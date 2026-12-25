// MIT License
//
// Copyright(c) 2022-2024 Matthieu Bucchianeri
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this softwareand associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright noticeand this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include "pch.h"
#include "NrBeforeSr.h"
#include "NrBeforeSrLayers.h"
#include "PairCaptureNrEngine.h"
#include "PairCaptureNrReturnGuard.h"

#include <array>

#include "depth_projection.h"
#include "log.h"
#include "runtime.h"
#include "nr_model_weights.h"
#ifdef VDXR_AUTO_NR_NVAPI
#include "auto_nr_startup_boost.h"
#endif
#include "utils.h"

#include "AlphaBlendingCS.h"

namespace virtualdesktop_openxr {

    using namespace virtualdesktop_openxr::log;
    using namespace virtualdesktop_openxr::utils;
    using namespace DirectX;
    using namespace xr::math;

    struct AlphaBlendingCSConstants {
        alignas(8) XrOffset2Di offset;
        alignas(8) XrExtent2Di dimension;
        uint32_t ignoreAlpha;
        uint32_t isPremultipliedAlpha;
        uint32_t isSRGB;
    };
    static_assert(offsetof(AlphaBlendingCSConstants, ignoreAlpha) == 16);
    static_assert(offsetof(AlphaBlendingCSConstants, isPremultipliedAlpha) == 20);
    static_assert(offsetof(AlphaBlendingCSConstants, isSRGB) == 24);
    static_assert(sizeof(AlphaBlendingCSConstants) == 32);

    // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrWaitFrame
    XrResult OpenXrRuntime::xrWaitFrame(XrSession session,
                                        const XrFrameWaitInfo* frameWaitInfo,
                                        XrFrameState* frameState) {
        if ((frameWaitInfo && frameWaitInfo->type != XR_TYPE_FRAME_WAIT_INFO) ||
            frameState->type != XR_TYPE_FRAME_STATE) {
            return XR_ERROR_VALIDATION_FAILURE;
        }

        TraceLoggingWrite(g_traceProvider, "xrWaitFrame", TLXArg(session, "Session"));

        if (!m_sessionCreated || session != (XrSession)1) {
            return XR_ERROR_HANDLE_INVALID;
        }

        if (!m_sessionBegun || m_sessionState == XR_SESSION_STATE_IDLE || m_sessionState == XR_SESSION_STATE_EXITING) {
            return XR_ERROR_SESSION_NOT_RUNNING;
        }

        // Critical section.
        {
            CpuTimer waitTimer;
            if (IsTraceEnabled()) {
                waitTimer.start();
            }

            std::unique_lock lock(m_frameMutex);

            // Check for user presence and exit conditions.
            CHECK_OVRCMD(ovr_GetSessionStatus(m_ovrSession, &m_hmdStatus));
            TraceLoggingWrite(g_traceProvider,
                              "OVR_SessionStatus",
                              TLArg(!!m_hmdStatus.HmdPresent, "HmdPresent"),
                              TLArg(!!m_hmdStatus.HmdMounted, "HmdMounted"),
                              TLArg(!!m_hmdStatus.IsVisible, "IsVisible"),
                              TLArg(!!m_hmdStatus.DisplayLost, "DisplayLost"),
                              TLArg(!!m_hmdStatus.ShouldRecenter, "ShouldRecenter"),
                              TLArg(!!m_hmdStatus.ShouldQuit, "ShouldQuit"));
            if (!m_sessionLossPending) {
                m_sessionLossPending = !m_hmdStatus.HmdPresent || m_hmdStatus.DisplayLost || m_hmdStatus.ShouldQuit;
            }
            const bool recentering = !m_shouldRecenter && m_hmdStatus.ShouldRecenter;
            const bool recenterSignal = m_hmdStatus.ShouldRecenter && !m_fgObservedRecenter;
            if (recentering) {
                // We will send one event for each world-locked reference space (LOCAL, STAGE and LOCAL_FLOOR_EXT).
                m_shouldRecenter = !(has_XR_EXT_local_floor || m_apiMinor >= 1) ? 2 : 3;
                m_recenterTime = ovrTimeToXrTime(ovr_GetTimeInSeconds());

                ovr_ClearShouldRecenterFlag(m_ovrSession);
            }
            if (m_frameGenerationMode && (recenterSignal || m_fgObservedVisible != !!m_hmdStatus.IsVisible)) {
                CHECK_MSG(m_fgHistoryEpoch != UINT64_MAX, "Frame-generation history epoch exhausted");
                ++m_fgHistoryEpoch;
                m_fgObservedVisible = !!m_hmdStatus.IsVisible;
            }
            if (m_frameGenerationMode) {
                // Clearing the backend flag acknowledges this signal. Pending
                // application events must not hide a subsequent backend recenter.
                m_fgObservedRecenter = !recentering && !!m_hmdStatus.ShouldRecenter;
            }
            updateSessionState();

            // Check for changes in display refresh rate.
            const ovrHmdDesc hmdInfo = ovr_GetHmdDesc(m_ovrSession);
            TraceLoggingWrite(g_traceProvider, "OVR_HmdDesc", TLArg(hmdInfo.DisplayRefreshRate, "DisplayRefreshRate"));
            if (hmdInfo.DisplayRefreshRate != m_displayRefreshRate) {
                m_displayRefreshRateChanged = m_displayRefreshRate;
                m_displayRefreshRate = hmdInfo.DisplayRefreshRate;
                m_idealFrameDuration = m_predictedFrameDuration = 1.0 / hmdInfo.DisplayRefreshRate;
            }

            frameState->shouldRender = (!m_isHeadless && !m_sessionStopping && !m_sessionExiting &&
                                        !m_sessionLossPending && m_hmdStatus.IsVisible)
                                           ? XR_TRUE
                                           : XR_FALSE;

            m_frameTimerApp.stop();
            m_lastCpuFrameTimeUs = m_frameTimerApp.query();

            if (m_frameCompleted > 0) {
                TraceLoggingWrite(g_traceProvider,
                                  "App_Statistics",
                                  TLArg(m_frameCompleted - 1, "FrameId"),
                                  TLArg(m_lastCpuFrameTimeUs, "AppFrameCpuTime"));
            }

            // Wait for a call to xrBeginFrame() to match the previous call to xrWaitFrame().
            {
                TraceLocalActivity(waitBeginFrame);
                TraceLoggingWriteStart(waitBeginFrame,
                                       "WaitBeginFrame",
                                       TLArg(m_frameWaited, "FrameWaited"),
                                       TLArg(m_frameBegun, "FrameBegun"),
                                       TLArg(m_frameCompleted, "FrameCompleted"));
                m_frameCondVar.wait(lock, [&] { return m_frameBegun == m_frameWaited; });
                TraceLoggingWriteStop(waitBeginFrame, "WaitBeginFrame");
            }

            // Workaround: OVR cannot wait for a frame without having a device. If no swapchain was created up to this
            // point, we must create one to initialize OVR.
            if (m_frameWaited == 0 && !m_headlessSwapchain) {
                // Make as small as possible of a memory footprint...
                ovrTextureSwapChainDesc desc{};
                desc.Type = ovrTexture_2D;
                desc.StaticImage = true;
                desc.ArraySize = 1;
                desc.Width = desc.Height = 128;
                desc.MipLevels = 1;
                desc.SampleCount = 1;
                desc.Format = OVR_FORMAT_B8G8R8A8_UNORM;

                CHECK_OVRCMD(
                    createSubmissionSwapchain(m_ovrSession, m_ovrSubmissionDevice.Get(), &desc, &m_headlessSwapchain));
            }

            if (m_needStartAsyncSubmissionThread) {
                {
                    std::unique_lock submissionLock(m_asyncSubmissionMutex);
                    m_terminateAsyncThread = false;
                    m_asyncSubmissionReady = false;
                    m_asyncNextFrameId = m_frameCompleted;
                    m_asyncSubmissionError = nullptr;
                    m_lastWaitToBeginFrameTime = {};
                    m_layersForAsyncSubmission.clear();
                }
                m_asyncSubmissionThread = std::thread([&]() { asyncSubmissionThread(); });
                m_needStartAsyncSubmissionThread = false;
            }

            // Capacity can release the frame lock while the worker advances
            // its native frontier. Reconcile only after reacquiring that lock.
            const auto currentAutoMode = [&] { return (std::min)(m_autoFgNextMode.load(), m_autoFgMaxMode.load()); };
            const bool deferred = m_useDeferredFrameWait.load(std::memory_order_relaxed);
            const bool waitDependsOnMode = deferred && m_hubrisFrameGeneration.load(std::memory_order_acquire);
            const auto waitMode = waitDependsOnMode && m_autoFgEnabled ? currentAutoMode() : m_frameGenerationMode;
            const bool useEarlierWait = !deferred || (waitDependsOnMode && waitMode == 3);
            if (m_useAsyncSubmission && useEarlierWait) {
                const bool doRunningStart = m_useRunningStart.load(std::memory_order_relaxed);
                const double predictedFrameDuration = m_predictedFrameDuration;
                lock.unlock();
                if (m_frameGenerationMode) {
                    waitForFrameGenerationCapacity();
                } else {
                    waitForAsyncSubmissionIdle(doRunningStart, predictedFrameDuration);
                }
                lock.lock();
            }
            if (m_frameGenerationMode) {
                const bool reanchor = m_fgTimelineReanchor.exchange(false);
                auto unissuedNativeId = std::max(m_fgWorkerGroupNativeId.load(), m_fgPublishedEndNativeId.load());
                if (m_frameBegun > m_frameCompleted) {
                    // Even a rejected reservation will publish one fallback
                    // cycle if this begun frame ends instead of being discarded.
                    unissuedNativeId += std::clamp(m_fgBegunReservation.multiplier, 1u, 4u);
                }
                const auto nextNativeId =
                    reanchor ? unissuedNativeId : std::max(m_fgNextReservedNativeId, unissuedNativeId);
                if (reanchor || nextNativeId != m_fgNextReservedNativeId) {
                    m_fgNextReservedNativeId = nextNativeId;
                    m_fgLastReservedTime = 0;
                }
            }
            const long long ovrFrameId =
                m_frameGenerationMode ? static_cast<long long>(m_fgNextReservedNativeId) : m_frameWaited;
            if (!m_useAsyncSubmission) {
                TraceLocalActivity(waitToBeginFrame);
                TraceLoggingWriteStart(waitToBeginFrame, "OVR_WaitToBeginFrame", TLArg(ovrFrameId, "FrameId"));
                lock.unlock();
                CHECK_OVRCMD(waitToBeginSubmissionFrame(m_ovrSession, ovrFrameId));
                lock.lock();
                TraceLoggingWriteStop(waitToBeginFrame, "OVR_WaitToBeginFrame");
            } else {
                TraceLoggingWrite(g_traceProvider, "AcquiredFrame", TLArg(ovrFrameId, "FrameId"));
            }

            if (IsTraceEnabled()) {
                waitTimer.stop();
            }

            const double now = ovr_GetTimeInSeconds();
            double predictedDisplayTime = ovr_GetPredictedDisplayTime(m_ovrSession, ovrFrameId);
            if (m_frameGenerationMode) {
                const auto period = static_cast<int64_t>(m_idealFrameDuration * 1e9);
                auto first = ovrTimeToXrTime(predictedDisplayTime);
                if (m_fgLastReservedTime && m_fgLastReservedTime <= INT64_MAX - period) {
                    first = std::max(first, m_fgLastReservedTime + period);
                }
                // Use the latest decision unless it would change the wait path we already took.
                // Leave that decision pending for the next Wait. A reduced capacity always wins.
                auto autoMode = m_autoFgEnabled ? currentAutoMode() : 0u;
                if (waitDependsOnMode && m_autoFgEnabled && (waitMode == 3) != (autoMode == 3)) {
                    autoMode = (std::min)(waitMode, m_autoFgMaxMode.load());
                }
                const auto desired = m_fgDesiredMultiplier.load();
                const auto multiplier = autoMode && desired > 1 ? autoMode : desired;
                m_fgWaitedReservation = m_frameGenerationCadence.reserve(ovrTimeToXrTime(now),
                                                                         first,
                                                                         period,
                                                                         multiplier,
                                                                         m_fgNextReservedNativeId,
                                                                         !!frameState->shouldRender);
                m_fgWaitedReservation.autoMode = autoMode;
                m_fgWaitedReservation.historyEpoch = m_fgHistoryEpoch;
                m_fgWaitedReservation.shouldRender = !!frameState->shouldRender;
                if (m_fgWaitedReservation.valid ||
                    m_fgWaitedReservation.reason == PredictionReservationReason::expired2) {
                    frameState->predictedDisplayTime = m_fgWaitedReservation.currentTarget;
                    m_fgLastReservedTime = m_fgWaitedReservation.currentTarget;
                    predictedDisplayTime = xrTimeToOvrTime(frameState->predictedDisplayTime);
                }
                // Expired 2x still owns its two ordinary native positions.
                if (m_fgWaitedReservation.valid ||
                    m_fgWaitedReservation.reason == PredictionReservationReason::expired2)
                    m_fgNextReservedNativeId += m_fgWaitedReservation.multiplier;
            }
            TraceLoggingWrite(g_traceProvider,
                              "WaitFrame",
                              TLArg(now, "Now"),
                              TLArg(predictedDisplayTime, "PredictedDisplayTime"),
                              TLArg(predictedDisplayTime - now, "PhotonTime"),
                              TLArg(waitTimer.query(), "WaitDurationUs"));

            // Setup the app frame for use and the next frame for this call.
            frameState->predictedDisplayTime =
                m_frameGenerationMode && (m_fgWaitedReservation.valid ||
                                          m_fgWaitedReservation.reason == PredictionReservationReason::expired2)
                    ? m_fgWaitedReservation.currentTarget
                    : ovrTimeToXrTime(predictedDisplayTime);

            // Workaround: during early calls, OVR times might violate OpenXR rules.
            const auto lastPredictedDisplayTime = m_lastPredictedDisplayTime.load(std::memory_order_relaxed);
            if (frameState->predictedDisplayTime <= lastPredictedDisplayTime) {
                frameState->predictedDisplayTime = lastPredictedDisplayTime + 1;
                m_fgWaitedReservation.valid = false;
                m_fgWaitedReservation.reason = PredictionReservationReason::monotonic;
            }
            m_lastPredictedDisplayTime.store(frameState->predictedDisplayTime, std::memory_order_relaxed);
            m_fgWaitedReservation.returnedDisplayTime = frameState->predictedDisplayTime;

            // We always use the native frame duration, regardless of Smart Smoothing.
            frameState->predictedDisplayPeriod =
                (XrDuration)(m_frameGenerationMode &&
                                     (m_fgWaitedReservation.valid ||
                                      m_fgWaitedReservation.reason == PredictionReservationReason::expired2)
                                 ? m_fgWaitedReservation.period * m_fgWaitedReservation.multiplier
                                 : (m_frameGenerationMode ? m_idealFrameDuration : m_predictedFrameDuration) * 1e9);

            m_frameTimerApp.start();

            m_frameWaited++;

            TraceLoggingWrite(g_traceProvider,
                              "WaitFrame_State",
                              TLArg(m_frameWaited, "FrameWaited"),
                              TLArg(m_frameBegun, "FrameBegun"),
                              TLArg(m_frameCompleted, "FrameCompleted"));
        }

        TraceLoggingWrite(g_traceProvider,
                          "xrWaitFrame",
                          TLArg(!!frameState->shouldRender, "ShouldRender"),
                          TLArg(frameState->predictedDisplayTime, "PredictedDisplayTime"),
                          TLArg(frameState->predictedDisplayPeriod, "PredictedDisplayPeriod"));

        return XR_SUCCESS;
    }

    // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrBeginFrame
    XrResult OpenXrRuntime::xrBeginFrame(XrSession session, const XrFrameBeginInfo* frameBeginInfo) {
        if (frameBeginInfo && frameBeginInfo->type != XR_TYPE_FRAME_BEGIN_INFO) {
            return XR_ERROR_VALIDATION_FAILURE;
        }

        TraceLoggingWrite(g_traceProvider, "xrBeginFrame", TLXArg(session, "Session"));

        if (!m_sessionCreated || session != (XrSession)1) {
            return XR_ERROR_HANDLE_INVALID;
        }

        if (!m_sessionBegun || m_sessionState == XR_SESSION_STATE_IDLE || m_sessionState == XR_SESSION_STATE_EXITING) {
            return XR_ERROR_SESSION_NOT_RUNNING;
        }

        bool frameDiscarded = false;

        // Critical section.
        {
            CpuTimer waitTimer;
            if (IsTraceEnabled()) {
                waitTimer.start();
            }

            std::unique_lock lock(m_frameMutex);

            if (m_frameWaited == m_frameCompleted || m_frameBegun == m_frameWaited) {
                return XR_ERROR_CALL_ORDER_INVALID;
            }

            if (m_frameBegun != m_frameWaited && m_frameWaited == m_frameCompleted + 1) {
                // Wait for a call to xrEndFrame() to match the previous call to xrBeginFrame().
                {
                    TraceLocalActivity(waitEndFrame);
                    TraceLoggingWriteStart(waitEndFrame,
                                           "WaitEndFrame",
                                           TLArg(m_frameWaited, "FrameWaited"),
                                           TLArg(m_frameBegun, "FrameBegun"),
                                           TLArg(m_frameCompleted, "FrameCompleted"));
                    m_frameCondVar.wait(lock, [&] { return m_frameCompleted == m_frameBegun; });
                    TraceLoggingWriteStop(waitEndFrame, "WaitEndFrame");
                }
            } else {
                frameDiscarded = true;
            }

            // Tell OVR we are about to begin the frame.
            const long long ovrFrameId = m_frameWaited - 1;
            if (!m_useAsyncSubmission) {
                TraceLocalActivity(beginFrame);
                TraceLoggingWriteStart(beginFrame, "OVR_BeginFrame", TLArg(ovrFrameId, "FrameId"));
                CHECK_OVRCMD(beginSubmissionFrame(m_ovrSession, ovrFrameId));
                TraceLoggingWriteStop(beginFrame, "OVR_BeginFrame");
            }

            // Per spec: "A successful call to xrBeginFrame again with no intervening xrEndFrame call must result in the
            // success code XR_FRAME_DISCARDED being returned from xrBeginFrame. In this case it is assumed that the
            // xrBeginFrame refers to the next frame and the previously begun frame is forfeited by the application."
            // Therefore, we always advance m_frameBegun even upon discard.
            m_frameBegun = m_frameWaited;
            if (m_frameGenerationMode) {
                if (frameDiscarded) {
                    // Returned timestamps cannot be rewritten. This frame is
                    // NR-only; future waits reanchor against the native worker.
                    m_fgWaitedReservation.valid = false;
                    m_fgWaitedReservation.reason = PredictionReservationReason::discarded;
                    m_fgNeedReprime = true;
                    m_fgTimelineReanchor = true;
                }
                m_fgBegunReservation = m_fgWaitedReservation;
            }

            if (IsTraceEnabled()) {
                waitTimer.stop();
            }

            TraceLoggingWrite(g_traceProvider,
                              "BeginFrame",
                              TLArg(frameDiscarded, "FrameDiscarded"),
                              TLArg(waitTimer.query(), "WaitDurationUs"));

            // Statistics for the previous frame.
            // Our principle is to always query() a timer before we start() it. This means that we get measurements
            // with k_numGpuTimers frames latency.
            m_lastGpuFrameTimeUs = m_gpuTimerApp[m_currentTimerIndex] ? m_gpuTimerApp[m_currentTimerIndex]->query() : 0;

            if (m_frameCompleted > 0) {
                TraceLoggingWrite(g_traceProvider,
                                  "App_Statistics",
                                  TLArg(m_frameCompleted - 1, "FrameId"),
                                  TLArg(m_renderTimerApp.query(), "AppRenderCpuTime"));
            }

            if (m_frameCompleted >= k_numGpuTimers) {
                TraceLoggingWrite(g_traceProvider,
                                  "App_Statistics",
                                  TLArg(m_frameCompleted - k_numGpuTimers, "FrameId"),
                                  TLArg(m_lastGpuFrameTimeUs, "AppRenderGpuTime"));
            }

            // Start app timers.
            m_renderTimerApp.start();
            if (m_autoFgEnabled)
                m_fgBegunReservation.appStartSeconds = ovr_GetTimeInSeconds();
            if (m_gpuTimerApp[m_currentTimerIndex]) {
                m_gpuTimerApp[m_currentTimerIndex]->start();
            }

            // Signal xrWaitFrame().
            TraceLoggingWrite(g_traceProvider,
                              "BeginFrame_Signal",
                              TLArg(m_frameWaited, "FrameWaited"),
                              TLArg(m_frameBegun, "FrameBegun"),
                              TLArg(m_frameCompleted, "FrameCompleted"));
            m_frameCondVar.notify_all();

            if (m_frameGenerationMode) {
                // OFXR 2x/3x/4x is used with headset ASW/SSW off. Its valid
                // reservations supply their own period; fallback is native.
                m_predictedFrameDuration = m_idealFrameDuration;
            } else {
                bool isAsyncReprojectionActive = false;
                ovrPerfStats stats{};
                if (OVR_SUCCESS(
                        nativeRenderingCall([&] { return ovr_GetPerfStats(m_ovrSession, &stats); }, "PerfStats"))) {
                    isAsyncReprojectionActive = stats.FrameStatsCount > 0 && stats.FrameStats[0].AswIsActive;
                    TraceLoggingWrite(
                        g_traceProvider, "OVR_AswStatus", TLArg(isAsyncReprojectionActive, "AsyncReprojectionActive"));
                }

                if (isAsyncReprojectionActive) {
                    m_predictedFrameDuration = m_idealFrameDuration * 2.f;
                } else {
                    m_predictedFrameDuration = m_idealFrameDuration;
                }
            }
        }

        if (m_observingBeforeSr) {
            // Only a definitive failure before any app-device model was opened releases late NR.
            if (m_usingBeforeSrNr.load(std::memory_order_acquire) && nr_before_sr::BeforeSrModelUnavailable())
                m_usingBeforeSrNr.store(false, std::memory_order_release);
            nr_before_sr::BeginBeforeSrFrame();
        }
        return !frameDiscarded ? XR_SUCCESS : XR_FRAME_DISCARDED;
    }

    // https://www.khronos.org/registry/OpenXR/specs/1.0/html/xrspec.html#xrEndFrame
    XrResult OpenXrRuntime::xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
        // Sample when the application calls End, before our swapchain/frame locks.
        // Waiting inside the runtime must not turn a timely game frame into an app-side miss.
        const double appCalledEnd = m_autoFgNextMode.load(std::memory_order_relaxed) ? ovr_GetTimeInSeconds() : 0.;
        if (frameEndInfo->type != XR_TYPE_FRAME_END_INFO) {
            return XR_ERROR_VALIDATION_FAILURE;
        }
        if (m_frameGeneration && m_frameGeneration->diagnosticEntryEnabled())
            vdxrfg::pair_capture::entry(0, frameEndInfo->displayTime);
        else
            vdxrfg::pair_capture::currentEntry = {};
        auto pairFrameExit = MakeScopeGuard([&] {
            if (m_frameGeneration)
                m_frameGeneration->diagnostic("xrEndFrame-selected-exit",
                                              vdxrfg::pair_capture::currentEntry.serial,
                                              reinterpret_cast<void*>(session),
                                              nullptr,
                                              static_cast<uint64_t>(frameEndInfo->displayTime));
        });

        TraceLoggingWrite(g_traceProvider,
                          "xrEndFrame",
                          TLXArg(session, "Session"),
                          TLArg(frameEndInfo->displayTime, "DisplayTime"),
                          TLArg(xr::ToCString(frameEndInfo->environmentBlendMode), "EnvironmentBlendMode"));

        if (!m_sessionCreated || session != (XrSession)1) {
            return XR_ERROR_HANDLE_INVALID;
        }

        if (!m_sessionBegun || m_sessionState == XR_SESSION_STATE_IDLE || m_sessionState == XR_SESSION_STATE_EXITING) {
            return XR_ERROR_SESSION_NOT_RUNNING;
        }

        if (m_isHeadless && frameEndInfo->layerCount) {
            return XR_ERROR_FEATURE_UNSUPPORTED;
        }

        if (frameEndInfo->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE) {
            return XR_ERROR_ENVIRONMENT_BLEND_MODE_UNSUPPORTED;
        }

        if (frameEndInfo->displayTime <= 0) {
            return XR_ERROR_TIME_INVALID;
        }

        if (frameEndInfo->layerCount > ovrMaxLayerCount) {
            return XR_ERROR_LAYER_LIMIT_EXCEEDED;
        }

