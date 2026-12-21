#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

namespace vdxr::auto_fg {
    constexpr double Unknown = std::numeric_limits<double>::quiet_NaN();

    // One completed, disjoint window in a single actual mode. Epoch changes on
    // workload/configuration discontinuities. Unknown flags are -1, false 0, true 1.
    struct Window {
        double endSeconds{Unknown}, durationSeconds{Unknown}, refreshHz{Unknown}, distinctHz{Unknown};
        double p99GapMs{Unknown}, repeatFraction{Unknown}, missedFraction{Unknown}, p95RealAgeMs{Unknown};
        double appWorkFloorMs{Unknown}; // Independent of pacing, synthesis and queue waits.
        std::uint64_t epoch{};
        int mode{};
        bool steady{};
        int runtimeCadenceOk{-1}, appLimited{-1};
        // GPU time admits a bounded higher-mode experiment. Actual delivery,
        // independent role deadlines and real-frame age qualify the result.
        int gpuHeadroomOk{-1}, slotDeadlinesOk{-1}, qualityOk{-1};
        int currentGpuBudgetOk{-1}, workerDeadlinesOk{-1}, sourceLate{-1};
        bool interrupted{};          // Known loss of visible gameplay, distinct from a settling measurement.
        int nrEnabled{-1};           // Effective NR setting. Only a known off state admits a native trial.
        double appCpuP75Ms{Unknown}; // Observed render span, never a floor for promoting to a higher mode.
        unsigned measuredGroups{};
    };

    enum class Action { Hold, Probe, Revert, Recommend };
    enum class NativePrimeFence { Unchecked, Unavailable, Pending, Ready, Unsupported, DeviceRemoved };
    struct MissingNativePrimeFence {
        NativePrimeFence operator()() const noexcept {
            return NativePrimeFence::Unsupported;
        }
    };
    struct Decision {
        Action action;
        int mode; // Requested mode, including temporary probes. Caller owns safe application.
        const char* reason;
    };

    class Governor {
      public:
        explicit Governor(int maxMode = 4) noexcept : cap_(std::clamp(maxMode, 1, 4)) {
            reset();
        }

        void reset() noexcept {
            stable_ = (std::min)(3, cap_);
            floor_ = (std::min)(2, cap_);
            trial_ = 0;
            lastEnd_ = Unknown;
            lastRefresh_ = Unknown;
            clearEvidence();
        }
        int requestedMode() const noexcept {
            return trial_ ? trial_ : stable_;
        }
        int stableMode() const noexcept {
            return stable_;
        }

