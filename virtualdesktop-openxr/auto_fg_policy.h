#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

namespace vdxr::auto_fg {
    // Fixed 4x remains a manual choice. An explicit larger ceiling is
    // available to offline replays of historical policies.
    constexpr int DefaultMaxMode = 3;
    constexpr double Unknown = std::numeric_limits<double>::quiet_NaN();

    // A starting request never changes the allocated ceiling. Allow rounding of
    // the negotiated period, and keep the conservative seed for unknown clocks.
    inline int startingMode(double refreshHz, bool nrEnabled, int cap = DefaultMaxMode) noexcept {
        const bool lowerRate =
            std::abs(refreshHz - 90.) < .5 || std::abs(refreshHz - 96.) < .5 || std::abs(refreshHz - 100.) < .5;
        return (std::min)(std::clamp(cap, 1, 4), !nrEnabled && lowerRate ? 2 : 3);
    }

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
        double appCpuP75Ms{Unknown}; // Observed render span. Requires independent delivery evidence.
        unsigned measuredGroups{};
        int resumeProbe{};   // Smallest viable trial from complete native GPU bins after an interruption.
        bool nrShortfall{};  // Three short, contiguous NR samples. Replaces rather than extends the ordinary baseline.
        bool nrSustained{};  // 3x game work still exceeds 2x on at least three quarters of groups.
        bool nrRoomForTwo{}; // Recent paired game timings, only for a reversible return trial.
        int cpuProbe{};      // Lowest useful CPU-driven probe, or ongoing 3x demand. Never proves a clock.
        bool lowerGpuLimited{}; // Measured app GPU work exceeds the lower mode's entire budget.
        bool longPause{};       // Includes a loading sequence of individually brief, non-gameplay groups.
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
        explicit Governor(int maxMode = DefaultMaxMode, int initial = 3) noexcept : cap_(std::clamp(maxMode, 1, 4)) {
            reset(initial);
        }

