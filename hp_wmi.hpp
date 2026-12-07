#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <oleauto.h>
#include <wbemidl.h>

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shell32.lib")
#endif

namespace hp {

struct Bstr {
    BSTR value = nullptr;
    explicit Bstr(const wchar_t* s) : value(SysAllocString(s)) {}
    ~Bstr() { if (value) SysFreeString(value); }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    operator BSTR() const { return value; }
};

enum class PolicyVersion {
    Auto,
    V1,
    V0,
};

enum class ThermalProfile {
    Balanced,
    Performance,
    Cool,
};

struct FanStatus {
    uint32_t fan1_rpm = 0;
    uint32_t fan2_rpm = 0;
};

struct BiosCallResult {
    bool ok = false;
    uint32_t bios_return_code = 0;
    std::vector<uint8_t> data;
    std::string error;
};

class WmiController {
public:
    WmiController() = default;
    ~WmiController() { close(); }

    WmiController(const WmiController&) = delete;
    WmiController& operator=(const WmiController&) = delete;

    bool init(std::string& out_error) {
        close();

        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
            out_error = "CoInitializeEx failed: " + hex_hr(hr);
            close();
            return false;
        }
        com_initialized_ = SUCCEEDED(hr);

        hr = CoInitializeSecurity(
            nullptr, -1, nullptr, nullptr,
            RPC_C_AUTHN_LEVEL_DEFAULT,
            RPC_C_IMP_LEVEL_IMPERSONATE,
            nullptr, EOAC_NONE, nullptr);
        if (FAILED(hr) && hr != RPC_E_TOO_LATE) {
            out_error = "CoInitializeSecurity failed: " + hex_hr(hr);
            close();
            return false;
        }

        hr = CoCreateInstance(
            CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
            IID_IWbemLocator, reinterpret_cast<void**>(&locator_));
        if (FAILED(hr) || !locator_) {
            out_error = "CoCreateInstance(WbemLocator) failed: " + hex_hr(hr);
            close();
            return false;
        }

        hr = locator_->ConnectServer(
            Bstr(L"ROOT\\WMI"),
            nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services_);
        if (FAILED(hr) || !services_) {
            out_error = "ConnectServer(ROOT\\WMI) failed (run as Administrator): " + hex_hr(hr);
            close();
            return false;
        }

        hr = CoSetProxyBlanket(
            services_, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
            RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
            nullptr, EOAC_NONE);
        if (FAILED(hr)) {
            out_error = "CoSetProxyBlanket failed: " + hex_hr(hr);
            close();
            return false;
        }

        // Locate the first active hpqBIntM instance path.
        IEnumWbemClassObject* enumerator = nullptr;
        hr = services_->CreateInstanceEnum(
            Bstr(L"hpqBIntM"),
            WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
            nullptr, &enumerator);
        if (FAILED(hr) || !enumerator) {
            out_error = "hpqBIntM class not found (HP BIOS WMI unavailable): " + hex_hr(hr);
            close();
            return false;
        }

        IWbemClassObject* obj = nullptr;
        ULONG returned = 0;
        hr = enumerator->Next(WBEM_INFINITE, 1, &obj, &returned);
        enumerator->Release();

        if (FAILED(hr) || returned == 0 || !obj) {
            if (obj) obj->Release();
            out_error = "No hpqBIntM instance found (run as Administrator on an HP OMEN/Victus).";
            close();
            return false;
        }

        VARIANT path_var;
        VariantInit(&path_var);
        hr = obj->Get(L"__RELPATH", 0, &path_var, nullptr, nullptr);
        obj->Release();

        if (FAILED(hr) || path_var.vt != VT_BSTR || !path_var.bstrVal) {
            VariantClear(&path_var);
            out_error = "Failed to read hpqBIntM __RELPATH.";
            close();
            return false;
        }

        instance_path_ = path_var.bstrVal;
        VariantClear(&path_var);
        return true;
    }

    void close() {
        instance_path_.clear();
        if (services_) {
            services_->Release();
            services_ = nullptr;
        }
        if (locator_) {
            locator_->Release();
            locator_ = nullptr;
        }
        if (com_initialized_) {
            CoUninitialize();
            com_initialized_ = false;
        }
    }