        template <typename CheckFence = MissingNativePrimeFence>
        Decision observe(const Window& w,
                         bool nativeTrialWitness = false,
                         bool unchangedVisiblePause = false,
                         CheckFence checkFence = {}) noexcept {
            if (!std::isfinite(w.endSeconds) || w.endSeconds < 0 || w.endSeconds <= lastEnd_) {
                return interrupt("invalid or reordered window");
            }
            const double previousEnd = lastEnd_;
            lastEnd_ = w.endSeconds;
            const bool knownRefresh = std::isfinite(w.refreshHz) && w.refreshHz > 0;
            const bool refreshChanged = knownRefresh && std::isfinite(lastRefresh_) && w.refreshHz != lastRefresh_;
            const int floor = (std::min)(w.nrEnabled == 0 ? 1 : 2, cap_);
            const bool floorChanged = floor != floor_;
            floor_ = floor;
            const bool workloadChanged = w.epoch != epoch_ || refreshChanged;
            epoch_ = w.epoch;
            if (knownRefresh)
                lastRefresh_ = w.refreshHz;
            if (trial_ && unchangedVisiblePause && knownRefresh && !refreshChanged && !floorChanged) {
                // Keep the renewed measurement epoch but let this trial own the in-game hitch.
                // A failed trial returns to its last qualified mode with the usual retry backoff.
                inadequateAt_.fill(-std::numeric_limits<double>::infinity());
                return failedTrial(w.endSeconds, "probe interrupted by a long visible handoff gap");
            }
            if (std::isfinite(previousEnd) && (workloadChanged || floorChanged)) {
                const int previous = requestedMode();
                trial_ = 0;
                // A new workload bootstraps again. A floor-only change can retain a normal mode,
                // but 4x needs two fresh paired comparisons under the new NR load.
                stable_ = workloadChanged || stable_ == 4 ? (std::min)(cap_, 3) : (std::max)(stable_, floor_);
                clearEvidence();
                boundaryPending_ = previous != stable_;
                stableStart_ = w.endSeconds + 1.0;
                return decision(previous != stable_ ? Action::Revert : Action::Hold,
                                workloadChanged ? "observing new workload" : "observing new NR setting");
            }
            if (w.interrupted)
                return interrupt("gameplay interrupted");
            if (trial_ && w.endSeconds >= trialDeadline_)
                return failedTrial(w.endSeconds, "probe deadline expired");
            const double start = w.endSeconds - w.durationSeconds;
            // Draining the old reservation and re-priming starts a new capture
            // window. Only the first window of our explicitly requested mode
            // may span that known discontinuity.
            const bool modeBoundary =
                boundaryPending_ && w.mode == requestedMode() && start >= previousEnd && start - previousEnd <= 3.0;
            // 50 ms accommodates noise between capture timestamps. Gaps and
            // overlaps otherwise break sustained evidence, even in the same epoch.
            if (!std::isfinite(w.durationSeconds) || w.durationSeconds <= 0 || w.durationSeconds > 10 ||
                start < -0.05 ||
                (std::isfinite(previousEnd) && !modeBoundary && std::abs(start - previousEnd) > 0.05)) {
                return interrupt("disjoint window");
            }
            if (w.mode != requestedMode()) {
                resetStreak();
                return decision(Action::Hold, "waiting for requested mode");
            }
            boundaryPending_ = false;
            if (trial_ && start + 0.05 < trialStart_) {
                return decision(Action::Hold, "probe settling");
            }
            if (!trial_ && start + 0.05 < stableStart_)
                return decision(Action::Hold, "restored mode settling");
            const bool measuredDelivery = w.runtimeCadenceOk == 1 && measured(w);
            // Missing synthesis can itself make a visible window unsteady. Its measured
            // repeats and missed slots still revoke a previously qualified emergency mode.
            // With only retained replays there are no fresh gaps to form a percentile.
            const bool allReplayed =
                w.runtimeCadenceOk == 1 && w.distinctHz == 0 && w.repeatFraction == 1 && w.missedFraction == 1;
            if (!trial_ && stable_ == 4 && (measuredDelivery || allReplayed) &&
                (w.currentGpuBudgetOk == 0 || w.slotDeadlinesOk == 0 || w.qualityOk == 0))
                return leaveEmergency(w.endSeconds, "emergency mode no longer meets safeguards");
            if (!w.steady || !measuredDelivery) {
                // A poor sample alone cannot establish a lower mode's failure.
                // Even a short visible window can establish actual source expiry
                // against its reservations when timing, clock and work all agree.
                // No fresh handoff means no gap percentile. A complete replay-only
                // window may establish failure, never success or a higher-mode fit.
                const bool failedDelivery = measuredDelivery || (knownRefresh && w.steady && allReplayed);
                if (trial_ && trial_ < stable_ && failedDelivery && w.sourceLate == 1 && w.workerDeadlinesOk != 0 &&
                    w.appLimited == 1 && pressure(w)) {
                    inadequateAt_[trial_] = w.endSeconds;
                    return failedTrial(w.endSeconds, "lower trial missed source deadlines");
                }
                return interrupt("waiting for visible steady measured delivery");
            }
            if (trial_) {
                return evaluateTrial(w);
            }
            const bool sufficient = fits(w);
            const bool distressed = pressure(w);
            const bool synthesisTrouble = !sufficient && stable_ > 1 && w.workerDeadlinesOk == 0;
            if ((sufficient || synthesisTrouble) && stable_ == floor_) {
                resetStreak();
                return decision(Action::Hold, "at minimum Auto mode");
            }
            if (!sufficient && !distressed && !synthesisTrouble) {
                resetStreak();
                return decision(Action::Hold, "inside hysteresis band");
            }
            if (sufficient || synthesisTrouble || w.endSeconds > repeatPairBy_)
                confirmedPairs_ = 0;
            // A smooth current mode does not mean the application can produce
            // real frames at the next lower multiplier. This veto applies only
            // to elective descent, never worker relief or emergency evidence.
            // Throttling can inflate this span. Keep the 4x exit trial available.
            const bool overBudget =
                sufficient && stable_ < 4 && std::isfinite(w.appCpuP75Ms) && w.appCpuP75Ms > (stable_ - 1) * slot(w);
            // A span tracking the current cadence may include an application
            // limiter. Allow one longer observation before trying that case.
            const bool possibleThrottle =
                overBudget && !failures_[stable_ - 1] && std::abs(w.appCpuP75Ms / (stable_ * slot(w)) - 1.) <= .03;
            if (overBudget && !possibleThrottle) {
                resetStreak();
                return decision(Action::Hold, "application work exceeds lower mode budget");
            }
            const int direction = possibleThrottle ? -3 : sufficient ? -1 : synthesisTrouble ? -2 : 1;
            if (direction != direction_)
                resetStreak();
            direction_ = direction;
            seconds_ += w.durationSeconds;
            summary_.add(w);
            // Only fresh real native handoffs with a healthy live SDK can explore unknown GPU capacity.
            // All known GPU observations keep the usual attribution and capacity gates.
            const bool nativeCandidate = nativeTrialWitness && stable_ == 1 && w.mode == 1 && w.nrEnabled == 0 &&
                                         cap_ >= 2 && w.distinctHz > 0 && w.distinctHz < .94 * w.refreshHz &&
                                         w.repeatFraction == 0 && std::isfinite(w.p95RealAgeMs) && w.p95RealAgeMs > 0 &&
                                         (w.gpuHeadroomOk == -1 || (w.gpuHeadroomOk == 1 && w.appLimited == 1));
            summary_.nativeEligible &= nativeCandidate;
            summary_.nativeGpuUnknown |= w.gpuHeadroomOk == -1;
            const bool exploratory = summary_.nativeEligible && summary_.nativeGpuUnknown;

            if ((sufficient || synthesisTrouble) && stable_ > floor_ && seconds_ >= (possibleThrottle ? 90 : 10) &&
                w.endSeconds >= retryAt_[stable_ - 1]) {
                return beginTrial(w, stable_ - 1);
            }
            if (synthesisTrouble)
                return decision(Action::Hold, "checking sustained synthesis shortfall");
            if (stable_ == 4 && distressed && seconds_ >= 6) {
                return leaveEmergency(w.endSeconds, "emergency mode no longer sustains target");
            }
            if (!distressed || (w.appLimited != 1 && !exploratory)) {
                if (distressed)
                    resetStreak(); // No app-side attribution for this interval.
                return decision(Action::Hold, sufficient ? "measured mode meets target" : "unattributed shortfall");
            }
            // Only sustained 2x pressure can supply the lower-mode evidence for a later 4x probe.
            if (stable_ == 2 && seconds_ >= 6 && summary_.capacity)
                inadequateAt_[2] = w.endSeconds;
            if (stable_ >= cap_ || stable_ >= 4)
                return decision(Action::Hold, "shortfall at allowed maximum");
            const bool emergency = stable_ == 3;
            const bool lowerLimited = summary_.exceedsTwoSlots || w.endSeconds - inadequateAt_[2] <= 90;
            if ((!summary_.capacity && !exploratory) || !summary_.ageKnown) {
                resetStreak();
                return decision(Action::Hold, "higher mode lacks capacity or real-age evidence");
            }
            if (emergency && !lowerLimited) {
                // Never infer 2x's capacity from the deliberately paced 3x rate.
                // A short, reversible lower trial can supply direct evidence.
                if (seconds_ >= 15 && w.endSeconds >= retryAt_[2])
                    return beginTrial(w, 2);
                return decision(Action::Hold, "waiting to check lower mode before emergency");
            }
            if (seconds_ >= (emergency ? 15 : 6) && (!exploratory || summary_.windows >= 3) &&
                w.endSeconds >= retryAt_[stable_ + 1]) {
                if (stable_ == 1 && w.nrEnabled == 0) {
                    const auto fence = checkFence();
                    if (fence == NativePrimeFence::DeviceRemoved)
                        return decision(Action::Hold, "native application fence reports device removal");
                    if (fence == NativePrimeFence::Pending)
                        return decision(Action::Hold, "prior native application fence still pending");
                    if (fence != NativePrimeFence::Ready && (exploratory || fence != NativePrimeFence::Unsupported))
                        return decision(Action::Hold, "no recent native application fence witness");
                }
                return beginTrial(w, stable_ + 1, exploratory);
            }
            return decision(Action::Hold, "waiting for sustained evidence");
        }