        void reset(int initial = 3) noexcept {
            stable_ = (std::min)(std::clamp(initial, 2, 3), cap_);
            qualified_ = false;
            epoch_ = 0;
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

        bool watchNrShortfall(double now) const noexcept {
            return cap_ == 3 && stable_ == 2 && floor_ == 2 && !trial_ && !boundaryPending_ && now >= stableStart_ &&
                   now >= retryAt_[3] && now >= nrShortcutAt_;
        }

        // The collector checks this before cutting short its regular two-second
        // interval. Borderline workloads must keep their normal evidence clock.
        static bool validNrShortfall(const Window& w) noexcept {
            const double slots = w.refreshHz * w.durationSeconds;
            return w.mode == 2 && w.nrEnabled == 1 && w.steady && measured(w) && w.durationSeconds >= 1 &&
                   w.durationSeconds < 1.3 && w.measuredGroups >= 24 && w.runtimeCadenceOk == 1 && w.appLimited == 1 &&
                   w.workerDeadlinesOk != 0 && w.gpuHeadroomOk == 1 && w.currentGpuBudgetOk == 1 &&
                   std::isfinite(w.p95RealAgeMs) && w.p95RealAgeMs > 0 && w.appCpuP75Ms > 2.06 * slot(w) &&
                   w.appCpuP75Ms < 3 * slot(w) && 2 * (w.measuredGroups + 1.) < .94 * slots &&
                   3. * w.measuredGroups >= .97 * slots && w.distinctHz <= .85 * w.refreshHz &&
                   w.distinctHz * w.durationSeconds > w.measuredGroups + 1. &&
                   // The game can miss 20% of the target even when no S1 is repeated.
                   (w.p99GapMs >= 1.6 * slot(w) || (w.distinctHz <= .80 * w.refreshHz && w.p99GapMs >= 1.35 * slot(w)));
        }

        template <typename CheckFence = MissingNativePrimeFence>
        Decision observe(const Window& w,
                         bool nativeTrialWitness = false,
                         bool unchangedVisiblePause = false,
                         CheckFence checkFence = {},
                         bool recoveredPressure = false) noexcept {
            // Each stage needs the very next matching window. Any early exit,
            // interruption or stale reservation otherwise consumes the opportunity.
            const auto retryStage = std::exchange(nrRetry_, NrRetry::None);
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
                lastGoodNrTwo_ = Unknown;
                // A visible gap can erase the only clock witness during priming.
                // Permit one renewed 2x measurement after the usual backoff.
                if (stable_ == 1 && trial_ == 2 && !failures_[2])
                    cpuRecovery_ = true;
                return failedTrial(w.endSeconds, "probe interrupted by a long visible handoff gap");
            }
            if (std::isfinite(previousEnd) && (workloadChanged || floorChanged)) {
                const int previous = requestedMode();
                trial_ = 0;
                // Carry only a proven mode across a same-rate resize. A different
                // clock needs a new seed and no trial survives the boundary.
                const bool retain = qualified_ && !refreshChanged && !floorChanged && stable_ <= 3;
                if (stable_ == 4)
                    stable_ = 3;
                else if (workloadChanged && !retain)
                    stable_ = startingMode(w.refreshHz, w.nrEnabled != 0, cap_);
                else
                    stable_ = (std::max)(stable_, floor_);
                qualified_ = retain;
                clearEvidence(retain);
                cpuRecovery_ = retain && stable_ == 1;
                boundaryPending_ = previous != stable_;
                stableStart_ = w.endSeconds + 1.0;
                return decision(previous != stable_ ? Action::Revert : Action::Hold,
                                workloadChanged ? "observing new workload" : "observing new NR setting");
            }
            if (w.interrupted) {
                // A single repeated input breaks evidence but cannot reopen a
                // failed clock check. A loading sequence can span many events.
                if (!trial_ && stable_ == 1 && qualified_ && (w.longPause || w.durationSeconds >= .5))
                    cpuRecovery_ = true;
                return interrupt("gameplay interrupted");
            }
            if (trial_ && w.endSeconds >= trialDeadline_)
                return failedTrial(w.endSeconds, "probe deadline expired");
            const double start = w.endSeconds - w.durationSeconds;
            // This independent interval can straddle an ordinary 2s boundary.
            // Do not add overlapping evidence or let a short sample grade a trial.
            if (w.nrShortfall) {
                if (!watchNrShortfall(start) || !validNrShortfall(w)) {
                    // A rejected supplemental sample does not own the
                    // normal interval, including any active verification.
                    lastEnd_ = previousEnd;
                    return decision(Action::Hold, "insufficient NR shortfall evidence");
                }
                // The collector reports a normal bin every two seconds.
                // A short sample can close it early or overlap its start,
                // but cannot skip a whole bin plus a final group.
                if (!std::isfinite(previousEnd) || w.endSeconds - previousEnd > 2. + 4. / w.refreshHz)
                    return interrupt("disjoint NR shortfall");
                resetStreak();
                summary_.add(w);
                summary_.nrShortfall = true;
                if (qualified_ && !failures_[3] && std::abs(w.refreshHz - 144.) < .5 && !w.longPause)
                    nrRetry_ = NrRetry::Starting;
                return beginTrial(w, 3);
            }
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
                // A previous 2x window can drain after the request. It cannot
                // grade 3x or consume its settling bin. Keep the original deadline.
                if (trial_ && baseline_.probeOnlyTwo && boundaryPending_ && w.mode == 2 && w.durationSeconds >= 2 &&
                    w.endSeconds - (trialDeadline_ - TrialLimitSeconds) < 2.3 && w.distinctHz >= .80 * w.refreshHz &&
                    w.distinctHz <= .90 * w.refreshHz && w.steady && w.runtimeCadenceOk == 1 && w.appLimited == 1 &&
                    w.qualityOk == 1 && measured(w) && w.slotDeadlinesOk == 1 && w.workerDeadlinesOk == 1 &&
                    w.currentGpuBudgetOk == 1 && w.sourceLate == 0 && w.repeatFraction == 0 && w.missedFraction == 0) {
                    trialStart_ = w.endSeconds + 1.;
                    return decision(Action::Hold, "waiting for 3x activation");
                }
                // A previously queued mode cannot consume the new 3x
                // settling interval. Keep the original wall-clock deadline.
                if (trial_ && (baseline_.fastThree || baseline_.nrRetry) && boundaryPending_) {
                    trialStart_ = w.endSeconds + 1.;
                    // There is no 3x evidence to reset during a normal native drain.
                    if (summary_.tailCheck == TailCheck::Eligible && w.mode == 1 && w.steady &&
                        w.runtimeCadenceOk == 1 && measured(w))
                        return decision(Action::Hold, "waiting for requested mode");
                }
                if (trial_ && summary_.tailCheck == TailCheck::Confirm)
                    return failedTrial(w.endSeconds, "mode changed during 3x confirmation");
                if (trial_ && (summary_.probeOnlyTwo || baseline_.probeOnlyTwo))
                    return failedTrial(w.endSeconds, "mode changed during provisional comparison");
                resetStreak();
                return decision(Action::Hold, "waiting for requested mode");
            }
            // Only an explicitly requested switch can drain one outgoing group
            // beyond the normal timestamp tolerance. Never count that time as evidence.
            const bool retryWindow = retryStage != NrRetry::None && validNrRetryWindow(w);
            const bool retryBoundary = retryWindow && boundaryPending_ && start >= previousEnd - 1e-6 &&
                                       start - previousEnd <= .05 + (trial_ ? stable_ : 3) / w.refreshHz;
            boundaryPending_ = false;
            if (trial_ && start + 0.05 < trialStart_) {
                if (retryBoundary && retryStage == NrRetry::Starting && w.slotDeadlinesOk == 1 &&
                    w.workerDeadlinesOk == 1 && w.qualityOk == 1 && w.sourceLate == 0 && fits(w))
                    nrRetry_ = NrRetry::FirstGrade;
                return decision(Action::Hold, "probe settling");
            }
            if (!trial_ && start + 0.05 < stableStart_) {
                if (retryBoundary && retryStage == NrRetry::Returning)
                    nrRetry_ = NrRetry::Recovering;
                return decision(Action::Hold, "restored mode settling");
            }
            // Separate the retry streak from ordinary timing evidence. A restored
            // clock or one unqualified bin must not inherit supplemental pressure.
            const bool retry = recoveredPressure && !trial_ && stable_ == 1 && cap_ >= 2 && w.nrEnabled == 0 &&
                               w.runtimeCadenceOk == 0 && w.appLimited == 1 && w.gpuHeadroomOk == 1 &&
                               w.distinctHz > 0 && w.distinctHz < .94 * w.refreshHz && w.repeatFraction == 0;
            const bool resume = w.resumeProbe >= 2 && w.resumeProbe <= 3 && w.resumeProbe <= cap_ && !trial_ &&
                                stable_ == 1 && w.nrEnabled == 0 && w.appLimited == 1 &&
                                w.gpuHeadroomOk == (w.resumeProbe == 2 ? 1 : 0) && w.measuredGroups >= 8 &&
                                w.distinctHz > 0 && w.distinctHz < (w.resumeProbe == 2 ? .94 : .50) * w.refreshHz &&
                                w.repeatFraction == 0;
            // Native has no adjacent generated handoffs with which to re-establish
            // cadence. Allow one clock-discovery trial after a genuine boundary.
            const bool cpuResume = cpuRecovery_ && cap_ == 3 && stable_ == 1 && !trial_ && w.mode == 1 &&
                                   w.nrEnabled == 0 && w.runtimeCadenceOk == 0 && w.resumeProbe == 0 &&
                                   (w.cpuProbe == 2 || w.cpuProbe == 3) && w.appLimited == 1 &&
                                   w.currentGpuBudgetOk == 1 && w.gpuHeadroomOk == 1 && w.repeatFraction == 0 &&
                                   w.distinctHz > .33 * w.refreshHz && w.distinctHz < .90 * w.refreshHz &&
                                   w.measuredGroups >= 24 && w.durationSeconds >= 2 && w.durationSeconds < 2.3;
            const bool measuredDelivery = (w.runtimeCadenceOk == 1 || retry || resume || cpuResume) && measured(w);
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
                return evaluateTrial(w, retryWindow && retryStage == NrRetry::FirstGrade);
            }
            if (resume || cpuResume) {
                const int target = cpuResume ? 2 : w.resumeProbe;
                const int recovery = cpuResume ? 6 : 1 + target;
                // Never restart at 3x on the pause itself. Require three new
                // consecutive gameplay bins that agree on the lowest viable trial.
                if (direction_ != recovery)
                    resetStreak();
                direction_ = recovery;
                summary_.add(w);
                seconds_ += w.durationSeconds;
                if (seconds_ >= 6 && summary_.windows >= 3 && summary_.ageKnown && w.endSeconds >= retryAt_[target]) {
                    const auto fence = checkFence();
                    if (fence == NativePrimeFence::Ready || (!cpuResume && fence == NativePrimeFence::Unsupported)) {
                        summary_.cpuDiscovery = cpuResume;
                        return beginTrial(w, target);
                    }
                }
                return decision(Action::Hold, "measuring resumed native GPU pressure");
            }
            const bool sufficient = fits(w);
            if (sufficient && w.qualityOk == 1 && w.slotDeadlinesOk == 1)
                qualified_ = true;
            const bool distressed = pressure(w);
            if (!distressed || w.appLimited != 1)
                provisionalRecheck_ = 0;
            const bool synthesisTrouble = !sufficient && stable_ > 1 && w.workerDeadlinesOk == 0;
            if (cap_ == 3 && stable_ == 2 && w.nrEnabled == 1 && sufficient && w.qualityOk == 1 &&
                w.slotDeadlinesOk == 1 && w.currentGpuBudgetOk == 1 && w.workerDeadlinesOk == 1)
                lastGoodNrTwo_ = w.endSeconds;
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
            if (sufficient && stable_ < 4 && w.lowerGpuLimited) {
                resetStreak();
                return decision(Action::Hold, "GPU work exceeds lower mode budget");
            }
            if (overBudget && !possibleThrottle) {
                resetStreak();
                return decision(Action::Hold, "application work exceeds lower mode budget");
            }
            // A capped 3x trial cannot unlock 4x. When the app is slower than even
            // 3x, keep the fresh slots the worker is delivering. Allow one group
            // at the measurement boundary. This is a veto for this window only.
            if (cap_ == 3 && stable_ == 3 && distressed && w.appLimited == 1 && w.workerDeadlinesOk == 1 &&
                w.measuredGroups >= 8 && std::isfinite(w.appCpuP75Ms) && w.appCpuP75Ms > 1.03 * 3 * slot(w) &&
                3 * (w.measuredGroups + 1.) < .94 * w.refreshHz * w.durationSeconds &&
                w.distinctHz * w.durationSeconds > 2 * (w.measuredGroups + 1.)) {
                resetStreak();
                return decision(Action::Hold, "3x delivers more than two fresh images per slow group");
            }
            // Some late 2x groups have no usable source-ready timestamp. Permit a
            // trial only when both game time and the observed real-group rate put
            // 2x below target but the observed group rate could sustain 3x.
            // Keep this streak separate. It never establishes worker capacity.
            const bool slowGroups = cap_ == 3 && stable_ == 2 && w.appLimited == 1 && w.slotDeadlinesOk == 0 &&
                                    w.sourceLate == -1 && w.workerDeadlinesOk != 0 && w.gpuHeadroomOk == 1 &&
                                    w.currentGpuBudgetOk == 1 && w.measuredGroups >= 8 && w.durationSeconds >= 2 &&
                                    w.appCpuP75Ms > 2.06 * slot(w) && w.appCpuP75Ms < 3 * slot(w) &&
                                    2 * (w.measuredGroups + 1.) < .94 * w.refreshHz * w.durationSeconds &&
                                    3 * (w.measuredGroups + 1.) >= .94 * w.refreshHz * w.durationSeconds &&
                                    w.distinctHz * w.durationSeconds > w.measuredGroups + 1. &&
                                    w.distinctHz < .94 * w.refreshHz && w.repeatFraction > 0 && w.missedFraction > 0;
            const int direction = possibleThrottle   ? -3
                                  : sufficient       ? -1
                                  : synthesisTrouble ? -2
                                  : retry            ? 2
                                  : slowGroups       ? 5
                                                     : 1;
            if (direction != direction_)
                resetStreak();
            direction_ = direction;
            // Only fresh real native handoffs with a healthy live SDK can explore unknown GPU capacity.
            // All known GPU observations keep the usual attribution and capacity gates.
            const bool nativeCandidate = nativeTrialWitness && stable_ == 1 && w.mode == 1 && w.nrEnabled == 0 &&
                                         cap_ >= 2 && w.distinctHz > 0 && w.distinctHz < .94 * w.refreshHz &&
                                         w.repeatFraction == 0 && std::isfinite(w.p95RealAgeMs) && w.p95RealAgeMs > 0 &&
                                         (w.gpuHeadroomOk == -1 || (w.gpuHeadroomOk == 1 && w.appLimited == 1));
            const auto accumulate = [&](const Window& bin, bool eligible) {
                seconds_ += bin.durationSeconds;
                summary_.add(bin);
                summary_.nativeEligible &= eligible;
                summary_.nativeGpuUnknown |= bin.gpuHeadroomOk == -1;
            };
            // A blocked 3x retry may span many 2-second windows. Compare
            // against only the latest three. A reset sets windows to zero,
            // so both entries must be overwritten before they can be reused.
            if (stable_ == 1 && provisionalRecheck_ > 0) {
                if (summary_.windows >= 2) {
                    summary_ = {};
                    seconds_ = 0;
                    for (const auto& prior : recentNative_)
                        accumulate(prior.window, prior.eligible);
                }
                recentNative_[0] = recentNative_[1];
                recentNative_[1] = {w, nativeCandidate};
            }
            accumulate(w, nativeCandidate);
            const bool exploratory = summary_.nativeEligible && summary_.nativeGpuUnknown;

            // Two complete windows can demonstrate that even perfect 2x
            // cannot reach the target. Do not start the shortcut on an old
            // clock, a failed 3x trial, a mixed window or a single spike.
            const double positions = w.durationSeconds * w.refreshHz;
            const bool strong =
                cap_ == 3 && stable_ < 3 && distressed && direction_ == 1 && w.nrEnabled == 0 && w.cpuProbe == 3 &&
                w.runtimeCadenceOk == 1 && w.appLimited == 1 && w.gpuHeadroomOk == 1 && w.currentGpuBudgetOk == 1 &&
                w.measuredGroups >= 24 && w.durationSeconds >= 2 && w.durationSeconds < 2.3 &&
                w.appCpuP75Ms > 2.06 * slot(w) && w.appCpuP75Ms < 3 * slot(w) && w.repeatFraction == 0 &&
                2. * (w.measuredGroups + 1.) < .94 * positions && 3. * w.measuredGroups >= .97 * positions &&
                std::isfinite(w.p95RealAgeMs) && w.p95RealAgeMs > 0 && w.distinctHz <= .94 * w.refreshHz &&
                (stable_ == 1 ? nativeCandidate
                              : w.workerDeadlinesOk == 1 && w.sourceLate == 0 && w.slotDeadlinesOk == 1);
            summary_.strongWindows = strong ? summary_.strongWindows + 1 : 0;
            NativePrimeFence nativeFence = NativePrimeFence::Unchecked;
            if (summary_.strongWindows >= 2 && !failures_[3] && w.endSeconds >= retryAt_[3] &&
                (stable_ != 1 ||
                 (w.endSeconds >= retryAt_[2] && (nativeFence = checkFence()) == NativePrimeFence::Ready))) {
                // Grade against exactly the two qualifying bins. An older
                // high-FPS bin with one long gap can otherwise make success
                // impossible even at perfect delivery throughout the trial.
                summary_ = {};
                summary_.add(previousStrong_);
                summary_.add(w);
                summary_.fastThree = true;
                return beginTrial(w, 3);
            }
            if (strong)
                previousStrong_ = w;

            // A recently successful NR 2x in this scene can be retested
            // after two clean low-work windows. Never shorten startup,
            // a post-load observation, or the real 2x qualification.
            const bool easyNr = stable_ == 3 && w.nrEnabled == 1 && (baseline_.nrShortfall || baseline_.nrRetry) &&
                                w.endSeconds - lastGoodNrTwo_ <= 90 && !possibleThrottle && sufficient &&
                                w.nrRoomForTwo && w.durationSeconds >= 2 && w.durationSeconds < 2.3 &&
                                w.workerDeadlinesOk == 1 && w.currentGpuBudgetOk == 1 && w.qualityOk == 1 &&
                                w.slotDeadlinesOk == 1 && w.repeatFraction == 0 && w.missedFraction == 0;
            summary_.lightNrWindows = easyNr ? summary_.lightNrWindows + 1 : 0;
            if ((sufficient || synthesisTrouble) && stable_ > floor_ &&
                (seconds_ >= (possibleThrottle ? 90 : 10) || summary_.lightNrWindows >= 2) &&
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
            const bool emergency = stable_ == 3;
            const bool lowerLimited = summary_.exceedsTwoSlots || w.endSeconds - inadequateAt_[2] <= 90;
            const bool checkLower = emergency && !lowerLimited;
            // The ceiling blocks escalation, never a reversible 3x to 2x trial.
            if (stable_ >= cap_ && !checkLower)
                return decision(Action::Hold, "shortfall at allowed maximum");
            if ((!summary_.capacity && !exploratory && !slowGroups) || !summary_.ageKnown) {
                resetStreak();
                return decision(Action::Hold, "higher mode lacks capacity or real-age evidence");
            }
            if (checkLower) {
                // Never infer 2x's capacity from the deliberately paced 3x rate.
                // A short, reversible lower trial can supply direct evidence.
                if (seconds_ >= 15 && w.endSeconds >= retryAt_[2])
                    return beginTrial(w, 2);
                return decision(Action::Hold, "waiting to check lower mode");
            }
            // The failed trial still owns its full backoff. Only three new
            // slow-group windows that can feed 3x get one earlier measurement.
            // Unknown 2x worker capacity cannot qualify the 3x result.
            if (retryWindow && retryStage == NrRetry::Recovering && slowGroups &&
                3. * w.measuredGroups >= .97 * positions && w.endSeconds < retryAt_[3]) {
                if (summary_.windows == 3 && seconds_ >= 6) {
                    summary_.nrRetry = true;
                    return beginTrial(w, 3);
                }
                if (summary_.windows < 3)
                    nrRetry_ = NrRetry::Recovering;
            }
            if (seconds_ >= (emergency ? 15 : 6) && (!(exploratory || retry || slowGroups) || summary_.windows >= 3) &&
                w.endSeconds >= retryAt_[stable_ + 1]) {
                if (stable_ == 1 && w.nrEnabled == 0) {
                    // Only suppress an identical, already measured shortfall.
                    // A changed workload gets the ordinary 2x test immediately.
                    if (w.endSeconds < provisionalRecheck_ && w.appCpuP75Ms > 2.05 * slot(w) &&
                        w.appCpuP75Ms < 3 * slot(w) && summary_.typicalGroupHz() < .5 * w.refreshHz &&
                        std::abs(summary_.typicalGroupHz() - baseline_.typicalGroupHz()) < .03 * w.refreshHz) {
                        return decision(Action::Hold, "same pressure while 3x is backing off");
                    }
                    const auto fence = nativeFence == NativePrimeFence::Unchecked ? checkFence() : nativeFence;
                    if (fence == NativePrimeFence::DeviceRemoved)
                        return decision(Action::Hold, "native application fence reports device removal");
                    if (fence == NativePrimeFence::Pending)
                        return decision(Action::Hold, "prior native application fence still pending");
                    if (fence != NativePrimeFence::Ready &&
                        (exploratory || retry || fence != NativePrimeFence::Unsupported))
                        return decision(Action::Hold, "no recent native application fence witness");
                }
                return beginTrial(w, stable_ + 1, exploratory);
            }
            return decision(Action::Hold, "waiting for sustained evidence");
        }

      private:
        static constexpr double TrialLimitSeconds = 20.;
        enum class TailCheck { Disabled, Eligible, Confirm };
        enum class NrRetry { None, Starting, FirstGrade, Returning, Recovering };
        struct Summary {
            TailCheck tailCheck{TailCheck::Disabled};
            double maxGroupHz{};
            std::array<double, 3> recentGroupHz{};
            std::array<double, 2> recentHz{};
            double typicalGroupHz() const noexcept {
                auto rates = recentGroupHz;
                if (windows < rates.size())
                    return 0;
                std::sort(rates.begin(), rates.end());
                return rates[1];
            }
            double minHz{std::numeric_limits<double>::infinity()}, maxHz{};
            double minGap{std::numeric_limits<double>::infinity()}, maxGap{};
            double minAge{std::numeric_limits<double>::infinity()}, maxAge{};
            bool ageKnown{true}, capacity{true}, exceedsTwoSlots{true};
            unsigned windows{};
            bool nativeEligible{true}, nativeGpuUnknown{}, partialWin{true}, cleanDelivery{true};
            bool sustainedTwoPressure{true}, fullTwo{true};
            bool probeOnlyTwo{}; // This 2x sample can test 3x but cannot become the rollback mode.
            bool nrShortfall{}, nrRetry{}, fastThree{}, cpuDiscovery{}, cpuDriven{};
            unsigned lightNrWindows{}, strongWindows{};
            void add(const Window& w) noexcept {
                recentGroupHz[windows % recentGroupHz.size()] = w.measuredGroups / w.durationSeconds;
                recentHz[windows % recentHz.size()] = w.distinctHz;
                ++windows;
                cpuDriven |= w.mode == 1 && (w.cpuProbe == 2 || w.cpuProbe == 3);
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
        static bool validNrRetryWindow(const Window& w) noexcept {
            return w.nrEnabled == 1 && w.steady && !w.longPause && w.runtimeCadenceOk == 1 && measured(w) &&
                   w.durationSeconds >= 2 && w.durationSeconds < 2.3 && w.measuredGroups >= 24 &&
                   std::isfinite(w.appCpuP75Ms) && w.appCpuP75Ms > 0 && std::isfinite(w.p95RealAgeMs) &&
                   w.p95RealAgeMs > 0 && w.gpuHeadroomOk == 1 && w.currentGpuBudgetOk == 1 &&
                   (w.workerDeadlinesOk == -1 || w.workerDeadlinesOk == 1);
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
        void clearEvidence(bool keepBackoff = false) noexcept {
            nrRetry_ = NrRetry::None;
            resetStreak();
            cpuRecovery_ = false;
            baseline_ = {};
            if (!keepBackoff) {
                retryAt_.fill(0);
                failures_.fill(0);
                nrShortcutAt_ = 0;
            }
            provisionalRecheck_ = 0;
            lastGoodNrTwo_ = Unknown;
            inadequateAt_.fill(-std::numeric_limits<double>::infinity());
            confirmedPairs_ = 0;
            repeatPairBy_ = 0;
            stableStart_ = 0;
            boundaryPending_ = false;
        }
        Decision interrupt(const char* reason) noexcept {
            provisionalRecheck_ = 0;
            lastGoodNrTwo_ = Unknown;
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
            provisionalRecheck_ = 0;
            cpuRecovery_ = false;
            baseline_ = summary_;
            baseline_.cpuDriven &= stable_ == 1 && mode == 2;
            if (mode == 2) {
                lastGoodNrTwo_ = Unknown;
                if (seconds_ >= 10)
                    baseline_.lightNrWindows = 0;
            }
            trial_ = mode;
            trialStart_ = w.endSeconds + 1.0; // Drop the first partial/transition window.
            trialDeadline_ = w.endSeconds + TrialLimitSeconds;
            boundaryPending_ = true;
            resetStreak();
            // Only a direct native trial. A 2x bridge can also have a native rollback mode.
            if (w.mode == 1 && mode == 3 && baseline_.fastThree)
                summary_.tailCheck = TailCheck::Eligible;
            if (baseline_.probeOnlyTwo)
                return decision(Action::Probe, "testing 3x after provisional 2x delivery");
            if (exploratory)
                return decision(Action::Probe, "testing native shortfall with missing GPU timing");
            return decision(Action::Probe,
                            mode < stable_ ? "testing less synthesis" : "testing sustained app shortfall");
        }
        Decision failedTrial(double now, const char* reason, bool pressureEnded = false) noexcept {
            const int target = trial_;
            if (stable_ == 1 && target == 3 && baseline_.fastThree && !failures_[3])
                cpuRecovery_ = true; // The failed trial may have invalidated the clock. Measure 2x independently.
            if (pressureEnded) {
                // A lighter game did not disqualify 3x. Pause the shortcut
                // without penalizing ordinary sustained-pressure decisions.
                nrShortcutAt_ = now + 15;
            } else {
                const int count = failures_[target] = (std::min)(failures_[target] + 1, 5);
                retryAt_[target] = now + 15 * (1 << (count - 1));
            }
            return restoreStable(now, reason);
        }
        Decision restoreStable(double now, const char* reason) noexcept {
            trial_ = 0;
            confirmedPairs_ = 0;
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
        Decision evaluateTrial(const Window& w, bool firstNrGrade) noexcept {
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
            const bool unsafe =
                w.qualityOk == 0 || (trial_ > 1 && w.slotDeadlinesOk == 0) ||
                (baseline_.nrShortfall && w.workerDeadlinesOk == 0) ||
                (baseline_.lightNrWindows >= 2 && (w.workerDeadlinesOk != 1 || w.currentGpuBudgetOk != 1));
            if (unsafe || (upward && (w.qualityOk != 1 || w.currentGpuBudgetOk != 1 || w.slotDeadlinesOk != 1)) ||
                (baseline_.nrRetry &&
                 (!validNrRetryWindow(w) || w.workerDeadlinesOk != 1 || w.sourceLate != 0 || !fits(w)))) {
                // An app that briefly cannot feed even 3x says little about
                // synthesis capacity. Reject the trial and keep the failure count.
                if (firstNrGrade && baseline_.nrShortfall && w.appLimited == 1 && w.sourceLate == 1 &&
                    w.workerDeadlinesOk == 1 && w.qualityOk == 0 && w.slotDeadlinesOk == 0 &&
                    w.appCpuP75Ms > 1.03 * 3 * slot(w) &&
                    3 * (w.measuredGroups + 1.) < .94 * w.refreshHz * w.durationSeconds)
                    nrRetry_ = NrRetry::Returning;
                return failedTrial(w.endSeconds, "probe lacks safe slot, GPU or quality evidence");
            }
            // When native cannot supply half the target, compare 2x against
            // measured native performance as well as the absolute target.
            // A bin spanning the load change can include earlier light play.
            // Use the median of three fresh bins. Keep the worst-bin checks in benefits().
            if (baseline_.cpuDriven && w.cpuProbe == 1 && fits(w))
                return restoreStable(w.endSeconds, "native workload returned during 2x trial");
            const double nativeRate = baseline_.typicalGroupHz();
            const bool nativeGain = stable_ == 1 && trial_ == 2 && nativeRate > 0 && nativeRate < .5 * w.refreshHz &&
                                    w.measuredGroups >= 8 && w.measuredGroups >= .90 * nativeRate * w.durationSeconds &&
                                    w.distinctHz >= .80 * w.refreshHz && w.distinctHz >= 1.75 * nativeRate &&
                                    w.workerDeadlinesOk == 1 && w.sourceLate == 0 && w.repeatFraction == 0 &&
                                    w.missedFraction == 0;
            const bool partial = nativeGain && w.p99GapMs <= 1.6 * slot(w);
            // A clock-quantized 2x can restore the target rate while trimming
            // less than a tenth of a slot off an already two-slot native tail.
            summary_.fullTwo &= nativeGain && baseline_.cpuDriven && fits(w) && w.measuredGroups >= 24 &&
                                w.durationSeconds >= 2 && w.durationSeconds < 2.3 &&
                                std::abs(2. * w.measuredGroups - w.distinctHz * w.durationSeconds) <= 2;

            // A game taking between two and three slots can deliver every 2x
            // group yet still leave a two-slot gap. Only test the next mode
            // on consistent, complete evidence. Neither leg may mix workloads.
            // A clock-discovery trial can demonstrate a real 2x ceiling outside
            // the partial-win band. Require a working synthetic clock and worker
            // before using that evidence to try 3x. Do not certify 2x here.
            const double slots = w.durationSeconds * w.refreshHz;
            // After a failed 3x, qualify any useful 2x first. Permit one
            // more comparison only below the 80% partial-win floor, when
            // the worker has recovered and the 3x backoff has expired.
            const bool discovery = baseline_.cpuDiscovery && !failures_[3];
            const bool severe = cap_ == 3 && baseline_.cpuDriven && failures_[3] == 1 && w.nrEnabled == 0 &&
                                w.distinctHz < .80 * w.refreshHz && nativeRate > 0;
            const bool recoveredClock =
                (discovery || severe) && stable_ == 1 && trial_ == 2 && w.steady && w.runtimeCadenceOk == 1 &&
                w.cpuProbe == 3 && w.workerDeadlinesOk == 1 && w.sourceLate == 0 && w.gpuHeadroomOk == 1 &&
                w.measuredGroups >= 24 && w.durationSeconds >= 2 && w.durationSeconds < 2.3 && w.repeatFraction == 0 &&
                w.missedFraction == 0 && w.distinctHz > 1.75 * nativeRate &&
                2 * (w.measuredGroups + 1.) < .94 * slots && 3 * w.measuredGroups >= .97 * slots &&
                std::abs(2. * w.measuredGroups - w.distinctHz * w.durationSeconds) <= 2 && w.endSeconds >= retryAt_[3];
            if (recoveredClock && summary_.strongWindows == summary_.windows && std::isfinite(w.p95RealAgeMs) &&
                w.p95RealAgeMs > 0) {
                summary_.add(w);
                if (++summary_.strongWindows >= 2) {
                    summary_.fastThree = true;
                    return beginTrial(w, 3);
                }
                return decision(Action::Hold, "checking recovered 2x clock");
            }
            if (summary_.strongWindows)
                return failedTrial(w.endSeconds, "inconsistent clock recovery");
            // A cluster of two-period gaps can narrowly fail the tail threshold
            // even when all roles arrived and 3x more than doubled native FPS.
            // Keep that measurement in the comparison. Only the third measured
            // window can earn one extra window, and its neighbors must be clean.
            const bool cpuRelief =
                baseline_.fastThree && w.cpuProbe != 3 && w.appCpuP75Ms > 0 && w.appCpuP75Ms <= 2 * slot(w);
            bool confirmTail = false;
            if (summary_.tailCheck != TailCheck::Disabled) {
                // The fastThree pressure check below handles relief without a failure backoff.
                const bool complete =
                    w.nrEnabled == 0 && w.runtimeCadenceOk == 1 && w.gpuHeadroomOk == 1 && w.workerDeadlinesOk == 1 &&
                    w.sourceLate == 0 && w.durationSeconds >= 2 && w.durationSeconds < 2.3 && w.measuredGroups >= 24 &&
                    w.distinctHz >= .97 * w.refreshHz && w.repeatFraction == 0 && w.missedFraction == 0 &&
                    std::abs(3. * w.measuredGroups - w.distinctHz * w.durationSeconds) < .5 &&
                    std::isfinite(w.p95RealAgeMs) && w.p95RealAgeMs > 0;
                const bool clean = complete && w.p99GapMs <= 1.5 * slot(w);
                // A lighter scene can stop the probe without proving 3x. It must
                // still pass ordinary cadence and have delivered every role.
                if (summary_.tailCheck == TailCheck::Confirm && !clean && !(cpuRelief && complete && fits(w)))
                    return failedTrial(w.endSeconds, "3x tail did not recover");
                confirmTail =
                    summary_.windows == 2 && complete && w.p99GapMs > 2 * slot(w) && w.p99GapMs <= 2.05 * slot(w);
                if (!clean)
                    summary_.tailCheck = TailCheck::Disabled;
            }
            const bool provisional = !fits(w) && !partial && !confirmTail;
            if (provisional &&
                (!nativeGain || w.appLimited != 1 || w.distinctHz > .90 * w.refreshHz || w.p99GapMs < 1.95 * slot(w) ||
                 w.p99GapMs > 2.05 * slot(w) || w.p99GapMs + .10 * slot(w) >= baseline_.minGap))
                return failedTrial(w.endSeconds, "probe missed cadence or tail target");
            if (provisional || baseline_.probeOnlyTwo) {
                const bool comparable =
                    cap_ == 3 && w.nrEnabled == 0 && w.durationSeconds >= 2 && w.durationSeconds < 2.3 &&
                    w.appCpuP75Ms > 2.05 * slot(w) && w.appCpuP75Ms < 3 * slot(w) && w.gpuHeadroomOk == 1 &&
                    w.workerDeadlinesOk == 1 && w.sourceLate == 0 && w.repeatFraction == 0 && w.missedFraction == 0 &&
                    std::isfinite(w.p95RealAgeMs) && w.p95RealAgeMs > 0 &&
                    std::abs(w.measuredGroups * double(w.mode) - w.distinctHz * w.durationSeconds) <= w.mode;
                if (!comparable)
                    return failedTrial(w.endSeconds, "provisional comparison lacks matching gameplay");
            }
            if (summary_.windows && summary_.probeOnlyTwo != provisional)
                return failedTrial(w.endSeconds, "inconsistent 2x cadence during probe");
            summary_.probeOnlyTwo = provisional;
            // After checking actual delivery failures, cancel a trial that is
            // only beating its baseline because the scene has become lighter.
            if (baseline_.fastThree && w.cpuProbe != 3) {
                if (cpuRelief)
                    return restoreStable(w.endSeconds, "sustained CPU pressure ended");
                return failedTrial(w.endSeconds, "3x pressure could not be verified");
            }
            if ((baseline_.nrShortfall || baseline_.nrRetry) && !w.nrSustained)
                return failedTrial(w.endSeconds, "2x NR pressure did not persist", true);
            summary_.partialWin &= partial;
            // Only post-settle trial windows count. Each one must show game
            // work above the 2x budget and below the proposed 3x budget.
            summary_.sustainedTwoPressure &= w.appLimited == 1 && w.durationSeconds >= 2 && w.durationSeconds < 2.3 &&
                                             w.appCpuP75Ms > 2 * slot(w) && w.appCpuP75Ms < 3 * slot(w);
            summary_.cleanDelivery &= w.workerDeadlinesOk == 1 && w.repeatFraction == 0 && w.missedFraction == 0;
            summary_.add(w);
            seconds_ += w.durationSeconds;
            if (seconds_ < 6)
                return decision(Action::Hold, "measuring probe");
            if (!summary_.ageKnown || !baseline_.ageKnown) {
                return failedTrial(w.endSeconds, "probe lacks comparable real handoff age");
            }
            // The first bin can straddle a load change. Only waive the age
            // limit if BOTH final bins still miss the target by at least 10%
            // and the new mode beats every baseline bin on spacing and FPS.
            const double recentPeak = (baseline_.nrShortfall || baseline_.fastThree) ? baseline_.maxHz
                                      : baseline_.windows >= 3
                                          ? (std::max)(baseline_.recentHz[0], baseline_.recentHz[1])
                                          : 0;
            // A 2x baseline at exactly 90% must not require a perfect 100%
            // result. A provisional comparison still requires the full 97% target.
            const double requiredHz =
                baseline_.probeOnlyTwo || baseline_.fastThree ? .97 * w.refreshHz : recentPeak + .10 * w.refreshHz;
            const bool improvedDelivery = upward && trial_ <= 3 && summary_.cleanDelivery && recentPeak > 0 &&
                                          recentPeak <= (baseline_.fastThree ? .94 : .90) * w.refreshHz &&
                                          summary_.minHz > baseline_.maxHz && summary_.minHz >= requiredHz &&
                                          summary_.maxGap + .10 * slot(w) < baseline_.minGap;
            if (summary_.probeOnlyTwo) {
                if (!improvedDelivery || summary_.windows < 3)
                    return failedTrial(w.endSeconds, "provisional 2x lacks sustained improvement");
                // Check at handoff. An active 3x backoff is not a 2x failure.
                if (w.endSeconds < retryAt_[3]) {
                    // Reserve only the six measured seconds. A drain can consume settling.
                    // Never inherit the potentially minutes-long 3x penalty.
                    provisionalRecheck_ = (std::min)(w.endSeconds + 30., retryAt_[3] - 6.);
                    return restoreStable(w.endSeconds, "provisional 2x cannot retry 3x yet");
                }
                // Transfer the measurements, never the provisional mode.
                return beginTrial(w, 3);
            }
            const bool fullTwo = summary_.fullTwo && summary_.windows >= 3 && summary_.minHz > 1.75 * baseline_.maxHz &&
                                 summary_.maxGap < baseline_.minGap &&
                                 summary_.maxAge <= baseline_.minAge + 3 * slot(w);
            const bool recoveredFps =
                fullTwo || (improvedDelivery && (summary_.minHz >= .97 * w.refreshHz || summary_.partialWin));
            if (baseline_.fastThree && (!recoveredFps || summary_.windows < 3))
                return failedTrial(w.endSeconds, "accelerated 3x did not restore target cadence");
            if (baseline_.probeOnlyTwo && (!recoveredFps || summary_.windows < 3))
                return failedTrial(w.endSeconds, "3x did not recover the target after provisional 2x");
            const bool bothImprove = upward && benefits(baseline_, summary_, w, true);
            const double ageAllowance = bothImprove ? (trial_ - stable_) * slot(w) : 1.0;
            // A 6-10% shortfall can justify a measurement, but only a
            // larger deficit warrants overriding the usual real-age budget.
            const bool waiveAge = recoveredFps && recentPeak <= .90 * w.refreshHz;
            if (!waiveAge && summary_.maxAge > baseline_.minAge + ageAllowance)
                return failedTrial(w.endSeconds, "probe worsened real-frame age");
            if (upward) {
                if (!recoveredFps && !benefits(baseline_, summary_, w, trial_ == 4)) {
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
            if (confirmTail) {
                summary_.tailCheck = TailCheck::Confirm;
                return decision(Action::Hold, "confirming 3x after one marginal tail");
            }
            qualified_ = true;
            stable_ = trial_;
            trial_ = 0;
            failures_[stable_] = 0;
            confirmedPairs_ = 0;
            // A partial native-to-2x win has already measured six seconds
            // at 2x. Preserve that baseline and 2x rollback point. The new
            // 3x trial still settles and has to prove its own improvement.
            if (cap_ == 3 && stable_ == 2 && upward && w.nrEnabled == 0 && summary_.windows >= 3 &&
                summary_.partialWin && summary_.sustainedTwoPressure && summary_.capacity &&
                summary_.maxHz <= .90 * w.refreshHz && w.endSeconds >= retryAt_[3]) {
                inadequateAt_[2] = w.endSeconds;
                return beginTrial(w, 3);
            }
            resetStreak();
            return decision(Action::Recommend,
                            recoveredFps ? "recovered sustained FPS deficit" : "qualified measured mode");
        }

        int cap_, floor_{}, stable_{}, trial_{}, direction_{}, confirmedPairs_{};
        bool boundaryPending_{}, qualified_{}, cpuRecovery_{};
        NrRetry nrRetry_{};
        double lastGoodNrTwo_{Unknown};
        double lastEnd_{Unknown}, lastRefresh_{Unknown}, seconds_{}, trialStart_{}, trialDeadline_{}, repeatPairBy_{},
            stableStart_{}, nrShortcutAt_{}, provisionalRecheck_{};
        std::uint64_t epoch_{};
        struct NativeBin {
            Window window;
            bool eligible{};
        };
        std::array<NativeBin, 2> recentNative_{};
        Window previousStrong_{}; // Read only after two successive qualifying measurements.
        Summary summary_, baseline_, firstBaseline_, firstTrial_;
        std::array<double, 5> retryAt_{}, inadequateAt_{};
        std::array<int, 5> failures_{};
    };
} // namespace vdxr::auto_fg
