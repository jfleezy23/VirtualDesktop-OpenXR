#pragma once

#include "auto_fg_policy.h"
#include "frame_generation_pacing.h"
#include <optional>

namespace virtualdesktop_openxr {
    struct AutoFgReadyS1 {
        uint64_t serial{};
        double seconds{};
    };

    // End returns measure PC handoffs. Neither this clock nor the native target proves headset scanout.
    struct AutoFgEnd {
        double seconds{}, target{}, sdkMs{};
        uint64_t serial{};
        unsigned role{}, slot{};
        bool expectedRole{}, visible{}, currentReal{}, replay{};
        AutoFgReadyS1 readyS1{};
    };

    enum class AutoFgSource { unknown, ready, late };

    // Worker-local history. The owner of the published fence outlives this submission worker.
    // A completed earlier frame is evidence about queue debt, never a release of a GPU resource.
    struct NativePrimeFenceSample {
        uint64_t value{}, serial{}, history{};
        uintptr_t domain{};
        int64_t period{};
        double issued{};

        static NativePrimeFenceSample from(const PredictionReservation& r, const AutoFgEnd& end, unsigned count) {
            if (!r.valid || !r.shouldRender || r.autoMode != 1 || r.multiplier != 1 || r.autoNrEnabled ||
                !r.autoGameplay || count != 1 || !end.visible || !end.expectedRole || !end.currentReal || end.replay ||
                end.slot || end.role != static_cast<unsigned>(FrameGenerationRole::real) || !end.serial ||
                !r.nativeAppFenceValue || !r.nativeAppFenceDomain || !std::isfinite(r.nativeAppFenceIssued) ||
                r.nativeAppFenceIssued <= 0 || r.period <= 0)
                return {};
            return {r.nativeAppFenceValue,
                    end.serial,
                    r.historyEpoch,
                    r.nativeAppFenceDomain,
                    r.period,
                    r.nativeAppFenceIssued};
        }

        template <typename ReadFence>
        vdxr::auto_fg::NativePrimeFence check(const NativePrimeFenceSample& current,
                                              double now,
                                              double realHz,
                                              uintptr_t liveDomain,
                                              ReadFence readFence) const {
            using Result = vdxr::auto_fg::NativePrimeFence;
            if (!value || !current.value || current.value <= value || current.serial <= serial ||
                current.serial - serial != 1 || history != current.history || domain != current.domain ||
                domain != liveDomain || period != current.period || current.issued <= issued || !std::isfinite(now) ||
                now < current.issued || !std::isfinite(realHz) || realHz <= 0 ||
                now - issued > (std::min)(.100, 2. / realHz))
                return Result::Unavailable;
            const uint64_t completed = readFence();
            if (completed == UINT64_MAX)
                return Result::DeviceRemoved;
            return completed >= value ? Result::Ready : Result::Pending;
        }
    };

    // A retained replay may return ahead of S1. Consume the one recheck at the
    // first handoff on or after S1, even when that fence read fails.
    inline bool takeAutoFgSourceRecheck(bool& pending, double target, double handoff) {
        if (!pending || handoff < target)
            return false;
        pending = false;
        return true;
    }

    inline AutoFgSource autoFgSourceAtDeadline(double target, double beforeRead, double afterRead, bool complete) {
        if (complete && afterRead < target)
            return AutoFgSource::ready;
        if (!complete && beforeRead >= target)
            return AutoFgSource::late;
        return AutoFgSource::unknown;
    }

    class AutoFgMeasurements {
        struct Window : vdxr::auto_fg::Window {
            // Measurement details for tracing a completed window. Interruptions have no groups.
            unsigned gpuSamples{};
            double appGpuP75Ms{vdxr::auto_fg::Unknown};
            bool nativeTrialWitness{}, unchangedVisiblePause{};
            double residualRate{};
        };
        // Only the worker that actually rolled back an upward trial can arm this.
        // A fresh native run may straddle two measurement windows. Its evidence can
        // admit one more trial, but never sets clockSeenSeconds_ or grades the trial.
        struct NativeRetry {
            // Subtracting two absolute clock readings can round an inclusive edge
            // either way. Bound this by the clock magnitude, not a fraction of a slot.
            static double roundoff(double end) {
                return 4 * std::numeric_limits<double>::epsilon() * end;
            }

            struct Run {
                double start{};
                unsigned intervals{};

                bool add(double end, double period, bool timely) {
                    if (!timely || !start) {
                        start = timely ? end : 0.;
                        intervals = 0;
                        return false;
                    }
                    ++intervals;
                    const double elapsed = end - start;
                    return intervals * period >= .98 * elapsed - roundoff(end) &&
                           intervals * period <= 1.02 * elapsed + roundoff(end);
                }
            };

