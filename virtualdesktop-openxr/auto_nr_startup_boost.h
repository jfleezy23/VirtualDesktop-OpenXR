#pragma once

// Use the NVIDIA SDK's checked structures and loader. No game device, SDK
// presentation device, driver profile or global clock setting is modified.
#include "../external/nvapi/nvapi.h"

namespace virtualdesktop_openxr {
    class AutoNrStartupBoost {
      public:
        AutoNrStartupBoost() = default;
        AutoNrStartupBoost(const AutoNrStartupBoost&) = delete;
        AutoNrStartupBoost& operator=(const AutoNrStartupBoost&) = delete;

        bool active() const noexcept {
            return active_;
        }

        void start(ID3D11Device* submission, bool transition = false) noexcept {
            start(submission, transition, [] { return true; });
        }

        template <typename Allowed>
        void start(ID3D11Device* submission, bool transition, Allowed allowed) noexcept {
            transition_ = transition;
            // The getter cannot reconstruct all sleep parameters. Use a fresh,
            // otherwise unused device on the same adapter, even if submission
            // already belongs to the runtime. Never fall back to a shared one.
            Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
            Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
            DXGI_ADAPTER_DESC desc{};
            if (!submission || FAILED(submission->QueryInterface(IID_PPV_ARGS(&dxgi))) ||
                FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc)) || desc.VendorId != 0x10de ||
                NvAPI_Initialize() != NVAPI_OK)
                return;
            initialized_ = true;
            if (FAILED(D3D11CreateDevice(adapter.Get(),
                                         D3D_DRIVER_TYPE_UNKNOWN,
                                         nullptr,
                                         0,
                                         nullptr,
                                         0,
                                         D3D11_SDK_VERSION,
                                         &device_,
                                         nullptr,
                                         nullptr)))
                return;
            NV_GET_SLEEP_STATUS_PARAMS status{};
            status.version = NV_GET_SLEEP_STATUS_PARAMS_VER;
            if (NvAPI_D3D_GetSleepStatus(device_.Get(), &status) != NVAPI_OK || status.bLowLatencyMode ||
                status.bUseGameSleep || status.sleepIntervalUs || status.bDfgControl)
                return;
            // Cold device creation can outlast the transition or overlap teardown.
            if (!allowed())
                return;
            active_ = request(true) == NVAPI_OK;
            if (transition_) {
                TraceLoggingWrite(log::g_traceProvider, "FG_TransitionBoost", TLArg(active_, "Active"));
            } else {
                TraceLoggingWrite(log::g_traceProvider, "NR_StartupBoost", TLArg(active_, "Active"));
            }
        }

        ~AutoNrStartupBoost() noexcept {
            if (active_) {
                const auto result = request(false);
                if (transition_) {
                    TraceLoggingWrite(
                        log::g_traceProvider, "FG_TransitionBoostRelease", TLArg(static_cast<int>(result), "Result"));
                } else {
                    TraceLoggingWrite(
                        log::g_traceProvider, "NR_StartupBoostRelease", TLArg(static_cast<int>(result), "Result"));
                }
                // The transition timer can run concurrently with the file logger.
                // Its release result is already recorded by the trace provider.
                if (!transition_ && result != NVAPI_OK)
                    log::ErrorLog("GPU boost release failed (%d). Releasing the private device.\n", result);
            }
            device_.Reset();
            if (initialized_)
                NvAPI_Unload();
        }

      private:
        NvAPI_Status request(bool on) noexcept {
            NV_SET_SLEEP_MODE_PARAMS options{};
            options.version = NV_SET_SLEEP_MODE_PARAMS_VER;
            options.bLowLatencyBoost = on;
            return NvAPI_D3D_SetSleepMode(device_.Get(), &options);
        }

        Microsoft::WRL::ComPtr<ID3D11Device> device_;
        bool initialized_{};
        bool active_{};
        bool transition_{};
    };
} // namespace virtualdesktop_openxr