      private:
        struct Summary {
            double maxGroupHz{};
            double minHz{std::numeric_limits<double>::infinity()}, maxHz{};
            double minGap{std::numeric_limits<double>::infinity()}, maxGap{};
            double minAge{std::numeric_limits<double>::infinity()}, maxAge{};
            bool ageKnown{true}, capacity{true}, exceedsTwoSlots{true};
            unsigned windows{};
            bool nativeEligible{true}, nativeGpuUnknown{};
            void add(const Window& w) noexcept {
                ++windows;
                maxGroupHz = (std::max)(maxGroupHz, w.measuredGroups / w.durationSeconds);
                minHz = (std::min)(minHz, w.distinctHz);
                maxHz = (std::max)(maxHz, w.distinctHz);
                minGap = (std::min)(minGap, w.p99GapMs);
                maxGap = (std::max)(maxGap, w.p99GapMs);
                ageKnown &= std::isfinite(w.p95RealAgeMs) && w.p95RealAgeMs > 0;
                if (ageKnown) {
                    minAge = (std::min)(minAge, w.p95RealAgeMs);
                    maxAge = (std::max)(maxAge, w.p95RealAgeMs);
                }
                capacity &= w.gpuHeadroomOk == 1 && canProbeFromSlots(w);
                exceedsTwoSlots &= std::isfinite(w.appWorkFloorMs) && w.appWorkFloorMs > 2.05 * slot(w);
            }
        };
        static double slot(const Window& w) noexcept {
            return 1000.0 / w.refreshHz;
        }
        static bool canProbeFromSlots(const Window& w) noexcept {
            // When the source already missed its reservation, worker capacity
            // can be unknown. Only a trial may resolve that counterfactual.
            return w.mode == 1 || (w.workerDeadlinesOk != 0 && (w.slotDeadlinesOk == 1 || w.sourceLate == 1));
        }
        static bool fraction(double v) noexcept {
            return v >= 0 && v <= 1;
        }
        static bool measured(const Window& w) noexcept {
            return std::isfinite(w.refreshHz) && w.refreshHz > 0 && std::isfinite(w.distinctHz) && w.distinctHz >= 0 &&
                   w.distinctHz <= 1.05 * w.refreshHz && std::isfinite(w.p99GapMs) && w.p99GapMs > 0 &&
                   fraction(w.repeatFraction) && fraction(w.missedFraction);
        }
        static bool fits(const Window& w) noexcept {
            return w.distinctHz >= 0.97 * w.refreshHz && w.p99GapMs <= 2 * slot(w) && w.repeatFraction <= 0.025 &&
                   w.missedFraction <= 0.025;
        }
        static bool pressure(const Window& w) noexcept {
            // The band between 94% and 97% does not initiate a trial.
            return w.distinctHz < 0.94 * w.refreshHz || w.p99GapMs > 2.4 * slot(w) || w.repeatFraction > 0.05 ||
                   w.missedFraction > 0.05;
        }
        Decision decision(Action action, const char* reason) const noexcept {
            return {action, requestedMode(), reason};
        }
        void resetStreak() noexcept {
            seconds_ = 0;
            direction_ = 0;
            summary_ = {};
        }
        void clearEvidence() noexcept {
            resetStreak();
            retryAt_.fill(0);
            failures_.fill(0);
            inadequateAt_.fill(-std::numeric_limits<double>::infinity());
            confirmedPairs_ = 0;
            repeatPairBy_ = 0;
            stableStart_ = 0;
            boundaryPending_ = false;
        }
        Decision interrupt(const char* reason) noexcept {
            confirmedPairs_ = 0;
            inadequateAt_.fill(-std::numeric_limits<double>::infinity());
            if (trial_)
                return failedTrial(lastEnd_, reason);
            resetStreak();
            return decision(Action::Hold, reason);
        }
        Decision beginTrial(const Window& w, int mode, bool exploratory = false) noexcept {
            if (mode != 4)
                confirmedPairs_ = 0;
            baseline_ = summary_;
            trial_ = mode;
            trialStart_ = w.endSeconds + 1.0; // Drop the first partial/transition window.
            trialDeadline_ = w.endSeconds + 20.0;
            boundaryPending_ = true;
            resetStreak();
            if (exploratory)
                return decision(Action::Probe, "testing native shortfall with missing GPU timing");
            return decision(Action::Probe,
                            mode < stable_ ? "testing less synthesis" : "testing sustained app shortfall");
        }
        Decision failedTrial(double now, const char* reason) noexcept {
            const int target = trial_;
            trial_ = 0;
            confirmedPairs_ = 0;
            const int count = failures_[target] = (std::min)(failures_[target] + 1, 5);
            retryAt_[target] = now + 15 * (1 << (count - 1));
            stableStart_ = now + 1.0;
            boundaryPending_ = true;
            resetStreak();
            return decision(Action::Revert, reason);
        }
        Decision leaveEmergency(double now, const char* reason) noexcept {
            stable_ = 3;
            retryAt_[4] = now + 30;
            stableStart_ = now + 1.0;
            boundaryPending_ = true;
            resetStreak();
            return decision(Action::Revert, reason);
        }
        static bool benefits(const Summary& baseline, const Summary& trial, const Window& w, bool emergency) noexcept {
            const double hzMargin =
                (std::max)({0.015 * w.refreshHz, baseline.maxHz - baseline.minHz, trial.maxHz - trial.minHz});
            const double gapMargin =
                (std::max)({0.10 * slot(w), baseline.maxGap - baseline.minGap, trial.maxGap - trial.minGap});
            const double gain = trial.minHz - baseline.maxHz, shorterGaps = baseline.minGap - trial.maxGap;
            if (emergency)
                return gain > hzMargin && shorterGaps > gapMargin;
            return (gain > hzMargin || shorterGaps > gapMargin) && gain >= -0.005 * w.refreshHz &&
                   shorterGaps >= -0.05 * slot(w);
        }
        static Summary pooled(Summary lhs, const Summary& rhs) noexcept {
            lhs.minHz = (std::min)(lhs.minHz, rhs.minHz);
            lhs.maxHz = (std::max)(lhs.maxHz, rhs.maxHz);
            lhs.minGap = (std::min)(lhs.minGap, rhs.minGap);
            lhs.maxGap = (std::max)(lhs.maxGap, rhs.maxGap);
            return lhs;
        }
        Decision evaluateTrial(const Window& w) noexcept {
            const bool upward = trial_ > stable_;
            // A real 2x comparison can fail even with perfect synthesis. Count
            // an extra group at the window boundary and require measured app
            // pressure as well. This never qualifies 4x or relabels a late slot.
            // Compare like workloads. A collapse in group rate during the
            // probe could instead be a transient stall.
            const bool baseLimited =
                trial_ == 2 && stable_ == 3 && w.measuredGroups >= 8 && w.durationSeconds >= 2 && w.sourceLate == -1 &&
                baseline_.maxGroupHz > 0 && w.measuredGroups / w.durationSeconds >= .90 * baseline_.maxGroupHz &&
                (w.measuredGroups + 1.) * 2 < .94 * w.refreshHz * w.durationSeconds && w.currentGpuBudgetOk == 1 &&
                w.workerDeadlinesOk != 0 && std::isfinite(w.appCpuP75Ms) && w.appCpuP75Ms > 2 * slot(w) &&
                std::isfinite(w.p95RealAgeMs) && w.p95RealAgeMs > 0;
            if (!upward && pressure(w) && w.appLimited == 1 && (canProbeFromSlots(w) || baseLimited)) {
                // A measured failure of the lower mode is informative even if
                // its GPU estimate would not admit adding more work there.
                inadequateAt_[trial_] = w.endSeconds;
            }
            const bool unsafe = w.qualityOk == 0 || (trial_ > 1 && w.slotDeadlinesOk == 0);
            if (unsafe || (upward && (w.qualityOk != 1 || w.currentGpuBudgetOk != 1 || w.slotDeadlinesOk != 1))) {
                return failedTrial(w.endSeconds, "probe lacks safe slot, GPU or quality evidence");
            }
            if (!fits(w)) {
                return failedTrial(w.endSeconds, "probe missed cadence or tail target");
            }
            summary_.add(w);
            seconds_ += w.durationSeconds;
            if (seconds_ < 6)
                return decision(Action::Hold, "measuring probe");
            if (!summary_.ageKnown || !baseline_.ageKnown) {
                return failedTrial(w.endSeconds, "probe lacks comparable real handoff age");
            }
            // App-End to real handoff can include an extra scheduled slot as
            // the multiplier rises. Only a measured win in *both* cadence and
            // tails can spend that slot; lower modes retain the 1 ms noise floor.
            const bool bothImprove = upward && benefits(baseline_, summary_, w, true);
            const double ageAllowance = bothImprove ? slot(w) : 1.0;
            if (summary_.maxAge > baseline_.minAge + ageAllowance) {
                return failedTrial(w.endSeconds, "probe worsened real-frame age");
            }
            if (upward) {
                if (!benefits(baseline_, summary_, w, trial_ == 4)) {
                    return failedTrial(w.endSeconds, "no repeatable benefit within age budget");
                }
                if (trial_ == 4 && ++confirmedPairs_ < 2) {
                    firstBaseline_ = baseline_;
                    firstTrial_ = summary_;
                    trial_ = 0;
                    retryAt_[4] = w.endSeconds + 10;
                    repeatPairBy_ = w.endSeconds + 90;
                    stableStart_ = w.endSeconds + 1.0;
                    boundaryPending_ = true;
                    resetStreak();
                    return decision(Action::Revert, "repeat the paired emergency comparison");
                }
                if (trial_ == 4 &&
                    !benefits(pooled(baseline_, firstBaseline_), pooled(summary_, firstTrial_), w, true)) {
                    return failedTrial(w.endSeconds, "emergency gain within run-to-run variation");
                }
            }
            stable_ = trial_;
            trial_ = 0;
            failures_[stable_] = 0;
            confirmedPairs_ = 0;
            resetStreak();
            return decision(Action::Recommend, "qualified measured mode");
        }

        int cap_, floor_{}, stable_{}, trial_{}, direction_{}, confirmedPairs_{};
        bool boundaryPending_{};
        double lastEnd_{Unknown}, lastRefresh_{Unknown}, seconds_{}, trialStart_{}, trialDeadline_{}, repeatPairBy_{},
            stableStart_{};
        std::uint64_t epoch_{};
        Summary summary_, baseline_, firstBaseline_, firstTrial_;
        std::array<double, 5> retryAt_{}, inadequateAt_{};
        std::array<int, 5> failures_{};
    };
} // namespace vdxr::auto_fg
