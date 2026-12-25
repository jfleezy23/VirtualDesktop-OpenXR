#define wmain retainedStereoAsyncMain
#include "nonnr_async_regression.cpp"
#undef wmain
#define wmain retainedStereoDeliveryMain
#include "fg_delivery_isolation_regression.cpp"
#undef wmain
#include "../virtualdesktop-openxr/frame_generation_layers.h"

static void checkHr(HRESULT hr) {
    success(hr, "late-B copy gate");
}
#include "nr_fg_last_copy_gate.h"

namespace {
    struct StereoClock {
        inline static std::atomic<double> time{};
        inline static thread_local double advanceAfterSample{};
        inline static decltype(&ovr_GetTimeInSeconds) original{};

        static double OVR_CDECL now() {
            const double sample = time.load();
            if (advanceAfterSample) {
                time = advanceAfterSample;
                advanceAfterSample = 0;
            }
            return sample;
        }
        StereoClock() {
            time = ovr_GetTimeInSeconds();
            const auto module = GetModuleHandleW(L"LibOVRRT64_1.dll");
            original = reinterpret_cast<decltype(original)>(GetProcAddress(module, "ovr_GetTimeInSeconds"));
            require(original, "clock fixture export");
            checkDetour(DetourTransactionBegin());
            checkDetour(DetourUpdateThread(GetCurrentThread()));
            checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&original), now));
            checkDetour(DetourTransactionCommit());
        }
        ~StereoClock() {
            if (DetourTransactionBegin() || DetourUpdateThread(GetCurrentThread()) ||
                DetourDetach(reinterpret_cast<PVOID*>(&original), now) || DetourTransactionCommit())
                std::_Exit(3);
        }
    };

    // Observe a real fence registration from the submission worker. The
    // fixture then releases the producer or advances the clock, never both.
    struct LeadSignal {
        inline static LastCopyGate::Registration original{};
        inline static std::atomic<DWORD> armedThread{};
        inline static std::atomic<ID3D11Fence*> observedFence{};
        inline static std::atomic<UINT64> observedValue{};
        inline static HANDLE registered{};
        wil::unique_handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        static HRESULT STDMETHODCALLTYPE observe(ID3D11Fence* fence, UINT64 value, HANDLE completion) {
            const auto result = original(fence, value, completion);
            if (SUCCEEDED(result) && armedThread.load() == GetCurrentThreadId() && armedThread.exchange(0)) {
                observedFence = fence;
                observedValue = value;
                SetEvent(registered);
            }
            return result;
        }
        explicit LeadSignal(ID3D11Fence* fence) {
            require(event.get() != nullptr, "S1 registration signal");
            registered = event.get();
            original = reinterpret_cast<LastCopyGate::Registration>((*reinterpret_cast<void***>(fence))[9]);
            checkDetour(DetourTransactionBegin());
            checkDetour(DetourUpdateThread(GetCurrentThread()));
            checkDetour(DetourAttach(reinterpret_cast<PVOID*>(&original), observe));
            checkDetour(DetourTransactionCommit());
        }
        ~LeadSignal() {
            if (DetourTransactionBegin() || DetourUpdateThread(GetCurrentThread()) ||
                DetourDetach(reinterpret_cast<PVOID*>(&original), observe) || DetourTransactionCommit())
                std::_Exit(3);
        }
    };

    struct Handoff {
        long long id{};
        ovrLayer_Union layer{};
        int colourIndex{-1}, depthIndex{-1};
        double submitTime{};
    };

    ovrTextureSwapChainDesc description(bool depth) {
        ovrTextureSwapChainDesc desc{};
        desc.Type = ovrTexture_2D;
        desc.Width = width;
        desc.Height = height;
        desc.ArraySize = desc.MipLevels = desc.SampleCount = 1;
        desc.Format = depth ? OVR_FORMAT_D32_FLOAT : OVR_FORMAT_R8G8B8A8_UNORM;
        desc.BindFlags = depth ? ovrTextureBind_DX_DepthStencil : ovrTextureBind_DX_RenderTarget;
        desc.MiscFlags = depth ? ovrTextureMisc_DX_Typeless : 0;
        return desc;
    }

    int lastCommitted(ovrSession session, ovrTextureSwapChain chain) {
        int length{}, current{};
        require(OVR_SUCCESS(ovr_GetTextureSwapChainLength(session, chain, &length)) && length == 3,
                "test must use the actual rotating OVRNull swapchain");
        require(OVR_SUCCESS(ovr_GetTextureSwapChainCurrentIndex(session, chain, &current)),
                "query actual native swapchain index");
        return (current + length - 1) % length;
    }
} // namespace

namespace virtualdesktop_openxr {
    enum class TailCase { none, normal, early, punctual, pending, expired, crossing, lateReady, duringWait, hidden };
    enum class AutoCase { none, starvation, catchUp, leadReady, leadExpires, onlyB };
    enum class LateB {
        none,
        pendingS1,
        readyS1,
        pendingBoth,
        synthesisInBegin,
        readyInBegin,
        expiredInBegin,
        throughS2,
        pendingS2,
        earlyPendingS2,
        directS2,
        split,
        failedRead,
        wake,
        expiredWake,
        tightWake,
        tailWake,
        graceReady,
        graceSource,
        graceWake,
        graceBusy,
        graceFailedRead,
        ordinaryExpiry,
        stagedExpiry,
        stagedThroughS2,
        pausedAfterBegin
    };

