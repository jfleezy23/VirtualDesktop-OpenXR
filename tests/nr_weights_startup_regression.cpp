// CPU-only admission regression. Redirect registry reads to a private volatile HKCU key.
#include "../virtualdesktop-openxr/pch.h"
#include "../virtualdesktop-openxr/runtime.h"
#include <nvsdk_ngx.h>

#include <filesystem>
#include <iostream>
#include <stdexcept>

#include "../virtualdesktop-openxr/game_profiles.h"
#include "../virtualdesktop-openxr/nr_model_weights.h"

static void require(bool value, const char* why) {
    if (!value)
        throw std::runtime_error(why);
}

namespace ngx {
    extern wil::unique_hmodule dlssnrModule;
    extern virtualdesktop_openxr::NrWeights loadedWeights;
    extern decltype(&::NVSDK_NGX_D3D12_CreateFeature) NVSDK_NGX_D3D12_CreateFeature;
    extern decltype(&::NVSDK_NGX_D3D12_ReleaseFeature) NVSDK_NGX_D3D12_ReleaseFeature;
    extern decltype(&::NVSDK_NGX_D3D12_EvaluateFeature) NVSDK_NGX_D3D12_EvaluateFeature;
} // namespace ngx

namespace virtualdesktop_openxr {
    extern std::filesystem::path dllHome;

    struct RuntimeFrameGenerationRegression {
        struct Parameters : NVSDK_NGX_Parameter {
#define DEFINE_PARAMETER_OVERLOAD(ValueType)                                                                           \
    void Set(const char*, ValueType) override {                                                                        \
    }                                                                                                                  \
    NVSDK_NGX_Result Get(const char*, ValueType*) const override {                                                     \
        return NVSDK_NGX_Result_Fail;                                                                                  \
    }
            DEFINE_PARAMETER_OVERLOAD(unsigned long long)
            DEFINE_PARAMETER_OVERLOAD(float)
            DEFINE_PARAMETER_OVERLOAD(double)
            DEFINE_PARAMETER_OVERLOAD(unsigned int)
            DEFINE_PARAMETER_OVERLOAD(int)
            DEFINE_PARAMETER_OVERLOAD(ID3D11Resource*)
            DEFINE_PARAMETER_OVERLOAD(ID3D12Resource*)
            DEFINE_PARAMETER_OVERLOAD(void*)
#undef DEFINE_PARAMETER_OVERLOAD
            void Reset() override {
            }
        };

        inline static bool succeed{};
        inline static int createCalls{};
        inline static std::uintptr_t fakeHandle{};

        static NVSDK_NGX_Result NVSDK_CONV create(ID3D12GraphicsCommandList*,
                                                  NVSDK_NGX_Feature,
                                                  NVSDK_NGX_Parameter*,
                                                  NVSDK_NGX_Handle** output) {
            ++createCalls;
            // Validate an opaque provider that writes its out parameter even on error.
            *output = reinterpret_cast<NVSDK_NGX_Handle*>(&fakeHandle);
            return succeed ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
        }

        static NVSDK_NGX_Result NVSDK_CONV release(NVSDK_NGX_Handle*) {
            return NVSDK_NGX_Result_Success;
        }
        static NVSDK_NGX_Result NVSDK_CONV evaluate(ID3D12GraphicsCommandList*,
                                                    const NVSDK_NGX_Handle*,
                                                    const NVSDK_NGX_Parameter*,
                                                    PFN_NVSDK_NGX_ProgressCallback) {
            return NVSDK_NGX_Result_Success;
        }

        static void checkCreateFailure(bool stock) {
            OpenXrRuntime runtime;
            Parameters parameters;
            runtime.m_ngxParameters = &parameters;
            const auto initialRelease = runtime.m_dlssnrFeatureRelease[0];
            const auto initialEvaluate = runtime.m_dlssnrFeatureEvaluate[0];
            // Use a harmless reference as the already-open dispatch owner and replace only Create.
            ngx::dlssnrModule.reset(LoadLibraryW(L"kernel32.dll"));
            require(ngx::dlssnrModule.get() != nullptr, "initialize test module owner");
            const auto oldCreate = ngx::NVSDK_NGX_D3D12_CreateFeature;
            const auto oldRelease = ngx::NVSDK_NGX_D3D12_ReleaseFeature;
            const auto oldEvaluate = ngx::NVSDK_NGX_D3D12_EvaluateFeature;
            ngx::loadedWeights = stock ? NrWeights::StockB : NrWeights::StrongBNba;
            ngx::NVSDK_NGX_D3D12_CreateFeature = create;
            ngx::NVSDK_NGX_D3D12_ReleaseFeature = release;
            ngx::NVSDK_NGX_D3D12_EvaluateFeature = evaluate;
            auto reset = wil::scope_exit([&] {
                ngx::NVSDK_NGX_D3D12_CreateFeature = oldCreate;
                ngx::NVSDK_NGX_D3D12_ReleaseFeature = oldRelease;
                ngx::NVSDK_NGX_D3D12_EvaluateFeature = oldEvaluate;
                ngx::dlssnrModule.reset();
                ngx::loadedWeights = NrWeights::StockB;
                runtime.m_ngxParameters = nullptr;
            });

            bool failureObserved{};
            try {
                runtime.createDlssnrFeature(0, {64, 64}, nullptr);
            } catch (const std::exception&) {
                failureObserved = true;
            }
            require(failureObserved && createCalls == 1, "a failed direct Create must be called exactly once");
            require(!runtime.m_dlssnrFeature[0] && runtime.m_dlssnrFeatureRelease[0] == initialRelease &&
                        runtime.m_dlssnrFeatureEvaluate[0] == initialEvaluate,
                    "provider failure published an invalid stereo handle");

            succeed = true;
            runtime.createDlssnrFeature(0, {64, 64}, nullptr);
            require(createCalls == 2 &&
                        runtime.m_dlssnrFeature[0] == reinterpret_cast<NVSDK_NGX_Handle*>(&fakeHandle) &&
                        runtime.m_dlssnrFeatureRelease[0] == release && runtime.m_dlssnrFeatureEvaluate[0] == evaluate,
                    "successful retry did not publish the matched handle and dispatch");
            runtime.m_dlssnrFeature[0] = nullptr;
            runtime.m_dlssnrFeatureRelease[0] = nullptr;
            runtime.m_dlssnrFeatureEvaluate[0] = nullptr;
        }
    };
} // namespace virtualdesktop_openxr

