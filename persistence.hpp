#pragma once

#include "hp_wmi.hpp"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace hp {

enum class SavedFanMode {
    None,
    Auto,
    Max,
    Manual,
};

struct SavedConfig {
    std::optional<ThermalProfile> profile;
    SavedFanMode fan_mode = SavedFanMode::None;
    uint8_t fan1_x100 = 0;
    uint8_t fan2_x100 = 0;
    PolicyVersion policy_version = PolicyVersion::Auto;

    bool has_any() const {
        return profile.has_value() || fan_mode != SavedFanMode::None;
    }
};

namespace detail {

inline std::string trim_ascii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

inline std::string to_lower_ascii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

inline std::string format_win32_error(DWORD err) {
    LPSTR buf = nullptr;
    const DWORD len = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        err,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPSTR>(&buf),
        0,
        nullptr);
    std::string msg;
    if (len > 0 && buf) {
        msg = trim_ascii(std::string(buf, len));
        LocalFree(buf);
    }
    if (msg.empty()) {
        return "Win32 error " + std::to_string(err);
    }
    return msg + " (error " + std::to_string(err) + ")";
}

inline bool parse_u8_strict(const std::string& s, uint8_t& out) {
    if (s.empty()) return false;
    for (char ch : s) {
        if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
    }
    char* end = nullptr;
    const unsigned long val = std::strtoul(s.c_str(), &end, 10);
    if (!end || *end != '\0' || val > 255ul) {
        return false;
    }
    out = static_cast<uint8_t>(val);
    return true;
}

inline const char* profile_to_lower(ThermalProfile p) {
    switch (p) {
        case ThermalProfile::Balanced:    return "balanced";
        case ThermalProfile::Performance: return "performance";
        case ThermalProfile::Cool:        return "cool";
    }
    return "balanced";
}

inline const char* profile_to_display(ThermalProfile p) {
    switch (p) {
        case ThermalProfile::Balanced:    return "Balanced";
        case ThermalProfile::Performance: return "Performance";
        case ThermalProfile::Cool:        return "Cool";
    }
    return "Balanced";
}

inline const char* policy_to_lower(PolicyVersion v) {
    switch (v) {
        case PolicyVersion::Auto: return "auto";
        case PolicyVersion::V0:   return "v0";
        case PolicyVersion::V1:   return "v1";
    }
    return "auto";
}

inline const char* fan_mode_to_lower(SavedFanMode m) {
    switch (m) {
        case SavedFanMode::None:   return "none";
        case SavedFanMode::Auto:   return "auto";
        case SavedFanMode::Max:    return "max";
        case SavedFanMode::Manual: return "manual";
    }
    return "none";
}

inline bool ensure_directory_exists(const std::wstring& dir, std::string& out_error) {
    if (dir.empty()) {
        out_error = "Directory path is empty.";
        return false;
    }
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        if (attrs & FILE_ATTRIBUTE_DIRECTORY) return true;
        out_error = "Config directory path exists and is not a directory.";
        return false;
    }

    const size_t sep = dir.find_last_of(L"\\/");
    if (sep != std::wstring::npos && sep > 0) {
        const std::wstring parent = dir.substr(0, sep);
        // Skip bare drive root such as "C:"
        if (!(parent.size() == 2 && parent[1] == L':')) {
            if (!ensure_directory_exists(parent, out_error)) {
                return false;
            }
        }
    }

    if (!CreateDirectoryW(dir.c_str(), nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) {
            out_error = "CreateDirectoryW failed: " + format_win32_error(err);
            return false;
        }
    }
    return true;
}

inline bool write_all_bytes(
    const std::wstring& path,
    const void* data,
    size_t size,
    std::string& out_error)
{
    HANDLE file = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        out_error = "CreateFileW failed: " + format_win32_error(GetLastError());
        return false;
    }

    const uint8_t* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    while (remaining > 0) {
        const DWORD chunk = remaining > 0x100000u ? 0x100000u : static_cast<DWORD>(remaining);
        DWORD written = 0;
        if (!WriteFile(file, ptr, chunk, &written, nullptr) || written == 0) {
            out_error = "WriteFile failed: " + format_win32_error(GetLastError());
            CloseHandle(file);
            return false;
        }
        ptr += written;
        remaining -= written;
    }

    FlushFileBuffers(file);
    CloseHandle(file);
    return true;
}

