// CPU-only regressions through the real asynchronous submission worker and session cleanup.
// The OVRNull exports are intercepted before they can reach a driver or GPU.
#include "pch.h"
#include "log.h"
#include "runtime.h"
#include <cstdlib>
#include <exception>
#include <iterator>

OVR_PUBLIC_FUNCTION(ovrResult)
ovr_InitializeWithPathOverride(const ovrInitParams*, const wchar_t*);

namespace virtualdesktop_openxr::log {
    extern std::ofstream logStream;
}

namespace {
    enum class Fault { None, Wait, Begin, End, NotInitialized, Timeout };

    struct SubmittedFrame {
        long long id;
        unsigned layerCount;
        std::vector<ovrLayerHeader> layers;
        float worldScale;
        bool hasViewScale;
        bool pointerListOnStack{};
        std::vector<int> quadOrder;
    };

    struct BackendState {
        std::mutex mutex;
        std::condition_variable changed;
        bool releaseWait{false};
        bool gateEnd{false};
        bool releaseEnd{false};
        unsigned enteredEnd{0};
        unsigned waitCalls{0};
        unsigned beginCalls{0};
        unsigned faultCalls{0};
        std::vector<long long> waitedIds;
        std::vector<long long> begunIds;
        std::vector<SubmittedFrame> frames;
        std::vector<ovrTextureSwapChain> createdChains;
        std::vector<ovrTextureSwapChain> destroyedChains;
        Fault fault{Fault::None};
        long long faultFrameId{-1};
        long long notVisibleFrame{-1};
        unsigned recoverAfterFaults{};
        bool visible{true}, recenter{};
        unsigned recenterClears{};
        std::function<void(const ovrLayerHeader* const*, unsigned)> observeLayers;
        std::function<void(long long)> observeWait;
        std::function<ovrResult(char, long long)> observePhase;

        template <typename Predicate>
        bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 2000ms) {
            std::unique_lock lock(mutex);
            return changed.wait_for(lock, timeout, predicate);
        }