            struct Bin {
                Run run;
                unsigned misses{}, retained{};
                double duration{};
                bool provedAtStart{}, burst{};
            } bin;
            Run continuous;
            NativePrimeFenceSample prior;
            uint64_t nativeId{};
            double source{}, target{}, proofEnd{};
            bool armed{}, drained{};

            bool record(const PredictionReservation& r, const AutoFgEnd& e, unsigned count, double priorEnd) {
                const auto stamp = NativePrimeFenceSample::from(r, e, count);
                const double period = r.period * 1e-9;
                if (!r.autoReleasedStereo || !stamp.value || stamp.value == UINT64_MAX || !r.nativeId ||
                    r.nativeId >= INT64_MAX || e.serial == UINT64_MAX ||
                    r.reason != PredictionReservationReason::usable || r.workload[4] != 0 || r.firstTarget <= 0 ||
                    r.firstTarget != r.currentTarget || r.returnedDisplayTime != r.currentTarget ||
                    !std::isfinite(e.target) || std::abs(e.target - r.firstTarget / 1e9) > 1e-9 ||
                    !(e.sdkMs > 0 && e.sdkMs < 1.5 * (r.period * 1e-6)) || !(r.sourceEndSeconds > source) ||
                    stamp.issued < r.sourceEndSeconds || stamp.issued >= e.seconds ||
                    !(r.appCpuMs > 0 && std::isfinite(r.appCpuMs)) || !(r.appGpuMs > 0 && std::isfinite(r.appGpuMs)))
                    return false;
                if (prior.value &&
                    (stamp.serial <= prior.serial || stamp.serial - prior.serial != 1 || r.nativeId <= nativeId ||
                     r.nativeId - nativeId != 1 || e.target <= target || stamp.domain != prior.domain ||
                     stamp.value <= prior.value || stamp.issued <= prior.issued))
                    return false;

                const bool first = !prior.value;
                prior = stamp;
                nativeId = r.nativeId;
                source = r.sourceEndSeconds;
                target = e.target;
                const bool timely = e.seconds <= target;
                if (first) {
                    continuous.add(e.seconds, period, timely);
                    return true;
                }

                const double dt = e.seconds - priorEnd;
                const double error = roundoff(e.seconds);
                const bool late = source >= target && e.seconds - source <= .5 * period + error;
                const bool longGap = dt > 1.2 * period + error;
                if (dt < .8 * period - error || (longGap && !late))
                    return false;
                // Charge each interval to its ending window. Only remove long holes
                // directly explained by a late application End. Test the entire rest.
                if (!longGap) {
                    ++bin.retained;
                    bin.duration += dt;
                }
                bin.misses += late;
                if (bin.run.add(e.seconds, period, timely) && bin.run.intervals >= 12)
                    bin.burst = true;
                if (proofEnd && e.seconds - proofEnd > 15. + error) {
                    proofEnd = 0;
                    bin.provedAtStart = false;
                }
                if (continuous.add(e.seconds, period, timely) && e.seconds - continuous.start >= 2. - error)
                    proofEnd = e.seconds;
                return true;
            }

            double finish(double period, unsigned groups) {
                const bool qualified = bin.provedAtStart && bin.burst && bin.misses * 5 >= groups;
                const double rate = qualified && bin.duration > 0 ? bin.retained * period / bin.duration : 0.;
                bin = {};
                bin.provedAtStart = proofEnd > 0;
                return rate;
            }
        } retry_;

        template <size_t Capacity>
        struct SampleBuffer {
            std::array<double, Capacity> values{};
            size_t count{};
            void add(double value) {
                if (count < values.size() && std::isfinite(value) && value >= 0)
                    values[count++] = value;
            }
            double percentile(double fraction) {
                if (!count)
                    return vdxr::auto_fg::Unknown;
                const auto index = static_cast<size_t>(std::ceil(fraction * count)) - 1;
                std::nth_element(values.begin(), values.begin() + index, values.begin() + count);
                return values[index];
            }
        };

        // A separate witness lets us leave the two-second collector alone
        // until slow *game* frames, rather than a pause, justify a trial.
        struct NrShortfall {
            double start{}, binStart{};
            unsigned bins{}, groups{}, inBin{}, fresh{}, inBinFresh{}, clockMatches{}, gpuCount{}, missed{}, overruns{};
            SampleBuffer<96> cpu, gpu, ages;
            SampleBuffer<192> gaps;

            void reset() {
                start = binStart = 0;
                groups = bins = inBin = fresh = inBinFresh = clockMatches = gpuCount = missed = overruns = 0;
                cpu.count = gpu.count = gaps.count = ages.count = 0;
            }