int wmain(int argc, wchar_t* argv[]) {
    if (argc == 2 && (std::wstring_view{argv[1]} == L"--create-failure" ||
                      std::wstring_view{argv[1]} == L"--stock-direct-create-failure")) {
        try {
            virtualdesktop_openxr::RuntimeFrameGenerationRegression::checkCreateFailure(
                std::wstring_view{argv[1]} == L"--stock-direct-create-failure");
            std::cout << "PASS: failed output handle is discarded and success publishes the matched dispatch\n";
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "FAIL: " << error.what() << '\n';
            return 1;
        }
    }
    if (argc != 3 && argc != 4) {
        std::cerr << "Usage: nr_weights_startup_regression fixture-root expected-compositor-flag [invalid-style]\n";
        return 2;
    }
    using namespace virtualdesktop_openxr;
    const auto prefix = L"Software\\VDXRWeightsAdmissionTest-" + std::to_wstring(GetCurrentProcessId());
    HKEY hive{}, profile{};
    bool redirected{};
    int result = 1;
    try {
        DWORD created{};
        require(RegCreateKeyExW(HKEY_CURRENT_USER,
                                prefix.c_str(),
                                0,
                                nullptr,
                                REG_OPTION_VOLATILE,
                                KEY_ALL_ACCESS,
                                nullptr,
                                &hive,
                                &created) == ERROR_SUCCESS &&
                    created == REG_CREATED_NEW_KEY,
                "create unique registry fixture");
        const auto& exe = vdxr_profiles::currentExecutable();
        const auto path = L"SOFTWARE\\Virtual Desktop, Inc.\\OpenXR\\Profiles\\" + vdxr_profiles::profileId(exe);
        require(RegCreateKeyExW(
                    hive, path.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, nullptr, &profile, nullptr) ==
                    ERROR_SUCCESS,
                "create local executable profile");
        require(RegSetValueExW(profile,
                               L"ExecutablePath",
                               0,
                               REG_SZ,
                               reinterpret_cast<const BYTE*>(exe.c_str()),
                               static_cast<DWORD>((exe.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS,
                "write exact executable identity");
        const DWORD mode = 3;
        require(RegSetValueExW(
                    profile, L"DLSSNR_Weights", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&mode), sizeof(mode)) ==
                    ERROR_SUCCESS,
                "write FP8 profile");
        if (argc == 4) {
            const DWORD invalidStyle = 99;
            require(RegSetValueExW(profile,
                                   L"DLSSNR_Style",
                                   0,
                                   REG_DWORD,
                                   reinterpret_cast<const BYTE*>(&invalidStyle),
                                   sizeof(invalidStyle)) == ERROR_SUCCESS,
                    "write unrelated invalid appearance");
        }
        require(RegOverridePredefKey(HKEY_LOCAL_MACHINE, hive) == ERROR_SUCCESS, "redirect registry for fixture only");
        redirected = true;
        dllHome = std::filesystem::absolute(argv[1]);
        const auto settings = vdxr_profiles::readCurrent(L"SOFTWARE\\Virtual Desktop, Inc.\\OpenXR");
        require(settings.nrValid == (argc != 4) && settings.get("DLSSNR_Weights") == 3,
                "fixture did not resolve an independently valid FP8 setting");
        require(requestedNrWeights() == NrWeights::TwoPassFp8, "a broken appearance field changed the FP8 selection");
        require(useCompositorFp8Weights() == (argv[2][0] == L'1'), "incorrect FP8 compositor admission");
        require(!GetModuleHandleW(L"vdxr-fp8-provider.dll"), "placement preflight must not load the companion");
        require(!GetModuleHandleW(L"nvngx_dlssnr.dll"), "placement preflight must not load the base model");
        std::cout << "PASS: correct FP8 placement admission with no model loaded\n";
        result = 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
    }
    if (redirected)
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    if (profile)
        RegCloseKey(profile);
    if (hive)
        RegCloseKey(hive);
    if (hive)
        RegDeleteTreeW(HKEY_CURRENT_USER, prefix.c_str());
    return result;
}