    /**
     * Set the thermal profile using HP v1 (0x30/0x31/0x50) or v0 (0x00/0x01/0x02) bytes.
     * In Auto mode, tries v1 first and falls back to v0 if the BIOS rejects v1.
     */
    BiosCallResult set_thermal_profile(ThermalProfile profile, PolicyVersion version = PolicyVersion::Auto) {
        auto policy_byte = [profile](bool v0) -> uint8_t {
            switch (profile) {
                case ThermalProfile::Balanced:    return v0 ? 0x00 : 0x30;
                case ThermalProfile::Performance: return v0 ? 0x01 : 0x31;
                case ThermalProfile::Cool:        return v0 ? 0x02 : 0x50;
            }
            return v0 ? 0x00 : 0x30;
        };

        auto send_policy = [this](uint8_t code) {
            return call_bios(0x20008, 0x1A, { 0xFF, code }, L"hpqBIOSInt0");
        };

        if (version == PolicyVersion::V0) return send_policy(policy_byte(true));
        if (version == PolicyVersion::V1) return send_policy(policy_byte(false));

        BiosCallResult res = send_policy(policy_byte(false));
        if (!res.ok) {
            BiosCallResult v0_res = send_policy(policy_byte(true));
            if (v0_res.ok) return v0_res;
        }
        return res;
    }

    BiosCallResult set_fan_max(bool enable) {
        // Command 0x20008, CommandType 0x27: { 0x01 } = Max, { 0x00 } = Auto
        const std::vector<uint8_t> payload = { static_cast<uint8_t>(enable ? 0x01 : 0x00) };
        return call_bios(0x20008, 0x27, payload, L"hpqBIOSInt0");
    }

    BiosCallResult set_fan_levels(uint8_t fan1_x100, uint8_t fan2_x100) {
        // Command 0x20008, CommandType 0x2E: { fan1_level, fan2_level } in 100-RPM units (0 = auto)
        const std::vector<uint8_t> payload = { fan1_x100, fan2_x100 };
        return call_bios(0x20008, 0x2E, payload, L"hpqBIOSInt0");
    }

    std::optional<FanStatus> get_fan_status(std::string& out_error) {
        // Command 0x20008, CommandType 0x2D: returns fan speeds divided by 100
        auto res = call_bios(0x20008, 0x2D, {}, L"hpqBIOSInt128");
        if (!res.ok) {
            out_error = res.error;
            return std::nullopt;
        }
        FanStatus status{};
        if (res.data.size() >= 1) status.fan1_rpm = static_cast<uint32_t>(res.data[0]) * 100u;
        if (res.data.size() >= 2) status.fan2_rpm = static_cast<uint32_t>(res.data[1]) * 100u;
        return status;
    }

