#pragma once

#include <cmath>

namespace virtualdesktop_openxr {
    enum class AutoFgDeadlineState { unknown, ready, pending };

    // Fence completion is monotonic for an exact ticket/value. CPU clock reads
    // around a fence probe bound the observation, not the actual GPU timestamp.
    class AutoFgDeadlineWitness {
      public:
        void observe(double before, double after, bool complete) noexcept {
            if (invalid_)
                return;
            if (!std::isfinite(before) || !std::isfinite(after) || before <= 0. || before < lastAfter_ ||
                after < before || (readyUpper_ && !complete)) {
                invalidate();
                return;
            }
            lastAfter_ = after;
            if (!complete)
                pendingLower_ = before;
            else if (!readyUpper_)
                readyUpper_ = after;
        }

        void invalidate() noexcept {
            invalid_ = true;
        }

        AutoFgDeadlineState at(double deadline) const noexcept {
            if (invalid_ || !std::isfinite(deadline) || deadline <= 0.)
                return AutoFgDeadlineState::unknown;
            if (readyUpper_ && readyUpper_ < deadline)
                return AutoFgDeadlineState::ready;
            if (pendingLower_ >= deadline)
                return AutoFgDeadlineState::pending;
            return AutoFgDeadlineState::unknown;
        }

      private:
        double readyUpper_{}, pendingLower_{}, lastAfter_{};
        bool invalid_{};
    };

    enum class AutoFgDeadlineStage {
        unknown,
        onTime,
        sourcePending,
        flowInputPending,
        flowPending,
        syntheticPending,
        deliveryPending,
        nativeEnd,
        count
    };

    // A pending stage describes the evidence at the reserved slot's cutoff.
    // It does not establish whether an alternate backend would have fit.
    inline AutoFgDeadlineStage classifyAutoFgDeadline(double deadline,
                                                      const AutoFgDeadlineWitness& source,
                                                      const AutoFgDeadlineWitness& flowInput,
                                                      const AutoFgDeadlineWitness& flow,
                                                      const AutoFgDeadlineWitness& synthetic,
                                                      const AutoFgDeadlineWitness& copy,
                                                      double endEntry,
                                                      double endReturn,
                                                      bool expectedEndSucceeded) noexcept {
        using Stage = AutoFgDeadlineStage;
        using State = AutoFgDeadlineState;
        if (!std::isfinite(deadline) || deadline <= 0.)
            return Stage::unknown;
        if (expectedEndSucceeded) {
            if (!std::isfinite(endEntry) || !std::isfinite(endReturn) || endEntry <= 0. || endReturn < endEntry)
                return Stage::unknown;
            if (endReturn <= deadline)
                return Stage::onTime;
        }

        const auto sourceAt = source.at(deadline);
        const auto inputAt = flowInput.at(deadline);
        const auto flowAt = flow.at(deadline);
        const auto syntheticAt = synthetic.at(deadline);
        const auto copyAt = copy.at(deadline);
        const bool produced = syntheticAt == State::ready || copyAt == State::ready;

        // A contradictory dependency cannot certify a timing at this slot.
        if ((inputAt == State::pending && flowAt == State::ready) ||
            (produced && (sourceAt == State::pending || inputAt == State::pending || flowAt == State::pending)) ||
            (copyAt == State::ready && syntheticAt == State::pending) ||
            (expectedEndSucceeded && endEntry < deadline && copyAt == State::pending))
            return Stage::unknown;

        if (produced) {
            if (expectedEndSucceeded && endEntry < deadline && copyAt == State::ready)
                return Stage::nativeEnd;
            if (copyAt == State::pending || (expectedEndSucceeded && endEntry >= deadline))
                return Stage::deliveryPending;
        }
        if (sourceAt == State::pending)
            return Stage::sourcePending;
        if (sourceAt == State::ready) {
            if (inputAt == State::pending)
                return Stage::flowInputPending;
            if (inputAt == State::ready && flowAt == State::pending)
                return Stage::flowPending;
            if (flowAt == State::ready && syntheticAt == State::pending)
                return Stage::syntheticPending;
        }
        return Stage::unknown;
    }
} // namespace virtualdesktop_openxr