            bool add(const PredictionReservation& r,
                     const std::array<AutoFgEnd, 4>& ends,
                     double previous,
                     unsigned distinct,
                     unsigned onTime,
                     bool sourceReady) {
                const auto& s1 = ends[0];
                const auto& real = ends[1];
                const double period = r.period * 1e-9;
                const double gap = real.seconds - previous;
                const double age = real.seconds - r.sourceEndSeconds;
                // A retained image has the old serial. The observed S1
                // completion still belongs to the current real pair.
                const bool readyReplay = s1.replay && s1.readyS1.serial == real.serial && s1.readyS1.seconds > 0 &&
                                         s1.readyS1.seconds < r.firstTarget * 1e-9;
                // Require recent, ordered stereo handoffs. A retained S1 can
                // indicate pressure. A replayed B or a known worker miss cannot.
                // A small game overrun can cross the fourth slot boundary.
                // Keep the original gap limit for unrelated delivery delays.
                const bool overrun = r.appCpuMs >= 3000 * period;
                const double gapLimit = (overrun ? 4.1 : 4.) * period;
                if (!(r.appCpuMs > 2060 * period && r.appCpuMs < 3150 * period) ||
                    !(gap > 0 && gap < gapLimit && s1.seconds > previous && real.seconds > s1.seconds) ||
                    !real.currentReal || real.replay || !real.expectedRole || real.slot != 1 || s1.slot != 0 ||
                    !r.shouldRender || !r.valid || !(r.sourceEndSeconds > 0 && age > 0) ||
                    !(s1.sdkMs >= 0 && s1.sdkMs < 1500 * period && real.sdkMs >= 0 && real.sdkMs < 1500 * period) ||
                    !(real.target > 0 && real.seconds <= real.target + .1 * period) ||
                    (!s1.replay && (s1.serial != real.serial || !s1.expectedRole || distinct != 2)) ||
                    (s1.replay && distinct != 1) || readyReplay || (sourceReady && onTime != 2) ||
                    (r.appGpuMs > 0 && !(r.appGpuMs < 2000 * period))) {
                    reset();
                    return false;
                }
                if (!start)
                    start = binStart = previous;
                ++groups;
                ++inBin;
                // Allow isolated overshoots of at most 5% of the 3x budget.
                // Evaluate the fraction on the completed bin, never its prefix.
                overruns += overrun;
                fresh += distinct;
                inBinFresh += distinct;
                missed += 2 - onTime;
                cpu.add(r.appCpuMs);
                if (r.appGpuMs > 0) {
                    gpu.add(r.appGpuMs);
                    ++gpuCount;
                }
                ages.add(1000 * age);
                const double spacing = real.seconds - s1.seconds;
                clockMatches += spacing >= .8 * period && spacing <= 1.2 * period;
                if (s1.replay) {
                    gaps.add(1000 * gap);
                } else {
                    gaps.add(1000 * (s1.seconds - previous));
                    gaps.add(1000 * spacing);
                }
                const double elapsed = real.seconds - binStart;
                if (elapsed < 1. / 3)
                    return false;
                const double slots = elapsed / period;
                if (inBin < 8 || overruns * 10 > inBin || gpuCount * 2 < inBin || clockMatches < .60 * inBin ||
                    2 * (inBin + 1.) >= .94 * slots || 3. * inBin < .97 * slots || inBinFresh <= inBin + 1 ||
                    inBinFresh > .90 * slots) {
                    reset();
                    return false;
                }
                binStart = real.seconds;
                inBin = inBinFresh = clockMatches = gpuCount = overruns = 0;
                return ++bins == 3;
            }

            Window finish(double now, double hz, uint64_t epoch) {
                Window w;
                w.mode = 2;
                w.epoch = epoch;
                w.nrEnabled = 1;
                w.nrShortfall = true;
                w.endSeconds = now;
                w.durationSeconds = now - start;
                w.refreshHz = hz;
                w.distinctHz = fresh / w.durationSeconds;
                w.p99GapMs = gaps.percentile(.99);
                w.p95RealAgeMs = ages.percentile(.95);
                w.appCpuP75Ms = cpu.percentile(.75);
                w.appGpuP75Ms = gpu.percentile(.75);
                w.gpuSamples = static_cast<unsigned>(gpu.count);
                w.measuredGroups = groups;
                w.repeatFraction = 1 - fresh / (2. * groups);
                w.missedFraction = missed / (2. * groups);
                w.steady = true;
                w.runtimeCadenceOk = w.appLimited = w.gpuHeadroomOk = w.currentGpuBudgetOk = 1;
                // The short sample demonstrates game pressure only. It cannot
                // certify worker capacity, quality or slot delivery for 3x.
                reset();
                return w;
            }
        } nrPressure_;

      public:
        void discardShortfall() {
            nrPressure_.reset();
        }

        void cancelNativeRetry() {
            if (retry_.armed)
                retry_ = {};
        }

