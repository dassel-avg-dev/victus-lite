#include "hp_wmi.hpp"
#include "persistence.hpp"

#include <shellapi.h>
#include <io.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr const char* kVersion = "1.3.0";

bool is_elevated() {
    BOOL admin = FALSE;
    SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
    PSID admin_group = nullptr;
    if (AllocateAndInitializeSid(
            &nt_auth, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
            0, 0, 0, 0, 0, 0, &admin_group)) {
        CheckTokenMembership(nullptr, admin_group, &admin);
        FreeSid(admin_group);
    }
    return admin == TRUE;
}

std::wstring get_exe_path() {
    std::wstring path(MAX_PATH, L'\0');
    DWORD len = GetModuleFileNameW(nullptr, &path[0], static_cast<DWORD>(path.size()));
    while (len == path.size() && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        path.resize(path.size() * 2);
        len = GetModuleFileNameW(nullptr, &path[0], static_cast<DWORD>(path.size()));
    }
    if (len == 0 || len >= path.size()) return {};
    path.resize(len);
    return path;
}

/** Relaunch self via UAC prompt when started interactively without elevation. */
bool try_relaunch_elevated(hp::PolicyVersion policy_ver, bool policy_explicit, bool save) {
    std::wstring exe_path = get_exe_path();
    if (exe_path.empty()) return false;

    std::wstring params;
    if (policy_explicit) {
        if (policy_ver == hp::PolicyVersion::V0) params += L"--v0";
        else if (policy_ver == hp::PolicyVersion::V1) params += L"--v1";
    }
    if (save) {
        if (!params.empty()) params += L" ";
        params += L"--save";
    }

    HINSTANCE res = ShellExecuteW(
        nullptr,
        L"runas",
        exe_path.c_str(),
        params.empty() ? nullptr : params.c_str(),
        nullptr,
        SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(res) > 32;
}

bool parse_int(const std::string& s, int& out) {
    if (s.empty() || std::isspace(static_cast<unsigned char>(s.front()))) {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    long val = std::strtol(s.c_str(), &end, 10);
    if (errno == ERANGE || end == s.c_str() || *end != '\0') {
        return false;
    }
    if (val < INT_MIN || val > INT_MAX) {
        return false;
    }
    out = static_cast<int>(val);
    return true;
}

uint8_t clamp_fan_level(int level_x100) {
    if (level_x100 <= 0) return 0;
    return static_cast<uint8_t>(std::clamp(level_x100, 20, 60));
}

bool is_known_command(const std::string& cmd) {
    return cmd == "status" || cmd == "st" ||
           cmd == "balanced" || cmd == "bal" ||
           cmd == "perf" || cmd == "performance" ||
           cmd == "cool" || cmd == "eco" ||
           cmd == "auto" || cmd == "fan-auto" ||
           cmd == "off" ||
           cmd == "max" || cmd == "fan-max" ||
           cmd == "fan" || cmd == "fan-set" ||
           cmd == "apply" ||
           cmd == "restore" || cmd == "reset" || cmd == "default";
}

void print_usage(std::ostream& os = std::cout) {
    os
        << "victus - Lightweight HP Victus/OMEN Performance & Fan CLI (v" << kVersion << ")\n\n"
        << "Commands (temporary until reboot/sleep unless -s/--save is passed):\n"
        << "  victus                  Interactive menu (auto-prompts Admin if double-clicked)\n"
        << "  victus status           Read current fan speeds (RPM) & saved persistence state\n"
        << "  victus perf             Set Performance mode (v1: 0x31, v0: 0x01)\n"
        << "  victus balanced | bal   Set Balanced mode (v1: 0x30, v0: 0x00)\n"
        << "  victus cool | eco       Set Cool/Eco mode (v1: 0x50, v0: 0x02)\n"
        << "  victus auto             Set fans to BIOS auto\n"
        << "  victus off              Turn off max/manual fan override + set Cool/Eco\n"
        << "  victus max              Set fans to Max speed\n"
        << "  victus fan <n> [n2]     Set manual fan speed in 100-RPM units (0=auto, or 20..60)\n"
        << "  victus apply            Re-apply saved config (used automatically on boot/wake)\n"
        << "  victus restore | reset  Restore Balanced + Auto fans, delete config & startup task\n\n"
        << "Options:\n"
        << "  -s, --save              Save this command's setting(s) for boot/wake (overwrites saved config)\n"
        << "  --no-save               Do not save (default; kept for backwards compatibility)\n"
        << "  --v0                    Force legacy v0 thermal policy bytes (older Victus/OMEN)\n"
        << "  --v1                    Force modern v1 thermal policy bytes (default: auto)\n"
        << "  -v, --version           Print version\n"
        << "  -h, --help              Print help\n";
}

void print_persistence_info() {
    hp::SavedConfig cfg;
    std::string err;
    bool loaded = hp::load_config(cfg, err);
    if (!err.empty()) {
        std::cerr << "[WARNING] Could not read saved config: " << err << "\n";
    }
    std::cout << "Saved config: " << (loaded ? hp::format_config_summary(cfg) : "none") << "\n";
    std::cout << "Startup task: " << (hp::is_startup_task_installed() ? "active" : "inactive") << "\n";
}

bool print_status(hp::WmiController& ctl) {
    std::string err;
    auto st = ctl.get_fan_status(err);
    if (!st) {
        std::cerr << "[ERROR] Could not read fan speeds: " << err << "\n";
        print_persistence_info();
        return false;
    }
    std::cout << "Fan 1: " << st->fan1_rpm << " RPM | Fan 2: " << st->fan2_rpm << " RPM\n";
    print_persistence_info();
    return true;
}

template <typename UpdateFn>
bool persist_setting(
    bool save,
    hp::PolicyVersion policy_ver,
    bool policy_explicit,
    UpdateFn&& update_fn)
{
    if (!save) return false;

    hp::SavedConfig cfg{};
    update_fn(cfg);
    cfg.policy_version = policy_explicit ? policy_ver : hp::PolicyVersion::Auto;

    std::string err;
    if (!hp::save_config(cfg, err)) {
        std::cerr << "[WARNING] Failed to save config: " << err << "\n";
        return false;
    }

    std::wstring exe_path = get_exe_path();
    if (exe_path.empty()) {
        std::cerr << "[WARNING] Failed to resolve executable path for startup task.\n";
        return false;
    }
    if (!hp::install_startup_task(exe_path, err)) {
        std::cerr << "[WARNING] Failed to install startup task: " << err << "\n";
        return false;
    }
    return true;
}

bool parse_fan_args(const std::vector<std::string>& args, uint8_t& u1, uint8_t& u2) {
    if (args.size() < 2) {
        std::cerr << "[ERROR] Usage: victus fan <level> [fan2_level] (0=auto, or 20..60)\n";
        return false;
    }
    int v1 = 0;
    if (!parse_int(args[1], v1) || v1 < 0) {
        std::cerr << "[ERROR] Invalid fan level '" << args[1] << "': expected 0 (auto) or 20..60.\n";
        return false;
    }
    int v2 = v1;
    if (args.size() >= 3) {
        if (!parse_int(args[2], v2) || v2 < 0) {
            std::cerr << "[ERROR] Invalid fan2 level '" << args[2] << "': expected 0 (auto) or 20..60.\n";
            return false;
        }
    }
    u1 = clamp_fan_level(v1);
    u2 = clamp_fan_level(v2);
    return true;
}

int handle_apply(hp::PolicyVersion cli_policy_ver, bool policy_explicit) {
    hp::SavedConfig cfg;
    std::string err;
    bool loaded = hp::load_config(cfg, err);
    if (!err.empty()) {
        std::cerr << "[ERROR] Failed to load saved config: " << err << "\n";
        return 1;
    }
    if (!loaded || !cfg.has_any()) {
        std::cout << "[INFO] No saved configuration to apply.\n";
        return 0;
    }

    if (!is_elevated()) {
        std::cerr << "[WARNING] Not running as Administrator. HP WMI BIOS calls will likely fail.\n";
    }

    hp::WmiController ctl;
    bool wmi_ok = false;
    for (int attempt = 1; attempt <= 5; ++attempt) {
        err.clear();
        if (ctl.init(err)) {
            wmi_ok = true;
            break;
        }
        ctl.close();
        if (attempt < 5) {
            std::cerr << "[WARNING] WMI init attempt " << attempt << "/5 failed (" << err
                      << "); retrying in 2s...\n";
            Sleep(2000);
        }
    }
    if (!wmi_ok) {
        std::cerr << "[FATAL] " << err << "\n";
        return 1;
    }

    bool all_ok = true;
    const hp::PolicyVersion eff_policy = policy_explicit ? cli_policy_ver : cfg.policy_version;

    if (cfg.profile.has_value()) {
        auto r = ctl.set_thermal_profile(*cfg.profile, eff_policy);
        if (r.ok) {
            std::cout << "[OK] Applied saved thermal profile.\n";
        } else {
            std::cerr << "[ERROR] Failed to apply saved thermal profile: " << r.error << "\n";
            all_ok = false;
        }
    }

    if (cfg.fan_mode == hp::SavedFanMode::Auto) {
        auto r_max = ctl.set_fan_max(false);
        auto r_lvl = ctl.set_fan_levels(0, 0);
        if (r_max.ok || r_lvl.ok) {
            std::cout << "[OK] Applied saved fan mode: Auto.\n";
        } else {
            std::cerr << "[ERROR] Failed to apply saved fan mode (Auto): "
                      << (!r_max.ok ? r_max.error : r_lvl.error) << "\n";
            all_ok = false;
        }
    } else if (cfg.fan_mode == hp::SavedFanMode::Max) {
        auto r = ctl.set_fan_max(true);
        if (r.ok) {
            std::cout << "[OK] Applied saved fan mode: Max.\n";
        } else {
            std::cerr << "[ERROR] Failed to apply saved fan mode (Max): " << r.error << "\n";
            all_ok = false;
        }
    } else if (cfg.fan_mode == hp::SavedFanMode::Manual) {
        ctl.set_fan_max(false);
        auto r = ctl.set_fan_levels(cfg.fan1_x100, cfg.fan2_x100);
        if (r.ok) {
            std::cout << "[OK] Applied saved fan mode: Manual ("
                      << (cfg.fan1_x100 * 100) << " / " << (cfg.fan2_x100 * 100) << " RPM).\n";
        } else {
            std::cerr << "[ERROR] Failed to apply saved fan mode (Manual): " << r.error << "\n";
            all_ok = false;
        }
    }

    return all_ok ? 0 : 1;
}

bool handle_command(
    hp::WmiController& ctl,
    const std::vector<std::string>& args,
    hp::PolicyVersion policy_ver,
    bool policy_explicit,
    bool save)
{
    const std::string& cmd = args[0];

    if (cmd == "status" || cmd == "st") {
        if (save) {
            std::cerr << "[WARNING] --save has no effect on '" << cmd << "'.\n";
        }
        return print_status(ctl);
    }
    if (cmd == "balanced" || cmd == "bal") {
        auto r = ctl.set_thermal_profile(hp::ThermalProfile::Balanced, policy_ver);
        if (r.ok) {
            bool saved = persist_setting(save, policy_ver, policy_explicit, [](hp::SavedConfig& cfg) {
                cfg.profile = hp::ThermalProfile::Balanced;
            });
            std::cout << "[OK] Mode set to Balanced"
                      << (saved ? " (saved for boot/wake)" : "") << ".\n";
        } else {
            std::cerr << "[ERROR] " << r.error << "\n";
        }
        return r.ok;
    }
    if (cmd == "perf" || cmd == "performance") {
        auto r = ctl.set_thermal_profile(hp::ThermalProfile::Performance, policy_ver);
        if (r.ok) {
            bool saved = persist_setting(save, policy_ver, policy_explicit, [](hp::SavedConfig& cfg) {
                cfg.profile = hp::ThermalProfile::Performance;
            });
            std::cout << "[OK] Mode set to Performance"
                      << (saved ? " (saved for boot/wake)" : "") << ".\n";
        } else {
            std::cerr << "[ERROR] " << r.error << "\n";
        }
        return r.ok;
    }
    if (cmd == "cool" || cmd == "eco") {
        auto r = ctl.set_thermal_profile(hp::ThermalProfile::Cool, policy_ver);
        if (r.ok) {
            bool saved = persist_setting(save, policy_ver, policy_explicit, [](hp::SavedConfig& cfg) {
                cfg.profile = hp::ThermalProfile::Cool;
            });
            std::cout << "[OK] Mode set to Cool/Eco"
                      << (saved ? " (saved for boot/wake)" : "") << ".\n";
        } else {
            std::cerr << "[ERROR] " << r.error << "\n";
        }
        return r.ok;
    }
    if (cmd == "auto" || cmd == "fan-auto") {
        auto r_max = ctl.set_fan_max(false);
        auto r_lvl = ctl.set_fan_levels(0, 0);
        if (r_max.ok || r_lvl.ok) {
            bool saved = persist_setting(save, policy_ver, policy_explicit, [](hp::SavedConfig& cfg) {
                cfg.fan_mode = hp::SavedFanMode::Auto;
                cfg.fan1_x100 = 0;
                cfg.fan2_x100 = 0;
            });
            std::cout << "[OK] Fans set to Auto"
                      << (saved ? " (saved for boot/wake)" : "") << ".\n";
            return true;
        }
        std::cerr << "[ERROR] " << (!r_max.ok ? r_max.error : r_lvl.error) << "\n";
        return false;
    }
    if (cmd == "off") {
        auto r_max = ctl.set_fan_max(false);
        auto r_lvl = ctl.set_fan_levels(0, 0);
        auto r_mode = ctl.set_thermal_profile(hp::ThermalProfile::Cool, policy_ver);
        if (r_mode.ok && (r_max.ok || r_lvl.ok)) {
            bool saved = persist_setting(save, policy_ver, policy_explicit, [](hp::SavedConfig& cfg) {
                cfg.fan_mode = hp::SavedFanMode::Auto;
                cfg.fan1_x100 = 0;
                cfg.fan2_x100 = 0;
                cfg.profile = hp::ThermalProfile::Cool;
            });
            std::cout << "[OK] Max/manual fan override off; Cool/Eco mode active (BIOS manages fan minimum)"
                      << (saved ? " (saved for boot/wake)" : "") << ".\n";
            return true;
        }
        std::cerr << "[ERROR] Failed: "
                  << (!r_mode.ok ? r_mode.error : (!r_max.ok ? r_max.error : r_lvl.error)) << "\n";
        return false;
    }
    if (cmd == "max" || cmd == "fan-max") {
        auto r = ctl.set_fan_max(true);
        if (r.ok) {
            bool saved = persist_setting(save, policy_ver, policy_explicit, [](hp::SavedConfig& cfg) {
                cfg.fan_mode = hp::SavedFanMode::Max;
            });
            std::cout << "[OK] Fans set to Max"
                      << (saved ? " (saved for boot/wake)" : "") << ".\n";
        } else {
            std::cerr << "[ERROR] " << r.error << "\n";
        }
        return r.ok;
    }
    if (cmd == "fan" || cmd == "fan-set") {
        uint8_t u1 = 0, u2 = 0;
        if (!parse_fan_args(args, u1, u2)) {
            return false;
        }
        if (u1 == 0 && u2 == 0) {
            auto r_max = ctl.set_fan_max(false);
            auto r_lvl = ctl.set_fan_levels(0, 0);
            if (r_max.ok || r_lvl.ok) {
                bool saved = persist_setting(save, policy_ver, policy_explicit, [](hp::SavedConfig& cfg) {
                    cfg.fan_mode = hp::SavedFanMode::Auto;
                    cfg.fan1_x100 = 0;
                    cfg.fan2_x100 = 0;
                });
                std::cout << "[OK] Fans set to Auto (0 RPM override)"
                          << (saved ? " (saved for boot/wake)" : "") << ".\n";
                return true;
            }
            std::cerr << "[ERROR] " << (!r_max.ok ? r_max.error : r_lvl.error)
                      << " (Some Victus 15 BIOS versions only allow auto / max.)\n";
            return false;
        }
        ctl.set_fan_max(false);
        auto r = ctl.set_fan_levels(u1, u2);
        if (r.ok) {
            bool saved = persist_setting(save, policy_ver, policy_explicit, [u1, u2](hp::SavedConfig& cfg) {
                cfg.fan_mode = hp::SavedFanMode::Manual;
                cfg.fan1_x100 = u1;
                cfg.fan2_x100 = u2;
            });
            std::cout << "[OK] Manual fan levels set: Fan1=" << (u1 * 100)
                      << " RPM, Fan2=" << (u2 * 100) << " RPM"
                      << (saved ? " (saved for boot/wake)" : "") << ".\n";
        } else {
            std::cerr << "[ERROR] " << r.error << " (Some Victus 15 BIOS versions only allow auto / max.)\n";
        }
        return r.ok;
    }
    if (cmd == "restore" || cmd == "reset" || cmd == "default") {
        if (save) {
            std::cerr << "[WARNING] --save has no effect on '" << cmd << "'.\n";
        }
        auto r_max = ctl.set_fan_max(false);
        auto r_lvl = ctl.set_fan_levels(0, 0);
        auto r_mode = ctl.set_thermal_profile(hp::ThermalProfile::Balanced, policy_ver);
        bool hw_ok = (r_max.ok || r_lvl.ok) && r_mode.ok;
        if (hw_ok) {
            std::cout << "[OK] Restored Balanced mode and Auto fans.\n";
        } else {
            std::cerr << "[ERROR] Failed to restore defaults: "
                      << (!r_mode.ok ? r_mode.error : (!r_max.ok ? r_max.error : r_lvl.error)) << "\n";
        }
        std::string perr;
        if (!hp::delete_config(perr)) {
            std::cerr << "[WARNING] Failed to delete saved config: " << perr << "\n";
        }
        perr.clear();
        if (!hp::remove_startup_task(perr)) {
            std::cerr << "[WARNING] Failed to remove startup task: " << perr << "\n";
        }
        return hw_ok;
    }

    print_usage(std::cerr);
    return false;
}

void run_interactive(
    hp::WmiController& ctl,
    hp::PolicyVersion policy_ver,
    bool policy_explicit,
    bool save)
{
    while (true) {
        std::cout << "\n=== victus-lite (v" << kVersion << ") ===\n";
        print_status(ctl);
        std::cout << "Save on apply: " << (save ? "ON" : "OFF") << "\n";
        std::cout
            << "1) Performance Mode\n"
            << "2) Balanced Mode\n"
            << "3) Cool / Eco Mode\n"
            << "4) Fan: Auto\n"
            << "5) Fan: Max\n"
            << "6) Fan: Manual RPM (if supported by BIOS)\n"
            << "7) Off (Cool/Eco + Auto Fan)\n"
            << "8) Restore Defaults (Balanced + Auto + clear persistence)\n"
            << "9) Toggle Save for Boot/Wake (currently " << (save ? "ON" : "OFF") << ")\n"
            << "10) Refresh Status\n"
            << "0) Exit\n"
            << "Select> ";

        int choice = -1;
        if (!(std::cin >> choice)) {
            if (std::cin.eof()) break;
            std::cin.clear();
            std::cin.ignore(1024, '\n');
            continue;
        }

        if (choice == 0) break;
        if (choice == 1) handle_command(ctl, {"perf"}, policy_ver, policy_explicit, save);
        else if (choice == 2) handle_command(ctl, {"balanced"}, policy_ver, policy_explicit, save);
        else if (choice == 3) handle_command(ctl, {"cool"}, policy_ver, policy_explicit, save);
        else if (choice == 4) handle_command(ctl, {"auto"}, policy_ver, policy_explicit, save);
        else if (choice == 5) handle_command(ctl, {"max"}, policy_ver, policy_explicit, save);
        else if (choice == 6) {
            int f1 = 0, f2 = 0;
            std::cout << "Enter Fan1 and Fan2 levels in 100-RPM units (0=auto, or 20..60, e.g. '35 35'): ";
            if (!(std::cin >> f1 >> f2)) {
                if (std::cin.eof()) break;
                std::cin.clear();
                std::cin.ignore(1024, '\n');
                std::cerr << "[ERROR] Invalid input. Expected two integers (0 or 20..60).\n";
                continue;
            }
            if (f1 < 0 || f2 < 0) {
                std::cerr << "[ERROR] Fan levels must be >= 0 (0=auto, or 20..60).\n";
                continue;
            }
            handle_command(
                ctl,
                {"fan", std::to_string(f1), std::to_string(f2)},
                policy_ver,
                policy_explicit,
                save);
        }
        else if (choice == 7) handle_command(ctl, {"off"}, policy_ver, policy_explicit, save);
        else if (choice == 8) handle_command(ctl, {"restore"}, policy_ver, policy_explicit, false);
        else if (choice == 9) {
            save = !save;
            std::cout << "[INFO] Save on apply is now " << (save ? "ON" : "OFF") << ".\n";
        }
    }
}

} // namespace

int main(int argc, char* argv[]) {
    hp::PolicyVersion policy_ver = hp::PolicyVersion::Auto;
    bool policy_explicit = false;
    bool save = false;
    std::vector<std::string> args;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help" || (args.empty() && a == "help")) {
            print_usage(std::cout);
            return 0;
        }
        if (a == "-v" || a == "--version" || (args.empty() && a == "version")) {
            std::cout << "victus-lite v" << kVersion << "\n";
            return 0;
        }
        if (a == "--v0") {
            policy_ver = hp::PolicyVersion::V0;
            policy_explicit = true;
            continue;
        }
        if (a == "--v1") {
            policy_ver = hp::PolicyVersion::V1;
            policy_explicit = true;
            continue;
        }
        if (a == "--save" || a == "-s") {
            save = true;
            continue;
        }
        if (a == "--no-save") {
            save = false;
            continue;
        }
        if (!a.empty() && a[0] == '-') {
            std::cerr << "[ERROR] Unknown option: " << a << "\n\n";
            print_usage(std::cerr);
            return 1;
        }
        args.push_back(std::move(a));
    }

    if (!args.empty()) {
        if (!is_known_command(args[0])) {
            std::cerr << "[ERROR] Unknown command: " << args[0] << "\n\n";
            print_usage(std::cerr);
            return 1;
        }
        if (args[0] == "fan" || args[0] == "fan-set") {
            uint8_t u1 = 0, u2 = 0;
            if (!parse_fan_args(args, u1, u2)) {
                return 1;
            }
        }
        if (args[0] == "apply") {
            if (save) {
                std::cerr << "[WARNING] --save has no effect on 'apply'.\n";
            }
            return handle_apply(policy_ver, policy_explicit);
        }
    }

    if (args.empty() && !is_elevated() && _isatty(_fileno(stdin))) {
        if (try_relaunch_elevated(policy_ver, policy_explicit, save)) {
            return 0;
        }
    }

    if (!is_elevated()) {
        std::cerr << "[WARNING] Not running as Administrator. HP WMI BIOS calls will likely fail.\n";
    }

    hp::WmiController ctl;
    std::string err;
    if (!ctl.init(err)) {
        std::cerr << "[FATAL] " << err << "\n";
        return 1;
    }

    if (!args.empty()) {
        return handle_command(ctl, args, policy_ver, policy_explicit, save) ? 0 : 1;
    }

    run_interactive(ctl, policy_ver, policy_explicit, save);
    return 0;
}
