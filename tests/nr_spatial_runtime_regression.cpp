// Public runtime integration with a private source-built NGX facade. The facade owns
// real feature handles; this observer supplies an identity copy, not vendor inference.
// Breaks caught: ignored processing setting, crop instead of whole-eye reduction,
// wrong-eye dimensions/depth, stale feature capacity after shrink, and scaled output.
#define VDXR_NR_TEST_ENTRYPOINT retainedInputMain
#include "nr_input_toggle_regression.cpp"
#undef VDXR_NR_TEST_ENTRYPOINT
#include <fstream>
#include <set>

namespace virtualdesktop_openxr::log {
    extern std::ofstream logStream;
}

namespace {
#ifdef VDXR_NR_SPATIAL_CANDIDATE
    // Actual queue/consumer failure boundaries. A real queue gate keeps submitted
    // spatial work pending until teardown or retry enters its native completion drain.
    struct SpatialSubmissionFailure {
        using Boundary = virtualdesktop_openxr::RuntimeInputRegression::SpatialSubmissionBoundary;
        using Execute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
        using Signal = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
        using Wait = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext4*, ID3D11Fence*, UINT64);
        using Event = HRESULT(STDMETHODCALLTYPE*)(ID3D12Fence*, UINT64, HANDLE);
        using Copy = void(STDMETHODCALLTYPE*)(
            ID3D11DeviceContext4*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
        struct Retired {
            std::atomic<unsigned> resources{}, lists{};
        };
        struct Lifetime final : IUnknown {
            std::atomic<ULONG> references{1};
            std::shared_ptr<Retired> retired;
            bool list;
            Lifetime(std::shared_ptr<Retired> value, bool isList) : retired(std::move(value)), list(isList) {
            }
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
                if (!out)
                    return E_POINTER;
                *out = nullptr;
                if (iid != __uuidof(IUnknown))
                    return E_NOINTERFACE;
                *out = this;
                AddRef();
                return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override {
                return ++references;
            }
            ULONG STDMETHODCALLTYPE Release() override {
                const auto count = --references;
                if (!count) {
                    if (list)
                        ++retired->lists;
                    else
                        ++retired->resources;
                    delete this;
                }
                return count;
            }
        };
        inline static SpatialSubmissionFailure* active{};
        inline static const GUID lifetimeId{
            0xe771a2c3, 0x6641, 0x4cea, {0x83, 0x45, 0xb9, 0x62, 0x71, 0x08, 0x58, 0x24}};
        Boundary target{};
        Execute originalExecute{};
        Signal originalSignal{};
        Wait originalWait{};
        Event originalEvent{};
        Copy originalCopy{};
        ComPtr<ID3D12Fence> gate;
        ComPtr<ID3D12Fence> retryBoundary;
        std::shared_ptr<Retired> retired = std::make_shared<Retired>();
        std::set<ID3D12Object*> watchedResources, watchedLists;
        std::thread releaseThread;
        std::atomic<bool> injected{}, enteredDrain{}, recoveryExpected{}, gateReleased{}, timedOut{}, retainedAtDrain{};
        bool signalFailure{}, native{}, retry{}, retryStarted{}, retryCopied{}, installed{}, retainedAtFailure{},
            cleanupSucceeded{};
        unsigned executions{}, acceptedSignals{}, consumerWaits{}, failures{};
        UINT64 lastAcceptedSignal{}, rejectedSignal{};
        SpatialSubmissionFailure(bool failSignal, bool nativeRoute, bool retryFrame)
            : signalFailure(failSignal), native(nativeRoute), retry(retryFrame) {
        }
        void check(bool condition, const char* message) {
            if (!condition) {
                ++failures;
                std::cerr << "ASSERTION FAILED: native submission " << message << '\n';
            }
        }
        static void STDMETHODCALLTYPE execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
            auto& self = *active;
            if (queue == self.target.queue)
                ++self.executions;
            self.originalExecute(queue, count, lists);
            if (queue == self.target.queue && self.retry && self.executions == 1)
                self.check(SUCCEEDED(self.originalSignal(queue, self.retryBoundary.Get(), 1)),
                           "must record a private test completion marker after the first Execute");
        }
        static HRESULT STDMETHODCALLTYPE signal(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) {
            auto& self = *active;
            if (queue == self.target.queue && fence == self.target.completion) {
                if (self.signalFailure && !self.injected.exchange(true)) {
                    self.check(self.executions == 1 && self.consumerWaits == 0,
                               "Signal failure must follow actual Execute without publishing a consumer wait");
                    self.rejectedSignal = value;
                    return E_FAIL;
                }
                const auto result = self.originalSignal(queue, fence, value);
                if (SUCCEEDED(result)) {
                    ++self.acceptedSignals;
                    self.lastAcceptedSignal = value;
                }
                return result;
            }
            return self.originalSignal(queue, fence, value);
        }
        static HRESULT STDMETHODCALLTYPE wait(ID3D11DeviceContext4* context, ID3D11Fence* fence, UINT64 value) {
            auto& self = *active;
            if (context == self.target.consumer && fence == self.target.consumerFence) {
                ++self.consumerWaits;
                if (!self.signalFailure && !self.injected.exchange(true)) {
                    self.check(self.executions == 1 && self.acceptedSignals == 1 && value == self.lastAcceptedSignal,
                               "consumer Wait failure must follow positive native submission registration");
                    return E_FAIL;
                }
            }
            return self.originalWait(context, fence, value);
        }
        static HRESULT STDMETHODCALLTYPE event(ID3D12Fence* fence, UINT64 value, HANDLE handle) {
            auto& self = *active;
            if (fence == self.target.completion && self.injected && self.recoveryExpected)
                self.enteredDrain = true;
            return self.originalEvent(fence, value, handle);
        }
        static void STDMETHODCALLTYPE copy(ID3D11DeviceContext4* context,
                                           ID3D11Resource* destination,
                                           UINT dstSubresource,
                                           UINT x,
                                           UINT y,
                                           UINT z,
                                           ID3D11Resource* source,
                                           UINT srcSubresource,
                                           const D3D11_BOX* box) {
            auto& self = *active;
            if (context == self.target.consumer && self.retryStarted && !self.retryCopied) {
                self.retryCopied = true;
                const bool safe = self.enteredDrain && self.retryBoundary->GetCompletedValue() == 1;
                self.check(safe, "retry attempted a source resolve before draining the rejected NR handoff");
                // A failing control must not write an in-use resource. It can
                // still finish readback and teardown after its gated NR work.
                if (!safe) {
                    context->Flush();
                    wil::unique_handle complete(CreateEventW(nullptr, FALSE, FALSE, nullptr));
                    if (!complete || FAILED(self.gate->Signal(1)) ||
                        FAILED(self.retryBoundary->SetEventOnCompletion(1, complete.get())) ||
                        WaitForSingleObject(complete.get(), 5000) != WAIT_OBJECT_0)
                        std::_Exit(2);
                }
            }
            self.originalCopy(context, destination, dstSubresource, x, y, z, source, srcSubresource, box);
        }
        void observe(ID3D12Object* object, bool list) {
            auto& set = list ? watchedLists : watchedResources;
            if (!set.insert(object).second)
                return;
            auto* owner = new Lifetime(retired, list);
            const auto result = object->SetPrivateDataInterface(lifetimeId, owner);
            owner->Release();
            checkHr(result);
        }
        void arm() {
            target = virtualdesktop_openxr::RuntimeInputRegression::spatialSubmissionBoundary(native);
            originalExecute = reinterpret_cast<Execute>((*reinterpret_cast<void***>(target.queue))[10]);
            originalSignal = reinterpret_cast<Signal>((*reinterpret_cast<void***>(target.queue))[14]);
            // ID3D11DeviceContext4 vtable slots147/148 are Signal/Wait in the retained Windows SDK.
            originalWait = reinterpret_cast<Wait>((*reinterpret_cast<void***>(target.consumer))[148]);
            originalEvent = reinterpret_cast<Event>((*reinterpret_cast<void***>(target.completion))[9]);
            // The retained Windows SDK places CopySubresourceRegion at slot 46.
            originalCopy = reinterpret_cast<Copy>((*reinterpret_cast<void***>(target.consumer))[46]);
            active = this;
            require(DetourTransactionBegin() == NO_ERROR, "native boundary hook transaction begin failed");
            LONG status = DetourUpdateThread(GetCurrentThread());
            if (status == NO_ERROR)
                status = DetourAttach(reinterpret_cast<PVOID*>(&originalExecute), execute);
            if (status == NO_ERROR)
                status = DetourAttach(reinterpret_cast<PVOID*>(&originalSignal), signal);
            if (status == NO_ERROR)
                status = DetourAttach(reinterpret_cast<PVOID*>(&originalWait), wait);
            if (status == NO_ERROR)
                status = DetourAttach(reinterpret_cast<PVOID*>(&originalEvent), event);
            if (status == NO_ERROR && retry)
                status = DetourAttach(reinterpret_cast<PVOID*>(&originalCopy), copy);
            if (status == NO_ERROR)
                status = DetourTransactionCommit();
            else
                DetourTransactionAbort();
            require(status == NO_ERROR, "pointer-filtered native boundary hook installation failed");
            installed = true;
            ComPtr<ID3D12Device> device;
            checkHr(target.completion->GetDevice(IID_PPV_ARGS(&device)));
            checkHr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
            if (retry)
                checkHr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&retryBoundary)));
            checkHr(target.queue->Wait(gate.Get(), 1));
            releaseThread = std::thread([this] {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (!enteredDrain && std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                timedOut = !enteredDrain;
                retainedAtDrain = !retired->resources && !retired->lists;
                // Always unblock GPU work, including a failing baseline control.
                gateReleased = SUCCEEDED(gate->Signal(1));
            });
        }
        void beforeRecovery() {
            retainedAtFailure =
                virtualdesktop_openxr::RuntimeInputRegression::spatialFailureOwnsResources(signalFailure, native) &&
                !retired->resources && !retired->lists;
            recoveryExpected = true;
        }
        void finish() {
            if (releaseThread.joinable())
                releaseThread.join();
            if (retry) {
                check(retryStarted && retryCopied && retainedAtFailure && enteredDrain && retainedAtDrain &&
                          gateReleased && !timedOut,
                      "retry must preserve the failed submission through an observed drain before copying sources");
                return;
            }
            check(injected && executions == 1, "fault must be injected into exactly one actual NR submission");
            check(cleanupSucceeded && retainedAtFailure,
                  "failed frame must retain resources and correct recovery flags");
            check(enteredDrain && retainedAtDrain && gateReleased && !timedOut,
                  "teardown must enter the real blocked completion drain before resource retirement");
            const unsigned expectedResources = native ? 5 : 6;
            check(watchedResources.size() == expectedResources && retired->resources == expectedResources &&
                      watchedLists.size() == 1 && retired->lists == 1,
                  "all exact route-specific resources and submitted list must retire after proven completion");
            check(signalFailure ? consumerWaits == 0 && acceptedSignals >= 1 && lastAcceptedSignal > rejectedSignal
                                : consumerWaits == 1 && acceptedSignals == 1,
                  "submission recovery must use the correct accepted fence contract");
            std::cout << "native submission failure route=" << (native ? "native100" : "spatial")
                      << " signal=" << signalFailure << " executes=" << executions
                      << " acceptedSignals=" << acceptedSignals << " consumerWaits=" << consumerWaits
                      << " resourcesRetired=" << retired->resources << " listsRetired=" << retired->lists
                      << " retainedAtFailure=" << retainedAtFailure << " retainedAtDrain=" << retainedAtDrain << '\n';
        }
        ~SpatialSubmissionFailure() {
            if (releaseThread.joinable()) {
                if (gate)
                    gate->Signal(1);
                releaseThread.join();
            }
            if (!installed)
                return;
            LONG status = DetourTransactionBegin();
            if (status == NO_ERROR)
                status = DetourUpdateThread(GetCurrentThread());
            if (status == NO_ERROR)
                status = DetourDetach(reinterpret_cast<PVOID*>(&originalExecute), execute);
            if (status == NO_ERROR)
                status = DetourDetach(reinterpret_cast<PVOID*>(&originalSignal), signal);
            if (status == NO_ERROR)
                status = DetourDetach(reinterpret_cast<PVOID*>(&originalWait), wait);
            if (status == NO_ERROR)
                status = DetourDetach(reinterpret_cast<PVOID*>(&originalEvent), event);
            if (status == NO_ERROR && retry)
                status = DetourDetach(reinterpret_cast<PVOID*>(&originalCopy), copy);
            if (status == NO_ERROR)
                status = DetourTransactionCommit();
            else
                DetourTransactionAbort();
            if (status != NO_ERROR)
                std::_Exit(2);
            active = nullptr;
        }
    };

    // Create/evaluate failures occur before Execute, so their unsubmitted list
    // may retire immediately. The prepared scratch must survive until teardown.
    struct NativePreparationFailure {
        inline static NativePreparationFailure* active{};
        std::shared_ptr<SpatialSubmissionFailure::Retired> retired =
            std::make_shared<SpatialSubmissionFailure::Retired>();
        bool observed{}, retainedAtFailure{}, cleanupSucceeded{};
        NativePreparationFailure() {
            active = this;
        }
        ~NativePreparationFailure() {
            active = nullptr;
        }
        void observe(ID3D12GraphicsCommandList* commands) {
            require(commands && commands->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT,
                    "native preparation fault must cross an actual DIRECT vendor call");
            if (observed)
                return;
            auto* scratch = virtualdesktop_openxr::RuntimeInputRegression::nativeAnswerResource();
            auto* owner = new SpatialSubmissionFailure::Lifetime(retired, false);
            const auto result = scratch->SetPrivateDataInterface(SpatialSubmissionFailure::lifetimeId, owner);
            owner->Release();
            checkHr(result);
            observed = true;
        }
        void beforeCleanup() {
            retainedAtFailure = observed && !retired->resources &&
                                virtualdesktop_openxr::RuntimeInputRegression::recoveredNativeModelRetainsScratch();
        }
        void finish() {
            require(observed && retainedAtFailure && cleanupSucceeded && retired->resources == 1,
                    "discarded model recording retains its scratch until successful session cleanup");
            std::cout << "native preparation failure retainedAtFailure=" << retainedAtFailure
                      << " resourcesRetired=" << retired->resources << " cleanupSucceeded=" << cleanupSucceeded << '\n';
        }
    };