        template <typename CheckFence>
        vdxr::auto_fg::Decision
        observe(vdxr::auto_fg::Governor& governor, const Window& w, bool matched, CheckFence checkFence) {
            using vdxr::auto_fg::Action;
            const bool nativeTrial = governor.stableMode() == 1 && governor.requestedMode() == 2;
            const double error = NativeRetry::roundoff(w.endSeconds) * w.refreshHz;
            const bool recovered =
                matched && w.residualRate > 0 && w.residualRate >= .98 - error && w.residualRate <= 1.02 + error;
            const auto result =
                governor.observe(w, w.nativeTrialWitness, w.unchangedVisiblePause, checkFence, recovered);
            if (result.action != Action::Hold) {
                cancelNativeRetry();
                retry_.armed = matched && nativeTrial && result.action == Action::Revert && result.mode == 1 &&
                               w.mode == 2 && w.nrEnabled == 0 && w.unchangedVisiblePause && w.interrupted &&
                               w.durationSeconds >= .5;
            }
            return result;
        }

        bool needsSourceObservation() const {
            // A short NR sample can finish before the normal two-second
            // interval. Check source readiness after its first missed slot.
            return missedSyntheticSlots_ || nrPressure_.missed != 0;
        }

        std::optional<Window> group(const PredictionReservation& r,
                                    const std::array<AutoFgEnd, 4>& ends,
                                    unsigned count,
                                    bool priming,
                                    bool operational,
                                    AutoFgSource source = AutoFgSource::unknown,
                                    const vdxr::auto_fg::Governor* nrGovernor = nullptr) {
            if (!count || count > ends.size() || !r.autoMode || r.period <= 0) {
                discardShortfall();
                cancelNativeRetry();
                return {};
            }
            const double now = ends[count - 1].seconds;
            if (!std::isfinite(now) || now <= lastEnd_) {
                discardShortfall();
                cancelNativeRetry();
                return {};
            }
            const double gap = lastEnd_ ? now - lastEnd_ : 0;
            const bool nrChanged = nrEnabled_ != r.autoNrEnabled;
            bool invalid =
                !r.autoGameplay || (!r.valid && r.reason != PredictionReservationReason::expired2) ||
                std::any_of(ends.begin(), ends.begin() + count, [](const auto& e) { return !e.visible || !e.serial; });
            auto workload = r.workload;
            bool usingPreviousGeometry = false;
            const auto inputs = workload.begin() + PredictionReservation::beforeSrInputOffset;
            if (!invalid && workload[4] == 2) {
                if (std::all_of(inputs, workload.end(), [](int64_t extent) { return extent > 0; })) {
                    lastBeforeSrGeometry_ = now;
                } else if (!nrChanged && lastBeforeSrGeometry_ > 0 && now - lastBeforeSrGeometry_ <= .25 &&
                           r.historyEpoch == history_ && r.period == period_ &&
                           std::equal(workload.begin(), inputs, workload_.begin())) {
                    // A missed SDK eye leaves the geometry unknown for this group. Brief gaps in an
                    // otherwise identical workload may use the most recently observed complete pair.
                    workload = workload_;
                    usingPreviousGeometry = true;
                } else {
                    invalid = true;
                }
            } else {
                lastBeforeSrGeometry_ = 0;
            }
            // A loading layer cannot establish a new workload, NR state or clock.
            // Visibility returning can renew frame history while input dimensions,
            // formats and timing stay the same. Still discard all timing samples.
            const bool changed = !invalid && (nrChanged || workload != workload_ || r.period != period_ ||
                                              (!interruptionStart_ && r.historyEpoch != history_));
            if (invalid || changed || gap > .25 || interruptionStart_) {
                cancelNativeRetry();
                missedSyntheticSlots_ = false;
                if (invalid && !interruptionStart_)
                    interruptionStart_ = lastEnd_ ? lastEnd_ : now;
                const bool longPause = gap >= .5 || (interruptionStart_ && now - interruptionStart_ >= .5);
                // A gap between valid visible handoffs can occur while the trial is priming or retiring.
                // Keep that gap attributable to the trial when the workload identity still matches.
                const bool unchangedVisiblePause = gap > .25 && !invalid && !changed && !interruptionStart_;
                if (changed || (longPause && !pauseReported_)) {
                    // A live NR toggle can change its route, resolution, coverage and SR inputs together.
                    // The governor sees the setting separately. Preserve the workload epoch only if the
                    // uninterrupted game's eye rectangles, colour formats, history and clock still match.
                    const bool onlyNrChanged = nrChanged && !invalid && !interruptionStart_ && gap <= .25 &&
                                               r.historyEpoch == history_ && r.period == period_ &&
                                               std::equal(workload.begin(), workload.begin() + 4, workload_.begin()) &&
                                               std::equal(workload.begin() + 7, inputs, workload_.begin() + 7);
                    // A pause invalidates samples, not the last qualified mode.
                    if (changed && !onlyNrChanged)
                        ++epoch_;
                    clockSeenSeconds_ = -100.;
                    pauseReported_ = true;
                }
                if (!invalid) {
                    nrEnabled_ = r.autoNrEnabled;
                    workload_ = workload;
                    history_ = r.historyEpoch;
                    period_ = r.period;
                    mode_ = r.autoMode;
                    interruptionStart_ = 0;
                    pauseReported_ = false;
                }
                clear(now);
                lastEnd_ = now;
                Window event;
                event.endSeconds = now;
                event.refreshHz = 1e9 / (invalid && period_ > 0 ? period_ : r.period);
                event.epoch = epoch_;
                event.interrupted = invalid || longPause || changed;
                event.longPause = longPause;
                event.unchangedVisiblePause = unchangedVisiblePause;
                // A short visible drain can fall inside the probe's settling
                // window. It carries no throughput evidence.
                event.durationSeconds = gap;
                event.mode = static_cast<int>(r.autoMode);
                event.nrEnabled = period_ > 0 ? nrEnabled_ : r.autoNrEnabled;
                return event;
            }
            if (retry_.armed) {
                // A queued 2x ticket may still drain before the first native handoff.
                if (!retry_.prior.value && !retry_.drained && r.autoMode == 2 && r.valid && r.shouldRender) {
                    retry_.drained = true;
                } else if (!operational || priming || !retry_.record(r, ends[0], count, lastEnd_))
                    cancelNativeRetry();
            }
            // A switch can have an old group in flight. Start counting actual groups
            // only after the new cadence has produced its first complete pair.
            if (mode_ != r.autoMode || !start_) {
                mode_ = r.autoMode;
                clear(now);
                lastEnd_ = now;
                return {};
            }
            const double slotMs = r.period * 1e-6;
            ++groups_;
            // An eligible busy/prime packet is a real handoff within the existing
            // workload. Include its lost positions without restarting the evidence clock.
            const bool completeGroup = operational && !priming && r.multiplier == mode_;
            // A carried input size preserves continuity but supplies no new evidence of stable geometry.
            if (completeGroup && !usingPreviousGeometry)
                ++fullGroups_;
            // A p75 spike on one frame in three can otherwise keep an unnecessary 3x.
            if (completeGroup && !usingPreviousGeometry && r.appCpuMs > 2.06 * slotMs && r.appCpuMs < 3 * slotMs)
                ++overTwoGroups_;
            if (!nrEnabled_ && mode_ == 1) {
                // A short heavy scene can dominate the two-second percentile
                // long after real frames have returned to a native budget.
                const bool light = completeGroup && !usingPreviousGeometry && r.valid && r.shouldRender &&
                                   r.autoReleasedStereo && count == 1 && ends[0].currentReal && !ends[0].replay &&
                                   r.appCpuMs > 0 && r.appGpuMs > 0 && r.appCpuMs + r.appGpuMs < .90 * slotMs;
                nativeLightTail_ = light ? nativeLightTail_ + 1 : 0;
            }
            if (nrEnabled_ && mode_ == 3) {
                const bool actual = completeGroup && !usingPreviousGeometry && r.valid && r.shouldRender && count == 3;
                // App timings alone cannot prove 2x delivery. Require paired
                // measurements with 25% margin even before trying it.
                const bool light = actual && r.appCpuMs > 0 && r.appGpuMs > 0 && r.appCpuMs + r.appGpuMs < 1.5 * slotMs;
                nrLightGroups_ += light;
                nrLightTail_ = light ? nrLightTail_ + 1 : 0;
            }
            if (r.appCpuMs > 0)
                cpu_.add(r.appCpuMs);
            if (groups_ > 4 && r.appGpuMs > 0) {
                gpu_.add(r.appGpuMs);
                sparseGpuOverload_ |= std::isfinite(r.appGpuMs) && r.appGpuMs >= 2 * slotMs;
            }
            expected_ += mode_;
            for (unsigned s = 0; s < mode_; ++s)
                ++reservedBySlot_[s];
            // xrWaitFrame recorded these absolute host-clock targets before the
            // app rendered. Include skipped positions as well as observed Ends.
            const double firstTarget = r.firstTarget * 1e-9;
            if (r.firstTarget > 0 && r.multiplier == mode_) {
                // A late CPU End proves the source missed S1. An early End only queues
                // work. A witnessed producer fence or an actual S1 handoff proves readiness.
                if (r.sourceEndSeconds >= firstTarget && r.sourceEndSeconds <= now)
                    source = AutoFgSource::late;
                else {
                    const auto& first = ends[0];
                    // A current-ticket S1 output fence can complete before the native SDK returns End.
                    // This proves the source was ready. Slot delivery below still uses the End return.
                    const bool witnessedS1 = completeGroup && r.valid && first.readyS1.serial == first.serial &&
                                             first.readyS1.seconds > 0 && first.readyS1.seconds < firstTarget;
                    if (source != AutoFgSource::late && first.slot == 0 &&
                        first.role == static_cast<unsigned>(FrameGenerationRole::synthetic1) && !first.currentReal &&
                        !first.replay && first.expectedRole && (first.seconds < firstTarget || witnessedS1))
                        source = AutoFgSource::ready;
                }
            } else {
                source = AutoFgSource::unknown;
            }
            knownSources_ += source != AutoFgSource::unknown;
            const bool sourceReadyForGroup = source == AutoFgSource::ready;
            readyGroups_ += sourceReadyForGroup;
            const auto previousSerial = lastSerial_;
            const auto previousFresh = distinct_;
            const auto previousTimely = onTime_;
            for (unsigned i = 0; i < count; ++i) {
                const auto& e = ends[i];
                ++accepted_;
                if (i && e.slot == ends[i - 1].slot + 1) {
                    ++adjacent_;
                    const double interval = (e.seconds - ends[i - 1].seconds) * 1000.;
                    clockMatches_ += interval >= .8 * slotMs && interval <= 1.2 * slotMs;
                }
                if (lastSerial_ != e.serial)
                    seen_ = 0;
                const unsigned bit = 1u << e.role;
                const bool fresh = !e.replay && !(seen_ & bit);
                if (mode_ == 1 && fresh && count == 1 && completeGroup && !usingPreviousGeometry && e.expectedRole &&
                    e.currentReal && e.role == static_cast<unsigned>(FrameGenerationRole::real) && e.slot == 0 &&
                    e.serial > lastSerial_ && e.target > 0 && e.sdkMs > 0 && std::isfinite(e.sdkMs) &&
                    e.seconds > r.sourceEndSeconds && r.sourceEndSeconds > 0) {
                    ++nativeRealGroups_;
                    // Match app render time to this exact real handoff interval.
                    // A long SDK call or old queued image cannot establish CPU pressure.
                    const double elapsed = 1000. * gap;
                    const bool current =
                        r.autoReleasedStereo && r.valid && r.shouldRender &&
                        r.reason == PredictionReservationReason::usable && r.workload[4] == 0 && r.nativeId &&
                        r.nativeId < INT64_MAX && r.nativeId > cpuNativeId_ && r.firstTarget > 0 &&
                        r.firstTarget == r.currentTarget && r.returnedDisplayTime == r.currentTarget &&
                        e.target > cpuTarget_ && std::abs(e.target - r.firstTarget / 1e9) <= 1e-9 &&
                        r.sourceEndSeconds > cpuSource_ && r.nativeAppFenceValue && r.nativeAppFenceValue != UINT64_MAX;
                    // A rejected handoff cannot move any identity watermark
                    // backwards and let the same small set of IDs count again.
                    if (current) {
                        cpuNativeId_ = r.nativeId;
                        cpuTarget_ = e.target;
                        cpuSource_ = r.sourceEndSeconds;
                    }
                    if (current && elapsed > 0 && r.appCpuMs >= .85 * elapsed && r.appCpuMs <= 1.15 * elapsed &&
                        e.sdkMs < .5 * slotMs && 1000. * (e.seconds - r.sourceEndSeconds) < .5 * slotMs)
                        ++cpuBoundGroups_;
                }
                if (fresh) {
                    if (lastDistinct_)
                        gaps_.add((e.seconds - lastDistinct_) * 1000.);
                    lastDistinct_ = e.seconds;
                    ++distinct_;
                } else
                    ++repeats_;
                seen_ |= bit;
                lastSerial_ = e.serial;
                if (fresh && (completeGroup || e.currentReal) && e.expectedRole && e.slot < r.multiplier &&
                    e.target > 0 && e.seconds <= e.target + slotMs * .0001) {
                    ++onTime_;
                    ++onTimeBySlot_[e.currentReal ? mode_ - 1 : e.slot];
                    // After S1 expires, later native calls can inherit its delay.
                    // Only source-ready groups isolate the worker's role deadlines.
                    if (!e.currentReal && sourceReadyForGroup)
                        ++readyOnTimeBySlot_[e.slot];
                }
                if (fresh && e.currentReal && e.seconds > r.sourceEndSeconds && r.sourceEndSeconds > 0)
                    ages_.add((e.seconds - r.sourceEndSeconds) * 1000.);
                sdk_.add(e.sdkMs);
            }
            // The sample starts at the previous End, which can precede
            // this group's source. Require both to be past the retry time.
            if (nrGovernor && nrEnabled_ && mode_ == 2 && completeGroup && !usingPreviousGeometry && count == 2 &&
                ends[1].serial > previousSerial &&
                nrGovernor->watchNrShortfall((std::min)(lastEnd_, r.sourceEndSeconds))) {
                if (nrPressure_.add(
                        r, ends, lastEnd_, distinct_ - previousFresh, onTime_ - previousTimely, sourceReadyForGroup)) {
                    auto shortfall = nrPressure_.finish(now, 1e9 / r.period, epoch_);
                    if (vdxr::auto_fg::Governor::validNrShortfall(shortfall)) {
                        lastEnd_ = now;
                        clear(now, true);
                        return shortfall;
                    }
                }
            } else if (nrPressure_.start) {
                discardShortfall();
            }
            lastEnd_ = now;
            if (now - start_ < 2.)
                return {};
            Window w;
            w.mode = static_cast<int>(mode_);
            w.epoch = epoch_;
            w.nrEnabled = nrEnabled_;
            w.endSeconds = now;
            w.durationSeconds = now - start_;
            w.refreshHz = 1e9 / r.period;
            w.distinctHz = distinct_ / w.durationSeconds;
            w.p99GapMs = gaps_.percentile(.99);
            w.p95RealAgeMs = ages_.percentile(.95);
            w.repeatFraction = static_cast<double>(repeats_) / accepted_;
            w.missedFraction = 1. - static_cast<double>(onTime_) / expected_;
            w.steady = groups_ >= 8 && fullGroups_ >= .85 * groups_ && w.durationSeconds < 2.3;
            // Check the wall clock between adjacent native positions independently of the
            // advertised period. A host that always returns at half rate cannot qualify.
            if ((adjacent_ >= 12 && clockMatches_ >= .60 * adjacent_) ||
                (accepted_ / w.durationSeconds >= .97 * w.refreshHz &&
                 accepted_ / w.durationSeconds <= 1.05 * w.refreshHz && w.p99GapMs <= 2 * slotMs))
                clockSeenSeconds_ = now;
            else if (adjacent_ >= 12 && clockMatches_ < .2 * adjacent_)
                clockSeenSeconds_ = -100.;
            const bool clockVerified = mode_ == 1 ? clockSeenSeconds_ > 0 : now - clockSeenSeconds_ <= 15.;
            const double sdkP95Ms = sdk_.percentile(.95);
            w.runtimeCadenceOk = clockVerified && sdkP95Ms < 1.5 * slotMs;
            const double gpu = gpu_.percentile(.75);
            const double cpu = cpu_.percentile(.75);
            w.measuredGroups = groups_;
            w.nrSustained = nrEnabled_ && mode_ == 3 && overTwoGroups_ >= .75 * groups_;
            w.nrRoomForTwo = nrLightTail_ >= 4 && nrLightGroups_ >= .90 * groups_;
            w.gpuSamples = static_cast<unsigned>(gpu_.count);
            if (cpu_.count >= .85 * groups_)
                w.appCpuP75Ms = cpu;
            w.appGpuP75Ms = gpu;
            // CPU render span excludes the runtime's End and Wait. GPU timestamps include
            // scheduling, so neither is an isolated critical-path lower bound for emergency 4x.
            w.appLimited = nativeLightTail_ < 4 && (cpu >= .85 * mode_ * slotMs || gpu >= .85 * mode_ * slotMs);
            // Estimate whether a higher multiplier can accommodate observed app work.
            // Its real synthesis cost, including queue contention, is measured during the probe.
            const unsigned probeBudget = (std::min)(4u, mode_ + 1);
            // Admission checks the proposed group period. Acceptance checks the
            // period actually tested plus its separately witnessed delivery.
            const bool gpuKnown = gpu_.count * 2 >= groups_;
            w.lowerGpuLimited = mode_ > 1 && gpuKnown && gpu > (mode_ - 1) * slotMs;
            if (!nrEnabled_ && w.steady) {
                if (mode_ == 1 && groups_ >= 24 && nativeRealGroups_ == groups_ && gpu_.count >= .85 * groups_ &&
                    gpu > 0 && gpu < slotMs && cpuBoundGroups_ >= .85 * groups_ && cpu > slotMs && cpu < 3 * slotMs &&
                    w.p95RealAgeMs < .5 * slotMs && sdkP95Ms < .5 * slotMs && w.p99GapMs <= 3 * slotMs)
                    w.cpuProbe = overTwoGroups_ >= .85 * groups_ ? 3 : 2;
                if ((mode_ == 2 || mode_ == 3) && overTwoGroups_ >= .75 * groups_)
                    w.cpuProbe = 3;
                else if (mode_ == 2 && cpu_.count >= .85 * groups_ && gpu_.count >= .85 * groups_ &&
                         cpu + gpu < .90 * slotMs)
                    w.cpuProbe = 1;
            }
            // The SDK span includes Begin and End service for this handoff, excluding intentional Wait.
            // A sparse GPU sample cannot establish headroom, but observed overload still vetoes exploration.
            // A native workload may be too slow even to re-observe the SDK clock
            // after loading. Only independent GPU evidence in complete gameplay
            // groups can nominate a probe. Its generated intervals must prove the clock.
            if (mode_ == 1 && (!clockVerified || gpu >= 2 * slotMs) && nativeRealGroups_ == groups_ &&
                gpu_.count >= .85 * groups_ && gpu > slotMs && gpu < 3 * slotMs && sdkP95Ms < 1.5 * slotMs &&
                w.p99GapMs <= 3.5 * slotMs)
                w.resumeProbe = gpu < 2 * slotMs ? 2 : 3;
            w.nativeTrialWitness = mode_ == 1 && nativeRealGroups_ == groups_ && now - clockSeenSeconds_ <= 15. &&
                                   sdkP95Ms < 1.5 * slotMs && (gpuKnown ? gpu < 2 * slotMs : !sparseGpuOverload_);
            w.gpuHeadroomOk = gpuKnown ? gpu < probeBudget * slotMs : -1;
            w.currentGpuBudgetOk = gpuKnown ? gpu < mode_ * slotMs : -1;
            w.slotDeadlinesOk = 1;
            const bool sourcesKnown = knownSources_ >= .85 * groups_ && fullGroups_ >= .85 * groups_;
            if (mode_ > 1 && fullGroups_ >= .85 * groups_) {
                if (knownSources_ - readyGroups_ > .05 * groups_)
                    w.sourceLate = 1;
                else if (readyGroups_ >= .95 * groups_)
                    w.sourceLate = 0;
            }
            w.workerDeadlinesOk = 1;
            for (unsigned s = 0; s + 1 < mode_; ++s) {
                if (onTimeBySlot_[s] < .95 * reservedBySlot_[s])
                    w.slotDeadlinesOk = 0;
                if (sourcesKnown && readyGroups_ >= 8 && readyGroups_ >= .10 * groups_) {
                    if (readyOnTimeBySlot_[s] < .95 * readyGroups_)
                        w.workerDeadlinesOk = 0;
                } else if (w.workerDeadlinesOk == 1) {
                    w.workerDeadlinesOk = -1;
                }
            }
            // Shipping synthesis is unchanged. This flag assesses content delivery only.
            w.qualityOk = w.repeatFraction <= .025 && w.missedFraction <= .025;
            missedSyntheticSlots_ = w.runtimeCadenceOk == 1 && w.slotDeadlinesOk == 0;
            if (retry_.armed) {
                if (clockSeenSeconds_ > 0)
                    cancelNativeRetry();
                else if (mode_ == 1)
                    w.residualRate = retry_.finish(r.period * 1e-9, groups_);
            }
            clear(now, true);
            return w;
        }