    struct RuntimeFrameGenerationRegression {
        static void retainedStereo(const wchar_t* backend,
                                   const wchar_t* module,
                                   bool nr,
                                   bool withDepth,
                                   bool consecutive,
                                   bool historyChange,
                                   bool catchUp,
                                   bool preDeadline,
                                   bool steady,
                                   bool warmup,
                                   bool slowEnd,
                                   AutoCase autoCase,
                                   unsigned multiplier,
                                   LateB late,
                                   TailCase tail,
                                   unsigned rate) {
            const bool testTail = tail != TailCase::none;
            const bool releaseAtReplay = testTail && tail != TailCase::normal && tail != TailCase::duringWait;
            const bool latePrevious = late != LateB::none;
            const bool autoRecovery = autoCase != AutoCase::none;
            const bool lead = autoCase == AutoCase::leadReady || autoCase == AutoCase::leadExpires;
            const bool onlyB = autoCase == AutoCase::onlyB;
            const bool expiredInBegin = late == LateB::expiredInBegin;
            const bool failedRead = late == LateB::failedRead || late == LateB::graceFailedRead;
            const bool replayStaged = late == LateB::ordinaryExpiry || late == LateB::stagedExpiry ||
                                      late == LateB::stagedThroughS2 || late == LateB::pausedAfterBegin;
            const bool tailWake = late == LateB::tailWake;
            const bool duringWait = late == LateB::wake || late == LateB::expiredWake || late == LateB::tightWake ||
                                    late == LateB::graceWake;
            const bool readyS1 = late == LateB::readyS1 || late == LateB::readyInBegin || expiredInBegin ||
                                 duringWait || late == LateB::graceReady || late == LateB::graceSource || replayStaged;
            const bool pendingBoth = late == LateB::pendingBoth;
            const bool directS2 = late == LateB::directS2;
            const bool pendingS2 = late == LateB::pendingS2 || late == LateB::earlyPendingS2;
            const bool split = late == LateB::split;
            // At 4x a normal pending S1 skips before Begin. Hold the NR source
            // until Begin to exercise the busy/error paths on an open S1.
            const bool deferredProbe = multiplier == 4 && (late == LateB::graceBusy || late == LateB::graceFailedRead);
            const bool synthesisInBegin = late == LateB::synthesisInBegin || late == LateB::readyInBegin ||
                                          late == LateB::graceSource || expiredInBegin || directS2 || duringWait ||
                                          deferredProbe;
            const unsigned heldSlots = late == LateB::throughS2 || pendingS2 || directS2 || split ? 2 : 1;
            OpenXrRuntime runtime;
            BackendState sdk;
            BackendHooks hooks(backend, sdk, false);
            StereoClock clock;
            Interop source;
            DeliveryDevice presentation(source.gpu.device.Get());
            RuntimeInputRegression::seed(runtime);
            ovrGraphicsLuid luid{};
            require(OVR_SUCCESS(ovr_Create(&runtime.m_ovrSession, &luid)), "create private OVRNull session");
            runtime.m_ovrSubmissionDevice = source.device;
            runtime.m_ovrSubmissionContext = source.context;
            runtime.m_deliveryTransport = std::make_unique<DeliveryTransport>(runtime.m_ovrSession,
                                                                              source.device.Get(),
                                                                              source.context.Get(),
                                                                              presentation.device.Get(),
                                                                              presentation.context.Get());
            auto& transport = *runtime.m_deliveryTransport;
            runtime.m_frameGenerationMode = multiplier;
            if (latePrevious || autoRecovery) {
                runtime.m_autoFgEnabled = true;
                runtime.m_autoFgNextMode = multiplier;
            }
            runtime.m_frameGeneration = std::make_unique<FrameGeneration>();
            runtime.m_fgEyeResolution = {eyeWidth, height};
            runtime.m_idealFrameDuration = 1. / rate;
            const int64_t period = 1000000000 / rate;
            const auto first = runtime.ovrTimeToXrTime(StereoClock::time + .25);
            runtime.m_fgNeedReprime = false;

            FrameGeneration::InitInfo init{source.device.Get(),
                                           source.context.Get(),
                                           source.gpu.device.Get(),
                                           std::filesystem::absolute(module),
                                           eyeWidth,
                                           height,
                                           multiplier,
                                           DXGI_FORMAT_R8G8B8A8_UNORM};
            require(selectDelivery(init, presentation, 0), "independent producer and presenter");
            success(runtime.m_frameGeneration->initialize(init), "initialize production NVIDIA module");
            for (auto& bank : runtime.m_fgPresentationBanks) {
                for (auto& output : bank) {
                    require(OVR_SUCCESS(transport.create(description(false), &output.ovrSwapchain, true)),
                            "create native OVRNull colour swapchain");
                    int count{};
                    require(OVR_SUCCESS(transport.length(output.ovrSwapchain, &count)) && count == 3,
                            "native colour chain rotates");
                    for (int index = 0; index < count; ++index) {
                        ComPtr<ID3D11Texture2D> image;
                        require(OVR_SUCCESS(transport.buffer(output.ovrSwapchain, index, IID_PPV_ARGS(&image))),
                                "owned native colour image");
                        output.images.push_back(std::move(image));
                    }
                }
            }
            if (withDepth) {
                for (auto& bank : runtime.m_fgDepthPresentationBanks) {
                    require(
                        OVR_SUCCESS(transport.createFrameGenerationDepth(description(true), &bank.output.ovrSwapchain)),
                        "create actual private depth bank and native chain");
                    int count{};
                    require(OVR_SUCCESS(transport.length(bank.output.ovrSwapchain, &count)) && count == 3,
                            "native depth chain rotates");
                    for (int index = 0; index < count; ++index) {
                        ComPtr<ID3D11Texture2D> image;
                        require(OVR_SUCCESS(transport.buffer(bank.output.ovrSwapchain, index, IID_PPV_ARGS(&image))),
                                "owned private depth image");
                        bank.output.images.push_back(std::move(image));
                    }
                }
            }

            ComPtr<ID3D11Fence> handoffFence;
            std::optional<LastCopyGate> pending;
            std::optional<ProducerHold> firstHold;
            std::optional<LastCopyGate> tailGate;
            bool stagedAtWait{}, stagedAtBegin{}, admittedAtEnd{};
            if (testTail && tail != TailCase::normal) {
                // A real presentation dependency immediately after B's copy. Only an S2
                // queued before the second Wait can settle during that Wait.
                tailGate.emplace(
                    source.gpu.device.Get(), presentation.device.Get(), presentation.context.Get(), 2, true, true);
                tailGate->armed = false;
                tailGate->startValue = 4;
                require(SetEvent(tailGate->resume.get()), "observe unexpected copy registrations without blocking");
            }
            if (latePrevious) {
                pending.emplace(source.gpu.device.Get(),
                                presentation.device.Get(),
                                presentation.context.Get(),
                                directS2 ? 2 : multiplier,
                                !pendingS2 && !split,
                                duringWait || tailWake || late == LateB::graceBusy);
                if (late == LateB::graceBusy)
                    require(SetEvent(pending->resume.get()), "let any unexpected registration return");
                pending->pauseTail = tailWake;
                pending->armed = false;
                // Group zero signalled one consumer value per image. Filter
                // out the depth transport's independent read-done signal.
                pending->startValue = multiplier + 1;
                pending->finishFirst = readyS1 && !duringWait;
            }
            success(presentation.device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&handoffFence)),
                    "SDK End presentation-queue proof");
            std::optional<LeadSignal> leadSignal;
            if (lead)
                leadSignal.emplace(handoffFence.Get());
            std::atomic<DWORD> submissionThread{};
            std::atomic<bool> enteredNative{};
            std::vector<Handoff> ends;
            ends.reserve(16);
            long long endingId{};
            std::mutex resumeMutex;
            std::condition_variable resumeChanged;
            bool resume{}, enteredBegin{};
            if (tail == TailCase::hidden)
                sdk.notVisibleFrame = 3;
            const auto resumeNative = [&] {
                std::lock_guard lock(resumeMutex);
                resume = true;
                resumeChanged.notify_all();
            };
            sdk.observePhase = [&](char phase, long long id) {
                if (lead) {
                    submissionThread = GetCurrentThreadId();
                    if (id == multiplier)
                        enteredNative = true;
                }
                if (releaseAtReplay && phase == 'E' && id == 3) {
                    std::unique_lock lock(resumeMutex);
                    enteredBegin = true;
                    resumeChanged.notify_all();
                    require(resumeChanged.wait_for(lock, 5s, [&] { return resume; }), "release input in replay End");
                }
                if (tailGate && phase == 'B' && id == 4) {
                    if (tail == TailCase::duringWait) {
                        stagedAtBegin = tailGate->inserted && tailGate->tailValue == 5;
                        tailGate->release();
                        tailGate->mark(1);
                        require(tailGate->waitMarker(1, 1000), "S2 finishes inside Begin");
                    } else if (tail == TailCase::punctual && !stagedAtWait) {
                        tailGate->release(); // A failed baseline must not hang on its normal copy wait.
                    }
                    const auto target = first + id * period;
                    StereoClock::time =
                        runtime.xrTimeToOvrTime(target + (tail == TailCase::expired ? period / 2 + 100'000 : -250'000));
                    if (tail == TailCase::lateReady)
                        StereoClock::time = runtime.xrTimeToOvrTime(target + period / 2 - 100'000);
                    if (tail == TailCase::crossing) {
                        StereoClock::time = runtime.xrTimeToOvrTime(target + period / 2 - 1'000);
                        StereoClock::advanceAfterSample = runtime.xrTimeToOvrTime(target + period / 2 + 100'000);
                    }
                }
                if (tailGate && phase == 'E' && id == 4) {
                    std::lock_guard lock(runtime.m_asyncSubmissionMutex);
                    admittedAtEnd = runtime.m_asyncSubmissionReady;
                }
                if (tailGate && phase == 'E' && id == 5) {
                    if (tail == TailCase::pending && stagedAtWait) {
                        require(tailGate->consumer.load()->GetCompletedValue() == 4,
                                "B is copied and S2 still blocked at real End entry");
                        require(handoffFence->GetCompletedValue() == 4,
                                "S2 End marker cannot pass its blocked GPU queue");
                    }
                    tailGate->release();
                    tailGate->armed = false;
                }
                if (phase == 'B' && failedRead && id == multiplier)
                    pending->failNextWorkerRead = true;
                if (phase == 'B' && ((slowEnd && id == 4) || (synthesisInBegin && id == multiplier))) {
                    std::unique_lock lock(resumeMutex);
                    enteredBegin = true;
                    resumeChanged.notify_all();
                    require(resumeChanged.wait_for(lock, 5s, [&] { return resume; }),
                            "first Begin waits for the fixture to release pending stereo");
                    if (expiredInBegin)
                        StereoClock::time =
                            runtime.xrTimeToOvrTime(first + multiplier * period + period / 2 + 1'010'000);
                    if (late == LateB::tightWake)
                        StereoClock::time = runtime.xrTimeToOvrTime(first + multiplier * period + period / 2 - 500'000);
                    if (directS2)
                        StereoClock::time = runtime.xrTimeToOvrTime(first + (multiplier + 1) * period) + .001;
                }
                if (phase == 'B' && id == multiplier) {
                    const auto target = first + multiplier * period;
                    if (late == LateB::graceBusy)
                        pending->observe = true;
                    if (late == LateB::graceReady || late == LateB::graceSource || late == LateB::graceBusy ||
                        late == LateB::graceFailedRead || late == LateB::ordinaryExpiry)
                        StereoClock::time = runtime.xrTimeToOvrTime(target) + .006;
                    if (late == LateB::stagedExpiry)
                        StereoClock::time = runtime.xrTimeToOvrTime(target + period / 2 + 1'010'000);
                    if (late == LateB::stagedThroughS2)
                        StereoClock::time = runtime.xrTimeToOvrTime(target + period) + .001;
                    if (late == LateB::pausedAfterBegin) {
                        // Sample Begin inside S1's window, then deschedule the worker until B is due.
                        StereoClock::time = runtime.xrTimeToOvrTime(target) + .006;
                        StereoClock::advanceAfterSample = runtime.xrTimeToOvrTime(target + 3 * period) + .001;
                    }
                }
                if (phase == 'E' && id == multiplier && late == LateB::graceBusy) {
                    require(pending->witnessed && !pending->currentReady, "the worker probed the blocked S1 fence");
                    require(pending->registrations == 0, "post-half S1 recovery must never start a copy wait");
                    pending->observe = false;
                }
                if (phase == 'E')
                    endingId = id;
                return ovrSuccess;
            };
            std::chrono::steady_clock::time_point s1Start{};
            double s1WallMs{};
            sdk.observeWait = [&](long long id) {
                if (pending && multiplier < 4 && id == multiplier + 1)
                    s1WallMs =
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s1Start).count();
                if (pending && id == multiplier + 1) {
                    std::lock_guard lock(runtime.m_asyncSubmissionMutex);
                    require(runtime.m_asyncSubmissionReady,
                            "staged copies admit the next producer before the next Wait");
                }
                if (readyS1 && multiplier == 3 && id == multiplier + 1) {
                    // The simulated SDK returns immediately. Give the ready
                    // control an actually completed S2 as well as S1. The
                    // earlyPendingS2 control holds this same copy through End.
                    require(pending->tailValue == multiplier + 3 &&
                                completed(pending->consumer.load(), pending->tailValue, 1000),
                            "positive control must have S2 ready at the S2 decision");
                }
                if (split && id == multiplier + 1) {
                    firstHold->finish();
                    require(completed(pending->consumer.load(), multiplier + 2, 1000),
                            "S1 completes inside S2 Wait while S2 remains blocked");
                }
                if (late == LateB::pendingS2 && id == multiplier + 1)
                    StereoClock::time = runtime.xrTimeToOvrTime(first + id * period) + .001;
                if (pending && !synthesisInBegin && id == (multiplier == 4 && !readyS1 ? multiplier + 1 : multiplier)) {
                    const auto consumer = pending->consumer.load();
                    require(consumer && pending->firstValue == multiplier + 2, "S1 consumer signal was queued");
                    if (readyS1) {
                        const auto value = consumer->GetCompletedValue();
                        require(value >= pending->firstValue && value != UINT64_MAX,
                                "positive control must have S1 ready on entry");
                    } else if (!pendingBoth && !split)
                        require(completed(consumer, multiplier + (pendingS2 ? 2 : 1), 1000),
                                "earlier copies have completed ahead of the held role");
                }
                if (pending && !readyS1 && !tailWake && id == multiplier + heldSlots) {
                    // The successor Wait must open with S1 still blocked. At
                    // 4x the unready closed S1 can expire without a native call.
                    const auto consumer = pending->consumer.load();
                    const auto value = consumer ? consumer->GetCompletedValue() : UINT64_MAX;
                    pending->release();
                    const auto expected = multiplier + (pendingBoth ? 0 : (pendingS2 || split) ? 2 : 1);
                    require(pending->inserted && pending->firstValue == multiplier + 2 &&
                                (synthesisInBegin ? value <= expected : value == expected),
                            "synthetic copy is pending at the successor Wait");
                    require(completed(consumer, pending->tailValue, 1000),
                            "all queued copies ready when the successor Wait returns");
                }
                if (tailGate && id == 4) {
                    {
                        std::lock_guard lock(runtime.m_asyncSubmissionMutex);
                        require(!runtime.m_asyncSubmissionReady, "producer must remain closed during early staging");
                    }
                    stagedAtWait = tailGate->inserted && tailGate->tailValue == 5;
                    if (tail == TailCase::duringWait) {
                        std::lock_guard lock(resumeMutex);
                        enteredBegin = true;
                        resumeChanged.notify_all();
                    }
                    if (stagedAtWait && tail == TailCase::pending) {
                        require(completed(tailGate->consumer.load(), 4, 1000), "B settles before held S2");
                    }
                    if (stagedAtWait && tail != TailCase::pending) {
                        tailGate->release();
                        tailGate->mark(1);
                        require(tailGate->waitMarker(1, 1000), "S2 settles inside second Wait");
                    }
                }
                if (catchUp && !steady && id == static_cast<long long>(multiplier + 1)) {
                    std::unique_lock lock(resumeMutex);
                    require(resumeChanged.wait_for(lock, 5s, [&] { return resume; }),
                            "test releases the second native slot");
                }
                const auto time = lead && id < multiplier ? runtime.xrTimeToOvrTime(first + (id - 3) * period)
                                                          : runtime.xrTimeToOvrTime(first + id * period) - .003;
                StereoClock::time = (std::max)(StereoClock::time.load(), time);
                if (pending && multiplier < 4 && id == multiplier)
                    s1Start = std::chrono::steady_clock::now();
            };
            sdk.observeLayers = [&](const ovrLayerHeader* const* layers, unsigned count) {
                require(count == 1 && layers && layers[0], "a single stereo layer must reach each native End");
                Handoff handoff{endingId};
                handoff.submitTime = StereoClock::time;
                if (layers[0]->Type == ovrLayerType_EyeFovDepth) {
                    handoff.layer.EyeFovDepth = *reinterpret_cast<const ovrLayerEyeFovDepth*>(layers[0]);
                    handoff.depthIndex = lastCommitted(runtime.m_ovrSession, handoff.layer.EyeFovDepth.DepthTexture[0]);
                } else {
                    require(layers[0]->Type == ovrLayerType_EyeFov, "invalid stereo End layer type");
                    handoff.layer.EyeFov = *reinterpret_cast<const ovrLayerEyeFov*>(layers[0]);
                }
                handoff.colourIndex = lastCommitted(runtime.m_ovrSession, handoff.layer.EyeFov.ColorTexture[0]);
                ends.push_back(handoff);
                success(presentation.context->Signal(handoffFence.Get(), ends.size()), "native End GPU marker");
                presentation.context->Flush();
                if (tailGate && endingId == 3)
                    tailGate->armed = true;
                if (tailGate && tail != TailCase::punctual && endingId == 2)
                    StereoClock::time = runtime.xrTimeToOvrTime(first + 3 * period) + .000005;
                if (pending && endingId == multiplier - 1) {
                    // The S2 wake case starts after the next S1 expires.
                    StereoClock::time =
                        runtime.xrTimeToOvrTime(first + multiplier * period + (tailWake ? period / 2 : 0)) +
                        (late == LateB::ordinaryExpiry ? -.001 : .001);
                }
                if (slowEnd && endingId == 4) {
                    // S1 has just been submitted. Model a long native End
                    // during which the queued S3 copy can finish.
                    require(completed(handoffFence.Get(), ends.size()), "S3 copy settles inside the slow native End");
                    StereoClock::time = runtime.xrTimeToOvrTime(first + 6 * period) + .001;
                }
            };
            std::optional<ProducerHold> slow;
            auto stop = MakeScopeGuard([&] {
                try {
                    if (tailGate)
                        tailGate->release();
                    if (firstHold && firstHold->armed)
                        firstHold->finish();
                    if (pending && pending->resume)
                        SetEvent(pending->resume.get());
                    if (pending)
                        pending->release();
                    if (slow)
                        slow->finish();
                    resumeNative();
                    RuntimeInputRegression::stop(runtime, sdk);
                } catch (...) {
                    std::_Exit(4);
                }
            });

            FrameGenerationCadence cadence;
            FinalProjectionInput input;
            input.period = period;
            input.nrEnabled = nr;
            input.observeAutoDeadline = lead;
            std::array<std::vector<uint8_t>, 5> colours{scene(0), scene(8), scene(16), scene(24), scene(32)};
            if (testTail) {
                // Move the otherwise stationary right eye in the opposite direction.
                for (size_t i = 1; i < colours.size(); ++i) {
                    for (unsigned y = 0; y < height; ++y) {
                        auto begin = colours[i].begin() + (y * width + eyeWidth) * 4;
                        std::rotate(begin, begin + i * 8 * 4, begin + eyeWidth * 4);
                    }
                }
            }
            for (unsigned eye = 0; eye < 2; ++eye) {
                auto& view = input.views[eye];
                view.rect = {eye * eyeWidth, 0, eyeWidth, height};
                view.orientation[3] = 1;
                view.position[0] = eye ? .032f : -.032f;
                view.fov[0] = view.fov[3] = -.8f;
                view.fov[1] = view.fov[2] = .8f;
            }
            if (!warmup) {
                input.serial = 1;
                input.time = first - period;
                input.slots =
                    cadence.plan(cadence.reserve(0, first - multiplier * period, period, multiplier, 0), 0, false);
                input.colour[0] = input.colour[1] = source.texture(&colours[0]);
                OwnedFrameTransaction prime;
                success(runtime.m_frameGeneration->capture(input, prime), "prime real module history");
                source.await(*runtime.m_frameGeneration, prime);
                source.retire(*runtime.m_frameGeneration, prime);
            }

            RuntimeInputRegression::start(runtime);
            sdk.release();
            runtime.waitForAsyncSubmissionIdle();

            const auto layerFor = [&](unsigned group, unsigned bank) {
                ovrLayer_Union layer{};
                const auto time = runtime.xrTimeToOvrTime(input.time);
                layer.Header.Type = withDepth ? ovrLayerType_EyeFovDepth : ovrLayerType_EyeFov;
                layer.EyeFov.SensorSampleTime = time;
                for (unsigned eye = 0; eye < 2; ++eye) {
                    layer.EyeFov.RenderPose[eye].Orientation.w = 1;
                    layer.EyeFov.RenderPose[eye].Position.x = input.views[eye].position[0];
                    layer.EyeFov.RenderPose[eye].Position.y = float(group);
                }
                if (withDepth) {
                    auto& depth = runtime.m_fgDepthPresentationBanks[bank];
                    layer.EyeFovDepth.ProjectionDesc = {float(group + 2), .5f, 1.f};
                    const auto chain = depth.output.ovrSwapchain;
                    int index{};
                    require(OVR_SUCCESS(transport.acquireFrameGenerationDepthForWrite(chain, &index)),
                            "prior depth reservation was consumed or discarded");
                    if (testTail && group == 1) {
                        // Repeated unpublished depth writes must never rotate
                        // the native destination or the producer index.
                        for (unsigned discard = 0; discard < 4; ++discard) {
                            require(OVR_SUCCESS(transport.commit(chain)), "queue unpublished depth");
                            const auto unused = transport.prepare({chain}, input.serial);
                            int writer{}, native{};
                            require(OVR_FAILURE(transport.current(chain, &writer)), "reserved producer is unavailable");
                            transport.discardUncopiedFgDepth(unused);
                            require(OVR_SUCCESS(transport.acquireFrameGenerationDepthForWrite(chain, &writer)) &&
                                        writer == index,
                                    "discard preserves depth writer");
                            require(OVR_SUCCESS(
                                        ovr_GetTextureSwapChainCurrentIndex(runtime.m_ovrSession, chain, &native)) &&
                                        native == index,
                                    "discard preserves native destination");
                        }
                    }
                    depth.token = input.serial;
                    depth.preparedImage = index;
                    ComPtr<ID3D11Texture2D> image;
                    require(OVR_SUCCESS(transport.buffer(chain, index, IID_PPV_ARGS(&image))), "producer depth");
                    D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
                    desc.Format = DXGI_FORMAT_D32_FLOAT;
                    desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                    ComPtr<ID3D11DepthStencilView> view;
                    success(source.device->CreateDepthStencilView(image.Get(), &desc, &view), "producer depth view");
                    source.context->ClearDepthStencilView(view.Get(), D3D11_CLEAR_DEPTH, (group + 1) / 8.f, 0);
                    require(OVR_SUCCESS(transport.commit(chain)), "publish private depth image to transport");
                    runtime.m_fgDepthDelivery[bank] = transport.prepare({chain}, input.serial);
                }
                return layer;
            };

            const auto finishInput = [&] {
                ComPtr<ID3D11Fence> settled;
                success(source.device->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&settled)),
                        "create source readiness witness");
                success(source.context->Signal(settled.Get(), 1), "source finishes both pending inputs");
                source.context->Flush();
                require(completed(settled.Get(), 1), "the current stereo and depth become ready");
            };
            for (unsigned group = 0; group < (consecutive ? 4u : 3u); ++group) {
                const bool primeGroup = warmup && group == 0;
                const auto native = warmup ? (group ? 1 + multiplier * (group - 1) : 0) : multiplier * group;
                const auto priorEnds = ends.size();
                const unsigned groupSlots = primeGroup ? 1u : multiplier;
                auto reservation = cadence.reserve(0, first + native * period, period, groupSlots, native);
                if (latePrevious || autoRecovery) {
                    reservation.autoMode = multiplier;
                    reservation.autoGameplay = true;
                    reservation.autoNrEnabled = nr;
                }
                if (historyChange && group)
                    ++reservation.historyEpoch;
                const auto previous = input.time;
                input.serial = group + (warmup ? 1u : 2u);
                input.time = reservation.currentTarget;
                input.slots = cadence.plan(reservation, previous, !primeGroup);
                require(input.slots.count == groupSlots, "all configured presentation slots are reserved");
                input.colour[0] = input.colour[1] = source.texture(&colours[group + 1]);
                const bool gated = !steady && (group == 1 || (consecutive && group == 2));
                const bool checkLateB = latePrevious && group == 1;
                const bool releaseInBegin = checkLateB && synthesisInBegin;
                const bool pendingS1 = checkLateB && !readyS1;
                const unsigned skipped = gated && onlyB                                                  ? 3u
                                         : pendingS1 && multiplier == 4 && !deferredProbe                ? 1u
                                         : gated && groupSlots == 4 && !lead && !preDeadline && !slowEnd ? 2u
                                                                                                         : 0u;
                const bool lateEnd = gated && slowEnd;
                const bool paused = checkLateB && late == LateB::pausedAfterBegin;
                const unsigned omittedAfterFirst = paused ? 2u : lateEnd ? 1u : 0u;
                const unsigned expectedSlots = groupSlots - skipped - omittedAfterFirst;
                if (gated || releaseInBegin)
                    slow.emplace(source);
                std::unique_lock producer(runtime.m_fgContextMutex);
                OwnedFrameTransaction ticket;
                success(runtime.m_frameGeneration->capture(input, ticket), "capture changing real projection");
                if (checkLateB)
                    require(runtime.m_frameGeneration->copyStatus(ticket, FrameGenerationRole::synthetic1) ==
                                VDXRFG_E_REJECTED,
                            "an unqueued copy is not a live GPU dependency");
                require((ticket.ticket.prime != 0) == primeGroup &&
                            ticket.ticket.previous_serial + 1 == ticket.ticket.current_serial,
                        "ticket contains the expected live prime or consecutive pair");
                const auto captureBank = ticket.ticket.bank;
                const auto full = static_cast<ID3D12Fence*>(ticket.ticket.output_ready_fence);
                const auto fullValue = ticket.ticket.output_ready_value;
                const auto s1Value = ticket.firstSynthetic.fence ? ticket.firstSynthetic.value : fullValue;
                auto layer = layerFor(group, ticket.ticket.bank);
                if (withDepth)
                    runtime.m_fgDepthPresentationBanks[ticket.ticket.bank].token = ticket.ticket.token;
                if (!gated && !releaseInBegin)
                    source.gpu.wait(full, fullValue);
                else
                    require(slow->after->GetCompletedValue() == 0 && full->GetCompletedValue() < fullValue,
                            "slow current pair is still pending before publication");
                if ((checkLateB || (testTail && !gated)) && withDepth) {
                    // The full FG fence does not cover the later depth commands.
                    // Isolate the copy dependency from deferred input recovery.
                    finishInput();
                    require(transport.fgDepthReady(runtime.m_fgDepthDelivery[ticket.ticket.bank]),
                            "depth input precedes the late-B copy test");
                }
                if (lead && group <= 1) {
                    StereoClock::time = runtime.xrTimeToOvrTime(reservation.firstTarget - 3 * period);
                    if (gated) {
                        require(!ends.empty() && ends.back().submitTime <= StereoClock::time.load(),
                                "early S1 lead must follow the preceding B without rewinding time");
                        LeadSignal::armedThread = submissionThread.load();
                    }
                } else if (!checkLateB) {
                    StereoClock::time = runtime.xrTimeToOvrTime(reservation.firstTarget + skipped * period) +
                                        (gated && !preDeadline && !slowEnd ? (testTail ? .000017 : .001) : -.003);
                }
                if (checkLateB && split)
                    firstHold.emplace(presentation.device.Get(), presentation.context.Get(), source.gpu.device.Get());
                if (checkLateB && pendingBoth)
                    success(presentation.context->Wait(pending->held.Get(), 1), "hold both real and synthetic copies");
                if (checkLateB)
                    pending->armed = true; // After the previous group's pixel readback, before publishing B.
                {
                    std::lock_guard lock(runtime.m_asyncSubmissionMutex);
                    runtime.m_fgReservationForSubmission = reservation;
                    runtime.m_fgTransactionForSubmission = std::move(ticket);
                    runtime.m_layersForAsyncSubmission.assign(1, layer);
                    runtime.m_asyncNextFrameId = input.serial;
                    runtime.m_asyncSubmissionReady = false;
                    runtime.m_asyncSubmissionCondVar.notify_all();
                }
                producer.unlock();

                const auto makeInputReady = [&] {
                    slow->finish();
                    slow.reset();
                    source.gpu.wait(full, fullValue);
                    finishInput();
                    resumeNative();
                };
                if (gated && lead) {
                    require(WaitForSingleObject(leadSignal->event.get(), 2000) == WAIT_OBJECT_0,
                            "early Auto S1 uses a completion event with the producer still gated");
                    const auto fence = LeadSignal::observedFence.load();
                    require(!enteredNative && fence && LeadSignal::observedValue == s1Value &&
                                fence->GetCompletedValue() < s1Value,
                            "pending S1 value registered before native Wait or Begin");
                    require(slow->after->GetCompletedValue() == 0, "registration precedes producer progress");
                    if (autoCase == AutoCase::leadReady)
                        makeInputReady();
                    else
                        // Freeze one microsecond beyond the one-period allowance.
                        StereoClock::time = runtime.xrTimeToOvrTime(reservation.firstTarget - 2 * period + 1'000);
                }
                if (lateEnd || releaseInBegin) {
                    {
                        std::unique_lock lock(resumeMutex);
                        require(resumeChanged.wait_for(lock, 3s, [&] { return enteredBegin; }),
                                "presentation enters the first Begin with the current NR input still pending");
                    }
                    require(slow->after->GetCompletedValue() == 0 && full->GetCompletedValue() < fullValue,
                            "the interim late-input classification is genuine");
                    makeInputReady();
                }
                if (checkLateB && (duringWait || tailWake)) {
                    require(WaitForSingleObject(pending->registered.get(), 3000) == WAIT_OBJECT_0,
                            "the selected copy registers a completion event");
                    const auto expectedPrior = priorEnds + (tailWake ? 1u : 0u);
                    require(ends.size() == expectedPrior, "registration precedes the intended handoff");
                    // Presenter is paused after registration. The producer
                    // must already be admitted and able to take its own lock.
                    std::unique_lock nextProducer(runtime.m_fgContextMutex, std::try_to_lock);
                    require(nextProducer.owns_lock(), "copy registration still holds the producer lock");
                    {
                        std::lock_guard state(runtime.m_asyncSubmissionMutex);
                        require(runtime.m_asyncSubmissionReady, "admission precedes the wait");
                    }
                    pending->release();
                    require(completed(pending->consumer.load(), pending->tailValue, 1000),
                            "the queued synthetic copies finish before the worker resumes");
                    if (late == LateB::graceWake)
                        StereoClock::time = runtime.xrTimeToOvrTime(reservation.firstTarget) + .006;
                    if (late == LateB::expiredWake)
                        StereoClock::time = runtime.xrTimeToOvrTime(reservation.firstTarget + period / 2 + 1'010'000);
                    require(SetEvent(pending->resume.get()), "deliver the completion to the worker");
                    require(sdk.waitFor([&] { return ends.size() > expectedPrior; }),
                            "the worker hands off the selected image independently of the admitted producer");
                    require(pending->registrations == 1, "one registration for the selected consumer value");
                }
                if (gated && tailGate) {
                    {
                        std::unique_lock lock(resumeMutex);
                        require(resumeChanged.wait_for(lock, 3s, [&] { return enteredBegin; }),
                                "worker reaches first replay with input held");
                    }
                    require(full->GetCompletedValue() < fullValue && slow->after->GetCompletedValue() == 0,
                            "current source still unavailable at S1");
                    makeInputReady();
                } else if (gated && !lateEnd && autoCase != AutoCase::leadReady) {
                    require(sdk.waitFor([&] { return ends.size() > priorEnds; }),
                            "first eligible native slot still presents promptly");
                    const bool progressed = !onlyB && completed(handoffFence.Get(), priorEnds + 1, 1000);
                    require(slow->after->GetCompletedValue() == 0 && full->GetCompletedValue() < fullValue,
                            "NR-backed input remains gated at the first missed presentation deadline");
                    if (nr && !historyChange) {
                        require(onlyB || progressed, "late NR must not block the presentation queue before replay");
                        const unsigned replayed = catchUp ? 1u : autoRecovery ? expectedSlots - 1 : expectedSlots;
                        require(sdk.waitFor([&] { return ends.size() >= priorEnds + replayed; }),
                                "every missed slot presents the retained frame");
                        require(completed(handoffFence.Get(), priorEnds + replayed, 1000) &&
                                    slow->after->GetCompletedValue() == 0 && full->GetCompletedValue() < fullValue,
                                "all replay markers complete while the current NR pair and copies remain pending");
                        if (autoRecovery && !catchUp) {
                            require(sdk.waitFor([&] { return ends.size() >= priorEnds + expectedSlots; }),
                                    "Auto submits a fresh B behind the GPU dependency without a CPU wait");
                            require(handoffFence->GetCompletedValue() == priorEnds + replayed,
                                    "only B waits for the new NR pair");
                        }
                        const auto& committed = ends[autoRecovery ? priorEnds - 1 : warmup ? 0u : multiplier - 1];
                        if (preDeadline) {
                            require(ends[priorEnds].submitTime < runtime.xrTimeToOvrTime(reservation.firstTarget),
                                    "a pending NR frame can reuse the last pair during the native render lead");
                        }
                        for (unsigned slot = 0; slot < replayed; ++slot) {
                            const auto& repeated = ends[priorEnds + slot];
                            require(repeated.layer.EyeFov.ColorTexture[0] == committed.layer.EyeFov.ColorTexture[0] &&
                                        repeated.layer.EyeFov.ColorTexture[1] ==
                                            committed.layer.EyeFov.ColorTexture[1] &&
                                        repeated.colourIndex == committed.colourIndex,
                                    "replay uses the last committed stereo colour, without a new commit");
                            require(repeated.layer.EyeFov.SensorSampleTime == committed.layer.EyeFov.SensorSampleTime,
                                    "stereo replay preserves the original sensor sample time");
                            for (unsigned eye = 0; eye < 2; ++eye) {
                                require(repeated.layer.EyeFov.RenderPose[eye].Position.y ==
                                                committed.layer.EyeFov.RenderPose[eye].Position.y &&
                                            repeated.layer.EyeFov.RenderPose[eye].Position.x ==
                                                committed.layer.EyeFov.RenderPose[eye].Position.x,
                                        "stereo replay keeps both original render poses");
                            }
                            if (withDepth)
                                require(repeated.layer.Header.Type == ovrLayerType_EyeFovDepth &&
                                            repeated.layer.EyeFovDepth.DepthTexture[0] ==
                                                committed.layer.EyeFovDepth.DepthTexture[0] &&
                                            repeated.layer.EyeFovDepth.DepthTexture[1] ==
                                                committed.layer.EyeFovDepth.DepthTexture[1] &&
                                            repeated.depthIndex == committed.depthIndex &&
                                            repeated.layer.EyeFovDepth.ProjectionDesc.Projection22 ==
                                                committed.layer.EyeFovDepth.ProjectionDesc.Projection22,
                                        "stereo replay retains the exact depth chain, image and projection");
                        }
                    } else {
                        require(!progressed, "NR-off or changed history uses the original current-B path");
                        std::lock_guard lock(sdk.mutex);
                        const auto& current = ends[priorEnds];
                        const auto& previous = ends[multiplier - 1];
                        require(current.layer.EyeFov.SensorSampleTime == layer.EyeFov.SensorSampleTime &&
                                    (current.layer.EyeFov.ColorTexture[0] != previous.layer.EyeFov.ColorTexture[0] ||
                                     current.colourIndex != previous.colourIndex),
                                "control case uses a fresh commit rather than replaying the previous stereo");
                    }
                    if (catchUp) {
                        makeInputReady();
                    } else {
                        slow->finish();
                        slow.reset();
                    }
                }
                if (checkLateB && failedRead) {
                    {
                        std::unique_lock lock(runtime.m_asyncSubmissionMutex);
                        require(runtime.m_asyncSubmissionCondVar.wait_for(
                                    lock, 2s, [&] { return runtime.m_asyncSubmissionError != nullptr; }),
                                "failed post-Begin fence read must stop the worker");
                        require(!pending->failNextWorkerRead && !runtime.m_asyncSubmissionReady &&
                                    runtime.m_fgFailedTransaction.ticket.token && ends.size() == priorEnds,
                                "failure must retain the ticket and close admission without replaying");
                    }
                    pending->armed = false;
                    pending->release();
                    runtime.m_asyncSubmissionThread.join();
                    require(completed(pending->consumer.load(), pending->tailValue, 1000),
                            "the real GPU queue drains after the injected read failure");
                    require(!runtime.m_frameGeneration->initialized() &&
                                runtime.m_frameGeneration->shutdown() == VDXRFG_E_POISONED,
                            "the failed read must leave the graph poisoned after the fault clears");
                    runtime.m_frameGeneration.reset();
                    std::cout << "PASS: failed consumer fence read aborts late-B recovery before End\n";
                    return;
                }
                const bool ended = sdk.waitFor([&] { return ends.size() >= priorEnds + expectedSlots; });
                if (checkLateB) {
                    pending->armed = false;
                    if (!ended) {
                        pending->release();
                        std::lock_guard state(runtime.m_asyncSubmissionMutex);
                        if (runtime.m_asyncSubmissionError)
                            std::rethrow_exception(runtime.m_asyncSubmissionError);
                    }
                    require(ended, "late S1 blocked the next native Wait behind its copy");
                }
                if (!ended && (slowEnd || testTail)) {
                    {
                        std::lock_guard lock(sdk.mutex);
                        for (const auto& handoff : ends)
                            std::cerr << "observed native End " << handoff.id << std::endl;
                    }
                    std::lock_guard lock(runtime.m_asyncSubmissionMutex);
                    if (runtime.m_asyncSubmissionError)
                        std::rethrow_exception(runtime.m_asyncSubmissionError);
                }
                require(ended, "all eligible original native cycles ended");
                require(completed(handoffFence.Get(), priorEnds + expectedSlots),
                        "actual presentation queue completed all Ends");
                {
                    std::unique_lock lock(runtime.m_asyncSubmissionMutex);
                    require(runtime.m_asyncSubmissionCondVar.wait_for(
                                lock,
                                4s,
                                [&] { return runtime.m_asyncSubmissionError || !runtime.m_fgActiveSubmission; }) &&
                                !runtime.m_asyncSubmissionError,
                            "all selected slots and queued owners retire without worker failure");
                }
                require(ends.size() == priorEnds + expectedSlots, "expired 4x slots cannot submit extra Ends");
                if (gated && autoRecovery && skipped) {
                    for (unsigned slot = 0; slot < skipped; ++slot) {
                        const auto id = static_cast<long long>(native + slot);
                        require(std::find(sdk.waitedIds.begin(), sdk.waitedIds.end(), id) == sdk.waitedIds.end() &&
                                    std::find(sdk.begunIds.begin(), sdk.begunIds.end(), id) == sdk.begunIds.end(),
                                "expired synthetic slots must not open native cycles before B");
                    }
                }
                for (unsigned slot = 0; slot < expectedSlots; ++slot) {
                    const auto expectedId = native + skipped + slot + (slot ? omittedAfterFirst : 0u);
                    require(ends[priorEnds + slot].id == expectedId,
                            "remaining native IDs retain their original ordering");
                }
                if (lateEnd) {
                    require(ends[priorEnds].layer.EyeFov.ColorTexture[0] ==
                                runtime.m_fgPresentationBanks[0][0].ovrSwapchain,
                            "input recovered during the first Begin preserves valid S1");
                    require(std::find(sdk.waitedIds.begin(), sdk.waitedIds.end(), 5) == sdk.waitedIds.end() &&
                                std::find(sdk.begunIds.begin(), sdk.begunIds.end(), 5) == sdk.begunIds.end(),
                            "expired S2 has no native Wait or Begin after the slow S1 End");
                }
                if (releaseInBegin && readyS1)
                    require(pending->firstValue == multiplier + 2, "the late source actually reached S1 copy");
                if (checkLateB &&
                    (late == LateB::graceReady || late == LateB::graceSource || late == LateB::graceWake)) {
                    const auto sent = runtime.ovrTimeToXrTime(ends[priorEnds].submitTime);
                    const auto midpoint = reservation.firstTarget + period / 2;
                    require(midpoint <= sent && sent < midpoint + 1'000'000,
                            "fresh S1 must land inside the grace window");
                }
                if (pendingS1 || (checkLateB && (expiredInBegin || late == LateB::expiredWake || replayStaged))) {
                    if (multiplier < 4 || replayStaged || deferredProbe) {
                        const auto begin = pendingS2 ? 1u : 0u;
                        const auto& last = ends[priorEnds + begin - 1];
                        if (pendingS2)
                            require(last.layer.EyeFov.ColorTexture[0] ==
                                        runtime.m_fgPresentationBanks[0][0].ovrSwapchain,
                                    "S1 is still delivered when only S2 is held");
                        for (unsigned index = begin; index < heldSlots; ++index) {
                            const auto& held = ends[priorEnds + index];
                            const auto bytes = withDepth ? sizeof(ovrLayerEyeFovDepth) : sizeof(ovrLayerEyeFov);
                            require(held.colourIndex == last.colourIndex && held.depthIndex == last.depthIndex &&
                                        !std::memcmp(&held.layer, &last.layer, bytes),
                                    "recovery repeats the most recent intact stereo projection and pose");
                        }
                    } else {
                        require(std::find(sdk.waitedIds.begin(), sdk.waitedIds.end(), native) == sdk.waitedIds.end() &&
                                    std::find(sdk.begunIds.begin(), sdk.begunIds.end(), native) == sdk.begunIds.end(),
                                "an unopened expired 4x S1 must have no Wait or Begin");
                    }
                    if (paused) {
                        for (auto id : {native + 1, native + 2})
                            require(std::find(sdk.waitedIds.begin(), sdk.waitedIds.end(), id) == sdk.waitedIds.end() &&
                                        std::find(sdk.begunIds.begin(), sdk.begunIds.end(), id) == sdk.begunIds.end(),
                                    "a pause after Begin must not reopen expired S2 or S3");
                    }
                    for (unsigned slot = paused ? multiplier - 1 : heldSlots; slot + 1 < multiplier; ++slot) {
                        const auto role = slot == 2 ? 3u : slot;
                        require(ends[priorEnds + slot - skipped].layer.EyeFov.ColorTexture[0] ==
                                    runtime.m_fgPresentationBanks[0][role].ovrSwapchain,
                                "S1 recovery retains the later generated roles");
                    }
                } else if (group == 0 || steady || (autoRecovery && (!gated || autoCase == AutoCase::leadReady))) {
                    const auto& presentationBank = runtime.m_fgPresentationBanks[0];
                    for (unsigned slot = 0; slot + 1 < groupSlots; ++slot) {
                        const unsigned role = slot == 2 ? 3u : slot;
                        require(ends[priorEnds + slot].layer.EyeFov.ColorTexture[0] ==
                                    presentationBank[role].ovrSwapchain,
                                "healthy delivery submits every intended synthetic role before B");
                    }
                }
                if (testTail && group) {
                    const auto& before = ends[priorEnds - 1];
                    const auto& initial = ends[priorEnds];
                    const auto& second = ends[priorEnds + 1];
                    const auto& last = ends[priorEnds + 2];
                    const auto s2Chain = runtime.m_fgPresentationBanks[0][1].ovrSwapchain;
                    const auto bChain = runtime.m_fgPresentationBanks[captureBank][2].ovrSwapchain;
                    const bool sameBank = before.layer.EyeFov.ColorTexture[0] == bChain;
                    if (sameBank) {
                        require(before.colourIndex != last.colourIndex, "B must rotate to a different colour index");
                        if (withDepth)
                            require(before.depthIndex != last.depthIndex, "B must rotate to a different depth index");
                    }
                    const bool prior = second.layer.EyeFov.ColorTexture[0] == before.layer.EyeFov.ColorTexture[0] &&
                                       second.colourIndex == before.colourIndex;
                    const bool haveS2 = second.layer.EyeFov.ColorTexture[0] == s2Chain;
                    const bool rejected = gated && (tail == TailCase::pending || tail == TailCase::expired ||
                                                    tail == TailCase::crossing || tail == TailCase::hidden);
                    const bool needS2 = !rejected;
                    if (gated && tailGate) {
                        std::cout << "TAIL staged=" << stagedAtWait << " S2=" << haveS2 << " prior=" << prior
                                  << " registrations=" << tailGate->registrations << " bank=" << captureBank
                                  << " rotated=" << sameBank << " admitted=" << admittedAtEnd << std::endl;
                        require(!tailGate->registrations, "no new S2 CPU fence wait");
                    }
                    if (gated && tailGate) {
                        if (tail == TailCase::duringWait)
                            require(!stagedAtWait && stagedAtBegin, "input finished in Wait, staged before Begin");
                        if (needS2)
                            require(admittedAtEnd, "recovered S2 admits the next producer before End");
                        if (!autoRecovery && tail == TailCase::pending)
                            require(!admittedAtEnd, "busy S2 must not admit a producer ahead of fallback");
                    }
                    for (unsigned eye = 0; eye < 2; ++eye) {
                        if (gated) {
                            require(initial.layer.EyeFov.ColorTexture[eye] == before.layer.EyeFov.ColorTexture[eye] &&
                                        initial.colourIndex == before.colourIndex &&
                                        initial.layer.EyeFov.SensorSampleTime == before.layer.EyeFov.SensorSampleTime &&
                                        initial.layer.EyeFov.RenderPose[eye].Position.y ==
                                            before.layer.EyeFov.RenderPose[eye].Position.y,
                                    "replay both eyes with the original stamp and pose");
                            if (withDepth)
                                require(initial.layer.EyeFovDepth.DepthTexture[eye] ==
                                                before.layer.EyeFovDepth.DepthTexture[eye] &&
                                            initial.depthIndex == before.depthIndex,
                                        "preserve preceding depth");
                        } else
                            require(initial.layer.EyeFov.ColorTexture[eye] ==
                                        runtime.m_fgPresentationBanks[0][0].ovrSwapchain,
                                    "next intact group must resume S1");
                        require(last.layer.EyeFov.ColorTexture[eye] == bChain, "real B uses current bank");
                        if (needS2 || haveS2) {
                            require(second.layer.Header.Type == ovrLayerType_EyeFov &&
                                        second.layer.EyeFov.ColorTexture[eye] == s2Chain &&
                                        second.layer.EyeFov.SensorSampleTime == layer.EyeFov.SensorSampleTime &&
                                        second.layer.EyeFov.RenderPose[eye].Position.y == float(group) &&
                                        second.layer.EyeFov.Viewport[eye].Pos.x == int(eye * eyeWidth),
                                    "recover S2 at its own slot with matching eye and pose");
                        } else if (prior) {
                            require(autoRecovery &&
                                        second.layer.EyeFov.ColorTexture[eye] ==
                                            before.layer.EyeFov.ColorTexture[eye] &&
                                        second.layer.EyeFov.SensorSampleTime == before.layer.EyeFov.SensorSampleTime,
                                    "Auto replay keeps previous B metadata");
                            require(std::memcmp(&second.layer.EyeFov.RenderPose[eye],
                                                &before.layer.EyeFov.RenderPose[eye],
                                                sizeof(ovrPosef)) == 0,
                                    "Auto replay keeps both previous B poses");
                            if (withDepth)
                                require(second.layer.Header.Type == ovrLayerType_EyeFovDepth &&
                                            second.layer.EyeFovDepth.DepthTexture[eye] ==
                                                before.layer.EyeFovDepth.DepthTexture[eye] &&
                                            second.depthIndex == before.depthIndex,
                                        "second replay retains both eyes of previous depth");
                        } else {
                            require(second.layer.EyeFov.ColorTexture[eye] == bChain &&
                                        second.colourIndex == last.colourIndex,
                                    "B fallback cannot commit twice");
                        }
                    }
                    if (gated) {
                        // Verify the replayed image again after current B has
                        // committed. A chain/index check alone misses overwrites.
                        ComPtr<ID3D11Texture2D> old;
                        require(OVR_SUCCESS(ovr_GetTextureSwapChainBufferDX(runtime.m_ovrSession,
                                                                            before.layer.EyeFov.ColorTexture[0],
                                                                            before.colourIndex,
                                                                            IID_PPV_ARGS(&old))),
                                "read retained real image after advancing B");
                        require(presentation.read(old.Get()) == colours[group], "retained stereo pixels unchanged");
                        if (withDepth) {
                            ComPtr<ID3D11Texture2D> depth;
                            require(
                                OVR_SUCCESS(ovr_GetTextureSwapChainBufferDX(runtime.m_ovrSession,
                                                                            before.layer.EyeFovDepth.DepthTexture[0],
                                                                            before.depthIndex,
                                                                            IID_PPV_ARGS(&depth))),
                                "read retained depth image after advancing B");
                            const auto bytes = presentation.read(depth.Get());
                            for (size_t offset = 0; offset < bytes.size(); offset += sizeof(float)) {
                                float value{};
                                std::memcpy(&value, bytes.data() + offset, sizeof(value));
                                require(value == group / 8.f, "retained stereo depth unchanged");
                            }
                        }
                    }
                    if (rejected)
                        require(!haveS2 && prior == (autoRecovery && tail != TailCase::hidden),
                                "reject unqualified S2");
                    if (gated && tailGate)
                        require(stagedAtWait == (tail != TailCase::hidden && tail != TailCase::duringWait),
                                "stage only after a visible replay and with both sources ready");
                    if (haveS2) {
                        ComPtr<ID3D11Texture2D> synthetic;
                        require(OVR_SUCCESS(ovr_GetTextureSwapChainBufferDX(
                                    runtime.m_ovrSession, s2Chain, second.colourIndex, IID_PPV_ARGS(&synthetic))),
                                "read actual submitted S2 index");
                        auto pixels = presentation.read(synthetic.Get());
                        require(pixels != colours[group] && pixels != colours[group + 1], "distinct generated pixels");
                        std::ofstream out("s2-" + std::to_string(group) + ".rgba", std::ios::binary);
                        out.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
                        out.close();
                        require(out.good(), "save both committed eye regions for comparison");
                    }
                } else if (gated && catchUp && autoRecovery && multiplier >= 3)
                    require(ends[priorEnds + 1].layer.EyeFov.ColorTexture[0] ==
                                runtime.m_fgPresentationBanks[0][1].ovrSwapchain,
                            "Auto can deliver a ready S2 after an S1 replay");
                else if (gated && catchUp)
                    require(ends[priorEnds + 1].layer.EyeFov.SensorSampleTime == layer.EyeFov.SensorSampleTime,
                            "fresh B takes over at the next slot once input is ready");
                if (!gated || catchUp || lateEnd || autoRecovery) {
                    const auto& last = ends[priorEnds + expectedSlots - 1];
                    require(last.layer.EyeFov.SensorSampleTime == layer.EyeFov.SensorSampleTime,
                            "fresh current real frame appears after release");
                    const auto chain = last.layer.EyeFov.ColorTexture[0];
                    require(chain == last.layer.EyeFov.ColorTexture[1], "packed two-eye colour is one selected image");
                    ComPtr<ID3D11Texture2D> colour;
                    require(OVR_SUCCESS(ovr_GetTextureSwapChainBufferDX(
                                runtime.m_ovrSession, chain, last.colourIndex, IID_PPV_ARGS(&colour))),
                            "read exact committed real image");
                    require(presentation.read(colour.Get()) == colours[group + 1],
                            "fresh stereo pixels match both eyes");
                    if (withDepth) {
                        ComPtr<ID3D11Texture2D> depth;
                        require(OVR_SUCCESS(ovr_GetTextureSwapChainBufferDX(runtime.m_ovrSession,
                                                                            last.layer.EyeFovDepth.DepthTexture[0],
                                                                            last.depthIndex,
                                                                            IID_PPV_ARGS(&depth))),
                                "read exact committed depth image");
                        const auto bytes = presentation.read(depth.Get());
                        for (size_t offset = 0; offset < bytes.size(); offset += sizeof(float)) {
                            float value{};
                            std::memcpy(&value, bytes.data() + offset, sizeof(value));
                            require(value == (group + 1) / 8.f, "fresh stereo depth texels match the producing frame");
                        }
                    }
                }
            }
            if (latePrevious && multiplier < 4)
                std::cout << "S1_WALL_MS " << s1WallMs << '\n';
            std::cout << "PASS: production " << multiplier << "x worker "
                      << (latePrevious    ? "keeps the next native slot independent of overdue S1"
                          : steady || !nr ? "retains ordinary FG behavior"
                          : historyChange ? "uses the current frame after a history change"
                          : slowEnd       ? "recovers 4x input then skips the expired S2 native cycle"
                                          : "replays completed stereo and returns to fresh delivery")
                      << (withDepth ? " with synchronized depth" : " colour-only") << '\n';
        }
    };
} // namespace virtualdesktop_openxr