        void release() {
            std::lock_guard lock(mutex);
            releaseWait = true;
            releaseEnd = true;
            changed.notify_all();
        }
    };

    BackendState* backendState;
    std::atomic<DWORD> allocationThread{};
    std::atomic<size_t> payloadBytes{};
    std::atomic<unsigned> payloadAllocations{};
    using HeapAllocate = void*(NTAPI*)(HANDLE, ULONG, SIZE_T);
    HeapAllocate originalHeapAllocate{};
    void* NTAPI observeAllocation(HANDLE heap, ULONG flags, SIZE_T size) {
        const auto bytes = payloadBytes.load(std::memory_order_relaxed);
        if (bytes && GetCurrentThreadId() == allocationThread.load(std::memory_order_relaxed) && size >= bytes &&
            size <= bytes + 64) {
            payloadAllocations.fetch_add(1, std::memory_order_relaxed);
        }
        return originalHeapAllocate(heap, flags, size);
    }
    decltype(&ovr_WaitToBeginFrame) originalWait;
    decltype(&ovr_BeginFrame) originalBegin;
    decltype(&ovr_EndFrame) originalEnd;
    decltype(&ovr_GetSessionStatus) originalStatus;
    decltype(&ovr_GetHmdDesc) originalHmdDesc;
    decltype(&ovr_GetTextureSwapChainCurrentIndex) originalIndex;
    decltype(&ovr_CreateTextureSwapChainDX) originalCreateChain;
    decltype(&ovr_DestroyTextureSwapChain) originalDestroyChain;

    void require(bool condition, const char* message) {
        if (!condition)
            throw std::runtime_error(message);
    }

    void checkDetour(LONG result) {
        require(result == NO_ERROR, "OVR export detour failed");
    }

    class PayloadAllocationObserver {
      public:
        PayloadAllocationObserver() {
            originalHeapAllocate =
                reinterpret_cast<HeapAllocate>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlAllocateHeap"));
            require(originalHeapAllocate != nullptr, "Heap observer export missing");
            checkDetour(DetourTransactionBegin());
            checkDetour(DetourUpdateThread(GetCurrentThread()));
            checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&originalHeapAllocate), observeAllocation));
            checkDetour(DetourTransactionCommit());
            allocationThread.store(GetCurrentThreadId());
            begin(752);
            auto control = HeapAlloc(GetProcessHeap(), 0, 752);
            end();
            require(control && payloadAllocations.load() == 1, "Payload allocation observer positive control failed");
            HeapFree(GetProcessHeap(), 0, control);
        }
        ~PayloadAllocationObserver() {
            end();
            if (DetourTransactionBegin() != NO_ERROR || DetourUpdateThread(GetCurrentThread()) != NO_ERROR ||
                DetourDetach(reinterpret_cast<PVOID*>(&originalHeapAllocate), observeAllocation) != NO_ERROR ||
                DetourTransactionCommit() != NO_ERROR) {
                std::_Exit(2);
            }
        }
        void begin(size_t bytes) {
            payloadAllocations.store(0);
            payloadBytes.store(bytes);
        }
        void end() {
            payloadBytes.store(0);
        }
    };

    class ScopedProductionLog {
      public:
        ScopedProductionLog() : m_previousState(virtualdesktop_openxr::log::logStream.rdstate()) {
            auto& stream = virtualdesktop_openxr::log::logStream;
            require(!stream.is_open(), "Layer-list fixture must not replace an already-open production log");
            wchar_t directory[MAX_PATH]{};
            const auto length = GetTempPathW(MAX_PATH, directory);
            require(length && length < MAX_PATH, "Cannot locate layer-list temporary log directory");
            wchar_t filename[MAX_PATH]{};
            require(GetTempFileNameW(directory, L"vxl", 0, filename) != 0,
                    "Cannot create unique layer-list temporary log");
            m_path = filename;
            auto rollback = MakeScopeGuard([&] {
                if (stream.is_open())
                    stream.close();
                stream.clear(m_previousState);
                std::error_code ignored;
                std::filesystem::remove(m_path, ignored);
            });
            stream.clear();
            stream.open(m_path, std::ios::out | std::ios::trunc);
            require(stream.is_open(), "Cannot open unique layer-list production log");
            rollback.Deactivate();
        }
        ~ScopedProductionLog() noexcept {
            auto& stream = virtualdesktop_openxr::log::logStream;
            stream.close();
            stream.clear(m_previousState);
            std::error_code error;
            std::filesystem::remove(m_path, error);
            if (error) {
                std::cerr << "FAIL: layer-list temporary log cleanup failed\n";
                std::_Exit(2);
            }
        }
        std::string contents() {
            auto& stream = virtualdesktop_openxr::log::logStream;
            stream.flush();
            require(stream.good(), "Layer-list production logger failed to write its capture");
            std::ifstream input(m_path);
            require(input.is_open(), "Cannot read layer-list production log capture");
            return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        }
        ScopedProductionLog(const ScopedProductionLog&) = delete;
        ScopedProductionLog& operator=(const ScopedProductionLog&) = delete;

      private:
        std::filesystem::path m_path;
        std::ios::iostate m_previousState;
    };

    ovrResult OVR_CDECL interceptedWait(ovrSession, long long frameId) {
        auto& state = *backendState;
        if (state.observePhase) {
            const auto checked = state.observePhase('W', frameId);
            if (OVR_FAILURE(checked))
                return checked;
        }
        if (state.observeWait) {
            state.observeWait(frameId);
        }
        std::unique_lock lock(state.mutex);
        ++state.waitCalls;
        state.waitedIds.push_back(frameId);
        state.changed.notify_all();
        state.changed.wait(lock, [&] { return state.releaseWait; });
        if ((state.fault == Fault::Wait || state.fault == Fault::NotInitialized) &&
            (state.faultFrameId < 0 || state.faultFrameId == frameId) &&
            (!state.recoverAfterFaults || state.faultCalls < state.recoverAfterFaults)) {
            ++state.faultCalls;
            state.changed.notify_all();
            return state.fault == Fault::Wait ? ovrError_DisplayLost : ovrError_NotInitialized;
        }
        if (state.fault == Fault::Timeout) {
            ++state.faultCalls;
            return ovrError_Timeout;
        }
        return ovrSuccess;
    }

    ovrResult OVR_CDECL interceptedBegin(ovrSession, long long frameId) {
        auto& state = *backendState;
        if (state.observePhase) {
            const auto checked = state.observePhase('B', frameId);
            if (OVR_FAILURE(checked))
                return checked;
        }
        std::lock_guard lock(state.mutex);
        ++state.beginCalls;
        state.begunIds.push_back(frameId);
        const bool failed = state.fault == Fault::Begin && (state.faultFrameId < 0 || state.faultFrameId == frameId);
        if (failed)
            ++state.faultCalls;
        state.changed.notify_all();
        return failed ? ovrError_DisplayLost : ovrSuccess;
    }

    ovrResult OVR_CDECL interceptedEnd(ovrSession,
                                       long long frameId,
                                       const ovrViewScaleDesc* scale,
                                       const ovrLayerHeader* const* layers,
                                       unsigned layerCount) {
        auto& state = *backendState;
        if (state.observePhase) {
            const auto checked = state.observePhase('E', frameId);
            if (OVR_FAILURE(checked))
                return checked;
        }
        std::unique_lock lock(state.mutex);
        ++state.enteredEnd;
        // Synchronous measurements end at the runtime/backend boundary, excluding this spy's allocations.
        if (GetCurrentThreadId() == allocationThread.load(std::memory_order_relaxed))
            payloadBytes.store(0, std::memory_order_relaxed);
        state.changed.notify_all();
        state.changed.wait(lock, [&] { return !state.gateEnd || state.releaseEnd; });
        if (state.observeLayers) {
            state.observeLayers(layers, layerCount);
        }
        SubmittedFrame frame{
            frameId, layerCount, {}, scale ? scale->HmdSpaceToWorldScaleInMeters : 0.f, scale != nullptr};
        ULONG_PTR stackLow = 0, stackHigh = 0;
        GetCurrentThreadStackLimits(&stackLow, &stackHigh);
        const auto listAddress = reinterpret_cast<ULONG_PTR>(layers);
        frame.pointerListOnStack = listAddress >= stackLow && listAddress < stackHigh &&
                                   layerCount * sizeof(*layers) <= stackHigh - listAddress;
        for (unsigned i = 0; i < layerCount; ++i) {
            // Copy at the backend boundary: the real worker owns the payload lifetime.
            if (layers && layers[i])
                frame.layers.push_back(*layers[i]);
            if (layers && layers[i] && layers[i]->Type == ovrLayerType_Quad) {
                frame.quadOrder.push_back(reinterpret_cast<const ovrLayerQuad*>(layers[i])->Viewport.Pos.x);
            }
        }
        state.frames.push_back(std::move(frame));
        const bool failed = state.fault == Fault::End && (state.faultFrameId < 0 || state.faultFrameId == frameId);
        if (failed)
            ++state.faultCalls;
        state.changed.notify_all();
        if (state.notVisibleFrame >= 0 && frameId == state.notVisibleFrame && !failed)
            return ovrSuccess_NotVisible;
        return failed ? ovrError_DisplayLost : ovrSuccess;
    }

    ovrResult OVR_CDECL interceptedStatus(ovrSession, ovrSessionStatus* status) {
        std::lock_guard lock(backendState->mutex);
        *status = {};
        status->HmdPresent = status->HmdMounted = ovrTrue;
        status->IsVisible = backendState->visible;
        status->ShouldRecenter = backendState->recenter;
        return ovrSuccess;
    }

    ovrHmdDesc OVR_CDECL interceptedHmdDesc(ovrSession) {
        ovrHmdDesc info{};
        info.DisplayRefreshRate = 90.f;
        return info;
    }

    ovrResult OVR_CDECL interceptedIndex(ovrSession, ovrTextureSwapChain, int* index) {
        *index = 0;
        return ovrSuccess;
    }

    ovrResult OVR_CDECL interceptedCreateChain(ovrSession,
                                               IUnknown*,
                                               const ovrTextureSwapChainDesc*,
                                               ovrTextureSwapChain* chain) {
        auto& state = *backendState;
        std::lock_guard lock(state.mutex);
        *chain = reinterpret_cast<ovrTextureSwapChain>(uintptr_t(0x1000 + state.createdChains.size()));
        state.createdChains.push_back(*chain);
        return ovrSuccess;
    }

    void OVR_CDECL interceptedDestroyChain(ovrSession, ovrTextureSwapChain chain) {
        auto& state = *backendState;
        std::lock_guard lock(state.mutex);
        state.destroyedChains.push_back(chain);
    }

    struct BackendHooks {
        const bool fakeSwapchains;
        explicit BackendHooks(const wchar_t* directory, BackendState& state, bool useFakeSwapchains = true)
            : fakeSwapchains(useFakeSwapchains) {
            ovrInitParams init{};
            init.Flags = ovrInit_RequestVersion;
            init.RequestedMinorVersion = OVR_MINOR_VERSION;
            auto path = std::filesystem::absolute(directory).wstring();
            if (path.back() != L'\\' && path.back() != L'/')
                path += L'\\';
            require(OVR_SUCCESS(ovr_InitializeWithPathOverride(&init, path.c_str())), "OVRNull initialization failed");
            const auto module = GetModuleHandleW(L"LibOVRRT64_1.dll");
            require(module != nullptr, "OVRNull module missing");
            originalWait = reinterpret_cast<decltype(originalWait)>(GetProcAddress(module, "ovr_WaitToBeginFrame"));
            originalBegin = reinterpret_cast<decltype(originalBegin)>(GetProcAddress(module, "ovr_BeginFrame"));
            originalEnd = reinterpret_cast<decltype(originalEnd)>(GetProcAddress(module, "ovr_EndFrame"));
            originalStatus = reinterpret_cast<decltype(originalStatus)>(GetProcAddress(module, "ovr_GetSessionStatus"));
            originalHmdDesc = reinterpret_cast<decltype(originalHmdDesc)>(GetProcAddress(module, "ovr_GetHmdDesc"));
            originalIndex = reinterpret_cast<decltype(originalIndex)>(
                GetProcAddress(module, "ovr_GetTextureSwapChainCurrentIndex"));
            originalCreateChain =
                reinterpret_cast<decltype(originalCreateChain)>(GetProcAddress(module, "ovr_CreateTextureSwapChainDX"));
            originalDestroyChain =
                reinterpret_cast<decltype(originalDestroyChain)>(GetProcAddress(module, "ovr_DestroyTextureSwapChain"));
            require(originalWait && originalBegin && originalEnd && originalStatus && originalHmdDesc &&
                        originalCreateChain && originalDestroyChain && originalIndex,
                    "OVR fixture exports missing");
            backendState = &state;
            checkDetour(DetourTransactionBegin());
            checkDetour(DetourUpdateThread(GetCurrentThread()));
            checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&originalWait), interceptedWait));
            checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&originalBegin), interceptedBegin));
            checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&originalEnd), interceptedEnd));
            checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&originalStatus), interceptedStatus));
            checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&originalHmdDesc), interceptedHmdDesc));
            if (fakeSwapchains) {
                checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&originalIndex), interceptedIndex));
                checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&originalCreateChain), interceptedCreateChain));
                checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&originalDestroyChain), interceptedDestroyChain));
            }
            checkDetour(DetourTransactionCommit());
        }

        ~BackendHooks() {
            // Every worker is joined before these exports are restored.
            if (DetourTransactionBegin() != NO_ERROR || DetourUpdateThread(GetCurrentThread()) != NO_ERROR ||
                DetourDetach(reinterpret_cast<PVOID*>(&originalWait), interceptedWait) != NO_ERROR ||
                DetourDetach(reinterpret_cast<PVOID*>(&originalBegin), interceptedBegin) != NO_ERROR ||
                DetourDetach(reinterpret_cast<PVOID*>(&originalEnd), interceptedEnd) != NO_ERROR ||
                DetourDetach(reinterpret_cast<PVOID*>(&originalStatus), interceptedStatus) != NO_ERROR ||
                DetourDetach(reinterpret_cast<PVOID*>(&originalHmdDesc), interceptedHmdDesc) != NO_ERROR ||
                (fakeSwapchains &&
                 (DetourDetach(reinterpret_cast<PVOID*>(&originalIndex), interceptedIndex) != NO_ERROR ||
                  DetourDetach(reinterpret_cast<PVOID*>(&originalCreateChain), interceptedCreateChain) != NO_ERROR ||
                  DetourDetach(reinterpret_cast<PVOID*>(&originalDestroyChain), interceptedDestroyChain) !=
                      NO_ERROR)) ||
                DetourTransactionCommit() != NO_ERROR) {
                std::cerr << "FAIL: OVR export detour cleanup failed\n";
                std::_Exit(2);
            }
            backendState = nullptr;
        }
    };

    XrFrameEndInfo emptyFrame() {
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.displayTime = 1;
        info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        return info;
    }
} // namespace