        // Critical section.
        {
            std::unique_lock lock1(m_swapchainsMutex);
            std::unique_lock lock2(m_frameMutex);

            if (vdxrfg::pair_capture::currentEntry.count)
                vdxrfg::pair_capture::currentEntry.serial = m_frameBegun;

            if (m_frameBegun == m_frameCompleted) {
                return XR_ERROR_CALL_ORDER_INVALID;
            }

            m_liveProducer.guides = 0;
            m_liveProducer.route =
                m_liveConfiguration.fgMode ? live_status::Route::unavailable : live_status::Route::off;
            CHECK_MSG(!m_fgDepthCompletionUnknown, "FG depth completion unknown; refusing frame processing");
            CHECK_MSG(!m_fgTransactionForFrame.ticket.token, "Unpublished FG transaction; refusing frame processing");

            m_renderTimerApp.stop();
            if (m_autoFgEnabled) {
                auto& sample = m_fgBegunReservation;
                sample.sourceEndSeconds = appCalledEnd;
                sample.appCpuMs = (sample.sourceEndSeconds - sample.appStartSeconds) * 1000.;
                // The existing GPU timer is delayed. Only steady windows use it.
                sample.appGpuMs = m_lastGpuFrameTimeUs * .001;
            }
            if (m_gpuTimerApp[m_currentTimerIndex]) {
                m_gpuTimerApp[m_currentTimerIndex]->stop();
            }

            const bool traceDispatch = m_useAsyncSubmission && m_frameGenerationMode && IsTraceEnabled();
            const bool earlyDispatchEligible = !m_isHeadless && m_useAsyncSubmission && m_frameGenerationMode &&
                                               !isD3D12Session() && !isVulkanSession() && !isOpenGLSession() &&
                                               m_d3d11Device && m_d3d11Context &&
                                               m_d3d11Device != m_ovrSubmissionDevice;
            double dispatchEnter{}, dispatchReturn{}, capacityEnter{}, capacityReturn{};
            bool appFlushed{};
            uint64_t earlyAppFence{};
            if (earlyDispatchEligible) {
                // Include this frame's completion signal in its early dispatch.
                // The later submission-device wait still uses this exact value.
                ++m_fenceValue;
                CHECK_HRCMD(m_d3d11Context->Signal(m_d3d11Fence.Get(), m_fenceValue));
                earlyAppFence = m_fenceValue;
                const bool observeNativeFence = m_autoFgEnabled && m_fgBegunReservation.autoMode == 1;
                dispatchEnter = traceDispatch || observeNativeFence ? ovr_GetTimeInSeconds() : 0.;
                if (observeNativeFence) {
                    m_fgBegunReservation.nativeAppFenceValue = earlyAppFence;
                    m_fgBegunReservation.nativeAppFenceDomain = reinterpret_cast<uintptr_t>(m_d3d11Fence.Get());
                    m_fgBegunReservation.nativeAppFenceIssued = dispatchEnter;
                }
                m_d3d11Context->Flush();
                appFlushed = true;
                dispatchReturn = traceDispatch ? ovr_GetTimeInSeconds() : 0.;
            }

            std::unique_lock contextLease(m_fgContextMutex, std::defer_lock);
            // These permissions belong only to this producer call. In particular,
            // a settings change during capacity cannot turn an accepted GPU wait
            // into a CPU drain halfway through the frame.
            m_precompositor.earlyNrPermission = false;
            m_precompositor.nrFallbackReadsApplicationImages = false;
            m_precompositor.syncGpuWorkOverride.reset();
            m_precompositor.compositorDepthOverride.reset();
            auto clearEarlyPolicy = MakeScopeGuard([&] {
                m_precompositor.earlyNrPermission = false;
                m_precompositor.syncGpuWorkOverride.reset();
                m_precompositor.compositorDepthOverride.reset();
            });
            auto restoreAppContext = MakeScopeGuard([&] {
                if (m_d3d11ContextState) {
                    m_d3d11Context->SwapDeviceContextState(m_d3d11ContextState.Get(), nullptr);
                    m_d3d11ContextState.Reset();
                }
            });
            std::optional<nr_capture::SourceReturnGuard> nrSourceReturnGuard;
            const auto readCompositorNrSettings = [&] {
                std::unique_lock settingsLock(m_dlssnrSettingsMutex);
                auto settings = m_dlssnrSettings;
                if (m_usingBeforeSrNr.load(std::memory_order_acquire) ||
                    (settings.enabled && nrProviderUnavailableForFrame()))
                    settings.enabled = false;
                return settings;
            };
            const auto initializePrecompositor = [&](const DlssnrSettings* acceptedSettings) {
                // A prior failed NR handoff must settle before any new source
                // resolves, even if NR is now disabled for this frame.
                recoverNeuralRendering();
                m_precompositor.displayTime = frameEndInfo->displayTime;
                m_precompositor.isFirstProjectionLayer = true;
                m_precompositor.layerIndex = 0;
                m_precompositor.resolvedSwapchainImages.clear();
                m_precompositor.pendingSwapchainCommits.clear();
                m_precompositor.pendingCommitSnapshot.clear();
                m_precompositor.finalColour = {};
                m_precompositor.finalDepth = {};
                m_precompositor.originalFgDepth = {};
                m_precompositor.pendingDepthCommits = {};
                m_fgDepthSnapshotForFrame = false;
                m_deliveryForFrame = {};
                m_precompositor.pendingColourCommits = {};
                m_precompositor.sharpenFactor = m_sharpenFactor.load(std::memory_order_relaxed);
                m_precompositor.dlssnrSettings = acceptedSettings ? *acceptedSettings : readCompositorNrSettings();
                nrSourceReturnGuard.emplace();
                observePrivateNrRawFrame(*frameEndInfo);
            };

            auto& layersAllocator = m_layersForFrame;
            const auto processLayers = [&](LayerStage stage) -> XrResult {
                const bool colour = stage != LayerStage::Pose;
                m_precompositor.isFirstProjectionLayer = true;
                if (colour) {
                    layersAllocator.clear();
                    layersAllocator.reserve(frameEndInfo->layerCount + 1);
                } else {
                    CHECK_MSG(layersAllocator.size() == frameEndInfo->layerCount, "Prepared layer count changed");
                }
                for (uint32_t i = 0; i < frameEndInfo->layerCount; i++) {
                    if (!frameEndInfo->layers[i]) {
                        return XR_ERROR_LAYER_INVALID;
                    }

                    std::shared_lock lock3(m_actionsAndSpacesMutex, std::defer_lock);
                    if (stage != LayerStage::Colour) {
                        lock3.lock();
                        if (!m_spaces.count(frameEndInfo->layers[i]->space))
                            return XR_ERROR_HANDLE_INVALID;
                    }

                    if (colour) {
                        layersAllocator.push_back({});
                        layersAllocator.back().Header.Flags = 0;
                        if (isOpenGLSession())
                            layersAllocator.back().Header.Flags = ovrLayerFlag_TextureOriginAtBottomLeft;
                    }
                    auto& layer = layersAllocator.at(i);

                    m_precompositor.layerIndex = i;

                    if (frameEndInfo->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                        const XrCompositionLayerProjection* proj =
                            reinterpret_cast<const XrCompositionLayerProjection*>(frameEndInfo->layers[i]);

                        const XrResult result = handleProjectionLayer(*proj, layer, &contextLease, stage);
                        if (XR_FAILED(result)) {
                            return result;
                        }

                        if (m_precompositor.isFirstProjectionLayer) {
                            m_precompositor.isFirstProjectionLayer = false;
                        }

                    } else if (frameEndInfo->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD ||
                               (has_XR_KHR_composition_layer_cylinder &&
                                frameEndInfo->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR)) {
                        const XrCompositionLayerQuad* quad =
                            reinterpret_cast<const XrCompositionLayerQuad*>(frameEndInfo->layers[i]);
                        const XrCompositionLayerCylinderKHR* cylinder =
                            reinterpret_cast<const XrCompositionLayerCylinderKHR*>(frameEndInfo->layers[i]);

                        const XrResult result = handleQuadCylinderLayer(*quad, *cylinder, layer, stage);
                        if (XR_FAILED(result)) {
                            return result;
                        }

                    } else if (has_XR_KHR_composition_layer_cube &&
                               frameEndInfo->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_CUBE_KHR) {
                        const XrCompositionLayerCubeKHR* cube =
                            reinterpret_cast<const XrCompositionLayerCubeKHR*>(frameEndInfo->layers[i]);

                        const XrResult result = handleCubeLayer(*cube, layer, stage);
                        if (XR_FAILED(result)) {
                            return result;
                        }

                    } else {
                        return XR_ERROR_LAYER_INVALID;
                    }
                }

                return XR_SUCCESS;
            };

            // A combined independent-D3D11 frame has one NR schedule. Snapshot
            // disabled settings too: a live enable during capacity starts next
            // frame instead of reintroducing a late NR execution.
            std::optional<DlssnrSettings> frameNrSettings;
            if (earlyDispatchEligible && m_deliveryTransport)
                frameNrSettings = readCompositorNrSettings();
            const auto stagingSerial = m_frameBegun;
            bool hasNrProjection{};
            if (frameNrSettings && frameNrSettings->enabled) {
                for (uint32_t i = 0; i < frameEndInfo->layerCount; ++i)
                    hasNrProjection |= frameEndInfo->layers[i] &&
                                       frameEndInfo->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION;
            }
            const bool stagedEarlyNr = frameNrSettings && frameNrSettings->enabled && hasNrProjection;
            FrameGenerationSourceLedger earlyFlowSources;
            bool earlyFlowAttempted{};
            bool earlySourcesPending{};
            auto protectUnpublishedSources = MakeScopeGuard([&] {
                if (!earlySourcesPending && !m_precompositor.nrFallbackReadsApplicationImages)
                    return;
                try {
                    if (m_frameGenerationMode && !contextLease.owns_lock())
                        lockFrameGenerationProducerContext(contextLease);
                    // Error-only protection includes trailing overlay reads,
                    // not just the first projection's NR input copy.
                    protectFrameGenerationSources(true);
                    earlySourcesPending = false;
                } catch (...) {
                    m_sourceReturnFailed = true; // xrEndFrame still owns m_swapchainsMutex.
                    const auto failure = std::current_exception();
                    {
                        std::unique_lock stateLock(m_asyncSubmissionMutex);
                        if (!m_asyncSubmissionError)
                            m_asyncSubmissionError = failure;
                        m_asyncSubmissionCondVar.notify_all();
                    }
                    ErrorLog("Failed to protect unpublished source reads; stopping submission.\n");
                }
            });
            auto cancelEarlyFlow = MakeScopeGuard([&] {
                if (!earlyFlowAttempted || !m_frameGeneration)
                    return;
                try {
                    if (!contextLease.owns_lock())
                        lockFrameGenerationProducerContext(contextLease);
                    CHECK_HRCMD(m_frameGeneration->cancelPreparedFlow());
                } catch (...) {
                    const auto failure = std::current_exception();
                    std::unique_lock stateLock(m_asyncSubmissionMutex);
                    if (!m_asyncSubmissionError)
                        m_asyncSubmissionError = failure;
                    m_asyncSubmissionCondVar.notify_all();
                    ErrorLog("Failed to cancel unpublished optical flow; retaining submission owners.\n");
                }
            });
            if (stagedEarlyNr) {
                waitForFrameGenerationSourceOwnership(lock2);
                if (m_frameBegun != stagingSerial)
                    return XR_ERROR_CALL_ORDER_INVALID;
                lockFrameGenerationProducerContext(contextLease);
                bool quiescent{};
                {
                    std::unique_lock stateLock(m_asyncSubmissionMutex);
                    quiescent = !m_fgActiveSubmission && m_layersForAsyncSubmission.empty();
                }
                if (quiescent)
                    m_deliveryTransport->collectRetired();
                const bool trace = IsTraceEnabled();
                const double enter = trace ? ovr_GetTimeInSeconds() : 0.;
                m_precompositor.earlyNrPermission = true;
                m_precompositor.syncGpuWorkOverride = m_syncGpuWorkInEndFrame.load(std::memory_order_relaxed);
                m_precompositor.compositorDepthOverride =
                    m_shouldUseDepth.load(std::memory_order_relaxed) || m_isConformanceTest;
                serializeD3D11Frame(&contextLease, earlyAppFence);
                m_deliveryTransport->orderProducerAfterNativeReads();
                initializePrecompositor(&*frameNrSettings);
                earlySourcesPending = true;
                bool colourComplete{};
                auto dispatchFailedColour = MakeScopeGuard([&] {
                    if (!colourComplete)
                        m_ovrSubmissionContext->Flush();
                });
                const auto result = processLayers(LayerStage::Colour);
                if (XR_FAILED(result))
                    return result;
                colourComplete = true;
                m_precompositor.earlyNrPermission = false;
                // Final colours are immutable under this frame's source lease.
                // This CPU-only view snapshot does not run the late Pose/depth
                // stage, consume reprime or plan cadence.
                earlyFlowAttempted = true;
                CHECK_HRCMD(prepareEarlyFrameGeneration(*frameEndInfo, earlyFlowSources));
                if (trace)
                    TraceLoggingWrite(g_traceProvider,
                                      "NR_EarlyPreparation",
                                      TLArg(m_frameBegun, "Serial"),
                                      TLArg(enter, "Enter"),
                                      TLArg(ovr_GetTimeInSeconds(), "Return"),
                                      TLArg(true, "Required"));
                contextLease.unlock();
            }

            // Make sure the previous frame finished submission.
            if (m_useAsyncSubmission) {
                // Polling and exit requests must still progress while the backend is waiting.
                lock2.unlock();
                capacityEnter = traceDispatch ? ovr_GetTimeInSeconds() : 0.;
                if (m_frameGenerationMode) {
                    waitForFrameGenerationCapacity();
                } else {
                    waitForAsyncSubmissionIdle();
                }
                capacityReturn = traceDispatch ? ovr_GetTimeInSeconds() : 0.;
                lock2.lock();
                if (stagedEarlyNr && m_frameBegun != stagingSerial)
                    return XR_ERROR_CALL_ORDER_INVALID;

                // From this point, we know that the asynchronous thread is waiting, and we may use the submission
                // context.
            }

            if (traceDispatch) {
                TraceLoggingWrite(g_traceProvider,
                                  "FG_AppDispatch",
                                  TLArg(m_frameBegun, "Serial"),
                                  TLArg(earlyDispatchEligible, "Eligible"),
                                  TLArg(appFlushed, "FlushIssued"),
                                  TLArg(earlyAppFence, "EarlyAppFence"),
                                  TLArg(isD3D12Session(), "D3D12"),
                                  TLArg(dispatchEnter, "FlushEnter"),
                                  TLArg(dispatchReturn, "FlushReturn"),
                                  TLArg(capacityEnter, "CapacityEnter"),
                                  TLArg(capacityReturn, "CapacityReturn"));
            }

            const bool traceContextLease = m_frameGenerationMode && IsTraceEnabled();
            const auto leaseSerial = m_frameBegun;
            const double leaseEnter = traceContextLease ? ovr_GetTimeInSeconds() : 0.;
            if (m_frameGenerationMode) {
                lockFrameGenerationProducerContext(contextLease);
            }
            const double leaseAcquired = traceContextLease ? ovr_GetTimeInSeconds() : 0.;
            vdxrfg::pair_capture::lease(m_ovrSubmissionDevice.Get(), m_ovrSubmissionContext.Get());
            if (m_frameGeneration)
                m_frameGeneration->diagnostic(
                    "producer-lease-begin", m_frameBegun, m_ovrSubmissionContext.Get(), m_ovrSubmissionDevice.Get(), 0);
            auto contextTiming = MakeScopeGuard([&] {
                if (m_frameGeneration)
                    m_frameGeneration->diagnostic("producer-lease-end",
                                                  leaseSerial,
                                                  m_ovrSubmissionContext.Get(),
                                                  m_ovrSubmissionDevice.Get(),
                                                  0);
                if (traceContextLease) {
                    TraceLoggingWrite(g_traceProvider,
                                      "FG_ProducerContext",
                                      TLArg(leaseSerial, "Serial"),
                                      TLArg(leaseEnter, "LeaseEnter"),
                                      TLArg(leaseAcquired, "LeaseAcquired"),
                                      TLArg(ovr_GetTimeInSeconds(), "LeaseLeaving"));
                }
            });

            if (!stagedEarlyNr && m_deliveryTransport) {
                bool quiescent{};
                {
                    std::unique_lock lock(m_asyncSubmissionMutex);
                    quiescent = !m_fgActiveSubmission && m_layersForAsyncSubmission.empty();
                }
                // Do this before queuing the new input dependency. Older ready
                // groups must never wait for this producer's unready S work.
                if (quiescent)
                    m_deliveryTransport->collectRetired();
            }
            // Serializes the app work between D3D12/Vulkan and D3D11.
            if (!stagedEarlyNr) {
                if (isD3D12Session()) {
                    serializeD3D12Frame(&contextLease);
                } else if (isVulkanSession()) {
                    serializeVulkanFrame();
                } else if (isOpenGLSession()) {
                    serializeOpenGLFrame();
                } else if (!m_isHeadless) {
                    serializeD3D11Frame(&contextLease, earlyAppFence);
                }

                if (m_deliveryTransport) {
                    // P's source reads finish before any later S or NR writer.
                    m_deliveryTransport->orderProducerAfterNativeReads();
                }
            }

            // Do not time a split interval across capacity: it includes idle
            // presentation time, not GPU processing. A recorded sample may
            // still be unavailable/disjoint when queried.
            const bool tracePrecomposition = IsTraceEnabled();
            const bool lastPrecompositionRecorded = m_gpuTimerPrecompositionRecorded[m_currentTimerIndex];
            const auto lastPrecompositionTime =
                tracePrecomposition && lastPrecompositionRecorded && m_gpuTimerPrecomposition[m_currentTimerIndex]
                    ? m_gpuTimerPrecomposition[m_currentTimerIndex]->query()
                    : 0;
            m_gpuTimerPrecompositionRecorded[m_currentTimerIndex] = false;
            const bool recordPrecomposition =
                !stagedEarlyNr && tracePrecomposition && m_gpuTimerPrecomposition[m_currentTimerIndex];
            if (recordPrecomposition)
                m_gpuTimerPrecomposition[m_currentTimerIndex]->start();
            if (!stagedEarlyNr) {
                initializePrecompositor(frameNrSettings ? &*frameNrSettings : nullptr);
                earlySourcesPending = m_frameGenerationMode || m_deliveryTransport != nullptr;
            }

            const auto layerResult = processLayers(stagedEarlyNr ? LayerStage::Pose : LayerStage::Complete);
            if (XR_FAILED(layerResult))
                return layerResult;

            // Add a dummy layer so we can still call ovr_endFrame() for timing purposes.
            if (layersAllocator.empty()) {
                layersAllocator.push_back({});
                layersAllocator.back().Header.Type = ovrLayerType_Disabled;
            }
            nr_before_sr::BeforeSrFrameObservation beforeSrObservation;
            auto beforeSrAppearance =
                m_autoFgEnabled && m_observingBeforeSr
                    ? nr_before_sr::EndBeforeSrFrame(nr_before_sr::HasStereoProjectionWithOptionalQuads(*frameEndInfo),
                                                     beforeSrObservation)
                    : std::nullopt;
            // Use the same frame for the workload and NR floor. Before-upscale NR latches
            // at BeginFrame, while compositor NR can be rejected during layer processing.
            const bool beforeSrEnabled =
                beforeSrObservation.enabled && m_usingBeforeSrNr.load(std::memory_order_acquire);
            if (m_autoFgEnabled)
                m_fgBegunReservation.autoNrEnabled = beforeSrEnabled || m_precompositor.dlssnrSettings.enabled;
            m_fgBegunReservation.autoReleasedStereo = false;
            if (m_autoFgEnabled && m_fgBegunReservation.shouldRender && m_sessionState == XR_SESSION_STATE_FOCUSED &&
                m_hmdStatus.IsVisible && nr_before_sr::HasStereoProjectionWithOptionalQuads(*frameEndInfo)) {
                // These handles and their rectangles were validated during layer processing.
                const auto& projection =
                    *reinterpret_cast<const XrCompositionLayerProjection*>(frameEndInfo->layers[0]);
                const auto& settings = m_precompositor.dlssnrSettings;
                auto& sample = m_fgBegunReservation;
                sample.autoGameplay = true;
                // Switching back to a different chain can reuse an already submitted release.
                // Snapshot both eyes before the shared colour source is marked clean below.
                bool releasedStereo = sample.autoMode == 1 && !sample.autoNrEnabled && sample.nativeAppFenceValue != 0;
                for (unsigned eye = 0; eye < 2; ++eye) {
                    const auto& image = projection.views[eye].subImage;
                    const auto& chain = *reinterpret_cast<const Swapchain*>(image.swapchain);
                    const auto released = std::make_pair(image.swapchain, chain.releaseSerial);
                    sample.autoGameplay &= released != m_autoFgLastInputs[eye] &&
                                           !(chain.xrDesc.createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT);
                    m_autoFgLastInputs[eye] = released;
                    releasedStereo = releasedStereo && chain.dirty && chain.releaseSerial != 0;
                    sample.workload[eye * 2] = image.imageRect.extent.width;
                    sample.workload[eye * 2 + 1] = image.imageRect.extent.height;
                    sample.workload[7 + eye] = chain.xrDesc.format;
                }
                sample.autoReleasedStereo = sample.autoGameplay && releasedStereo;
                sample.workload[4] = beforeSrEnabled ? 2 : settings.enabled ? 1 : 0;
                if (beforeSrEnabled) {
                    for (unsigned i = 0; i < beforeSrObservation.inputs.size(); ++i) {
                        const auto offset = PredictionReservation::beforeSrInputOffset + 2 * i;
                        sample.workload[offset] = beforeSrObservation.inputs[i].width;
                        sample.workload[offset + 1] = beforeSrObservation.inputs[i].height;
                    }
                } else if (settings.enabled) {
                    sample.workload[5] = settings.processingResolution;
                    sample.workload[6] = std::lround(settings.foveationSize * 100);
                }
            }
            const bool captured = m_frameGenerationMode && prepareFrameGeneration(*frameEndInfo, &earlyFlowSources);
            if (m_liveStatus.available()) {
                // Read context state under the existing producer lease. Publishing
                // the packet below can already let the worker use that state.
                const bool active = m_frameGeneration && m_frameGeneration->initialized();
                m_liveProducer.context = active;
                m_liveProducer.mode = active ? (m_autoFgEnabled ? (captured && !m_fgTransactionForFrame.ticket.prime
                                                                       ? m_fgBegunReservation.multiplier
                                                                       : 0u)
                                                                : m_frameGenerationMode)
                                             : 0u;
                m_liveProducer.backend = active ? m_frameGenerationBackend : live_status::Unknown;
                m_liveProducer.depth = active ? m_frameGeneration->negotiatedDepthMode() : live_status::Unknown;
            }
            if (!captured) {
                const auto submitted = [&](ovrTextureSwapChain chain) {
                    return std::any_of(layersAllocator.begin(), layersAllocator.end(), [&](const auto& layer) {
                        if (layer.Header.Type != ovrLayerType_EyeFov && layer.Header.Type != ovrLayerType_EyeFovDepth) {
                            return false;
                        }
                        return layer.EyeFov.ColorTexture[0] == chain || layer.EyeFov.ColorTexture[1] == chain ||
                               (layer.Header.Type == ovrLayerType_EyeFovDepth &&
                                (layer.EyeFovDepth.DepthTexture[0] == chain ||
                                 layer.EyeFovDepth.DepthTexture[1] == chain));
                    });
                };
                // Raw ordinary inputs were held back for FG just like
                // NR/upscale outputs. Commit only chains actually used by
                // the complete fallback layers, retaining pending copies.
                auto& pending = m_precompositor.pendingCommitSnapshot;
                pending.assign(m_precompositor.pendingSwapchainCommits.begin(),
                               m_precompositor.pendingSwapchainCommits.end());
                for (const auto& [swapchain, slice] : pending) {
                    const auto chain = swapchain->resolvedSlices[slice].ovrSwapchain;
                    if (submitted(chain)) {
                        resolveSwapchainImage(*swapchain, slice, m_precompositor.resolvedSwapchainImages);
                    }
                }
                for (auto chain : m_precompositor.pendingColourCommits) {
                    if (!chain) {
                        continue;
                    }
                    // An internal source must not fill a compositor chain
                    // that no End references. Fallback still commits every
                    // final color chain before publishing the full layers.
                    if (submitted(chain)) {
                        CHECK_OVRCMD(commitSubmissionSwapchain(m_ovrSession, chain));
                    }
                }
                for (auto chain : m_precompositor.pendingDepthCommits) {
                    if (chain && submitted(chain)) {
                        CHECK_OVRCMD(commitSubmissionSwapchain(m_ovrSession, chain));
                    }
                }
            }
            const bool capturedHud = captured && layersAllocator.size() == 2;
            if (capturedHud) {
                // handleQuadCylinderLayer resolved and finalized this ordinary chain. Only its
                // pending image travels to the worker; the FG ticket supplies the projection.
                m_deliveryForFrame = m_deliveryTransport->prepare({layersAllocator[1].Quad.ColorTexture}, m_frameBegun);
            } else if (m_deliveryTransport && !captured) {
                m_deliveryForFrame = prepareDeliveryLayers(layersAllocator, m_frameBegun);
            }
            if (m_frameGenerationMode || m_deliveryTransport || m_precompositor.nrFallbackReadsApplicationImages) {
                // Fallback also reads newly private ordinary source images.
                // Protect application reuse whether FG accepted this input or
                // submitted the complete original layers instead.
                protectFrameGenerationSources(!captured || capturedHud);
                earlySourcesPending = false;
                m_precompositor.nrFallbackReadsApplicationImages = false;
            }

            // Dirty belongs to the whole source. A deferred direct static
            // slice must retain it even when another slice used a private copy.
            for (auto resolvedSwapchain : m_precompositor.resolvedSwapchainImages) {
                const auto& source = *resolvedSwapchain.first;
                if ((source.xrDesc.createFlags & XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) &&
                    std::any_of(m_precompositor.pendingSwapchainCommits.begin(),
                                m_precompositor.pendingSwapchainCommits.end(),
                                [&](const auto& pending) {
                                    return pending.first == &source &&
                                           source.resolvedSlices[pending.second].ovrSwapchain ==
                                               source.appSwapchain.ovrSwapchain;
                                })) {
                    // The released static image may be submitted directly in a
                    // later frame, including after a compatibility re-release.
                    continue;
                }
                resolvedSwapchain.first->dirty = false;
            }

            if (recordPrecomposition) {
                m_gpuTimerPrecomposition[m_currentTimerIndex]->stop();
                m_gpuTimerPrecompositionRecorded[m_currentTimerIndex] = true;
            }

            // FPS samples feed only tracing and the optional mirror title.
            // A created mirror can remain visible after its setting is disabled.
            if (IsTraceEnabled() || m_useMirrorWindow.load(std::memory_order_relaxed) ||
                m_mirrorWindowThread.joinable()) {
                const auto now = ovr_GetTimeInSeconds();
                m_frameTimes.push_back(now);
                while (now - m_frameTimes.front() >= 1.0) {
                    m_frameTimes.pop_front();
                }
            } else {
                m_frameTimes.clear();
            }

            // Inform Virtual Desktop of the measured application GPU work duration.
            // Ignore return code since this is a non-standard option.
            if (!m_isHeadless && !m_useOculusRuntime) {
                ovr_SetFloat(m_ovrSession, "AppGpuTime", m_lastGpuFrameTimeUs / 1e6f);
            }

            // Submit the layers to OVR.
            const long long ovrFrameId = m_frameBegun - 1;
            if (!m_useAsyncSubmission) {
                if (m_deliveryTransport)
                    m_deliveryTransport->execute(m_deliveryForFrame);
                std::array<ovrLayerHeader*, ovrMaxLayerCount> layers{};
                unsigned int layerCount = 0;
                for (auto& layer : layersAllocator) {
                    layers[layerCount++] = &layer.Header;

                    if (layerCount == ovrMaxLayerCount) {
                        if (layersAllocator.size() > ovrMaxLayerCount) {
                            ErrorLog("Too many layers in this frame (%zu)\n", layersAllocator.size());
                        }
                        break;
                    }
                }

                TraceLocalActivity(endFrame);
                TraceLoggingWriteStart(endFrame,
                                       "OVR_EndFrame",
                                       TLArg(ovrFrameId, "FrameId"),
                                       TLArg(layerCount, "NumLayers"),
                                       TLArg(m_frameTimes.size(), "Fps"),
                                       TLArg(lastPrecompositionTime, "LastPrecompositionTimeUs"),
                                       TLArg(lastPrecompositionRecorded, "LastPrecompositionRecorded"));
                ovrViewScaleDesc scaleDesc{};
                scaleDesc.HmdToEyePose[xr::StereoView::Left] = m_cachedEyeInfo[xr::StereoView::Left].HmdToEyePose;
                scaleDesc.HmdToEyePose[xr::StereoView::Right] = m_cachedEyeInfo[xr::StereoView::Right].HmdToEyePose;
                scaleDesc.HmdSpaceToWorldScaleInMeters = 1.f;
                CHECK_OVRCMD(endSubmissionFrame(m_ovrSession,
                                                ovrFrameId,
                                                &scaleDesc,
                                                layers.data(),
                                                layerCount,
                                                frameEndInfo->layerCount ? m_frameBegun : 0));
                TraceLoggingWriteStop(endFrame, "OVR_EndFrame");
            }

            // Defer initialization of mirror window resources until they are first needed.
            try {
                if (!m_isHeadless && m_useMirrorWindow.load(std::memory_order_relaxed) &&
                    !m_mirrorWindowThread.joinable()) {
                    createMirrorWindow();
                }
                updateMirrorWindow(m_precompositor.isProj0SRGB);
            } catch (std::exception& exc) {
                TraceLoggingWrite(g_traceProvider, "MirrorWindow", TLArg(exc.what(), "Error"));
                ErrorLog("Failed to update the mirror window: %s\n", exc.what());
            }

            // When using RenderDoc, signal a frame through the dummy swapchain.
            if (m_dxgiSwapchain) {
                m_dxgiSwapchain->Present(0, 0);
                m_ovrSubmissionContext->Flush();
            }

            if (m_useAsyncSubmission) {
                TraceLoggingWrite(g_traceProvider,
                                  "SubmitLayers",
                                  TLArg(ovrFrameId, "FrameId"),
                                  TLArg(m_frameTimes.size(), "Fps"),
                                  TLArg(lastPrecompositionTime, "LastPrecompositionTimeUs"),
                                  TLArg(lastPrecompositionRecorded, "LastPrecompositionRecorded"));

                std::unique_lock lock(m_asyncSubmissionMutex);
                if (m_frameGenerationMode && m_asyncSubmissionError) {
                    std::rethrow_exception(m_asyncSubmissionError);
                }
                if (m_frameGenerationMode) {
                    CHECK_MSG(!m_terminateAsyncThread, "Frame-generation submission is stopping");
                    CHECK_MSG(!m_fgTransactionForSubmission.ticket.token, "Unretired frame-generation publication");
                    CHECK_MSG(!m_fgDepthCompletionUnknown ||
                                  (m_deliveryTransport && m_fgTransactionForFrame.ticket.token &&
                                   m_fgDepthDelivery[m_fgTransactionForFrame.ticket.bank].sourceReady),
                              "FG depth completion has no transferable owner; refusing publication");
                }
                m_layersForAsyncSubmission.swap(layersAllocator);
                m_deliveryForSubmission = std::move(m_deliveryForFrame);
                m_deliveryForFrame = {};
                if (m_frameGenerationMode) {
                    m_fgTransactionForSubmission = std::move(m_fgTransactionForFrame);
                    m_fgTransactionForFrame = {};
                    m_fgReservationForSubmission = m_fgBegunReservation;
                    m_fgPublishedEndNativeId =
                        std::max(m_fgWorkerGroupNativeId.load(), m_fgPublishedEndNativeId.load()) +
                        std::clamp(m_fgBegunReservation.multiplier, 1u, 4u);
                }
                m_asyncNextFrameId = m_frameBegun;
                m_asyncSubmissionReady = false;

                m_asyncSubmissionCondVar.notify_all();

                // From this point, we know that the asynchronous thread may be executing, and we shall not use the
                // submission context.
            }

            m_frameCompleted = m_frameBegun;
            if (!m_autoFgEnabled && m_observingBeforeSr)
                beforeSrAppearance =
                    nr_before_sr::EndBeforeSrFrame(nr_before_sr::HasStereoProjectionWithOptionalQuads(*frameEndInfo));
            updateSessionState();

            m_currentTimerIndex = (m_currentTimerIndex + 1) % k_numGpuTimers;

            m_sessionTotalFrameCount++;
            if (m_liveStatus.available()) {
                const auto& settings = m_precompositor.dlssnrSettings;
                const auto percent = [](float value) { return static_cast<uint64_t>(value * 100.f + .5f); };
                ++m_liveProducer.baseFrames;
                if (beforeSrAppearance)
                    ++m_liveProducer.nrPairs;
                m_liveProducer.serial = m_frameCompleted;
                m_liveProducer.nrEnabled = beforeSrAppearance || settings.enabled;
                m_liveProducer.coverage = beforeSrAppearance ? 100 : percent(settings.foveationSize);
                m_liveProducer.processing = beforeSrAppearance ? 100 : settings.processingResolution;
                m_liveProducer.style = beforeSrAppearance ? beforeSrAppearance->style : settings.style;
                m_liveProducer.intensity =
                    percent(beforeSrAppearance ? beforeSrAppearance->intensity : settings.intensity);
                m_liveProducer.tone =
                    percent(beforeSrAppearance ? beforeSrAppearance->localToneStrength : settings.localToneStrength);
                m_liveProducer.structure = percent(beforeSrAppearance ? beforeSrAppearance->localStructureStrength
                                                                      : settings.localStructureStrength);
                m_liveProducer.skin = percent(beforeSrAppearance ? beforeSrAppearance->skinStructureStrength
                                                                 : settings.skinStructureStrength);
                m_liveStatus.publishProducer(m_liveProducer.payload());
            }

            // Signal xrBeginFrame().
            TraceLoggingWrite(g_traceProvider,
                              "EndFrame_Signal",
                              TLArg(m_frameWaited, "FrameWaited"),
                              TLArg(m_frameBegun, "FrameBegun"),
                              TLArg(m_frameCompleted, "FrameCompleted"));
            m_frameCondVar.notify_all();
        }

