// CPU-only real Win32 registry test; all writes stay in a unique HKCU fixture.
#include <windows.h>
#include <iostream>
#if __has_include("../virtualdesktop-openxr/game_profiles.h")
#include "../virtualdesktop-openxr/game_profiles.h"
#include <stdexcept>

void require(bool value, const char* message) {
    if (!value)
        throw std::runtime_error(message);
}
int main() {
    using namespace vdxr_profiles;
    const auto base = L"Software\\VDXRProfileNativeTests\\" + std::to_wstring(GetCurrentProcessId());
    const auto exe = L"C:\\ProfileFixtures\\One\\fixture.exe";
    try {
        require(profileId(exe) == profileId(L"c:/profilefixtures/one/sub/../FIXTURE.EXE"), "identity normalization");
        require(profileId(exe) == L"40d1fe279f0e8a92", "Controls/runtime UTF16 hash contract");
        require(profileId(L"\\\\?\\unc\\SERVER\\SHARE\\FIXTURE.EXE") == profileId(L"\\\\server\\share\\fixture.exe"),
                "extended UNC case normalization");
        require(profileId(exe) != profileId(L"C:\\ProfileFixtures\\Two\\fixture.exe"), "basename collision");
        auto absent = readEffective(HKEY_CURRENT_USER, base, exe);
        require(absent.get("DLSSNR_Weights") == 0, "absent profile weights use stock");
        bool depthDefaultUsesAssist = absent.get("FrameGenerationDepthMode") == 1;
        std::cout << "DEPTH_DEFAULT scope=missing-global-and-profile actual="
                  << absent.get("FrameGenerationDepthMode").value_or(-1) << " expected=1\n";
        HKEY global{};
        require(RegCreateKeyExW(HKEY_CURRENT_USER,
                                base.c_str(),
                                0,
                                nullptr,
                                0,
                                KEY_ALL_ACCESS | KEY_WOW64_64KEY,
                                nullptr,
                                &global,
                                nullptr) == ERROR_SUCCESS,
                "fixture create");
        DWORD enabled = 1, mode = 3, intensity = 83;
        RegSetValueExW(global, L"DLSSNR_Enabled", 0, REG_DWORD, reinterpret_cast<BYTE*>(&enabled), sizeof(enabled));
        RegSetValueExW(global, L"FrameGenerationMode", 0, REG_DWORD, reinterpret_cast<BYTE*>(&mode), sizeof(mode));
        RegSetValueExW(
            global, L"DLSSNR_Intensity", 0, REG_DWORD, reinterpret_cast<BYTE*>(&intensity), sizeof(intensity));
        require(RegSetValueExW(
                    global, L"DLSSNR_Weights", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&mode), sizeof(mode)) ==
                    ERROR_SUCCESS,
                "global weights fixture");
        RegCloseKey(global);
        auto values = readEffective(HKEY_CURRENT_USER, base, exe);
        require(values.nrValid && values.fgValid && values.get("DLSSNR_Intensity") == 83, "global inheritance");
        require(values.get("DLSSNR_Weights") == 0, "weights must never inherit a global value");
        require(values.get("FoveationSize") == 100, "missing global/profile coverage must use full coverage");
        depthDefaultUsesAssist &= values.get("FrameGenerationDepthMode") == 1;
        std::cout << "DEPTH_DEFAULT scope=missing-global-value-and-profile actual="
                  << values.get("FrameGenerationDepthMode").value_or(-1) << " expected=1\n";
        require(RegOpenKeyExW(HKEY_CURRENT_USER, base.c_str(), 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &global) ==
                    ERROR_SUCCESS,
                "global coverage fixture");
        DWORD coverage = 90;
        RegSetValueExW(global, L"FoveationSize", 0, REG_DWORD, reinterpret_cast<BYTE*>(&coverage), sizeof(coverage));
        RegCloseKey(global);
        const auto path = base + L"\\Profiles\\" + profileId(exe);
        HKEY profile{};
        require(RegCreateKeyExW(HKEY_CURRENT_USER,
                                path.c_str(),
                                0,
                                nullptr,
                                0,
                                KEY_ALL_ACCESS | KEY_WOW64_64KEY,
                                nullptr,
                                &profile,
                                nullptr) == ERROR_SUCCESS,
                "profile create");
        auto identity = normalizeExecutable(exe);
        RegSetValueExW(profile,
                       L"ExecutablePath",
                       0,
                       REG_SZ,
                       reinterpret_cast<const BYTE*>(identity.c_str()),
                       static_cast<DWORD>((identity.size() + 1) * sizeof(wchar_t)));
        mode = 4;
        RegSetValueExW(profile, L"FrameGenerationMode", 0, REG_DWORD, reinterpret_cast<BYTE*>(&mode), sizeof(mode));
        values = readEffective(HKEY_CURRENT_USER, base, exe);
        require(values.get("FrameGenerationMode") == 4 && values.get("DLSSNR_Intensity") == 83 &&
                    values.get("FoveationSize") == 90,
                "profile mode and individual inheritance");
        depthDefaultUsesAssist &= values.get("FrameGenerationDepthMode") == 1;
        std::cout << "DEPTH_DEFAULT scope=missing-global-and-profile-values actual="
                  << values.get("FrameGenerationDepthMode").value_or(-1) << " expected=1\n";
        require(RegOpenKeyExW(HKEY_CURRENT_USER, base.c_str(), 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &global) ==
                    ERROR_SUCCESS,
                "global depth-mode fixture");
        const DWORD depthModes[][2] = {{0, 2}, {1, 0}, {2, 1}};
        for (const auto& modes : depthModes) {
            require(RegSetValueExW(global,
                                   L"FrameGenerationDepthMode",
                                   0,
                                   REG_DWORD,
                                   reinterpret_cast<const BYTE*>(&modes[0]),
                                   sizeof(DWORD)) == ERROR_SUCCESS,
                    "write explicit global depth mode");
            values = readEffective(HKEY_CURRENT_USER, base, exe);
            require(values.fgValid && values.get("FrameGenerationDepthMode") == static_cast<int>(modes[0]),
                    "missing profile depth mode inherits explicit global 0, 1 or 2");
            require(RegSetValueExW(profile,
                                   L"FrameGenerationDepthMode",
                                   0,
                                   REG_DWORD,
                                   reinterpret_cast<const BYTE*>(&modes[1]),
                                   sizeof(DWORD)) == ERROR_SUCCESS,
                    "write explicit profile depth mode");
            values = readEffective(HKEY_CURRENT_USER, base, exe);
            require(values.fgValid && values.get("FrameGenerationDepthMode") == static_cast<int>(modes[1]),
                    "explicit profile depth mode 0, 1 or 2 overrides the global value");
            std::cout << "DEPTH_EXPLICIT global=" << modes[0] << " inherited=" << modes[0] << " profile=" << modes[1]
                      << " effective=" << values.get("FrameGenerationDepthMode").value_or(-1) << '\n';
            require(RegDeleteValueW(profile, L"FrameGenerationDepthMode") == ERROR_SUCCESS,
                    "clear depth-mode profile override");
        }
        require(RegDeleteValueW(global, L"FrameGenerationDepthMode") == ERROR_SUCCESS,
                "clear depth-mode global fixture");
        RegCloseKey(global);
        require(depthDefaultUsesAssist, "missing global/profile depth mode must default to Depth Assist (1)");
        const wchar_t bad[] = L"100";
        for (const DWORD requested : {0u, 2u, 3u, 4u, 5u, 1u, 6u}) {
            require(RegSetValueExW(profile,
                                   L"FrameGenerationMode",
                                   0,
                                   REG_DWORD,
                                   reinterpret_cast<const BYTE*>(&requested),
                                   sizeof(requested)) == ERROR_SUCCESS,
                    "set frame generation for combined profile");
            for (const DWORD choice : {0u, 1u, 2u, 3u}) {
                require(RegSetValueExW(profile,
                                       L"DLSSNR_Weights",
                                       0,
                                       REG_DWORD,
                                       reinterpret_cast<const BYTE*>(&choice),
                                       sizeof(choice)) == ERROR_SUCCESS,
                        "set weights for combined profile");
                values = readEffective(HKEY_CURRENT_USER, base, exe);
                const bool validMode = requested != 1 && requested <= 5;
                require(values.nrValid && values.fgValid == validMode &&
                            values.get("FrameGenerationMode") == static_cast<int>(validMode ? requested : 0u) &&
                            values.get("DLSSNR_Weights") == static_cast<int>(choice),
                        "FG mode including Auto and weights remain independent");
            }
        }
        require(
            RegSetValueExW(
                profile, L"FrameGenerationMode", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&mode), sizeof(mode)) ==
                ERROR_SUCCESS,
            "restore fixed mode for error-path checks");
        for (const DWORD weights : {0u, 1u, 2u, 3u, 4u}) {
            require(RegSetValueExW(profile,
                                   L"DLSSNR_Weights",
                                   0,
                                   REG_DWORD,
                                   reinterpret_cast<const BYTE*>(&weights),
                                   sizeof(weights)) == ERROR_SUCCESS,
                    "per-title weights fixture");
            values = readEffective(HKEY_CURRENT_USER, base, exe);
            require(values.nrValid && values.fgValid &&
                        values.get("DLSSNR_Weights") == static_cast<int>(weights <= 3 ? weights : 0),
                    "per-title weights preserve explicit stock and reject unknown variants");
            require(readEffective(HKEY_CURRENT_USER, base, L"C:\\ProfileFixtures\\Two\\fixture.exe")
                            .get("DLSSNR_Weights") == 0,
                    "weights do not leak to a different image with the same basename");
        }
        require(
            RegSetValueExW(profile, L"DLSSNR_Weights", 0, REG_SZ, reinterpret_cast<const BYTE*>(bad), sizeof(bad)) ==
                ERROR_SUCCESS,
            "wrong weights value type fixture");
        values = readEffective(HKEY_CURRENT_USER, base, exe);
        require(values.nrValid && values.get("DLSSNR_Weights") == 0, "bad weights use stock without disabling NR");
        RegSetValueExW(profile, L"DLSSNR_Intensity", 0, REG_SZ, reinterpret_cast<const BYTE*>(bad), sizeof(bad));
        values = readEffective(HKEY_CURRENT_USER, base, exe);
        require(!values.nrValid && values.get("DLSSNR_Enabled") == 0 && values.get("FrameGenerationMode") == 4,
                "bad NR value must reject NR without changing FG");
        RegSetValueExW(profile, L"FrameGenerationBackend", 0, REG_SZ, reinterpret_cast<const BYTE*>(bad), sizeof(bad));
        values = readEffective(HKEY_CURRENT_USER, base, exe);
        require(!values.fgValid && values.get("FrameGenerationMode") == 0, "bad backend disables FG");
        RegDeleteValueW(profile, L"DLSSNR_Intensity");
        RegDeleteValueW(profile, L"FrameGenerationBackend");
        const wchar_t other[] = L"c:\\other\\fixture.exe";
        RegSetValueExW(profile, L"ExecutablePath", 0, REG_SZ, reinterpret_cast<const BYTE*>(other), sizeof(other));
        values = readEffective(HKEY_CURRENT_USER, base, exe);
        require(!values.nrValid && !values.fgValid && values.get("DLSSNR_Enabled") == 0 &&
                    values.get("FrameGenerationMode") == 0,
                "metadata collision rejection");
        RegCloseKey(profile);
        RegDeleteTreeW(HKEY_CURRENT_USER, base.c_str());
        std::cout << "game profile native policy PASS\n";
        return 0;
    } catch (const std::exception& error) {
        RegDeleteTreeW(HKEY_CURRENT_USER, base.c_str());
        std::cerr << error.what() << '\n';
        return 1;
    }
}
#else
int main() {
    std::cerr << "FAIL: executable profile policy is missing\n";
    return 1;
}
#endif