inline bool run_schtasks(
    const std::wstring& args,
    DWORD& out_exit_code,
    std::string& out_output,
    std::string& out_error)
{
    out_exit_code = 1;
    out_output.clear();

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        out_error = "CreatePipe failed: " + format_win32_error(GetLastError());
        return false;
    }
    // Parent's read end must not be inherited, or ReadFile will hang until timeout.
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = INVALID_HANDLE_VALUE;
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;

    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"schtasks.exe " + args;
    const BOOL ok = CreateProcessW(
        nullptr,
        &cmd[0],
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);

    // Close write end in parent immediately so ReadFile observes EOF when child exits.
    CloseHandle(write_pipe);

    if (!ok) {
        const DWORD err = GetLastError();
        CloseHandle(read_pipe);
        out_error = "Failed to launch schtasks.exe: " + format_win32_error(err);
        return false;
    }

    char buf[1024];
    DWORD bytes_read = 0;
    while (ReadFile(read_pipe, buf, sizeof(buf), &bytes_read, nullptr) && bytes_read > 0) {
        out_output.append(buf, bytes_read);
    }
    CloseHandle(read_pipe);

    WaitForSingleObject(pi.hProcess, 30000);
    if (!GetExitCodeProcess(pi.hProcess, &out_exit_code)) {
        out_error = "GetExitCodeProcess failed: " + format_win32_error(GetLastError());
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    out_output = trim_ascii(out_output);
    return true;
}

} // namespace detail

inline std::wstring config_dir() {
    std::wstring base;
    const DWORD needed = GetEnvironmentVariableW(L"ProgramData", nullptr, 0);
    if (needed > 0) {
        base.resize(needed);
        const DWORD written = GetEnvironmentVariableW(L"ProgramData", &base[0], needed);
        if (written > 0 && written < needed) {
            base.resize(written);
        } else {
            base.clear();
        }
    }
    if (base.empty()) {
        base = L"C:\\ProgramData";
    }
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) {
        base.pop_back();
    }
    return base + L"\\victus-lite";
}

inline std::wstring config_path() {
    return config_dir() + L"\\config.ini";
}

inline bool load_config(SavedConfig& out, std::string& out_error) {
    out = SavedConfig{};
    out_error.clear();

    const std::wstring path = config_path();
    HANDLE file = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return false;
        }
        out_error = "Failed to open config.ini: " + detail::format_win32_error(err);
        return false;
    }

    std::string content;
    char buf[4096];
    DWORD bytes_read = 0;
    BOOL read_ok = TRUE;
    while ((read_ok = ReadFile(file, buf, sizeof(buf), &bytes_read, nullptr)) != FALSE && bytes_read > 0) {
        content.append(buf, bytes_read);
        if (content.size() > 1048576u) {
            CloseHandle(file);
            out_error = "config.ini exceeds maximum supported size.";
            return false;
        }
    }
    if (!read_ok) {
        const DWORD err = GetLastError();
        if (err != ERROR_HANDLE_EOF) {
            CloseHandle(file);
            out_error = "Failed to read config.ini: " + detail::format_win32_error(err);
            return false;
        }
    }
    CloseHandle(file);

    // Strip optional UTF-8 BOM
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF)
    {
        content.erase(0, 3);
    }

    size_t pos = 0;
    while (pos < content.size()) {
        const size_t nl = content.find('\n', pos);
        const std::string raw_line = (nl == std::string::npos)
            ? content.substr(pos)
            : content.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? content.size() : nl + 1;

        const std::string line = detail::trim_ascii(raw_line);
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') {
            continue;
        }

        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }

        const std::string key = detail::to_lower_ascii(detail::trim_ascii(line.substr(0, eq)));
        const std::string val = detail::to_lower_ascii(detail::trim_ascii(line.substr(eq + 1)));

        if (key == "profile") {
            if (val == "balanced") out.profile = ThermalProfile::Balanced;
            else if (val == "performance") out.profile = ThermalProfile::Performance;
            else if (val == "cool") out.profile = ThermalProfile::Cool;
            else {
                out_error = "Invalid profile in config.ini: " + val;
                return false;
            }
        } else if (key == "fan_mode") {
            if (val == "auto") out.fan_mode = SavedFanMode::Auto;
            else if (val == "max") out.fan_mode = SavedFanMode::Max;
            else if (val == "manual") out.fan_mode = SavedFanMode::Manual;
            else {
                out_error = "Invalid fan_mode in config.ini: " + val;
                return false;
            }
        } else if (key == "fan1") {
            if (!detail::parse_u8_strict(val, out.fan1_x100)) {
                out_error = "Invalid fan1 value in config.ini: " + val;
                return false;
            }
        } else if (key == "fan2") {
            if (!detail::parse_u8_strict(val, out.fan2_x100)) {
                out_error = "Invalid fan2 value in config.ini: " + val;
                return false;
            }
        } else if (key == "policy_version") {
            if (val == "auto") out.policy_version = PolicyVersion::Auto;
            else if (val == "v0") out.policy_version = PolicyVersion::V0;
            else if (val == "v1") out.policy_version = PolicyVersion::V1;
            else {
                out_error = "Invalid policy_version in config.ini: " + val;
                return false;
            }
        }
    }

    return true;
}