      private:
        void clear(double now, bool preservePrevious = false) {
            start_ = now;
            adjacent_ = clockMatches_ = 0;
            reservedBySlot_.fill(0);
            onTimeBySlot_.fill(0);
            readyOnTimeBySlot_.fill(0);
            knownSources_ = readyGroups_ = 0;
            nativeLightTail_ = nativeRealGroups_ = cpuBoundGroups_ = overTwoGroups_ = 0;
            nrLightGroups_ = nrLightTail_ = 0;
            sparseGpuOverload_ = false;
            fullGroups_ = groups_ = accepted_ = expected_ = distinct_ = repeats_ = onTime_ = 0;
            cpu_.count = gpu_.count = gaps_.count = ages_.count = sdk_.count = 0;
            if (!preservePrevious) {
                discardShortfall();
                lastDistinct_ = 0;
                cpuNativeId_ = 0;
                cpuTarget_ = cpuSource_ = 0;
                lastSerial_ = 0;
                seen_ = 0;
            }
        }
        SampleBuffer<512> gaps_, ages_, cpu_, gpu_, sdk_;
        uint64_t epoch_{}, history_{}, lastSerial_{}, cpuNativeId_{};
        double cpuTarget_{}, cpuSource_{};
        int64_t period_{};
        bool nrEnabled_{}, missedSyntheticSlots_{};
        decltype(PredictionReservation::workload) workload_{};
        double lastBeforeSrGeometry_{};
        unsigned mode_{}, seen_{}, groups_{}, fullGroups_{}, accepted_{}, expected_{}, distinct_{}, repeats_{},
            onTime_{};
        std::array<unsigned, 4> reservedBySlot_{}, onTimeBySlot_{}, readyOnTimeBySlot_{};
        unsigned knownSources_{}, readyGroups_{}, nativeRealGroups_{}, nativeLightTail_{};
        unsigned cpuBoundGroups_{}, overTwoGroups_{};
        unsigned nrLightGroups_{}, nrLightTail_{};
        unsigned adjacent_{}, clockMatches_{};
        double start_{}, lastEnd_{}, lastDistinct_{}, clockSeenSeconds_{-100.};
        double interruptionStart_{};
        bool pauseReported_{}, sparseGpuOverload_{};
    };
} // namespace virtualdesktop_openxr
