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
        };
        struct Samples {
            std::array<double, 512> values{};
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

      public:
        bool needsSourceObservation() const {
            return missedSyntheticSlots_;
        }

        std::optional<Window> group(const PredictionReservation& r,
                                    const std::array<AutoFgEnd, 4>& ends,
                                    unsigned count,
                                    bool priming,
                                    bool operational,
                                    AutoFgSource source = AutoFgSource::unknown) {
            if (!count || count > ends.size() || !r.autoMode || r.period <= 0)
                return {};
            const double now = ends[count - 1].seconds;
            if (!std::isfinite(now) || now <= lastEnd_)
                return {};
            const double gap = lastEnd_ ? now - lastEnd_ : 0;
            const bool nrChanged = nrEnabled_ != r.autoNrEnabled;
            nrEnabled_ = r.autoNrEnabled;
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
            const bool changed =
                nrChanged || (!invalid && (workload != workload_ || r.historyEpoch != history_ || r.period != period_));
            if (invalid || changed || gap > .25 || interruptionStart_) {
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
                    if (!onlyNrChanged)
                        ++epoch_;
                    clockSeenSeconds_ = -100.;
                    pauseReported_ = true;
                }
                if (!invalid) {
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
                event.refreshHz = 1e9 / r.period;
                event.epoch = epoch_;
                event.interrupted = invalid || longPause || changed;
                event.unchangedVisiblePause = unchangedVisiblePause;
                // A short visible drain can fall inside the probe's settling
                // window. It carries no throughput evidence.
                event.durationSeconds = gap;
                event.mode = static_cast<int>(r.autoMode);
                event.nrEnabled = nrEnabled_;
                return event;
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
                    e.seconds > r.sourceEndSeconds && r.sourceEndSeconds > 0)
                    ++nativeRealGroups_;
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
            w.gpuSamples = static_cast<unsigned>(gpu_.count);
            if (cpu_.count >= .85 * groups_)
                w.appCpuP75Ms = cpu;
            w.appGpuP75Ms = gpu;
            // CPU render span excludes the runtime's End and Wait. GPU timestamps include
            // scheduling, so neither is an isolated critical-path lower bound for emergency 4x.
            w.appLimited = cpu >= .85 * mode_ * slotMs || gpu >= .85 * mode_ * slotMs;
            // Estimate whether a higher multiplier can accommodate observed app work.
            // Its real synthesis cost, including queue contention, is measured during the probe.
            const unsigned probeBudget = (std::min)(4u, mode_ + 1);
            // Admission checks the proposed group period. Acceptance checks the
            // period actually tested plus its separately witnessed delivery.
            const bool gpuKnown = gpu_.count * 2 >= groups_;
            // The SDK span includes Begin and End service for this handoff, excluding intentional Wait.
            // A sparse GPU sample cannot establish headroom, but observed overload still vetoes exploration.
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
            nativeRealGroups_ = 0;
            sparseGpuOverload_ = false;
            fullGroups_ = groups_ = accepted_ = expected_ = distinct_ = repeats_ = onTime_ = 0;
            cpu_.count = gpu_.count = gaps_.count = ages_.count = sdk_.count = 0;
            if (!preservePrevious) {
                lastDistinct_ = 0;
                lastSerial_ = 0;
                seen_ = 0;
            }
        }
        Samples gaps_, ages_, cpu_, gpu_, sdk_;
        uint64_t epoch_{}, history_{}, lastSerial_{};
        int64_t period_{};
        bool nrEnabled_{}, missedSyntheticSlots_{};
        decltype(PredictionReservation::workload) workload_{};
        double lastBeforeSrGeometry_{};
        unsigned mode_{}, seen_{}, groups_{}, fullGroups_{}, accepted_{}, expected_{}, distinct_{}, repeats_{},
            onTime_{};
        std::array<unsigned, 4> reservedBySlot_{}, onTimeBySlot_{}, readyOnTimeBySlot_{};
        unsigned knownSources_{}, readyGroups_{}, nativeRealGroups_{};
        unsigned adjacent_{}, clockMatches_{};
        double start_{}, lastEnd_{}, lastDistinct_{}, clockSeenSeconds_{-100.};
        double interruptionStart_{};
        bool pauseReported_{}, sparseGpuOverload_{};
    };
} // namespace virtualdesktop_openxr
