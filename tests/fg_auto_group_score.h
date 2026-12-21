#pragma once

#include "../virtualdesktop-openxr/frame_generation_pacing.h"
#include <algorithm>
#include <limits>
#include <vector>

// Test-only PC handoff accounting. Index by issued ID and leave an empty
// slot for each expired synthetic cycle skipped before Wait.
namespace auto_fg_test {
    using virtualdesktop_openxr::FrameGenerationRole;
    using virtualdesktop_openxr::PredictionReservation;

    struct Handoff {
        uint64_t id;
        FrameGenerationRole role;
        int64_t entered, returned;
        bool committed;
    };

    struct Group {
        bool complete{}, timely{}, lateReal{};
        int64_t realReturn{};
    };

    inline Group score(const PredictionReservation& r, const std::vector<Handoff>& ends) {
        const auto n = r.multiplier;
        if (!r.valid || !r.shouldRender || n < 2 || n > 4 || (r.autoMode && r.autoMode != n) || r.period <= 0 ||
            r.firstTarget <= 0 || r.period > ((std::numeric_limits<int64_t>::max)() - r.firstTarget) / (n - 1) ||
            r.currentTarget != r.firstTarget + (n - 1) * r.period)
            return {};
        constexpr FrameGenerationRole synth[] = {
            FrameGenerationRole::synthetic1, FrameGenerationRole::synthetic2, FrameGenerationRole::synthetic3};
        Group result{true, true, false};
        for (unsigned i = 0; i < n; ++i) {
            const auto id = r.nativeId + i;
            const auto target = r.firstTarget + i * r.period;
            if (id >= ends.size())
                return {};
            const auto& end = ends[id];
            if (end.id != id || !end.entered) {
                result.complete = result.timely = false;
                continue;
            }
            const auto expected = i + 1 == n ? FrameGenerationRole::real : synth[i];
            if (!end.committed || end.role != expected)
                result.complete = false;
            // Distinguish late entry from delay inside End. Auto allows End
            // to return up to one tenth of a display period after the target.
            if (i + 1 == n)
                result.realReturn = end.returned;
            const bool late = end.entered > target || (end.returned >= target && end.returned - target > r.period / 10);
            if (end.entered <= target - r.period || end.returned < end.entered || late) {
                result.timely = false;
                if (i + 1 == n && late && end.committed && end.role == FrameGenerationRole::real)
                    result.lateReal = true;
            }
        }
        result.timely &= result.complete;
        return result;
    }

    struct Recovery {
        unsigned pending{}, longestMissRun{}, resumed{};
        uint64_t epoch{}, nextId{};
        int64_t period{}, firstMissTarget{}, longestRecoveryNs{};

        void observe(const PredictionReservation& r, Group group) {
            if (!r.valid || !r.shouldRender || r.multiplier < 2 || r.multiplier > 4) {
                pending = 0;
                return;
            }
            if (r.historyEpoch != epoch || r.period != period || r.nativeId != nextId)
                pending = 0;
            epoch = r.historyEpoch;
            period = r.period;
            nextId = r.nativeId + r.multiplier;
            if (!group.timely) {
                if (!pending)
                    firstMissTarget = r.currentTarget;
                ++pending;
                longestMissRun = (std::max)(longestMissRun, pending);
            } else if (pending) {
                // From the first missed group's original B target through the first
                // complete on-time group's B return. Never bridge a re-prime.
                longestRecoveryNs = (std::max)(longestRecoveryNs, group.realReturn - firstMissTarget);
                ++resumed;
                pending = 0;
            }
        }
    };
} // namespace auto_fg_test