namespace virtualdesktop_openxr {
    struct RuntimeInputRegression {
        static void seed(OpenXrRuntime& runtime) {
            runtime.stopRegistryWatcher();
            runtime.m_sessionCreated = true;
            runtime.m_sessionBegun = true;
            runtime.m_sessionState = XR_SESSION_STATE_SYNCHRONIZED;
            runtime.m_isHeadless = true;
            runtime.m_useAsyncSubmission = true;
            runtime.m_needStartAsyncSubmissionThread = false;
            runtime.m_terminateAsyncThread = false;
            runtime.m_frameWaited = runtime.m_frameBegun = 1;
            runtime.m_frameCompleted = 0;
            runtime.m_renderTimerApp.start();
            // No OVR session, swapchain, graphics binding, or device is created.
        }

        static void start(OpenXrRuntime& runtime) {
            runtime.m_asyncSubmissionThread = std::thread([&] { runtime.asyncSubmissionThread(); });
        }

        static void stop(OpenXrRuntime& runtime, BackendState& state, std::thread* producer = nullptr) {
            state.release();
            {
                std::lock_guard lock(runtime.m_asyncSubmissionMutex);
                runtime.m_terminateAsyncThread = true;
                runtime.m_asyncSubmissionCondVar.notify_all();
            }
            if (producer && producer->joinable())
                producer->join();
            runtime.cleanupSessionResources();
        }