inline bool save_config(const SavedConfig& cfg, std::string& out_error) {
    out_error.clear();

    const std::wstring dir = config_dir();
    if (!detail::ensure_directory_exists(dir, out_error)) {
        return false;
    }

    std::string body;
    if (cfg.profile.has_value()) {
        body += "profile=";
        body += detail::profile_to_lower(*cfg.profile);
        body += "\r\n";
    }
    if (cfg.fan_mode != SavedFanMode::None) {
        body += "fan_mode=";
        body += detail::fan_mode_to_lower(cfg.fan_mode);
        body += "\r\n";
        if (cfg.fan_mode == SavedFanMode::Manual) {
            body += "fan1=" + std::to_string(cfg.fan1_x100) + "\r\n";
            body += "fan2=" + std::to_string(cfg.fan2_x100) + "\r\n";
        }
    }
    body += "policy_version=";
    body += detail::policy_to_lower(cfg.policy_version);
    body += "\r\n";

    const std::wstring target = config_path();
    const std::wstring tmp = target + L".tmp";
    if (!detail::write_all_bytes(tmp, body.data(), body.size(), out_error)) {
        DeleteFileW(tmp.c_str());
        return false;
    }

    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        out_error = "MoveFileExW failed: " + detail::format_win32_error(GetLastError());
        DeleteFileW(tmp.c_str());
        return false;
    }

    return true;
}

inline bool delete_config(std::string& out_error) {
    out_error.clear();
    if (DeleteFileW(config_path().c_str())) {
        return true;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
        return true;
    }
    out_error = "DeleteFileW failed: " + detail::format_win32_error(err);
    return false;
}

inline std::string format_config_summary(const SavedConfig& cfg) {
    if (!cfg.has_any()) {
        return "none";
    }

    std::string summary;
    if (cfg.profile.has_value()) {
        summary += "profile=";
        summary += detail::profile_to_display(*cfg.profile);
    }
    if (cfg.fan_mode != SavedFanMode::None) {
        if (!summary.empty()) summary += ", ";
        switch (cfg.fan_mode) {
            case SavedFanMode::Auto:
                summary += "fan=Auto";
                break;
            case SavedFanMode::Max:
                summary += "fan=Max";
                break;
            case SavedFanMode::Manual:
                summary += "fan=Manual (" +
                    std::to_string(static_cast<unsigned>(cfg.fan1_x100) * 100u) + "/" +
                    std::to_string(static_cast<unsigned>(cfg.fan2_x100) * 100u) + " RPM)";
                break;
            case SavedFanMode::None:
                break;
        }
    }
    summary += " (policy=";
    summary += detail::policy_to_lower(cfg.policy_version);
    summary += ")";
    return summary;
}

inline std::wstring xml_escape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        switch (ch) {
            case L'&':  out += L"&amp;"; break;
            case L'<':  out += L"&lt;"; break;
            case L'>':  out += L"&gt;"; break;
            case L'"':  out += L"&quot;"; break;
            case L'\'': out += L"&apos;"; break;
            default:    out.push_back(ch); break;
        }
    }
    return out;
}