int wmain(int argc, wchar_t** argv) {
    try {
        require(argc == 4 || argc == 5 || argc == 8,
                "usage: nr_fg_retained_stereo_regression OVRNULL_DIRECTORY FG_DLL "
                "colour|depth|consecutive|catch-up|auto-starvation|auto-colour|auto-catch|auto-lead|auto-expiry|auto-"
                "only-b|"
                "pre-deadline|history-change|nr-off|steady|warmup|slow-end|"
                "late-b-nr-on|late-b-nr-off|late-b-depth|late-b-ready-on|late-b-ready-off|"
                "late-b-both-on|late-b-both-off|late-b-begin|late-b-begin-on|late-b-begin-ready|"
                "late-b-begin-expired|late-b-tail-on|late-b-tail-off|late-b-tail-s2|late-b-tail-direct|"
                "late-b-tail-split|late-b-tail-early|late-b-ready-depth|late-b-failed-read|"
                "late-b-begin-wake|late-b-begin-expired-wake|late-b-begin-tight-wake|late-b-tail-wake|"
                "late-b-begin-grace-ready|late-b-begin-grace-source|late-b-begin-grace-wake|"
                "late-b-begin-grace-ready-off|late-b-begin-grace-busy|late-b-begin-grace-busy-off|"
                "late-b-begin-grace-failed-read|late-b-begin-ordinary-expiry|late-b-begin-staged-expiry|"
                "late-b-tail-staged|late-b-paused-after-begin [2|3|4] "
                "[early|punctual|pending|expired|crossing|late-ready|normal|during-wait|hidden 90|120 colour|depth]");
        const std::wstring mode = argv[3];
        using virtualdesktop_openxr::LateB;
        LateB late = LateB::none;
        if (mode == L"late-b-nr-on" || mode == L"late-b-nr-off" || mode == L"late-b-depth")
            late = LateB::pendingS1;
        if (mode == L"late-b-ready-on" || mode == L"late-b-ready-off" || mode == L"late-b-ready-depth")
            late = LateB::readyS1;
        if (mode == L"late-b-both-on" || mode == L"late-b-both-off")
            late = LateB::pendingBoth;
        if (mode == L"late-b-begin" || mode == L"late-b-begin-on")
            late = LateB::synthesisInBegin;
        if (mode == L"late-b-begin-ready")
            late = LateB::readyInBegin;
        if (mode == L"late-b-begin-expired")
            late = LateB::expiredInBegin;
        if (mode == L"late-b-begin-wake")
            late = LateB::wake;
        if (mode == L"late-b-begin-expired-wake")
            late = LateB::expiredWake;
        if (mode == L"late-b-begin-tight-wake")
            late = LateB::tightWake;
        if (mode == L"late-b-begin-grace-ready" || mode == L"late-b-begin-grace-ready-off")
            late = LateB::graceReady;
        if (mode == L"late-b-begin-grace-source")
            late = LateB::graceSource;
        if (mode == L"late-b-begin-grace-wake")
            late = LateB::graceWake;
        if (mode == L"late-b-begin-grace-busy" || mode == L"late-b-begin-grace-busy-off")
            late = LateB::graceBusy;
        if (mode == L"late-b-begin-grace-failed-read")
            late = LateB::graceFailedRead;
        if (mode == L"late-b-begin-ordinary-expiry")
            late = LateB::ordinaryExpiry;
        if (mode == L"late-b-begin-staged-expiry")
            late = LateB::stagedExpiry;
        if (mode == L"late-b-tail-staged")
            late = LateB::stagedThroughS2;
        if (mode == L"late-b-tail-on" || mode == L"late-b-tail-off")
            late = LateB::throughS2;
        if (mode == L"late-b-tail-s2")
            late = LateB::pendingS2;
        if (mode == L"late-b-tail-early")
            late = LateB::earlyPendingS2;
        if (mode == L"late-b-tail-wake")
            late = LateB::tailWake;
        if (mode == L"late-b-tail-direct")
            late = LateB::directS2;
        if (mode == L"late-b-tail-split")
            late = LateB::split;
        if (mode == L"late-b-failed-read")
            late = LateB::failedRead;
        if (mode == L"late-b-paused-after-begin")
            late = LateB::pausedAfterBegin;
        const bool latePrevious = late != LateB::none;
        const unsigned multiplier = argc >= 5 ? std::stoul(argv[4]) : 3;
        using virtualdesktop_openxr::TailCase;
        TailCase tail = TailCase::none;
        unsigned rate = 90;
        if (argc == 8) {
            const std::wstring scenario = argv[5];
            rate = std::stoul(argv[6]);
            require(multiplier == 3 && (mode == L"auto-catch" || mode == L"catch-up") && (rate == 90 || rate == 120) &&
                        (std::wstring(argv[7]) == L"colour" || std::wstring(argv[7]) == L"depth"),
                    "invalid 3x tail case");
            if (scenario == L"early")
                tail = TailCase::early;
            else if (scenario == L"late-ready")
                tail = TailCase::lateReady;
            else if (scenario == L"punctual")
                tail = TailCase::punctual;
            else if (scenario == L"crossing" && mode == L"catch-up")
                tail = TailCase::crossing;
            else if (scenario == L"normal")
                tail = TailCase::normal;
            else if (scenario == L"pending")
                tail = TailCase::pending;
            else if (scenario == L"expired")
                tail = TailCase::expired;
            else if (scenario == L"during-wait")
                tail = TailCase::duringWait;
            else if (scenario == L"hidden")
                tail = TailCase::hidden;
            else
                require(false, "invalid tail condition");
        }
        require(multiplier >= 2 && multiplier <= 4, "supported multiplier");
        using virtualdesktop_openxr::AutoCase;
        const auto autoCase = mode == L"auto-starvation" || mode == L"auto-colour" ? AutoCase::starvation
                              : mode == L"auto-catch"                              ? AutoCase::catchUp
                              : mode == L"auto-lead"                               ? AutoCase::leadReady
                              : mode == L"auto-expiry"                             ? AutoCase::leadExpires
                              : mode == L"auto-only-b"                             ? AutoCase::onlyB
                                                                                   : AutoCase::none;
        const bool autoRecovery = autoCase != AutoCase::none;
        require(autoCase != AutoCase::onlyB || multiplier == 4, "only 4x can skip all unopened synthetic slots");
        require(autoRecovery || mode == L"colour" || mode == L"depth" || mode == L"consecutive" ||
                    mode == L"catch-up" || mode == L"pre-deadline" || mode == L"history-change" || mode == L"nr-off" ||
                    mode == L"steady" || mode == L"warmup" || mode == L"slow-end" || latePrevious,
                "valid regression mode");
        require(multiplier != 4 || (mode != L"catch-up" && mode != L"history-change"),
                "four-slot expiration is exercised separately from partial recovery");
        require(mode != L"slow-end" || multiplier == 4, "slow-end requires the 4x closed-slot scheduler");
        require(late != LateB::pausedAfterBegin || multiplier == 4, "S2 and S3 skip requires 4x");
        require(mode.find(L"late-b-begin") != 0 || multiplier != 4 || late == LateB::graceReady ||
                    mode == L"late-b-begin-grace-busy" || late == LateB::graceFailedRead ||
                    late == LateB::ordinaryExpiry || late == LateB::stagedExpiry,
                "4x can skip an unopened S1 before Begin");
        require(late != LateB::failedRead || multiplier < 4, "4x skips the unopened S1");
        require(mode.find(L"late-b-tail") != 0 || multiplier == 3, "only 3x has an obligatory S2 after overdue S1");
        virtualdesktop_openxr::RuntimeFrameGenerationRegression::retainedStereo(
            argv[1],
            argv[2],
            mode != L"nr-off" && mode != L"late-b-nr-off" && mode != L"late-b-ready-off" &&
                mode != L"late-b-both-off" && mode != L"late-b-begin" && mode != L"late-b-tail-off" &&
                late != LateB::readyInBegin && late != LateB::expiredInBegin && late != LateB::directS2 &&
                late != LateB::graceSource && late != LateB::ordinaryExpiry &&
                mode != L"late-b-begin-grace-ready-off" && mode != L"late-b-begin-grace-busy-off",
            argc == 8 ? std::wstring(argv[7]) == L"depth"
                      : (autoRecovery && mode != L"auto-colour") || mode == L"depth" || mode == L"consecutive" ||
                            mode == L"catch-up" || mode == L"warmup" || mode == L"late-b-depth" ||
                            mode == L"late-b-ready-depth",
            mode == L"consecutive" || autoCase == AutoCase::starvation,
            mode == L"history-change",
            mode == L"catch-up" || mode == L"auto-catch",
            mode == L"pre-deadline" || (mode == L"auto-catch" && multiplier == 4),
            tail == TailCase::normal || mode == L"steady" || (mode == L"nr-off" && multiplier == 4) || latePrevious,
            mode == L"warmup",
            mode == L"slow-end",
            autoCase,
            multiplier,
            late,
            tail,
            rate);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