        return XR_SUCCESS;
    }

    XrResult OpenXrRuntime::handleProjectionLayer(const XrCompositionLayerProjection& proj,
                                                  ovrLayer_Union& layer,
                                                  std::unique_lock<std::mutex>* producerLease,
                                                  LayerStage stage) {
        const bool colour = stage != LayerStage::Pose;
        const bool writePose = stage != LayerStage::Colour;
        if (writePose) {
            TraceLoggingWrite(g_traceProvider,
                              "xrEndFrame_Layer",
                              TLArg("Proj", "Type"),
                              TLArg(proj.layerFlags, "Flags"),
                              TLXArg(proj.space, "Space"));
        }

        if (proj.viewCount != xr::StereoView::Count) {
            return XR_ERROR_VALIDATION_FAILURE;
        }

        // Make sure that we can use the EyeFov part of EyeFovDepth equivalently.
        static_assert(offsetof(decltype(layer.EyeFov), ColorTexture) ==
                      offsetof(decltype(layer.EyeFovDepth), ColorTexture));
        static_assert(offsetof(decltype(layer.EyeFov), Viewport) == offsetof(decltype(layer.EyeFovDepth), Viewport));
        static_assert(offsetof(decltype(layer.EyeFov), Fov) == offsetof(decltype(layer.EyeFovDepth), Fov));
        static_assert(offsetof(decltype(layer.EyeFov), RenderPose) ==
                      offsetof(decltype(layer.EyeFovDepth), RenderPose));
        static_assert(offsetof(decltype(layer.EyeFov), SensorSampleTime) ==
                      offsetof(decltype(layer.EyeFovDepth), SensorSampleTime));

        // We only upscale the bottom projection layer and only the focus view (when applicable).
        const bool canUpscale = std::abs(m_upscalingMultiplier - 1.f) > FLT_EPSILON;
        const bool canSharpen = m_precompositor.sharpenFactor > 0.f;
        const bool shouldUseDepth = m_precompositor.compositorDepthOverride.has_value()
                                        ? *m_precompositor.compositorDepthOverride
                                        : m_shouldUseDepth.load(std::memory_order_relaxed) || m_isConformanceTest;
        const bool needUpscaling = m_precompositor.isFirstProjectionLayer && (canUpscale || canSharpen);
        bool needUplifting = m_precompositor.isFirstProjectionLayer && m_precompositor.dlssnrSettings.enabled;

        // Guide camera eligibility and compositor restoration must use the same
        // IPD sample even if a concurrent locate publishes another view.
        std::optional<float> lastSeenIpd;
        if (writePose) {
            std::lock_guard cacheLock(m_trackingCacheMutex);
            lastSeenIpd = m_lastSeenIpd;
        }

#ifdef VDXR_AUTO_NR_NVAPI
        // Driver clock ramp can outlast a group after a long first model load.
        // Scope the request to that call, including the first stereo evaluation.
        // Never enable it from the presentation loop or on ordinary frames.
        std::optional<AutoNrStartupBoost> startupBoost;
        if (colour && needUplifting && !m_dlssnrResourcesInitialized && m_autoNrStartupPending) {
            // Prime and loading projections can precede the first NR request.
            // Consume this once per session before any fallible setup or retry.
            m_autoNrStartupPending = false;
            if (!m_dlssnrDevice && m_frameGenerationBackend == 0 && isD3D12Session() && m_deliveryTransport &&
                !m_useApplicationDeviceForSubmission && !m_usingBeforeSrNr.load(std::memory_order_acquire) &&
                m_gpuVendor == 0x10de) {
                startupBoost.emplace().start(m_ovrSubmissionDevice.Get());
            }
        }
#endif
        // FG-only and ordinary sessions do not need NGX or an NR device. Keep
        // live NR toggling by initializing before the first NR resource import.
        if (colour && needUplifting && !m_dlssnrResourcesInitialized && !initializeDlssnrResources()) {
            // Direct model initialization was quarantined before any source import.
            // Use the ordinary stereo color path, including sharpening and FG.
            m_precompositor.dlssnrSettings.enabled = false;
            needUplifting = false;
        }

        const XrSwapchainSubImage* subImages[xr::StereoView::Count] = {};
        const XrSwapchainSubImage* depthSubImages[xr::StereoView::Count] = {};
        const XrCompositionLayerDepthInfoKHR* depthMetadata[xr::StereoView::Count] = {};
        bool depthInverted[xr::StereoView::Count]{};
        XrPosef layerPose;

        // Preserve the prepared layer type when assembling deferred pose metadata.
        if (colour) {
            layer.Header.Type = ovrLayerType_EyeFov;
        }

        for (uint32_t viewIndex = 0; viewIndex < xr::StereoView::Count; viewIndex++) {
            if (writePose) {
                TraceLoggingWrite(g_traceProvider,
                                  "xrEndFrame_View",
                                  TLArg("Proj", "Type"),
                                  TLArg(viewIndex, "ViewIndex"),
                                  TLXArg(proj.views[viewIndex].subImage.swapchain, "Swapchain"),
                                  TLArg(proj.views[viewIndex].subImage.imageArrayIndex, "ImageArrayIndex"),
                                  TLArg(xr::ToString(proj.views[viewIndex].subImage.imageRect).c_str(), "ImageRect"),
                                  TLArg(xr::ToString(proj.views[viewIndex].pose).c_str(), "Pose"),
                                  TLArg(xr::ToString(proj.views[viewIndex].fov).c_str(), "Fov"));
            }

            if (!Quaternion::IsNormalized(proj.views[viewIndex].pose.orientation)) {
                return XR_ERROR_POSE_INVALID;
            }

            if (!m_swapchains.count(proj.views[viewIndex].subImage.swapchain)) {
                return XR_ERROR_HANDLE_INVALID;
            }

            Swapchain& xrSwapchain = *(Swapchain*)proj.views[viewIndex].subImage.swapchain;
            subImages[viewIndex] = &proj.views[viewIndex].subImage;

            if (xrSwapchain.lastReleasedIndex == -1) {
                return XR_ERROR_LAYER_INVALID;
            }

            if (proj.views[viewIndex].subImage.imageArrayIndex >= xrSwapchain.xrDesc.arraySize ||
                xrSwapchain.xrDesc.faceCount != 1) {
                return XR_ERROR_VALIDATION_FAILURE;
            }

            if (colour) {
                if (m_precompositor.isFirstProjectionLayer) {
                    m_precompositor.isProj0SRGB = isSRGBFormat(xrSwapchain.dxgiFormatForSubmission);
                }

                // Fill out color buffer information.
                resolveSwapchainImage(
                    xrSwapchain,
                    proj.views[viewIndex].subImage.imageArrayIndex,
                    m_precompositor.resolvedSwapchainImages,
                    (m_frameGenerationMode && m_precompositor.isFirstProjectionLayer &&
                     (needUplifting || m_d3d11Context || m_d3d12CommandQueue)) ||
                        needUpscaling || needUplifting /* Skip committing if we will not use the swapchain directly */);
                layer.EyeFov.ColorTexture[viewIndex] =
                    xrSwapchain.resolvedSlices[proj.views[viewIndex].subImage.imageArrayIndex].ovrSwapchain;

                if (!isValidSwapchainRect(xrSwapchain.ovrDesc, proj.views[viewIndex].subImage.imageRect)) {
                    return XR_ERROR_SWAPCHAIN_RECT_INVALID;
                }

                preprocessSwapchainImage(xrSwapchain,
                                         m_precompositor.layerIndex,
                                         proj.views[viewIndex].subImage.imageArrayIndex,
                                         proj.layerFlags,
                                         proj.views[viewIndex].subImage.imageRect);

                if (m_frameGenerationMode && m_precompositor.isFirstProjectionLayer && !needUplifting) {
                    const auto& slice = xrSwapchain.resolvedSlices[proj.views[viewIndex].subImage.imageArrayIndex];
                    m_precompositor.finalColour[viewIndex] = slice.images[slice.lastCommittedIndex];
                }

                layer.EyeFov.Viewport[viewIndex].Pos.x = proj.views[viewIndex].subImage.imageRect.offset.x;
                layer.EyeFov.Viewport[viewIndex].Pos.y = proj.views[viewIndex].subImage.imageRect.offset.y;
                layer.EyeFov.Viewport[viewIndex].Size.w = proj.views[viewIndex].subImage.imageRect.extent.width;
                layer.EyeFov.Viewport[viewIndex].Size.h = proj.views[viewIndex].subImage.imageRect.extent.height;

                if (needUplifting) {
                    ensureSwapchainDlssnrResources(xrSwapchain, proj.views[viewIndex].subImage.imageArrayIndex);
                }
            }

            if (writePose) {
                // Fill out pose and FOV information.
                if (viewIndex == 0) {
                    locateSpace(*(Space*)proj.space, *m_originSpace, m_precompositor.displayTime, layerPose);
                }
                layer.EyeFov.RenderPose[viewIndex] =
                    xrPoseToOvrPose(Pose::Multiply(proj.views[viewIndex].pose, layerPose));
            }

            XrFovf fov = proj.views[viewIndex].fov;
            if (writePose) {
                layer.EyeFov.Fov[viewIndex].DownTan = -tan(fov.angleDown);
                layer.EyeFov.Fov[viewIndex].UpTan = tan(fov.angleUp);
                layer.EyeFov.Fov[viewIndex].LeftTan = -tan(fov.angleLeft);
                layer.EyeFov.Fov[viewIndex].RightTan = tan(fov.angleRight);

                // In the case of OpenXR, we expect the app to use the predictedDisplayTime to query the
                // head pose, and pass that same time as displayTime.
                layer.EyeFov.SensorSampleTime = xrTimeToOvrTime(m_precompositor.displayTime);
            }

            // Submit depth.
            if (has_XR_KHR_composition_layer_depth) {
                const XrBaseInStructure* entry = reinterpret_cast<const XrBaseInStructure*>(proj.views[viewIndex].next);
                while (entry) {
                    if (entry->type == XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR) {
                        const XrCompositionLayerDepthInfoKHR* depth =
                            reinterpret_cast<const XrCompositionLayerDepthInfoKHR*>(entry);

                        if (writePose) {
                            TraceLoggingWrite(g_traceProvider,
                                              "xrEndFrame_View",
                                              TLArg("Depth", "Type"),
                                              TLArg(viewIndex, "ViewIndex"),
                                              TLXArg(depth->subImage.swapchain, "Swapchain"),
                                              TLArg(depth->subImage.imageArrayIndex, "ImageArrayIndex"),
                                              TLArg(xr::ToString(depth->subImage.imageRect).c_str(), "ImageRect"),
                                              TLArg(depth->nearZ, "Near"),
                                              TLArg(depth->farZ, "Far"),
                                              TLArg(depth->minDepth, "MinDepth"),
                                              TLArg(depth->maxDepth, "MaxDepth"));
                        }

                        // Some games (like WRC) will not properly submit depth. We bypass all the checks if the runtime
                        // does not care about depth.
                        // We check the input and we resolve the images regardless (for correctness).
                        if (colour) {
                            if (shouldUseDepth) {
                                layer.Header.Type = ovrLayerType_EyeFovDepth;
                            } else {
                                TraceLoggingWrite(g_traceProvider, "xrEndFrame_View_IgnoreDepth");
                            }
                        }

                        if (!m_swapchains.count(depth->subImage.swapchain)) {
                            return XR_ERROR_HANDLE_INVALID;
                        }

                        Swapchain& xrDepthSwapchain = *(Swapchain*)depth->subImage.swapchain;

                        if (xrDepthSwapchain.lastReleasedIndex == -1) {
                            return XR_ERROR_LAYER_INVALID;
                        }

                        if (depth->subImage.imageArrayIndex >= xrDepthSwapchain.xrDesc.arraySize ||
                            xrSwapchain.xrDesc.faceCount != 1) {
                            return XR_ERROR_VALIDATION_FAILURE;
                        }

                        // Preserve the genuine submitted allocation and metadata before
                        // resolve, NR, upscaling or compositor depth alignment. The
                        // app-device interfaces may differ; appSwapchain owns the
                        // identical allocation on our submission device.
                        if (m_frameGenerationMode && m_precompositor.isFirstProjectionLayer &&
                            m_frameGenerationDepthMode != 0 && (m_d3d11Context || m_d3d12CommandQueue) &&
                            size_t(xrDepthSwapchain.lastReleasedIndex) < xrDepthSwapchain.appSwapchain.images.size() &&
                            !(xrDepthSwapchain.xrDesc.createFlags &
                              (XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT | XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT))) {
                            auto& guide = m_precompositor.originalFgDepth[viewIndex];
                            if (colour) {
                                guide.source = xrDepthSwapchain.appSwapchain.images[xrDepthSwapchain.lastReleasedIndex];
                                guide.source->GetDesc(&guide.description);
                                guide.releasedIndex = static_cast<uint32_t>(xrDepthSwapchain.lastReleasedIndex);
                                guide.arraySlice = depth->subImage.imageArrayIndex;
                                const auto copyRect = [](const XrRect2Di& rect) {
                                    return VDXRFG_RectV1{static_cast<uint32_t>(rect.offset.x),
                                                         static_cast<uint32_t>(rect.offset.y),
                                                         static_cast<uint32_t>(rect.extent.width),
                                                         static_cast<uint32_t>(rect.extent.height)};
                                };
                                guide.colourRect = copyRect(proj.views[viewIndex].subImage.imageRect);
                                guide.colourCrop = guide.colourRect;
                                guide.depthRect = copyRect(depth->subImage.imageRect);
                                guide.minDepth = depth->minDepth;
                                guide.maxDepth = depth->maxDepth;
                                guide.nearZ = depth->nearZ;
                                guide.farZ = depth->farZ;
                            }
                            if (writePose) {
                                const auto& pose = layer.EyeFov.RenderPose[viewIndex];
                                guide.captureView.position[0] = pose.Position.x;
                                guide.captureView.position[1] = pose.Position.y;
                                guide.captureView.position[2] = pose.Position.z;
                                guide.captureView.orientation[0] = pose.Orientation.x;
                                guide.captureView.orientation[1] = pose.Orientation.y;
                                guide.captureView.orientation[2] = pose.Orientation.z;
                                guide.captureView.orientation[3] = pose.Orientation.w;
                                guide.captureView.fov[0] = fov.angleLeft;
                                guide.captureView.fov[1] = fov.angleRight;
                                guide.captureView.fov[2] = fov.angleUp;
                                guide.captureView.fov[3] = fov.angleDown;
                                // Both NR paths restore edits at original raster
                                // coordinates, including reduced working grids and
                                // coverage crops. FSR then resizes the complete rect.
                                // Altered IPD changes the camera rays and is declined.
                                guide.affineVerified = !lastSeenIpd;
                            }
                        }

                        if (colour) {
                            // Fill out depth buffer information.
                            resolveSwapchainImage(xrDepthSwapchain,
                                                  depth->subImage.imageArrayIndex,
                                                  m_precompositor.resolvedSwapchainImages,
                                                  true);
                            layer.EyeFovDepth.DepthTexture[viewIndex] =
                                xrDepthSwapchain.resolvedSlices[depth->subImage.imageArrayIndex].ovrSwapchain;
                        }

                        // TODO: We don't enforce that the viewport must match the color buffer.
                        if (!isValidSwapchainRect(xrDepthSwapchain.ovrDesc, depth->subImage.imageRect)) {
                            return XR_ERROR_SWAPCHAIN_RECT_INVALID;
                        }

                        depthSubImages[viewIndex] = &depth->subImage;
                        depthMetadata[viewIndex] = depth;

                        if (colour && needUplifting) {
                            ensureSwapchainDlssnrResources(xrDepthSwapchain, depth->subImage.imageArrayIndex);
                        }

                        if (writePose) {
                            // Fill out projection information.
                            layer.EyeFovDepth.ProjectionDesc = projectionFromDepthInfo(*depth);
                        }

                        depthInverted[viewIndex] = depth->nearZ > depth->farZ;

                        break;
                    }
                    entry = entry->next;
                }
            }
        }

        // Restore the original IPD, otherwise the compositor will reproject the altered IPD
        // into the real IPD.
        if (writePose && lastSeenIpd) {
            overrideIpd(
                layer.EyeFov.RenderPose[ovrEye_Left], layer.EyeFov.RenderPose[ovrEye_Right], lastSeenIpd.value());
        }

        // Run Neural Rendering if needed.
        if (colour && needUplifting) {
            try {
                upliftLayer(subImages, depthSubImages, depthInverted, layer.EyeFov, !needUpscaling, producerLease);
                // Count only complete stereo work after submission and output ordering.
                ++m_liveProducer.nrPairs;
            } catch (const NrModelRecordingRejected&) {
                if (m_nrNativeNeedsDrain || m_nrSpatialNeedsDrain)
                    throw;
                CHECK_HRCMD(m_ovrSubmissionDevice->GetDeviceRemovedReason());
                CHECK_HRCMD(m_dlssnrDevice->GetDeviceRemovedReason());
                // The NR recording was discarded before any execution. Retain
                // older features until normal teardown, including any prior
                // submitted work still referencing them.
                m_nrNativeNeedsFeatureReset = false;
                m_nrSpatialNeedsFeatureReset = false;
                nr_capture::captureEngine().abandonModelSample(m_frameBegun);
                m_precompositor.dlssnrSettings.enabled = false;
                // Returning EndFrame permits reuse on a separate application
                // queue. Any fault-only copy or postFX needs that return edge
                // even when frame generation and delivery transport are off.
                m_precompositor.nrFallbackReadsApplicationImages =
                    m_d3d12CommandQueue || (m_d3d11Context && m_d3d11Device.Get() != m_ovrSubmissionDevice.Get());

                const auto ordinarySource = [&](const XrSwapchainSubImage& sub,
                                                ovrTextureSwapChain& chain) -> const SwapchainSlice& {
                    auto& swapchain = *reinterpret_cast<Swapchain*>(sub.swapchain);
                    const auto slice = sub.imageArrayIndex;
                    auto& resolved = swapchain.resolvedSlices[slice];
                    const auto key = std::make_pair(&swapchain, slice);
                    // A deferred direct alias may have wrapped since the last
                    // ordinary EndFrame. Promote it only on the fault frame.
                    // An already committed alias can be reused as-is.
                    if (resolved.ovrSwapchain == swapchain.appSwapchain.ovrSwapchain &&
                        std::binary_search(m_precompositor.pendingSwapchainCommits.begin(),
                                           m_precompositor.pendingSwapchainCommits.end(),
                                           key)) {
                        resolveSwapchainImage(swapchain, slice, m_precompositor.resolvedSwapchainImages, true, true);
                    }
                    chain = resolved.ovrSwapchain;
                    return resolved;
                };
                for (uint32_t eye = 0; eye < xr::StereoView::Count; ++eye) {
                    if (!needUpscaling) {
                        const auto& raw = ordinarySource(*subImages[eye], layer.EyeFov.ColorTexture[eye]);
                        if (m_frameGenerationMode)
                            m_precompositor.finalColour[eye] = raw.images[raw.lastCommittedIndex];
                    }
                    if (layer.Header.Type == ovrLayerType_EyeFovDepth && depthSubImages[eye])
                        ordinarySource(*depthSubImages[eye], layer.EyeFovDepth.DepthTexture[eye]);
                }
            }
        }

        // Run the upscaler or sharpening if needed.
        if (colour && needUpscaling) {
            upscaler(subImages, layer.EyeFov);
        }

        if (writePose && layer.Header.Type == ovrLayerType_EyeFovDepth) {
            alignDepthLayer(subImages, depthSubImages, depthMetadata, layer.EyeFovDepth);
        }

        return XR_SUCCESS;
    }

    XrResult OpenXrRuntime::handleQuadCylinderLayer(const XrCompositionLayerQuad& quad,
                                                    const XrCompositionLayerCylinderKHR& cylinder,
                                                    ovrLayer_Union& layer,
                                                    LayerStage stage) {
        const bool colour = stage != LayerStage::Pose;
        const bool pose = stage != LayerStage::Colour;
        const bool isCylinder = quad.type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR;

        // Make sure that we can use the XrCompositionLayerQuad part of XrCompositionLayerCylinderKHR
        // equivalently.
        static_assert(offsetof(XrCompositionLayerQuad, layerFlags) ==
                      offsetof(XrCompositionLayerCylinderKHR, layerFlags));
        static_assert(offsetof(XrCompositionLayerQuad, space) == offsetof(XrCompositionLayerCylinderKHR, space));
        static_assert(offsetof(XrCompositionLayerQuad, eyeVisibility) ==
                      offsetof(XrCompositionLayerCylinderKHR, eyeVisibility));
        static_assert(offsetof(XrCompositionLayerQuad, subImage) == offsetof(XrCompositionLayerCylinderKHR, subImage));
        static_assert(offsetof(XrCompositionLayerQuad, pose) == offsetof(XrCompositionLayerCylinderKHR, pose));

        if (pose) {
            TraceLoggingWrite(g_traceProvider,
                              "xrEndFrame_Layer",
                              TLArg(!isCylinder ? "Quad" : "Cylinder", "Type"),
                              TLArg(quad.layerFlags, "Flags"),
                              TLXArg(quad.space, "Space"));
            if (!isCylinder) {
                TraceLoggingWrite(g_traceProvider,
                                  "xrEndFrame_View",
                                  TLArg("Quad", "Type"),
                                  TLXArg(quad.subImage.swapchain, "Swapchain"),
                                  TLArg(quad.subImage.imageArrayIndex, "ImageArrayIndex"),
                                  TLArg(xr::ToString(quad.subImage.imageRect).c_str(), "ImageRect"),
                                  TLArg(xr::ToString(quad.pose).c_str(), "Pose"),
                                  TLArg(quad.size.width, "Width"),
                                  TLArg(quad.size.height, "Height"),
                                  TLArg(xr::ToCString(quad.eyeVisibility), "EyeVisibility"));
            } else {
                TraceLoggingWrite(g_traceProvider,
                                  "xrEndFrame_View",
                                  TLArg("Cylinder", "Type"),
                                  TLXArg(cylinder.subImage.swapchain, "Swapchain"),
                                  TLArg(cylinder.subImage.imageArrayIndex, "ImageArrayIndex"),
                                  TLArg(xr::ToString(cylinder.subImage.imageRect).c_str(), "ImageRect"),
                                  TLArg(xr::ToString(cylinder.pose).c_str(), "Pose"),
                                  TLArg(cylinder.radius, "Radius"),
                                  TLArg(cylinder.centralAngle, "CentralAngle"),
                                  TLArg(cylinder.aspectRatio, "AspectRatio"),
                                  TLArg(xr::ToCString(cylinder.eyeVisibility), "EyeVisibility"));
            }
        }

        // Make sure that we can use the Quad part of Cylinder equivalently.
        static_assert(offsetof(decltype(layer.Quad), ColorTexture) == offsetof(decltype(layer.Cylinder), ColorTexture));
        static_assert(offsetof(decltype(layer.Quad), Viewport) == offsetof(decltype(layer.Cylinder), Viewport));
        static_assert(offsetof(decltype(layer.Quad), QuadPoseCenter) ==
                      offsetof(decltype(layer.Cylinder), CylinderPoseCenter));

        if (colour)
            layer.Header.Type = isCylinder ? ovrLayerType_Cylinder : ovrLayerType_Quad;

        if (!Quaternion::IsNormalized(quad.pose.orientation)) {
            return XR_ERROR_POSE_INVALID;
        }

        if (!m_swapchains.count(quad.subImage.swapchain)) {
            return XR_ERROR_HANDLE_INVALID;
        }

        Swapchain& xrSwapchain = *(Swapchain*)quad.subImage.swapchain;

        if (xrSwapchain.lastReleasedIndex == -1) {
            return XR_ERROR_LAYER_INVALID;
        }

        if (colour && quad.eyeVisibility != XR_EYE_VISIBILITY_BOTH) {
            if (!m_useOculusRuntime) {
                if (quad.eyeVisibility == XR_EYE_VISIBILITY_LEFT) {
                    layer.Header.Flags |= ovrLayerFlag_DisableRight;
                } else if (quad.eyeVisibility == XR_EYE_VISIBILITY_RIGHT) {
                    layer.Header.Flags |= ovrLayerFlag_DisableLeft;
                }
            } else {
                OnceLog("Application is using unimplemented eyeVisibility on a quad/cylinder layer");
            }
        }

        if (quad.subImage.imageArrayIndex >= xrSwapchain.xrDesc.arraySize || xrSwapchain.xrDesc.faceCount != 1) {
            return XR_ERROR_VALIDATION_FAILURE;
        }

        if (colour) {
            // Fill out color buffer information.
            resolveSwapchainImage(xrSwapchain, quad.subImage.imageArrayIndex, m_precompositor.resolvedSwapchainImages);
            layer.Quad.ColorTexture = xrSwapchain.resolvedSlices[quad.subImage.imageArrayIndex].ovrSwapchain;

            if (!isValidSwapchainRect(xrSwapchain.ovrDesc, quad.subImage.imageRect)) {
                return XR_ERROR_SWAPCHAIN_RECT_INVALID;
            }

            preprocessSwapchainImage(xrSwapchain,
                                     m_precompositor.layerIndex,
                                     quad.subImage.imageArrayIndex,
                                     quad.layerFlags,
                                     quad.subImage.imageRect);

            layer.Quad.Viewport.Pos.x = quad.subImage.imageRect.offset.x;
            layer.Quad.Viewport.Pos.y = quad.subImage.imageRect.offset.y;
            layer.Quad.Viewport.Size.w = quad.subImage.imageRect.extent.width;
            layer.Quad.Viewport.Size.h = quad.subImage.imageRect.extent.height;
        }

        if (pose) {
            // processLayers validated this space while holding the shared lock.
            Space& xrSpace = *(Space*)quad.space;

            // Fill out pose and quad information.
            if (xrSpace.referenceType != XR_REFERENCE_SPACE_TYPE_VIEW) {
                XrPosef layerPose;
                locateSpace(*(Space*)quad.space, *m_originSpace, m_precompositor.displayTime, layerPose);
                layer.Quad.QuadPoseCenter = xrPoseToOvrPose(Pose::Multiply(quad.pose, layerPose));
            } else {
                layer.Quad.QuadPoseCenter = xrPoseToOvrPose(Pose::Multiply(quad.pose, xrSpace.poseInSpace));
                layer.Header.Flags |= ovrLayerFlag_HeadLocked;
            }
        }

        if (!isCylinder) {
            layer.Quad.QuadSize.x = quad.size.width;
            layer.Quad.QuadSize.y = quad.size.height;
        } else {
            layer.Cylinder.CylinderRadius = cylinder.radius;
            layer.Cylinder.CylinderAngle = cylinder.centralAngle;
            layer.Cylinder.CylinderAspectRatio = cylinder.aspectRatio;
        }

        return XR_SUCCESS;
    }

    XrResult OpenXrRuntime::handleCubeLayer(const XrCompositionLayerCubeKHR& cube,
                                            ovrLayer_Union& layer,
                                            LayerStage stage) {
        const bool colour = stage != LayerStage::Pose;
        const bool pose = stage != LayerStage::Colour;
        if (pose) {
            TraceLoggingWrite(g_traceProvider,
                              "xrEndFrame_Layer",
                              TLArg("Cube", "Type"),
                              TLArg(cube.layerFlags, "Flags"),
                              TLXArg(cube.space, "Space"));
            TraceLoggingWrite(g_traceProvider,
                              "xrEndFrame_View",
                              TLArg("Cube", "Type"),
                              TLXArg(cube.swapchain, "Swapchain"),
                              TLArg(cube.imageArrayIndex, "ImageArrayIndex"),
                              TLArg(xr::ToString(cube.orientation).c_str(), "Pose"),
                              TLArg(xr::ToCString(cube.eyeVisibility), "EyeVisibility"));
        }
        if (colour)
            layer.Header.Type = ovrLayerType_Cube;

        if (!Quaternion::IsNormalized(cube.orientation)) {
            return XR_ERROR_POSE_INVALID;
        }

        if (!m_swapchains.count(cube.swapchain)) {
            return XR_ERROR_HANDLE_INVALID;
        }

        Swapchain& xrSwapchain = *(Swapchain*)cube.swapchain;

        if (xrSwapchain.lastReleasedIndex == -1) {
            return XR_ERROR_LAYER_INVALID;
        }

        if (colour && cube.eyeVisibility != XR_EYE_VISIBILITY_BOTH) {
            if (!m_useOculusRuntime) {
                if (cube.eyeVisibility == XR_EYE_VISIBILITY_LEFT) {
                    layer.Header.Flags |= ovrLayerFlag_DisableRight;
                } else if (cube.eyeVisibility == XR_EYE_VISIBILITY_RIGHT) {
                    layer.Header.Flags |= ovrLayerFlag_DisableLeft;
                }
            } else {
                OnceLog("Application is using unimplemented eyeVisibility on a cube layer");
            }
        }

        if (cube.imageArrayIndex != 0 || xrSwapchain.xrDesc.faceCount != 6) {
            return XR_ERROR_VALIDATION_FAILURE;
        }

        if (colour) {
            // Fill out color buffer information.
            resolveSwapchainImage(xrSwapchain, 0, m_precompositor.resolvedSwapchainImages);
            layer.Cube.CubeMapTexture = xrSwapchain.resolvedSlices[0].ovrSwapchain;

            preprocessSwapchainImage(xrSwapchain,
                                     m_precompositor.layerIndex,
                                     0,
                                     cube.layerFlags,
                                     {{0, 0}, {(int32_t)xrSwapchain.xrDesc.width, (int32_t)xrSwapchain.xrDesc.height}});
        }

        if (pose) {
            // processLayers validated this space while holding the shared lock.
            Space& xrSpace = *(Space*)cube.space;

            // Fill out the rotation.
            if (xrSpace.referenceType != XR_REFERENCE_SPACE_TYPE_VIEW) {
                XrPosef layerPose;
                locateSpace(*(Space*)cube.space, *m_originSpace, m_precompositor.displayTime, layerPose);
                layer.Cube.Orientation =
                    xrPoseToOvrPose(Pose::Multiply(Pose::MakePose(cube.orientation, XrVector3f{0, 0, 0}), layerPose))
                        .Orientation;
            } else {
                layer.Cube.Orientation =
                    xrPoseToOvrPose(
                        Pose::Multiply(Pose::MakePose(cube.orientation, XrVector3f{0, 0, 0}), xrSpace.poseInSpace))
                        .Orientation;
                layer.Header.Flags |= ovrLayerFlag_HeadLocked;
            }
        }

        return XR_SUCCESS;
    }

    void OpenXrRuntime::preprocessSwapchainImage(Swapchain& xrSwapchain,
                                                 uint32_t layerIndex,
                                                 uint32_t slice,
                                                 XrCompositionLayerFlags compositionFlags,
                                                 XrRect2Di viewport) {
        const bool copiedImage = xrSwapchain.resolvedSlices[slice].hasCopyForPreprocessing;
        if (!copiedImage && !xrSwapchain.dirty) {
            return;
        }

        const bool needClearAlpha =
            (layerIndex > 0 && !(compositionFlags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT));
        // Workaround: this is questionable, but an app should always submit layer 0 without alpha-blending (ie: alpha =
        // 1). This avoids needing to run the premultiply alpha shader only do multiply all values by 1...
        const bool needPremultiplyAlpha =
            layerIndex > 0 && (compositionFlags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT);

        const int ovrDestIndex = xrSwapchain.resolvedSlices[slice].lastCommittedIndex;

        TraceLoggingWrite(g_traceProvider,
                          "PreprocessSwapchainImage",
                          TLArg(ovrDestIndex, "DestIndex"),
                          TLArg(slice, "Slice"),
                          TLArg(needClearAlpha, "NeedClearAlpha"),
                          TLArg(needPremultiplyAlpha, "needPremultiplyAlpha"));

        if ((needClearAlpha || needPremultiplyAlpha) && ovrDestIndex >= 0) {
            // Circumvent some of OVR's limitations:
            // - For alpha-blended layers, we must pre-process the alpha channel.

            ensurePreprocessResources();

            // We are about to do something destructive to the application context. Save the context. It will be
            // restored at the end of xrEndFrame().
            if (m_d3d11Device == m_ovrSubmissionDevice && !m_d3d11ContextState) {
                m_ovrSubmissionContext->SwapDeviceContextState(m_ovrSubmissionContextState.Get(),
                                                               m_d3d11ContextState.ReleaseAndGetAddressOf());
            }

            auto& corrections = xrSwapchain.resolvedSlices[slice].alphaCorrections;
            // Emit the four nonoverlapping pieces outside an intersecting rectangle.
            const auto subtractRectangle = [](XrRect2Di region, XrRect2Di removed, auto&& remaining) {
                const int64_t left = std::max<int64_t>(region.offset.x, removed.offset.x);
                const int64_t top = std::max<int64_t>(region.offset.y, removed.offset.y);
                const int64_t right = std::min<int64_t>(int64_t(region.offset.x) + region.extent.width,
                                                        int64_t(removed.offset.x) + removed.extent.width);
                const int64_t bottom = std::min<int64_t>(int64_t(region.offset.y) + region.extent.height,
                                                         int64_t(removed.offset.y) + removed.extent.height);
                if (left >= right || top >= bottom) {
                    return false;
                }
                const auto emit = [&](int64_t x, int64_t y, int64_t width, int64_t height) {
                    if (width > 0 && height > 0) {
                        remaining(XrRect2Di{{int32_t(x), int32_t(y)}, {int32_t(width), int32_t(height)}});
                    }
                };
                emit(region.offset.x, region.offset.y, region.extent.width, top - region.offset.y);
                emit(region.offset.x,
                     bottom,
                     region.extent.width,
                     int64_t(region.offset.y) + region.extent.height - bottom);
                emit(region.offset.x, top, left - region.offset.x, bottom - top);
                emit(right, top, int64_t(region.offset.x) + region.extent.width - right, bottom - top);
                return true;
            };
            if (copiedImage) {
                // Different transforms invalidate only pixels they change. Preserve coverage elsewhere.
                const size_t previousCount = corrections.size();
                size_t retainedCount = 0;
                for (size_t i = 0; i < previousCount; ++i) {
                    const auto previous = corrections[i];
                    const bool different =
                        previous.clearAlpha != needClearAlpha || previous.premultiplyAlpha != needPremultiplyAlpha;
                    if (different && subtractRectangle(previous.viewport, viewport, [&](XrRect2Di remaining) {
                            corrections.push_back({remaining, previous.clearAlpha, previous.premultiplyAlpha});
                        })) {
                        continue;
                    }
                    corrections[retainedCount++] = previous;
                }
                const size_t totalCount = corrections.size();
                for (size_t i = previousCount; i < totalCount; ++i) {
                    corrections[retainedCount++] = corrections[i];
                }
                corrections.resize(retainedCount);
                // Reserve before dispatch so publishing the completed region cannot allocate.
                corrections.reserve(corrections.size() + 1);
            }
            m_ovrSubmissionContext->CSSetShader(m_alphaCorrectShader.Get(), nullptr, 0);
            auto correctRegion = [&](XrRect2Di region) {
                AlphaBlendingCSConstants constants{};
                constants.offset = region.offset;
                constants.dimension = region.extent;
                constants.ignoreAlpha = needClearAlpha;
                constants.isPremultipliedAlpha = !needPremultiplyAlpha;
                constants.isSRGB = isSRGBFormat(xrSwapchain.dxgiFormatForSubmission);

                D3D11_MAPPED_SUBRESOURCE mappedResources;
                CHECK_HRCMD(m_ovrSubmissionContext->Map(
                    m_alphaCorrectConstants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResources));
                memcpy(mappedResources.pData, &constants, sizeof(constants));
                m_ovrSubmissionContext->Unmap(m_alphaCorrectConstants.Get(), 0);
                m_ovrSubmissionContext->CSSetConstantBuffers(0, 1, m_alphaCorrectConstants.GetAddressOf());
                m_ovrSubmissionContext->Dispatch((region.extent.width + 31) / 32, (region.extent.height + 31) / 32, 1);
            };

            if ((int)xrSwapchain.resolvedSlices[slice].uavs.size() <= ovrDestIndex) {
                xrSwapchain.resolvedSlices[slice].uavs.resize(ovrDestIndex + 1);
            }
            if (!xrSwapchain.resolvedSlices[slice].uavs[ovrDestIndex]) {
                D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                desc.Format = getUnorderedAccessViewFormat(xrSwapchain.dxgiFormatForSubmission);
                CHECK_HRCMD(m_ovrSubmissionDevice->CreateUnorderedAccessView(
                    xrSwapchain.resolvedSlices[slice].images[ovrDestIndex].Get(),
                    &desc,
                    xrSwapchain.resolvedSlices[slice].uavs[ovrDestIndex].ReleaseAndGetAddressOf()));
                setDebugName(xrSwapchain.resolvedSlices[slice].uavs[ovrDestIndex].Get(),
                             fmt::format("Runtime Slice UAV[{}, {}, {}]", slice, ovrDestIndex, (void*)&xrSwapchain));
            }
            m_ovrSubmissionContext->CSSetUnorderedAccessViews(
                0, 1, xrSwapchain.resolvedSlices[slice].uavs[ovrDestIndex].GetAddressOf(), nullptr);

            if (!copiedImage) {
                correctRegion(viewport);
            } else {
                // Different eyes/layers may use disjoint or overlapping rectangles of one copied image.
                // Subtract equivalent corrections before dispatching; alpha multiplication is not idempotent.
                bool corrected = false;
                auto correctUncovered = [&](auto&& self, XrRect2Di region, size_t next) -> void {
                    for (; next < corrections.size(); ++next) {
                        const auto& previous = corrections[next];
                        if (previous.clearAlpha != needClearAlpha ||
                            previous.premultiplyAlpha != needPremultiplyAlpha) {
                            continue;
                        }
                        if (subtractRectangle(region, previous.viewport, [&](XrRect2Di remaining) {
                                self(self, remaining, next + 1);
                            })) {
                            return;
                        }
                    }
                    correctRegion(region);
                    corrected = true;
                };
                correctUncovered(correctUncovered, viewport, 0);
                if (corrected) {
                    corrections.push_back({viewport, needClearAlpha, needPremultiplyAlpha});
                }
            }

            // Unbind all resources to avoid D3D validation errors.
            {
                m_ovrSubmissionContext->CSSetShader(nullptr, nullptr, 0);
                ID3D11Buffer* nullCBV[] = {nullptr};
                m_ovrSubmissionContext->CSSetConstantBuffers(0, 1, nullCBV);
                ID3D11UnorderedAccessView* nullUAV[] = {nullptr};
                m_ovrSubmissionContext->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
            }
        }
    }

    void OpenXrRuntime::ensurePreprocessResources() {
        if (!m_alphaCorrectShader) {
            CHECK_HRCMD(m_ovrSubmissionDevice->CreateComputeShader(
                g_AlphaBlendingCS, sizeof(g_AlphaBlendingCS), nullptr, m_alphaCorrectShader.ReleaseAndGetAddressOf()));
            setDebugName(m_alphaCorrectShader.Get(), "AlphaBlending CS");
        }
        if (!m_alphaCorrectConstants) {
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = ((sizeof(AlphaBlendingCSConstants) + 15) / 16) * 16;
            desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            desc.Usage = D3D11_USAGE_DYNAMIC;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

            CHECK_HRCMD(
                m_ovrSubmissionDevice->CreateBuffer(&desc, nullptr, m_alphaCorrectConstants.ReleaseAndGetAddressOf()));
            setDebugName(m_alphaCorrectConstants.Get(), "AlphaBlending Constants");
        }
    }

    void OpenXrRuntime::asyncSubmissionThread() {
        if (m_frameGenerationMode) {
            asyncFrameGenerationThread();
            return;
        }
        TraceLocalActivity(local);
        TraceLoggingWriteStart(local, "AsyncSubmissionThread");

        try {
            SetThreadPriority(GetCurrentThread(),
                              getSetting("async_submission_priority").value_or(THREAD_PRIORITY_TIME_CRITICAL));

            while (true) {
                long long ovrFrameId;
                {
                    std::unique_lock lock(m_asyncSubmissionMutex);
                    if (m_terminateAsyncThread) {
                        break;
                    }
                    ovrFrameId = m_asyncNextFrameId;
                }
                {
                    TraceLocalActivity(waitToBeginFrame);
                    TraceLoggingWriteStart(waitToBeginFrame, "OVR_WaitToBeginFrame", TLArg(ovrFrameId, "FrameId"));
                    const auto result = waitToBeginSubmissionFrame(m_ovrSession, ovrFrameId);
                    TraceLoggingWriteStop(waitToBeginFrame, "OVR_WaitToBeginFrame", TLArg((int)result, "Result"));
                    if (result == ovrError_Timeout) {
                        ErrorLog(
                            "Timeout in async submission thread! This is normal if you have a debugger attached.\n");
                    } else if (result == ovrError_NotInitialized) {
                        ErrorLog("Not initialized in async sybmission thread! Retrying...\n");
                        std::this_thread::sleep_for(1ms);
                        continue;
                    } else {
                        CHECK_OVRCMD(result);
                    }
                }
                const auto waitCompletedTime = std::chrono::high_resolution_clock::now();

                {
                    std::unique_lock lock(m_asyncSubmissionMutex);
                    if (m_terminateAsyncThread) {
                        break;
                    }
                }

                {
                    TraceLocalActivity(beginFrame);
                    TraceLoggingWriteStart(beginFrame, "OVR_BeginFrame", TLArg(ovrFrameId, "FrameId"));
                    CHECK_OVRCMD(beginSubmissionFrame(m_ovrSession, ovrFrameId));
                    TraceLoggingWriteStop(beginFrame, "OVR_BeginFrame");
                }

                bool stoppingWithoutFrame = false;
                uint64_t sourceSerial{};
                {
                    std::unique_lock lock(m_asyncSubmissionMutex);

                    // Mark us as ready to accept a new frame.
                    m_layersForAsyncSubmission.clear();
                    m_lastWaitToBeginFrameTime = waitCompletedTime;
                    m_asyncSubmissionReady = true;
                    m_asyncSubmissionCondVar.notify_all();

                    // Wait for the frame.
                    m_asyncSubmissionCondVar.wait(
                        lock, [&] { return m_terminateAsyncThread || !m_layersForAsyncSubmission.empty(); });
                    // A published packet still owns this begun frame when shutdown wins the wakeup.
                    stoppingWithoutFrame = m_terminateAsyncThread && m_layersForAsyncSubmission.empty();
                    if (!stoppingWithoutFrame &&
                        m_layersForAsyncSubmission.front().Header.Type != ovrLayerType_Disabled)
                        sourceSerial = m_asyncNextFrameId;
                }
                if (stoppingWithoutFrame) {
                    ovrLayerHeader disabled{};
                    disabled.Type = ovrLayerType_Disabled;
                    const ovrLayerHeader* layers[] = {&disabled};
                    CHECK_OVRCMD(endSubmissionFrame(m_ovrSession, ovrFrameId, nullptr, layers, 1));
                    break;
                }

                {
                    if (m_deliveryTransport) {
                        m_deliveryTransport->execute(m_deliveryForSubmission);
                        m_deliveryForSubmission = {};
                    }
                    std::array<ovrLayerHeader*, ovrMaxLayerCount> layers{};
                    unsigned int layerCount = 0;
                    for (auto& layer : m_layersForAsyncSubmission) {
                        layers[layerCount++] = &layer.Header;

                        if (layerCount == ovrMaxLayerCount) {
                            if (m_layersForAsyncSubmission.size() > ovrMaxLayerCount) {
                                ErrorLog("Too many layers in this frame (%zu)\n", m_layersForAsyncSubmission.size());
                            }
                            break;
                        }
                    }

                    TraceLocalActivity(endFrame);
                    TraceLoggingWriteStart(
                        endFrame, "OVR_EndFrame", TLArg(ovrFrameId, "FrameId"), TLArg(layerCount, "NumLayers"));
                    ovrViewScaleDesc scaleDesc{};
                    scaleDesc.HmdToEyePose[xr::StereoView::Left] = m_cachedEyeInfo[xr::StereoView::Left].HmdToEyePose;
                    scaleDesc.HmdToEyePose[xr::StereoView::Right] = m_cachedEyeInfo[xr::StereoView::Right].HmdToEyePose;
                    scaleDesc.HmdSpaceToWorldScaleInMeters = 1.f;
                    CHECK_OVRCMD(endSubmissionFrame(
                        m_ovrSession, ovrFrameId, &scaleDesc, layers.data(), layerCount, sourceSerial));
                    TraceLoggingWriteStop(endFrame, "OVR_EndFrame");
                }
            }
        } catch (...) {
            std::unique_lock lock(m_asyncSubmissionMutex);
            m_asyncSubmissionError = std::current_exception();
            m_asyncSubmissionReady = false;
            m_asyncSubmissionCondVar.notify_all();
        }

        TraceLoggingWriteStop(local, "AsyncSubmissionThread");
    }

    void OpenXrRuntime::waitForAsyncSubmissionIdle(bool doRunningStart, double predictedFrameDuration) {
        TraceLocalActivity(waitToBeginFrame);
        TraceLoggingWriteStart(waitToBeginFrame, "WaitForAsyncSubmissionIdle", TLArg(doRunningStart, "DoRunningStart"));

        std::unique_lock lock(m_asyncSubmissionMutex);

        bool wokeUpEarly = false;
        const auto ready = [&] {
            return m_terminateAsyncThread || m_asyncSubmissionError ||
                   (m_asyncSubmissionReady &&
                    (!m_frameGenerationMode || (!m_fgActiveSubmission && m_layersForAsyncSubmission.empty())));
        };
        if (doRunningStart && m_lastWaitToBeginFrameTime != std::chrono::high_resolution_clock::time_point{}) {
            constexpr double RunningStart = 0.002;
            const auto timeout =
                m_lastWaitToBeginFrameTime + std::chrono::duration<double>(predictedFrameDuration - RunningStart);

            wokeUpEarly = !m_asyncSubmissionCondVar.wait_until(lock, timeout, ready);
        } else {
            m_asyncSubmissionCondVar.wait(lock, ready);
        }
        if (m_asyncSubmissionError) {
            std::rethrow_exception(m_asyncSubmissionError);
        }
        CHECK_MSG(!m_terminateAsyncThread, "Asynchronous submission is stopping");

        TraceLoggingWriteStop(
            waitToBeginFrame, "WaitForAsyncSubmissionIdle", TLArg(wokeUpEarly, "WokeUpForRunningStart"));
    }

} // namespace virtualdesktop_openxr