inline bool install_startup_task(const std::wstring& exe_path, std::string& out_error) {
    out_error.clear();
    if (exe_path.empty()) {
        out_error = "Executable path is empty.";
        return false;
    }

    const std::wstring dir = config_dir();
    if (!detail::ensure_directory_exists(dir, out_error)) {
        return false;
    }

    static_assert(sizeof(wchar_t) == 2, "Expected UTF-16 wchar_t on Windows");

    const std::wstring sub_troubleshooter = xml_escape(
        L"<QueryList><Query Id=\"0\" Path=\"System\">"
        L"<Select Path=\"System\">*[System[Provider[@Name='Microsoft-Windows-Power-Troubleshooter'] and EventID=1]]</Select>"
        L"</Query></QueryList>");
    const std::wstring sub_kernel_power = xml_escape(
        L"<QueryList><Query Id=\"0\" Path=\"System\">"
        L"<Select Path=\"System\">*[System[Provider[@Name='Microsoft-Windows-Kernel-Power'] and EventID=507]]</Select>"
        L"</Query></QueryList>");

    std::wstring xml;
    xml.reserve(2048);
    xml += L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n";
    xml += L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n";
    xml += L"  <Triggers>\r\n";
    xml += L"    <BootTrigger>\r\n";
    xml += L"      <Enabled>true</Enabled>\r\n";
    xml += L"      <Delay>PT5S</Delay>\r\n";
    xml += L"    </BootTrigger>\r\n";
    xml += L"    <EventTrigger>\r\n";
    xml += L"      <Enabled>true</Enabled>\r\n";
    xml += L"      <Subscription>" + sub_troubleshooter + L"</Subscription>\r\n";
    xml += L"    </EventTrigger>\r\n";
    xml += L"    <EventTrigger>\r\n";
    xml += L"      <Enabled>true</Enabled>\r\n";
    xml += L"      <Subscription>" + sub_kernel_power + L"</Subscription>\r\n";
    xml += L"    </EventTrigger>\r\n";
    xml += L"  </Triggers>\r\n";
    xml += L"  <Principals>\r\n";
    xml += L"    <Principal id=\"Author\">\r\n";
    xml += L"      <UserId>S-1-5-18</UserId>\r\n";
    xml += L"      <RunLevel>HighestAvailable</RunLevel>\r\n";
    xml += L"    </Principal>\r\n";
    xml += L"  </Principals>\r\n";
    xml += L"  <Settings>\r\n";
    xml += L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n";
    xml += L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n";
    xml += L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n";
    xml += L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n";
    xml += L"    <Enabled>true</Enabled>\r\n";
    xml += L"    <Hidden>true</Hidden>\r\n";
    xml += L"    <ExecutionTimeLimit>PT1M</ExecutionTimeLimit>\r\n";
    xml += L"  </Settings>\r\n";
    xml += L"  <Actions Context=\"Author\">\r\n";
    xml += L"    <Exec>\r\n";
    xml += L"      <Command>" + xml_escape(exe_path) + L"</Command>\r\n";
    xml += L"      <Arguments>apply</Arguments>\r\n";
    xml += L"    </Exec>\r\n";
    xml += L"  </Actions>\r\n";
    xml += L"</Task>\r\n";

    std::vector<uint8_t> bytes;
    bytes.reserve(2 + xml.size() * sizeof(wchar_t));
    bytes.push_back(0xFF);
    bytes.push_back(0xFE);
    const uint8_t* raw = reinterpret_cast<const uint8_t*>(xml.data());
    bytes.insert(bytes.end(), raw, raw + xml.size() * sizeof(wchar_t));

    const std::wstring xml_path = dir + L"\\task.xml";
    if (!detail::write_all_bytes(xml_path, bytes.data(), bytes.size(), out_error)) {
        DeleteFileW(xml_path.c_str());
        return false;
    }

    DWORD exit_code = 1;
    std::string output;
    const std::wstring args = L"/Create /TN \"victus-lite\" /XML \"" + xml_path + L"\" /F";
    const bool launched = detail::run_schtasks(args, exit_code, output, out_error);
    DeleteFileW(xml_path.c_str());

    if (!launched) {
        return false;
    }
    if (exit_code != 0) {
        out_error = "schtasks /Create failed (exit " + std::to_string(exit_code) + ")";
        if (!output.empty()) {
            out_error += ": " + output;
        }
        return false;
    }
    return true;
}

inline bool is_startup_task_installed() {
    DWORD exit_code = 1;
    std::string output;
    std::string error;
    if (!detail::run_schtasks(L"/Query /TN \"victus-lite\"", exit_code, output, error)) {
        return false;
    }
    return exit_code == 0;
}

inline bool remove_startup_task(std::string& out_error) {
    out_error.clear();
    if (!is_startup_task_installed()) {
        return true;
    }

    DWORD exit_code = 1;
    std::string output;
    if (!detail::run_schtasks(L"/Delete /TN \"victus-lite\" /F", exit_code, output, out_error)) {
        return false;
    }
    if (exit_code != 0) {
        out_error = "schtasks /Delete failed (exit " + std::to_string(exit_code) + ")";
        if (!output.empty()) {
            out_error += ": " + output;
        }
        return false;
    }
    return true;
}

} // namespace hp