    BiosCallResult call_bios(
        uint32_t command,
        uint32_t command_type,
        const std::vector<uint8_t>& payload,
        const wchar_t* method_name = L"hpqBIOSInt128")
    {
        BiosCallResult result{};
        if (!services_ || instance_path_.empty()) {
            result.error = "WMI controller not initialized.";
            return result;
        }

        IWbemClassObject* bintm_class = nullptr;
        HRESULT hr = services_->GetObject(Bstr(L"hpqBIntM"), 0, nullptr, &bintm_class, nullptr);
        if (FAILED(hr) || !bintm_class) {
            result.error = "GetObject(hpqBIntM) failed: " + hex_hr(hr);
            return result;
        }

        IWbemClassObject* in_params_def = nullptr;
        hr = bintm_class->GetMethod(method_name, 0, &in_params_def, nullptr);
        bintm_class->Release();
        if (FAILED(hr) || !in_params_def) {
            result.error = "GetMethod failed: " + hex_hr(hr);
            return result;
        }

        IWbemClassObject* in_params = nullptr;
        hr = in_params_def->SpawnInstance(0, &in_params);
        in_params_def->Release();
        if (FAILED(hr) || !in_params) {
            result.error = "SpawnInstance(in_params) failed: " + hex_hr(hr);
            return result;
        }

        IWbemClassObject* data_in_class = nullptr;
        hr = services_->GetObject(Bstr(L"hpqBDataIn"), 0, nullptr, &data_in_class, nullptr);
        if (FAILED(hr) || !data_in_class) {
            in_params->Release();
            result.error = "GetObject(hpqBDataIn) failed: " + hex_hr(hr);
            return result;
        }

        IWbemClassObject* data_in = nullptr;
        hr = data_in_class->SpawnInstance(0, &data_in);
        data_in_class->Release();
        if (FAILED(hr) || !data_in) {
            in_params->Release();
            result.error = "SpawnInstance(hpqBDataIn) failed: " + hex_hr(hr);
            return result;
        }

        // Populate hpqBDataIn fields: Sign ("SECU"), Command, CommandType, Size, hpqBData
        const std::vector<uint8_t> sign = { 'S', 'E', 'C', 'U' };
        auto fail_in = [&](const char* field, HRESULT put_hr) -> BiosCallResult {
            data_in->Release();
            in_params->Release();
            result.error = std::string("Failed to set hpqBDataIn.") + field + ": " + hex_hr(put_hr);
            return result;
        };

        if (FAILED(hr = put_byte_array(data_in, L"Sign", sign))) {
            return fail_in("Sign", hr);
        }
        if (FAILED(hr = put_uint32(data_in, L"Command", command))) {
            return fail_in("Command", hr);
        }
        if (FAILED(hr = put_uint32(data_in, L"CommandType", command_type))) {
            return fail_in("CommandType", hr);
        }
        if (FAILED(hr = put_uint32(data_in, L"Size", static_cast<uint32_t>(payload.size())))) {
            return fail_in("Size", hr);
        }
        if (!payload.empty() && FAILED(hr = put_byte_array(data_in, L"hpqBData", payload))) {
            return fail_in("hpqBData", hr);
        }

        VARIANT v_in;
        VariantInit(&v_in);
        v_in.vt = VT_UNKNOWN;
        v_in.punkVal = data_in;
        data_in->AddRef();
        hr = in_params->Put(L"InData", 0, &v_in, 0);
        VariantClear(&v_in);
        data_in->Release();

        if (FAILED(hr)) {
            in_params->Release();
            result.error = "Failed to bind InData parameter: " + hex_hr(hr);
            return result;
        }

        IWbemClassObject* out_params = nullptr;
        hr = services_->ExecMethod(
            Bstr(instance_path_.c_str()),
            Bstr(method_name),
            0, nullptr, in_params, &out_params, nullptr);
        in_params->Release();

        if (FAILED(hr) || !out_params) {
            result.error = "ExecMethod failed: " + hex_hr(hr);
            return result;
        }

        VARIANT v_out;
        VariantInit(&v_out);
        hr = out_params->Get(L"OutData", 0, &v_out, nullptr, nullptr);
        out_params->Release();

        if (FAILED(hr) || v_out.vt != VT_UNKNOWN || !v_out.punkVal) {
            VariantClear(&v_out);
            result.error = FAILED(hr)
                ? "Failed to read OutData from BIOS response: " + hex_hr(hr)
                : "Missing or invalid OutData in BIOS response.";
            return result;
        }

        IWbemClassObject* out_data = nullptr;
        hr = v_out.punkVal->QueryInterface(IID_IWbemClassObject, reinterpret_cast<void**>(&out_data));
        VariantClear(&v_out);
        if (FAILED(hr) || !out_data) {
            result.error = "QueryInterface(IWbemClassObject) on OutData failed: " + hex_hr(hr);
            return result;
        }

        VARIANT v_rc;
        VariantInit(&v_rc);
        hr = out_data->Get(L"rwReturnCode", 0, &v_rc, nullptr, nullptr);
        bool has_valid_rc = false;
        if (SUCCEEDED(hr)) {
            switch (v_rc.vt) {
                case VT_UI4:
                    result.bios_return_code = v_rc.ulVal;
                    has_valid_rc = true;
                    break;
                case VT_I4:
                    result.bios_return_code = static_cast<uint32_t>(v_rc.lVal);
                    has_valid_rc = true;
                    break;
                case VT_UI2:
                    result.bios_return_code = static_cast<uint32_t>(v_rc.uiVal);
                    has_valid_rc = true;
                    break;
                case VT_I2:
                    result.bios_return_code = static_cast<uint32_t>(static_cast<int32_t>(v_rc.iVal));
                    has_valid_rc = true;
                    break;
                case VT_UI1:
                    result.bios_return_code = static_cast<uint32_t>(v_rc.bVal);
                    has_valid_rc = true;
                    break;
                case VT_I1:
                    result.bios_return_code = static_cast<uint32_t>(static_cast<int32_t>(v_rc.cVal));
                    has_valid_rc = true;
                    break;
                default:
                    if (v_rc.vt != VT_NULL && v_rc.vt != VT_EMPTY && v_rc.vt != VT_BOOL) {
                        VARIANT v_u4;
                        VariantInit(&v_u4);
                        if (SUCCEEDED(VariantChangeType(&v_u4, &v_rc, 0, VT_UI4))) {
                            result.bios_return_code = v_u4.ulVal;
                            has_valid_rc = true;
                        }
                        VariantClear(&v_u4);
                    }
                    break;
            }
        }
        VariantClear(&v_rc);

        if (!has_valid_rc) {
            out_data->Release();
            result.error = FAILED(hr)
                ? "Failed to read rwReturnCode from BIOS OutData: " + hex_hr(hr)
                : "Missing, null, or non-integer rwReturnCode in BIOS OutData.";
            return result;
        }

        VARIANT v_bytes;
        VariantInit(&v_bytes);
        if (SUCCEEDED(out_data->Get(L"Data", 0, &v_bytes, nullptr, nullptr)) &&
            (v_bytes.vt == (VT_ARRAY | VT_UI1)) && v_bytes.parray) {
            LONG lb = 0, ub = 0;
            if (SUCCEEDED(SafeArrayGetLBound(v_bytes.parray, 1, &lb)) &&
                SUCCEEDED(SafeArrayGetUBound(v_bytes.parray, 1, &ub)) &&
                ub >= lb) {
                uint8_t* raw = nullptr;
                if (SUCCEEDED(SafeArrayAccessData(v_bytes.parray, reinterpret_cast<void**>(&raw))) && raw) {
                    result.data.assign(raw, raw + (ub - lb + 1));
                    SafeArrayUnaccessData(v_bytes.parray);
                }
            }
        }
        VariantClear(&v_bytes);
        out_data->Release();

        result.ok = (result.bios_return_code == 0);
        if (!result.ok) {
            result.error = "BIOS returned non-zero status: " + hex_u32(result.bios_return_code);
        }
        return result;
    }

private:
    static HRESULT put_uint32(IWbemClassObject* obj, const wchar_t* name, uint32_t value) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = static_cast<LONG>(value);
        HRESULT hr = obj->Put(name, 0, &v, CIM_UINT32);
        VariantClear(&v);
        return hr;
    }

    static HRESULT put_byte_array(IWbemClassObject* obj, const wchar_t* name, const std::vector<uint8_t>& bytes) {
        SAFEARRAYBOUND bound{};
        bound.lLbound = 0;
        bound.cElements = static_cast<ULONG>(bytes.size());
        SAFEARRAY* sa = SafeArrayCreate(VT_UI1, 1, &bound);
        if (!sa) return E_OUTOFMEMORY;

        uint8_t* raw = nullptr;
        HRESULT hr = SafeArrayAccessData(sa, reinterpret_cast<void**>(&raw));
        if (FAILED(hr) || (!bytes.empty() && !raw)) {
            SafeArrayDestroy(sa);
            return FAILED(hr) ? hr : E_POINTER;
        }
        for (size_t i = 0; i < bytes.size(); ++i) raw[i] = bytes[i];
        hr = SafeArrayUnaccessData(sa);
        if (FAILED(hr)) {
            SafeArrayDestroy(sa);
            return hr;
        }

        VARIANT v;
        VariantInit(&v);
        v.vt = VT_ARRAY | VT_UI1;
        v.parray = sa;
        hr = obj->Put(name, 0, &v, CIM_UINT8 | CIM_FLAG_ARRAY);
        VariantClear(&v);
        return hr;
    }

    static std::string hex_hr(HRESULT hr) {
        char buf[32];
        snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
        return buf;
    }

    static std::string hex_u32(uint32_t v) {
        char buf[32];
        snprintf(buf, sizeof(buf), "0x%08X", v);
        return buf;
    }

    IWbemLocator* locator_ = nullptr;
    IWbemServices* services_ = nullptr;
    std::wstring instance_path_;
    bool com_initialized_ = false;
};

} // namespace hp