#endif
    struct SpatialRuntimeProbe {
        struct Feature {
            int width{}, height{};
            unsigned generation{};
        };
        HMODULE module{};
        decltype(&NVSDK_NGX_D3D12_CreateFeature) create{};
        decltype(&NVSDK_NGX_D3D12_EvaluateFeature) evaluate{};
        decltype(&NVSDK_NGX_D3D12_ReleaseFeature) release{};
        std::map<const NVSDK_NGX_Handle*, Feature> features;
        std::array<unsigned, 2> previousGeneration{};
        std::set<ID3D12Resource*> nativeBanks;
        std::set<ID3D12Resource*> publishedBanks;
        unsigned frame{}, evaluations{}, creations{}, releases{}, failures{}, beforeEvaluations{}, beforeCreations{};
        unsigned faultCalls{}, rawFrames{};
        unsigned previousPercent{100};
        bool nativeOnly{};
        bool failEvaluation{}, failCreation{}, missingEvaluateExport{}, injectedFailure{};
        inline static SpatialRuntimeProbe* active{};

        void check(bool condition, const char* message) {
            if (!condition) {
                ++failures;
                std::cerr << "ASSERTION FAILED: frame=" << frame << " processing=" << nrProcessingResolution << ' '
                          << message << '\n';
            }
        }
        int integer(const NVSDK_NGX_Parameter* parameters, const char* name) {
            int result = -999;
            check(NVSDK_NGX_SUCCEED(parameters->Get(name, &result)), name);
            return result;
        }
        ID3D12Resource* resource(const NVSDK_NGX_Parameter* parameters, const char* name) {
            ID3D12Resource* result{};
            check(NVSDK_NGX_SUCCEED(parameters->Get(name, &result)) && result, name);
            return result;
        }
        std::array<int, 4> rect(const NVSDK_NGX_Parameter* parameters, const char* prefix) {
            std::array<int, 4> result{};
            const char* fields[]{"SubrectBaseX", "SubrectBaseY", "SubrectWidth", "SubrectHeight"};
            for (unsigned i = 0; i < result.size(); ++i)
                result[i] = integer(parameters, (std::string(prefix) + fields[i]).c_str());
            return result;
        }
        static NVSDK_NGX_Result NVSDK_CONV onCreate(ID3D12GraphicsCommandList* commands,
                                                    NVSDK_NGX_Feature kind,
                                                    NVSDK_NGX_Parameter* parameters,
                                                    NVSDK_NGX_Handle** handle) {
            auto& self = *active;
            if (self.failCreation && self.frame == self.faultFrame() && self.creations == self.beforeCreations + 1) {
                ++self.faultCalls;
                std::cout << "INJECT_MODEL_REJECTION create frame=" << self.frame << " eye=1\n";
#ifdef VDXR_NR_SPATIAL_CANDIDATE
                if (NativePreparationFailure::active)
                    NativePreparationFailure::active->observe(commands);
#endif
                self.injectedFailure = true;
                *handle = nullptr;
                return NVSDK_NGX_Result_FAIL_OutOfGPUMemory;
            }
            // Capture creation arguments before the other eye overwrites the shared parameter map.
            Feature value{self.integer(parameters, "DLSSNR.Width"),
                          self.integer(parameters, "DLSSNR.Height"),
                          self.creations + 1};
            const auto result = self.create(commands, kind, parameters, handle);
            if (NVSDK_NGX_SUCCEED(result) && handle && *handle) {
                self.check(!self.features.count(*handle), "create reused a live feature handle");
                self.features[*handle] = value;
                ++self.creations;
                std::cout << "create generation=" << value.generation << " size=" << value.width << 'x' << value.height
                          << '\n';
            }
            return result;
        }
        static NVSDK_NGX_Result NVSDK_CONV onRelease(NVSDK_NGX_Handle* handle) {
            auto& self = *active;
            self.check(self.features.count(handle) == 1, "release received unknown/stale feature");
            const auto result = self.release(handle);
            if (NVSDK_NGX_SUCCEED(result)) {
                self.features.erase(handle);
                ++self.releases;
            }
            return result;
        }
        static NVSDK_NGX_Result NVSDK_CONV onEvaluate(ID3D12GraphicsCommandList* commands,
                                                      const NVSDK_NGX_Handle* handle,
                                                      const NVSDK_NGX_Parameter* parameters,
                                                      PFN_NVSDK_NGX_ProgressCallback callback) {
            auto& self = *active;
            const auto eye = (self.evaluations - self.beforeEvaluations) % 2;
            ++self.evaluations;
            // Preserve the source facade's live-feature/error checks before recording pixels.
            const auto result = self.evaluate(commands, handle, parameters, callback);
            if (NVSDK_NGX_FAILED(result))
                return result;
            if (self.failEvaluation && self.frame == 7 && eye == 1) {
                ++self.faultCalls;
                std::cout << "INJECT_MODEL_REJECTION evaluate frame=" << self.frame << " eye=1\n";
#ifdef VDXR_NR_SPATIAL_CANDIDATE
                if (NativePreparationFailure::active)
                    NativePreparationFailure::active->observe(commands);
#endif
                self.injectedFailure = true;
                return NVSDK_NGX_Result_FAIL_PlatformError;
            }
            const auto color = self.resource(parameters, "DLSSNR.Color");
            const auto answer = self.resource(parameters, "DLSSNR.Output");
            const auto depth = self.resource(parameters, "DLSSNR.Depth");
#ifdef VDXR_NR_SPATIAL_CANDIDATE
            if (self.frame == 8 && SpatialSubmissionFailure::active && SpatialSubmissionFailure::active->installed) {
                auto& submission = *SpatialSubmissionFailure::active;
                submission.observe(commands, true);
                for (auto* resource : {color, answer, depth})
                    if (resource)
                        submission.observe(resource, false);
            }
#endif
            const auto cr = self.rect(parameters, "DLSSNR.Color");
            const auto ar = self.rect(parameters, "DLSSNR.Output");
            const auto dr = self.rect(parameters, "DLSSNR.Depth");
            const bool reduced = nrProcessingResolution != 100;
            if (reduced && self.frame == 3) {
                self.check(self.integer(parameters, "DLSSNR.Reset") != 0,
                           "same-size source replacement must reset NR history without resetting rotating banks");
            }
            const int width = !reduced                       ? (eye ? 480 : 512)
                              : nrProcessingResolution == 90 ? (eye ? 432 : 464)
                              : nrProcessingResolution == 80 ? (eye ? 384 : 412)
                                                             : (eye ? 360 : 384);
            const int height = !reduced                       ? (eye ? 496 : 512)
                               : nrProcessingResolution == 90 ? (eye ? 448 : 464)
                               : nrProcessingResolution == 80 ? (eye ? 400 : 412)
                                                              : (eye ? 372 : 384);
            self.check(cr == std::array<int, 4>{reduced || !eye ? 0 : 16, reduced || !eye ? 0 : 8, width, height},
                       "NGX color rectangle must be whole eye at expected independent working grid");
            self.check(ar == std::array<int, 4>{reduced ? 0 : int(eye * 512), 0, width, height},
                       "NGX answer rectangle must match active eye working grid");
            self.check(dr == std::array<int, 4>{reduced || !eye ? 0 : 8,
                                                reduced || !eye ? 0 : 12,
                                                reduced ? width : (eye ? 496 : 512),
                                                reduced ? height : (eye ? 480 : 512)},
                       "paired depth rectangle must match working grid using its own valid rectangle");
            self.check(self.integer(parameters, "DLSSNR.DepthInverted") == int(eye),
                       "paired depth inversion must remain per eye");
            self.check(color != answer, "proxy and answer must be separate resources");
            const auto found = self.features.find(handle);
            self.check(found != self.features.end(), "evaluate received released/unobserved feature");
            if (found != self.features.end()) {
                const auto& feature = found->second;
                self.check(reduced ? feature.width == width && feature.height == height
                                   : feature.width >= width && feature.height >= height,
                           "actual feature creation dimensions do not match active geometry");
                if (frameChanged(self) && self.previousGeneration[eye])
                    self.check(feature.generation != self.previousGeneration[eye],
                               "processing change reused stale feature instead of recreation");
                self.previousGeneration[eye] = feature.generation;
            }
            if (color && answer && depth) {
                const auto cd = color->GetDesc(), ad = answer->GetDesc(), dd = depth->GetDesc();
                if (self.frame == 2) {
                    const auto describe = [&](const char* role, const D3D12_RESOURCE_DESC& desc) {
                        std::cout << "spatial resource eye=" << eye << " role=" << role << " format=" << desc.Format
                                  << " flags=" << desc.Flags << " extent=" << desc.Width << 'x' << desc.Height
                                  << " slices=" << desc.DepthOrArraySize << " mips=" << desc.MipLevels
                                  << " samples=" << desc.SampleDesc.Count << '\n';
                    };
                    describe("color", cd);
                    describe("answer", ad);
                    describe("depth", dd);
                }
                if (reduced) {
                    self.check(cd.Width == width && cd.Height == height && ad.Width == width && ad.Height == height &&
                                   dd.Width == width && dd.Height == height,
                               "proxy, answer and paired depth allocations must use active per-eye extent");
                    self.check(cd.Format == DXGI_FORMAT_R8G8B8A8_UNORM && ad.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                                   dd.Format == DXGI_FORMAT_R32_FLOAT,
                               "spatial backend must receive canonical color and typed R32F depth");
                } else {
                    self.check(cd.Width == 512 && cd.Height == 512 && ad.Width == 1024 && ad.Height == 512,
                               "native100 must keep existing imported input and double-wide output contract");
                    self.nativeBanks.insert(answer);
                }
                // Test-only identity NR: exact stored proxy -> answer, preserving COMMON interop.
                D3D12_RESOURCE_BARRIER barriers[]{
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        color, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        answer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
                commands->ResourceBarrier(2, barriers);
                D3D12_TEXTURE_COPY_LOCATION src{color, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
                    dst{answer, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                const D3D12_BOX box{UINT(cr[0]), UINT(cr[1]), 0, UINT(cr[0] + cr[2]), UINT(cr[1] + cr[3]), 1};
                commands->CopyTextureRegion(&dst, ar[0], ar[1], 0, &src, &box);
                for (auto& barrier : barriers)
                    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
                commands->ResourceBarrier(2, barriers);
            }
            std::cout << "evaluate frame=" << self.frame << " eye=" << eye << " color=" << cr[0] << ',' << cr[1] << ','
                      << cr[2] << ',' << cr[3] << " depth=" << dr[0] << ',' << dr[1] << ',' << dr[2] << ',' << dr[3]
                      << '\n';
            return result;
        }
        static bool frameChanged(const SpatialRuntimeProbe& self) {
            return self.previousPercent != nrProcessingResolution;
        }
        explicit SpatialRuntimeProbe(const char* backend, const std::string& mode)
            : nativeOnly(mode == "native100" || mode.rfind("native-", 0) == 0),
              failEvaluation(mode == "evaluate-failure" || mode == "native-evaluate-failure"),
              failCreation(mode == "create-failure" || mode == "native-create-failure"),
              missingEvaluateExport(mode == "missing-export") {
            const auto path = std::filesystem::absolute(backend) / L"nvngx_dlssnr.dll";
            module = LoadLibraryW(path.c_str());
            require(module && GetProcAddress(module, "NR_Test_GetVariant"),
                    "Use a private source-built NR_Test facade, never an installed/vendor module");
            create = reinterpret_cast<decltype(create)>(GetProcAddress(module, "NVSDK_NGX_D3D12_CreateFeature"));
            evaluate = reinterpret_cast<decltype(evaluate)>(GetProcAddress(module, "NVSDK_NGX_D3D12_EvaluateFeature"));
            release = reinterpret_cast<decltype(release)>(GetProcAddress(module, "NVSDK_NGX_D3D12_ReleaseFeature"));
            if (missingEvaluateExport) {
                const auto variant =
                    reinterpret_cast<uint32_t(__cdecl*)()>(GetProcAddress(module, "NR_Test_GetVariant"));
                require(variant && variant() == 1 && create && !evaluate && release,
                        "missing-export recovery requires precisely the incomplete private test facade");
                injectedFailure = true;
                faultCalls = 1;
                std::cout << "INJECT_MODEL_REJECTION incomplete vendor dispatch\n";
                return;
            }
            require(create && evaluate && release, "Private module observation exports missing");
            active = this;
            checkHr(HRESULT_FROM_WIN32(DetourTransactionBegin()));
            checkHr(HRESULT_FROM_WIN32(DetourUpdateThread(GetCurrentThread())));
            checkHr(HRESULT_FROM_WIN32(DetourAttach(reinterpret_cast<PVOID*>(&create), onCreate)));
            checkHr(HRESULT_FROM_WIN32(DetourAttach(reinterpret_cast<PVOID*>(&evaluate), onEvaluate)));
            checkHr(HRESULT_FROM_WIN32(DetourAttach(reinterpret_cast<PVOID*>(&release), onRelease)));
            checkHr(HRESULT_FROM_WIN32(DetourTransactionCommit()));
        }
        ~SpatialRuntimeProbe() {
            if (missingEvaluateExport) {
                FreeLibrary(module);
                return;
            }
            if (DetourTransactionBegin() != NO_ERROR || DetourUpdateThread(GetCurrentThread()) != NO_ERROR ||
                DetourDetach(reinterpret_cast<PVOID*>(&create), onCreate) != NO_ERROR ||
                DetourDetach(reinterpret_cast<PVOID*>(&evaluate), onEvaluate) != NO_ERROR ||
                DetourDetach(reinterpret_cast<PVOID*>(&release), onRelease) != NO_ERROR ||
                DetourTransactionCommit() != NO_ERROR)
                std::_Exit(2);
            active = nullptr;
            FreeLibrary(module);
        }
        void before(int index) {
            frame = index;
            beforeEvaluations = evaluations;
            beforeCreations = creations;
            constexpr DWORD percent[]{100, 100, 80, 80, 100, 75, 90, 80};
            nrProcessingResolution = nativeOnly ? 100 : percent[std::min<unsigned>(index, 7)];
            // Alternating imports/banks must use this frame, not a cached earlier color.
            expectedOffColour = {{{29u + unsigned(index), 61, 101, 255}, {173, 83u + unsigned(index), 37, 255}}};
        }
        unsigned faultFrame() const {
            return missingEvaluateExport ? 0u : failCreation ? (nativeOnly ? 0u : 5u) : 7u;
        }
        bool expectsRaw(unsigned index) const {
            return (failCreation || failEvaluation || missingEvaluateExport) && index >= faultFrame();
        }
        void after(int) {
            if (expectsRaw(frame)) {
                ++rawFrames;
                if (frame != faultFrame())
                    check(evaluations == beforeEvaluations && creations == beforeCreations,
                          "an already-rejected model must not poison subsequent frames");
                return;
            }
            check(evaluations == beforeEvaluations + 2, "each frame must run both NGX eyes exactly once");
            check(features.size() == 2, "retain only one current feature per eye after a completed frame");
#ifdef VDXR_NR_SPATIAL_CANDIDATE
            virtualdesktop_openxr::RuntimeInputRegression::checkSpatialPipeline(nrProcessingResolution != 100);
            auto* output = virtualdesktop_openxr::RuntimeInputRegression::publishedNrOutputResource();
            publishedBanks.insert(output);
            if (nativeOnly)
                check(output != virtualdesktop_openxr::RuntimeInputRegression::nativeAnswerResource(),
                      "native answer scratch must remain separate from published output bank");
#endif
            previousPercent = nrProcessingResolution;
        }
    };
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 4,
                "Usage: nr_spatial_runtime_regression <private-backend-folder> <state> "
                "<native100|sequence|evaluate-failure|create-failure|[native-]signal-failure|[native-]wait-failure|"
                "[native-]wait-retry-off|[native-]signal-retry-off|native-create-failure|native-evaluate-failure|"
                "missing-export>");
        const std::string mode = argv[3];
        const bool nativeFault = mode.rfind("native-", 0) == 0;
        const std::string fault = nativeFault ? mode.substr(7) : mode;
        const bool sameFrameRecovery =
            fault == "create-failure" || fault == "evaluate-failure" || fault == "missing-export";
        const bool retryFrame = fault == "wait-retry-off" || fault == "signal-retry-off";
        const bool signalFailure = fault == "signal-failure" || fault == "signal-retry-off";
        const bool failSubmission = signalFailure || fault == "wait-failure" || retryFrame;
        require(mode == "native100" || mode == "sequence" || mode == "evaluate-failure" || mode == "create-failure" ||
                    failSubmission || sameFrameRecovery,
                "Unknown spatial runtime mode");
        std::filesystem::create_directories(std::filesystem::absolute(argv[2]));
        virtualdesktop_openxr::log::logStream.open(std::filesystem::absolute(argv[2]) / "runtime-test.log");
        require(virtualdesktop_openxr::log::logStream.is_open(), "Private runtime diagnostic log could not be opened");
        SpatialRuntimeProbe probe(argv[1], mode);
#ifdef VDXR_NR_SPATIAL_CANDIDATE
        std::unique_ptr<SpatialSubmissionFailure> submission;
        std::unique_ptr<NativePreparationFailure> preparation;
        if (failSubmission) {
            submission = std::make_unique<SpatialSubmissionFailure>(signalFailure, nativeFault, retryFrame);
            if (retryFrame) {
                asyncSubmissionDisabledOverride = 0;
                nrDepthSubmissionSetting = 0;
                // Test recovery of private resolve textures. Do not expose the
                // failed reader to an application write through a fast-path alias.
                forceSlowPathSwapchains = true;
                acceptInputFrameFailure = [&](int frame, XrResult result) {
                    if (frame != 8 || result != XR_ERROR_RUNTIME_FAILURE || !submission->injected)
                        return false;
                    {
                        std::lock_guard lock(captureMutex);
                        require(captured == 8, "failed NR frame must not present a partial image");
                    }
                    submission->beforeRecovery();
                    submission->retryStarted = true;
                    return true;
                };
            } else {
                beforeFailureCleanup = [&] { submission->beforeRecovery(); };
                afterFailureCleanup = [&](XrResult result) { submission->cleanupSucceeded = result == XR_SUCCESS; };
            }
        } else if (nativeFault && sameFrameRecovery) {
            preparation = std::make_unique<NativePreparationFailure>();
        }
#else
        require(!failSubmission && !nativeFault, "NR fault modes require a matching candidate build");
#endif
        additionalSteadyFrames = 12;
        checkOffColourEdges = checkEnabledColourIdentity = true;
#ifdef VDXR_NR_SPATIAL_CANDIDATE
        // Both inputs cover .1 to 100 units, in opposite depth encodings.
        // The compositor's one reversed encoding complements the left eye.
        complementReadbackDepth[0] = true;
#endif
        refreshColourEachFrame = true;
        expectedOffColour = {{{29, 61, 101, 255}, {173, 83, 37, 255}}};
        inputFrameNrEnabled = [&](int frame) { return !retryFrame || frame != 9; };
        if (sameFrameRecovery)
            inputFrameNrBypassed = [&](int frame) { return probe.expectsRaw(frame); };
        beforeInputFrame = [&](int frame) {
            probe.before(frame);
#ifdef VDXR_NR_SPATIAL_CANDIDATE
            if (sameFrameRecovery && !probe.missingEvaluateExport && unsigned(frame) == probe.faultFrame())
                virtualdesktop_openxr::RuntimeInputRegression::verifyModelRecoverySourceReturn(false);
#endif
        };
        afterInputFrame = [&](int frame) {
            if (!retryFrame || frame != 9)
                probe.after(frame);
#ifdef VDXR_NR_SPATIAL_CANDIDATE
            if (submission && frame == 7)
                submission->arm();
            if (sameFrameRecovery && !probe.missingEvaluateExport && unsigned(frame) == probe.faultFrame()) {
                virtualdesktop_openxr::RuntimeInputRegression::verifyModelRecoverySourceReturn(true);
                if (preparation)
                    preparation->beforeCleanup();
            }
#endif
        };
        std::array<XrCompositionLayerProjectionView, 2> views;
        std::array<XrCompositionLayerDepthInfoKHR, 2> depths;
        XrCompositionLayerProjection adjusted{};
        const XrCompositionLayerBaseHeader* header{};
        adjustFrameLayers = [&](auto& end, const auto& layer) {
            adjusted = layer;
            for (unsigned eye = 0; eye < 2; ++eye) {
                views[eye] = layer.views[eye];
                depths[eye] = *static_cast<const XrCompositionLayerDepthInfoKHR*>(views[eye].next);
                views[eye].next = &depths[eye];
                if (eye) {
                    views[eye].subImage.imageRect = {{16, 8}, {480, 496}};
                    depths[eye].subImage.imageRect = {{8, 12}, {496, 480}};
                    depths[eye].nearZ = 100;
                    depths[eye].farZ = .1f;
                }
            }
            adjusted.views = views.data();
            header = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&adjusted);
            end.layers = &header;
        };
        observeProjection = [&](const auto& layer) {
            if (!enabled.load())
                return;
            if (complementReadbackDepth[0] && layer.Header.Type == ovrLayerType_EyeFovDepth) {
                const auto& projection = reinterpret_cast<const ovrLayerEyeFovDepth&>(layer).ProjectionDesc;
                const auto closeDepth = projection.Projection23 / .1 - projection.Projection22;
                const auto farDepth = projection.Projection23 / 100. - projection.Projection22;
                require(projection.Projection32 == -1.f && std::abs(closeDepth - 1.) < .0001 &&
                            std::abs(farDepth) < .0001,
                        "combined compositor depth must encode .1 to 100 in reversed order");
            }
            for (unsigned eye = 0; eye < 2; ++eye) {
                require(layer.Viewport[eye].Size.w == (eye ? 480 : 512) &&
                            layer.Viewport[eye].Size.h == (eye ? 496 : 512),
                        "spatial processing changed native final viewport dimensions");
                if (probe.expectsRaw(probe.frame)) {
                    require(layer.Viewport[eye].Pos.x == int(eye * 16) && layer.Viewport[eye].Pos.y == int(eye * 8) &&
                                layer.ColorTexture[eye] !=
                                    virtualdesktop_openxr::RuntimeInputRegression::nrOutputChain(),
                            "the affected native End must use this frame\'s raw eye, never a packed NR output");
                } else {
                    require(layer.Viewport[eye].Pos.x == int(eye * 512) && layer.Viewport[eye].Pos.y == 0,
                            "spatial processing changed native final eye packing");
                }
            }
        };
        observeSubmittedColour = [&](const auto& desc, unsigned) {
            if (!enabled.load() || probe.expectsRaw(probe.frame))
                return;
            require(desc.Width == 1024 && desc.Height == 512,
                    "final compositor resource must remain the native double-wide bank");
        };
        char toggle[] = "toggle", full[] = "100";
        char* arguments[]{argv[0], argv[1], argv[2], toggle, full};
        const auto result = retainedInputMain(5, arguments);
        beforeInputFrame = afterInputFrame = {};
        inputFrameNrEnabled = {};
        inputFrameNrBypassed = {};
        acceptInputFrameFailure = {};
        observeProjection = {};
        observeSubmittedColour = {};
        adjustFrameLayers = {};
        beforeFailureCleanup = {};
        afterFailureCleanup = {};
#ifdef VDXR_NR_SPATIAL_CANDIDATE
        if (submission) {
            submission->finish();
            probe.failures += submission->failures;
        }
        if (preparation && result == 0) {
            preparation->cleanupSucceeded = true; // Retained fixture checked actual xrDestroyInstance.
            preparation->finish();
        }
#endif
        require(result == (failSubmission && !retryFrame ? 1 : 0),
                "public spatial runtime fixture returned unexpected status");
        require(probe.features.empty() && probe.creations == probe.releases,
                "normal teardown must release every created feature exactly once");
        if (sameFrameRecovery) {
            if (probe.missingEvaluateExport) {
                using GetStats = void(__cdecl*)(uint32_t*, uint32_t);
                const auto getStats = reinterpret_cast<GetStats>(GetProcAddress(probe.module, "NR_Test_GetStats"));
                require(getStats, "incomplete dispatch facade must expose its call counters");
                std::array<uint32_t, 5> calls{};
                getStats(calls.data(), static_cast<uint32_t>(calls.size()));
                require(std::all_of(calls.begin(), calls.end(), [](uint32_t count) { return count == 0; }),
                        "an incomplete vendor dispatch must never publish or call an entrypoint");
            }
            require(probe.injectedFailure && probe.faultCalls == 1 && captured == 19 && probe.rawFrames >= 12,
                    "model failure must submit the same frame and every later fresh stereo frame without retry");
            require(!probe.failures, "recovery changed model expectations or native source ownership");
            std::cout << "STEREO_MODEL_RECOVERY rawFrames=" << probe.rawFrames << " faultCalls=" << probe.faultCalls
                      << " totalNativeEnds=" << captured << '\n';
            std::cout << "PASS: public runtime " << mode
                      << "; native output/identity pixels/depth intact; creates=" << probe.creations
                      << " releases=" << probe.releases << '\n';
            return 0;
        }
        require(probe.evaluations == (retryFrame       ? 36
                                      : failSubmission ? 18
                                                       : 38),
                "bounded run must observe the exact expected stereo evaluation count");
        if (retryFrame) {
            require(captured == 18, "retry must continue submitting fresh stereo images after the rejected frame");
        } else if (failSubmission) {
            require(captured == 8, "failed native submission must not publish partial or stale final output");
        }
#ifdef VDXR_NR_SPATIAL_CANDIDATE
        if (probe.nativeOnly) {
            require(probe.nativeBanks.size() == 1, "native100 must reuse one cached packed answer scratch");
            require(probe.publishedBanks.size() > 1, "native100 must still rotate final published output banks");
        } else {
            require(probe.nativeBanks.size() > 1, "test must exercise rotating native output banks");
        }
#else
        require(probe.nativeBanks.size() > 1, "test must exercise rotating native output banks");
#endif
        require(!probe.failures, "spatial backend geometry/lifecycle assertions failed");
        std::cout << "PASS: public runtime " << mode
                  << "; native output/identity pixels/depth intact; creates=" << probe.creations
                  << " releases=" << probe.releases << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