        static void verifyDisabledFrame(const SubmittedFrame& frame, long long expectedFrameId = 0) {
            require(frame.id == expectedFrameId, "submitted backend frame has the wrong ID");
            require(frame.layerCount == 1 && frame.layers.size() == 1 &&
                        frame.layers[0].Type == ovrLayerType_Disabled && frame.layers[0].Flags == 0 &&
                        frame.worldScale == 1.f,
                    "zero-layer xrEndFrame must submit exactly one disabled layer with world scale 1");
        }

        static void layerLists(const wchar_t* backendDirectory, bool async, bool storage = false) {
            OpenXrRuntime runtime;
            BackendState state;
            BackendHooks hooks(backendDirectory, state);
            seed(runtime);
            runtime.m_isHeadless = false;
            runtime.m_useOculusRuntime = true;
            runtime.m_useMirrorWindow = false;
            runtime.m_useAsyncSubmission = async;
            // Declared before the worker cleanup guard: even an assertion failure joins before log teardown.
            ScopedProductionLog logCapture;
            std::unique_ptr<PayloadAllocationObserver> allocationObserver;
            if (storage)
                allocationObserver = std::make_unique<PayloadAllocationObserver>();
            log::ErrorLog("layer-list error-log capture control\n");
            OpenXrRuntime::Space space{};
            space.referenceType = XR_REFERENCE_SPACE_TYPE_VIEW;
            space.poseInSpace = xr::math::Pose::Identity();
            const auto spaceHandle = reinterpret_cast<XrSpace>(&space);
            runtime.m_spaces.insert(spaceHandle);
            OpenXrRuntime::Swapchain chain{};
            chain.xrDesc.width = chain.xrDesc.height = 64;
            chain.xrDesc.arraySize = chain.xrDesc.faceCount = chain.xrDesc.mipCount = chain.xrDesc.sampleCount = 1;
            chain.ovrDesc.Width = chain.ovrDesc.Height = 64;
            chain.ovrSwapchainLength = 1;
            chain.appSwapchain.ovrSwapchain = reinterpret_cast<ovrTextureSwapChain>(uintptr_t(0x5000));
            chain.appSwapchain.images.resize(1); // No pixels are accessed by this clean metadata-only chain.
            // This fake backend handle represents an already committed clean
            // image. A first real Commit would require an actual GPU chain.
            chain.appSwapchain.hasCommittedImage = true;
            chain.appSwapchain.lastCommittedIndex = 0;
            chain.lastReleasedIndex = 0;
            const auto chainHandle = reinterpret_cast<XrSwapchain>(&chain);
            runtime.m_swapchains.insert(chainHandle);
            auto cleanup = MakeScopeGuard([&] {
                runtime.m_spaces.erase(spaceHandle);
                runtime.m_swapchains.erase(chainHandle);
                stop(runtime, state);
            });
            if (async)
                start(runtime);
            state.release();
            unsigned failures = 0;
            unsigned submitted = 0;
            const std::vector<unsigned> counts = storage
                                                     ? std::vector<unsigned>{16, 16, 16, 16, 0, 1, 4, 16, 1, 0, 16, 4}
                                                     : std::vector<unsigned>{0, 1, 4, unsigned(ovrMaxLayerCount)};
            for (unsigned count : counts) {
                if (async)
                    runtime.waitForAsyncSubmissionIdle();
                log::Log("layer-list case count=%u\n", count);
                runtime.m_frameWaited = runtime.m_frameBegun = submitted + 1;
                runtime.m_renderTimerApp.start();
                std::vector<XrCompositionLayerQuad> quads(count, {XR_TYPE_COMPOSITION_LAYER_QUAD});
                std::vector<const XrCompositionLayerBaseHeader*> layers;
                for (unsigned i = 0; i < count; ++i) {
                    auto& quad = quads[i];
                    quad.space = spaceHandle;
                    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    quad.subImage = {chainHandle, {{int(i), 0}, {1, 1}}, 0};
                    quad.pose = xr::math::Pose::Identity();
                    quad.size = {1.f, 1.f};
                    layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad));
                }
                auto info = emptyFrame();
                info.layerCount = count;
                info.layers = layers.data();
                if (storage && submitted >= 3)
                    allocationObserver->begin((count + 1) * sizeof(ovrLayer_Union));
                require(runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &info) == XR_SUCCESS,
                        "layer-list frame failed");
                if (storage && submitted >= 3) {
                    allocationObserver->end();
                    const auto observed = payloadAllocations.load();
                    std::cout << "storage async=" << async << " count=" << count << " payloadAllocations=" << observed
                              << '\n';
                    require(observed == 0, "Warmed frame-layer storage still allocates");
                }
                ++submitted;
                require(state.waitFor([&] { return state.frames.size() == submitted; }),
                        "layer-list frame not submitted");
                std::lock_guard lock(state.mutex);
                const auto& frame = state.frames.back();
                require(frame.id == submitted - 1 && frame.layerCount == (count ? count : 1),
                        "layer-list changed submitted frame ID/count");
                if (!count)
                    verifyDisabledFrame(frame, submitted - 1);
                else {
                    require(frame.quadOrder.size() == count, "layer-list lost quad payloads");
                    for (unsigned i = 0; i < count; ++i) {
                        require(frame.quadOrder[i] == int(i) && frame.layers[i].Type == ovrLayerType_Quad,
                                "layer-list reordered payloads");
                    }
                }
                std::cout << "layer-list async=" << async << " count=" << count
                          << " onStack=" << frame.pointerListOnStack << '\n';
                if (!frame.pointerListOnStack)
                    ++failures;
            }
            runtime.m_frameWaited = runtime.m_frameBegun = submitted + 1;
            if (storage) {
                XrCompositionLayerQuad validQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
                validQuad.space = spaceHandle;
                validQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                validQuad.subImage = {chainHandle, {{0, 0}, {1, 1}}, 0};
                validQuad.pose = xr::math::Pose::Identity();
                validQuad.size = {1.f, 1.f};
                const XrCompositionLayerBaseHeader* invalid[] = {
                    reinterpret_cast<const XrCompositionLayerBaseHeader*>(&validQuad), nullptr};
                auto invalidInfo = emptyFrame();
                invalidInfo.layerCount = 2;
                invalidInfo.layers = invalid;
                require(runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &invalidInfo) == XR_ERROR_LAYER_INVALID,
                        "Invalid layer was accepted");
                auto validInfo = emptyFrame();
                require(runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &validInfo) == XR_SUCCESS,
                        "Valid retry after partial layer construction failed");
                ++submitted;
                require(state.waitFor([&] { return state.frames.size() == submitted; }),
                        "Valid retry was not submitted");
                std::lock_guard lock(state.mutex);
                verifyDisabledFrame(state.frames.back(), submitted - 1);
            }
            runtime.m_frameWaited = runtime.m_frameBegun = submitted + 1;
            auto overLimit = emptyFrame();
            overLimit.layerCount = ovrMaxLayerCount + 1; // Must reject before reading any layer pointer.
            require(runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &overLimit) == XR_ERROR_LAYER_LIMIT_EXCEEDED,
                    "over-limit submission was accepted");
            runtime.m_spaces.erase(spaceHandle);
            runtime.m_swapchains.erase(chainHandle);
            stop(runtime, state);
            cleanup.Deactivate();
            // Read only after the worker has stopped, so no logger writer races with capture teardown/readback.
            const auto capturedLog = logCapture.contents();
            std::cout << "production layer-list log capture begins\n"
                      << capturedLog << "production layer-list log capture ends\n";
            require(capturedLog.find("layer-list error-log capture control") != std::string::npos,
                    "Production ErrorLog capture positive control was not observed");
            unsigned falseLimitDiagnostics = 0;
            for (unsigned count : {0u, 1u, 4u, unsigned(ovrMaxLayerCount)}) {
                const auto marker = "layer-list case count=" + std::to_string(count) + '\n';
                const auto begin = capturedLog.find(marker);
                require(begin != std::string::npos, "Accepted layer-list case was not captured by production logger");
                const auto end = capturedLog.find("layer-list case count=", begin + marker.size());
                const auto diagnostic = capturedLog.find("Too many layers in this frame", begin + marker.size());
                const bool falseLimit =
                    diagnostic != std::string::npos && (end == std::string::npos || diagnostic < end);
                std::cout << "layer-list async=" << async << " acceptedCount=" << count
                          << " falseLimitDiagnostic=" << falseLimit << '\n';
                if (falseLimit) {
                    ++falseLimitDiagnostics;
                    std::cerr << "FAIL: valid " << count << "-layer submission emitted Too many layers\n";
                }
            }
            require(!failures, "submission pointer lists must use bounded stack storage");
            require(!falseLimitDiagnostics, "Valid layer counts must not consume the production error-log budget");
            std::cout << "PASS: bounded stack layer pointers preserve dummy/order/count/limit in "
                      << (async ? "async" : "sync") << " submission\n";
        }

        static void startup(const wchar_t* backendDirectory) {
            OpenXrRuntime runtime;
            BackendState state;
            BackendHooks hooks(backendDirectory, state);
            seed(runtime);
            std::thread producer;
            std::mutex producerMutex;
            std::condition_variable producerChanged;
            bool producerDone = false;
            XrResult producerResult = XR_ERROR_RUNTIME_FAILURE;
            std::exception_ptr producerError;
            const auto info = emptyFrame();
            auto cleanup = MakeScopeGuard([&] { stop(runtime, state, &producer); });
            start(runtime);
            require(state.waitFor([&] { return state.waitCalls == 1; }), "worker did not reach its first backend Wait");
            producer = std::thread([&] {
                try {
                    producerResult = runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &info);
                } catch (...) {
                    producerError = std::current_exception();
                }
                {
                    std::lock_guard lock(producerMutex);
                    producerDone = true;
                    producerChanged.notify_all();
                }
            });

            // Observe entry into the real frame critical section, rather than just thread startup.
            bool producerEntered = false;
            const auto entryDeadline = std::chrono::steady_clock::now() + 2000ms;
            while (std::chrono::steady_clock::now() < entryDeadline) {
                {
                    std::lock_guard lock(producerMutex);
                    if (producerDone) {
                        producerEntered = true;
                        break;
                    }
                }
                {
                    std::unique_lock probe(runtime.m_swapchainsMutex, std::try_to_lock);
                    if (!probe.owns_lock()) {
                        producerEntered = true;
                        break;
                    }
                }
                std::this_thread::sleep_for(1ms);
            }
            require(producerEntered, "producer did not enter xrEndFrame before the first backend Begin");
            bool returnedBeforeBegin;
            {
                std::unique_lock lock(producerMutex);
                // The backend cannot Begin while Wait is gated. This is a negative ordering assertion.
                returnedBeforeBegin = producerChanged.wait_for(lock, 150ms, [&] { return producerDone; });
            }
            if (returnedBeforeBegin)
                std::cerr << "FAIL: xrEndFrame returned before the worker's first backend Begin\n";
            state.release();
            bool producerFinished;
            {
                std::unique_lock lock(producerMutex);
                producerFinished = producerChanged.wait_for(lock, 2000ms, [&] { return producerDone; });
            }
            const bool submitted = state.waitFor([&] { return !state.frames.empty(); });
            if (!submitted)
                std::cerr << "FAIL: first queued disabled payload was discarded; backend End calls=0\n";
            bool secondSubmitted = false;
            bool shutdownFrameBegun = false;
            if (!returnedBeforeBegin && producerFinished && !producerError && producerResult == XR_SUCCESS &&
                submitted) {
                producer.join();
                runtime.waitForAsyncSubmissionIdle();
                {
                    std::lock_guard lock(runtime.m_frameMutex);
                    runtime.m_frameWaited = runtime.m_frameBegun = 2;
                    runtime.m_renderTimerApp.start();
                }
                auto secondInfo = emptyFrame();
                secondInfo.displayTime = 2;
                require(runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &secondInfo) == XR_SUCCESS,
                        "second zero-layer xrEndFrame failed");
                secondSubmitted = state.waitFor([&] { return state.frames.size() == 2; });
                // Stop with an open backend cycle and no third application packet.
                shutdownFrameBegun = secondSubmitted && state.waitFor([&] { return state.begunIds.size() >= 3; });
            }
            // Always stop and join before assertions can unwind the runtime or the producer.
            stop(runtime, state, &producer);
            cleanup.Deactivate();
            require(producerFinished, "xrEndFrame did not finish after backend Wait was released");
            if (producerError)
                std::rethrow_exception(producerError);
            require(producerResult == XR_SUCCESS, "zero-layer xrEndFrame failed");
            require(!returnedBeforeBegin && submitted, "first frame readiness/payload ordering failed");
            require(secondSubmitted, "second queued disabled payload did not reach the backend");
            require(shutdownFrameBegun, "worker did not begin the shutdown frame");
            {
                std::lock_guard lock(state.mutex);
                const std::vector<long long> expectedIds{0, 1, 2};
                require(state.waitedIds == expectedIds && state.begunIds == expectedIds && state.frames.size() == 3,
                        "two published frames and the open shutdown frame must each complete once");
                verifyDisabledFrame(state.frames.front());
                verifyDisabledFrame(state.frames[1], 1);
                const auto& shutdown = state.frames[2];
                require(shutdown.id == 2 && shutdown.layerCount == 1 && shutdown.layers.size() == 1 &&
                            shutdown.layers[0].Type == ovrLayerType_Disabled && shutdown.layers[0].Flags == 0 &&
                            !shutdown.hasViewScale,
                        "shutdown must close frame 2 with one disabled layer and no view scale");
            }
            std::cout << "PASS: first xrEndFrame waits for backend Begin; frames 0 and 1 submit and shutdown closes "
                         "frame 2\n";
        }

        static void workerError(const wchar_t* backendDirectory, Fault fault) {
            OpenXrRuntime runtime;
            BackendState state;
            state.fault = fault;
            BackendHooks hooks(backendDirectory, state);
            seed(runtime);
            auto cleanup = MakeScopeGuard([&] { stop(runtime, state); });
            start(runtime);
            require(state.waitFor([&] { return state.waitCalls == 1; }), "worker did not reach its first backend Wait");
            state.release();
            if (fault == Fault::End) {
                require(state.waitFor([&] { return state.beginCalls == 1; }),
                        "worker did not Begin before End error injection");
                runtime.waitForAsyncSubmissionIdle();
                const auto info = emptyFrame();
                require(runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &info) == XR_SUCCESS,
                        "could not queue the frame for backend End error injection");
            }
            require(state.waitFor([&] { return state.faultCalls == 1; }), "backend failure was not injected");
            std::cout << "INFO: injected ovrError_DisplayLost; checking caller error propagation\n" << std::flush;
            bool propagated = false;
            try {
                runtime.waitForAsyncSubmissionIdle();
            } catch (const std::exception&) {
                propagated = true;
            }
            // A caught worker failure must also remain safe to join during actual session cleanup.
            stop(runtime, state);
            cleanup.Deactivate();
            require(propagated, "worker backend failure must propagate to the waiting caller");
            require(!runtime.m_asyncSubmissionThread.joinable() && runtime.m_needStartAsyncSubmissionThread,
                    "session cleanup did not join the failed worker");
            if (fault == Fault::End) {
                std::lock_guard lock(state.mutex);
                require(state.frames.size() == 1, "End failure must have exactly one submitted frame");
                verifyDisabledFrame(state.frames.front());
            }
            std::cout << "PASS: backend failure reaches the caller and actual session cleanup joins the worker\n";
        }

        static void shutdownNotInitialized(const wchar_t* backendDirectory) {
            OpenXrRuntime runtime;
            BackendState state;
            state.fault = Fault::NotInitialized;
            BackendHooks hooks(backendDirectory, state);
            seed(runtime);
            auto cleanup = MakeScopeGuard([&] { stop(runtime, state); });
            start(runtime);
            state.release();
            require(state.waitFor([&] { return state.faultCalls >= 2; }),
                    "persistent NotInitialized retry was not reached");
            std::cout << "INFO: persistent ovrError_NotInitialized; invoking actual cleanupSessionResources\n"
                      << std::flush;
            // Run each mode in its own process with an external timeout: the baseline never returns from this join.
            runtime.cleanupSessionResources();
            cleanup.Deactivate();
            require(!runtime.m_asyncSubmissionThread.joinable() && runtime.m_needStartAsyncSubmissionThread &&
                        !runtime.m_sessionCreated,
                    "cleanup must join a worker retrying NotInitialized and clear session state");
            std::cout << "PASS: actual session cleanup interrupts persistent NotInitialized retry\n";
        }

        static void controlDuringWait(const wchar_t* backendDirectory) {
            OpenXrRuntime runtime;
            BackendState state;
            state.fault = Fault::NotInitialized;
            BackendHooks hooks(backendDirectory, state);
            seed(runtime);
            runtime.m_instanceCreated = true;
            runtime.m_sessionState = XR_SESSION_STATE_FOCUSED;
            std::thread producer, poll, requestExit;
            std::mutex controlMutex;
            std::condition_variable controlChanged;
            bool producerDone = false;
            bool pollStarted = false, pollDone = false;
            bool exitStarted = false, exitDone = false;
            XrResult pollResult = XR_ERROR_RUNTIME_FAILURE;
            XrResult exitResult = XR_ERROR_RUNTIME_FAILURE;
            std::exception_ptr pollError, exitError;
            const auto info = emptyFrame();
            const auto finish = [&] {
                state.release();
                {
                    // Termination must not need the frame mutex held by the waiting producer.
                    std::lock_guard lock(runtime.m_asyncSubmissionMutex);
                    runtime.m_terminateAsyncThread = true;
                    runtime.m_asyncSubmissionCondVar.notify_all();
                }
                if (producer.joinable())
                    producer.join();
                if (poll.joinable())
                    poll.join();
                if (requestExit.joinable())
                    requestExit.join();
                runtime.cleanupSessionResources();
            };
            auto cleanup = MakeScopeGuard([&] { finish(); });
            start(runtime);
            state.release();
            require(state.waitFor([&] { return state.faultCalls >= 2; }),
                    "persistent NotInitialized wait was not reached");
            producer = std::thread([&] {
                try {
                    runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &info);
                } catch (const std::exception&) { /* Expected when fixture cleanup stops its worker. */
                }
                {
                    std::lock_guard lock(controlMutex);
                    producerDone = true;
                    controlChanged.notify_all();
                }
            });
            bool producerEntered = false;
            const auto entryDeadline = std::chrono::steady_clock::now() + 2000ms;
            while (std::chrono::steady_clock::now() < entryDeadline) {
                {
                    std::unique_lock probe(runtime.m_swapchainsMutex, std::try_to_lock);
                    if (!probe.owns_lock()) {
                        producerEntered = true;
                        break;
                    }
                }
                std::this_thread::sleep_for(1ms);
            }
            require(producerEntered, "producer did not enter the real xrEndFrame critical section");
            {
                std::lock_guard lock(controlMutex);
                require(!producerDone, "xrEndFrame unexpectedly completed during persistent NotInitialized");
            }
            poll = std::thread([&] {
                {
                    std::lock_guard lock(controlMutex);
                    pollStarted = true;
                    controlChanged.notify_all();
                }
                XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
                try {
                    pollResult = runtime.xrPollEvent(reinterpret_cast<XrInstance>(1), &event);
                } catch (...) {
                    pollError = std::current_exception();
                }
                {
                    std::lock_guard lock(controlMutex);
                    pollDone = true;
                    controlChanged.notify_all();
                }
            });
            requestExit = std::thread([&] {
                {
                    std::lock_guard lock(controlMutex);
                    exitStarted = true;
                    controlChanged.notify_all();
                }
                try {
                    exitResult = runtime.xrRequestExitSession(reinterpret_cast<XrSession>(1));
                } catch (...) {
                    exitError = std::current_exception();
                }
                {
                    std::lock_guard lock(controlMutex);
                    exitDone = true;
                    controlChanged.notify_all();
                }
            });
            bool pollResponsive, exitResponsive;
            {
                std::unique_lock lock(controlMutex);
                require(controlChanged.wait_for(lock, 2000ms, [&] { return pollStarted && exitStarted; }),
                        "control threads did not start");
                controlChanged.wait_for(lock, 250ms, [&] { return pollDone && exitDone; });
                pollResponsive = pollDone;
                exitResponsive = exitDone;
            }
            if (!pollResponsive)
                std::cerr << "FAIL: xrPollEvent blocked for 250ms while xrEndFrame waited for the backend\n";
            if (!exitResponsive)
                std::cerr << "FAIL: xrRequestExitSession blocked for 250ms while xrEndFrame waited for the backend\n";
            finish();
            cleanup.Deactivate();
            require(pollResponsive && exitResponsive,
                    "session control calls must remain responsive during async frame wait");
            if (pollError)
                std::rethrow_exception(pollError);
            if (exitError)
                std::rethrow_exception(exitError);
            require(pollResult == XR_EVENT_UNAVAILABLE || pollResult == XR_SUCCESS,
                    "live-session event polling failed");
            require(exitResult == XR_SUCCESS, "live-session exit request failed");
            std::cout << "PASS: event polling and exit request finish during persistent async backend wait\n";
        }

        static void gatedEnd(const wchar_t* backendDirectory) {
            OpenXrRuntime runtime;
            BackendState state;
            state.gateEnd = true;
            BackendHooks hooks(backendDirectory, state);
            seed(runtime);
            runtime.m_isHeadless = false;
            runtime.m_useOculusRuntime = true;
            runtime.m_useMirrorWindow = false;
            OpenXrRuntime::Space space{};
            space.referenceType = XR_REFERENCE_SPACE_TYPE_VIEW;
            space.poseInSpace = xr::math::Pose::Identity();
            const auto spaceHandle = reinterpret_cast<XrSpace>(&space);
            runtime.m_spaces.insert(spaceHandle);
            OpenXrRuntime::Swapchain chain{};
            chain.xrDesc.width = chain.xrDesc.height = 64;
            chain.xrDesc.arraySize = chain.xrDesc.faceCount = chain.xrDesc.mipCount = chain.xrDesc.sampleCount = 1;
            chain.ovrDesc.Width = chain.ovrDesc.Height = 64;
            chain.ovrSwapchainLength = 1;
            chain.appSwapchain.ovrSwapchain = reinterpret_cast<ovrTextureSwapChain>(uintptr_t(0x5000));
            chain.appSwapchain.images.resize(1);
            // Match the already committed metadata-only chain in layerLists.
            chain.appSwapchain.hasCommittedImage = true;
            chain.appSwapchain.lastCommittedIndex = 0;
            chain.lastReleasedIndex = 0;
            const auto chainHandle = reinterpret_cast<XrSwapchain>(&chain);
            runtime.m_swapchains.insert(chainHandle);
            std::thread producer;
            std::atomic<bool> producerDone{false};
            std::exception_ptr error;
            auto cleanup = MakeScopeGuard([&] {
                state.release();
                if (producer.joinable())
                    producer.join();
                runtime.m_spaces.erase(spaceHandle);
                runtime.m_swapchains.erase(chainHandle);
                stop(runtime, state);
            });
            start(runtime);
            {
                std::lock_guard lock(state.mutex);
                state.releaseWait = true;
                state.changed.notify_all();
            }
            std::array<XrCompositionLayerQuad, 2> quads{};
            std::array<const XrCompositionLayerBaseHeader*, 2> layers{};
            for (unsigned i = 0; i < quads.size(); ++i) {
                quads[i].type = XR_TYPE_COMPOSITION_LAYER_QUAD;
                quads[i].space = spaceHandle;
                quads[i].eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quads[i].subImage = {chainHandle, {{i ? 23 : 11, 0}, {1, 1}}, 0};
                quads[i].pose = xr::math::Pose::Identity();
                quads[i].size = {1.f, 1.f};
                layers[i] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads[i]);
            }
            auto info = emptyFrame();
            info.layerCount = 1;
            info.layers = layers.data();
            require(runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &info) == XR_SUCCESS, "First gated End failed");
            require(state.waitFor([&] { return state.enteredEnd == 1; }), "Worker did not enter gated backend End");
            runtime.m_frameWaited = runtime.m_frameBegun = 2;
            info.layers = layers.data() + 1;
            producer = std::thread([&] {
                try {
                    require(runtime.xrEndFrame(reinterpret_cast<XrSession>(1), &info) == XR_SUCCESS,
                            "Second gated End failed");
                } catch (...) {
                    error = std::current_exception();
                }
                producerDone.store(true);
            });
            bool entered = false;
            for (unsigned attempt = 0; attempt < 2000; ++attempt) {
                if (!runtime.m_swapchainsMutex.try_lock()) {
                    entered = true;
                    break;
                }
                runtime.m_swapchainsMutex.unlock();
                std::this_thread::sleep_for(1ms);
            }
            require(entered && !producerDone.load(), "Second producer did not block inside xrEndFrame");
            {
                std::lock_guard lock(runtime.m_asyncSubmissionMutex);
                require(!runtime.m_asyncSubmissionReady && runtime.m_asyncNextFrameId == 1 &&
                            runtime.m_layersForAsyncSubmission.size() == 1 &&
                            runtime.m_layersForAsyncSubmission[0].Quad.Viewport.Pos.x == 11,
                        "Second producer overwrote the in-flight mailbox");
            }
            state.release();
            producer.join();
            if (error)
                std::rethrow_exception(error);
            require(state.waitFor([&] { return state.frames.size() == 2; }), "Gated frames did not reach backend");
            {
                std::lock_guard lock(state.mutex);
                require(state.frames[0].id == 0 && state.frames[1].id == 1 &&
                            state.frames[0].quadOrder == std::vector<int>{11} &&
                            state.frames[1].quadOrder == std::vector<int>{23},
                        "In-flight payload or consecutive IDs were corrupted");
            }
            std::cout
                << "PASS: gated backend End retains first payload and blocks second producer until ownership returns\n";
        }

        static void waitRetry(const wchar_t* backendDirectory) {
            OpenXrRuntime runtime;
            BackendState state;
            state.fault = Fault::Wait;
            BackendHooks hooks(backendDirectory, state);
            seed(runtime);
            runtime.m_useAsyncSubmission = false;
            runtime.m_frameWaited = runtime.m_frameBegun = 0;
            runtime.m_frameTimerApp.start();
            auto cleanup = MakeScopeGuard([&] { runtime.cleanupSessionResources(); });
            state.release();
            unsigned failedWaits = 0;
            for (unsigned attempt = 0; attempt < 2; ++attempt) {
                XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
                XrFrameState frameState{XR_TYPE_FRAME_STATE};
                try {
                    runtime.xrWaitFrame(reinterpret_cast<XrSession>(1), &waitInfo, &frameState);
                } catch (const std::exception&) {
                    ++failedWaits;
                }
            }
            runtime.cleanupSessionResources();
            cleanup.Deactivate();
            require(failedWaits == 2 && state.faultCalls == 2,
                    "both first-frame backend Wait failures must reach the caller");
            if (state.createdChains.size() != 1 || state.destroyedChains.size() != 1) {
                std::cerr << "FAIL: retrying failed first-frame wait created=" << state.createdChains.size()
                          << " destroyed=" << state.destroyedChains.size() << " expected one of each\n";
            }
            require(state.createdChains.size() == 1 && state.destroyedChains.size() == 1 &&
                        state.createdChains.front() == state.destroyedChains.front(),
                    "first-frame wait retry must retain and destroy its original dummy swapchain exactly once");
            std::cout << "PASS: failed first-frame waits reuse one dummy swapchain and cleanup destroys it once\n";
        }
    };
} // namespace virtualdesktop_openxr

int wmain(int argc, wchar_t** argv) {
    // Fault modes run as child processes: the caller detects a crash and bounds a stuck cleanup join.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    try {
        require(argc == 3,
                "usage: nonnr_async_regression "
                "startup/error-wait/error-begin/error-end/shutdown-not-initialized/control-during-wait/wait-retry "
                "OVRNull-directory");
        const std::wstring mode = argv[1];
        using virtualdesktop_openxr::RuntimeInputRegression;
        if (mode == L"layers-sync" || mode == L"layers-async")
            RuntimeInputRegression::layerLists(argv[2], mode == L"layers-async");
        else if (mode == L"storage-sync" || mode == L"storage-async")
            RuntimeInputRegression::layerLists(argv[2], mode == L"storage-async", true);
        else if (mode == L"gated-end")
            RuntimeInputRegression::gatedEnd(argv[2]);
        else if (mode == L"startup")
            RuntimeInputRegression::startup(argv[2]);
        else if (mode == L"error-wait")
            RuntimeInputRegression::workerError(argv[2], Fault::Wait);
        else if (mode == L"error-begin")
            RuntimeInputRegression::workerError(argv[2], Fault::Begin);
        else if (mode == L"error-end")
            RuntimeInputRegression::workerError(argv[2], Fault::End);
        else if (mode == L"shutdown-not-initialized")
            RuntimeInputRegression::shutdownNotInitialized(argv[2]);
        else if (mode == L"control-during-wait")
            RuntimeInputRegression::controlDuringWait(argv[2]);
        else if (mode == L"wait-retry")
            RuntimeInputRegression::waitRetry(argv[2]);
        else
            throw std::runtime_error("Unknown async regression mode");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
