#pragma once

#include <array>
#include <cstdint>

// Fixed 2x retains both positions of an issued reservation.
#ifndef VDXR_PRIVATE_2X_RECOVERY
#define VDXR_PRIVATE_2X_RECOVERY 1
#endif
static_assert(VDXR_PRIVATE_2X_RECOVERY == 1);

namespace virtualdesktop_openxr {
    enum class FrameGenerationRole { synthetic1, synthetic2, real, synthetic3 };

    enum class PredictionReservationReason : uint32_t { none, usable, expired2, monotonic, discarded };

    struct PredictionReservation {
        int64_t currentTarget{};
        int64_t firstTarget{};
        int64_t period{};
        uint64_t nativeId{};
        // Snapshot at xrWaitFrame, retained through pipelined Begin/End calls.
        uint64_t historyEpoch{};
        uint32_t multiplier{};
        bool valid{};
        bool shouldRender{true};
        PredictionReservationReason reason{};
        // The actual public timestamp returned by this Wait, including clamp.
        int64_t returnedDisplayTime{};
        uint32_t autoMode{}; // Target at reservation, including native (1). Zero denotes fixed mode.
        // Stereo viewport, NR route/scale/coverage, colour formats, and observed pre-SR input sizes.
        static constexpr std::size_t beforeSrInputOffset = 9;
        std::array<int64_t, beforeSrInputOffset + 4> workload{};
        double appStartSeconds{}, appCpuMs{}, appGpuMs{}, sourceEndSeconds{};
        // Published with this packet. The application-side timeline is immutable for the session.
        uint64_t nativeAppFenceValue{};
        uintptr_t nativeAppFenceDomain{};
        double nativeAppFenceIssued{};
        bool autoGameplay{};
        bool autoNrEnabled{}; // Effective NR setting for this gameplay sample, including temporary route outages.
        // Immutable evidence for supplemental Auto native retry only, never a pixel-change test.
        bool autoReleasedStereo{};
    };

    // Wait snapshots the negotiated native period as a truncated nanosecond count.
    // At 144 Hz even a completed S1 expires half a slot plus 1 ms after its target.
    // Use only the interval where that cutoff was crossed by the prior B itself.
    constexpr bool autoS1ExpiredAt144(const PredictionReservation& r, int64_t priorEnd, int64_t now) noexcept {
        constexpr int64_t period144 = 1'000'000'000 / 144;
        if (r.period != period144 || !r.valid || !r.shouldRender || !r.autoGameplay || r.autoMode != r.multiplier ||
            r.multiplier < 2 || r.multiplier > 3 || r.firstTarget <= 0 || priorEnd < r.firstTarget || now < priorEnd)
            return false;
        // At 3x the next slot still needs its own copy. Leave the existing
        // 1 ms copy-event budget intact, or keep ordinary recovery. At 2x
        // the next slot is the already staged real frame.
        const int64_t tailBudget = r.multiplier == 3 ? 1'000'000 : 0;
        return priorEnd - r.firstTarget >= period144 / 2 + 1'000'000 && now - r.firstTarget < period144 - tailBudget;
    }

    struct FrameGenerationSlotPlan {
        std::array<FrameGenerationRole, 4> roles{};
        std::array<int64_t, 4> targets{};
        std::array<float, 3> fractions{};
        uint32_t count{1};
        // Optional synthesis sample times; native presentation/deadline targets stay above.
        std::array<int64_t, 3> synthesisTimes{};
        int64_t synthesisTime(unsigned slot) const noexcept {
            if (slot >= targets.size())
                return 0;
            return slot + 1 < count && slot < synthesisTimes.size() && synthesisTimes[slot] > 0 ? synthesisTimes[slot]
                                                                                                : targets[slot];
        }
    };

    class FrameGenerationCadence {
      public:
        PredictionReservation reserve(int64_t now,
                                      int64_t nextNativeTarget,
                                      int64_t displayPeriod,
                                      uint32_t multiplier,
                                      uint64_t nextNativeId,
                                      bool shouldRender = true) const noexcept;
        FrameGenerationSlotPlan plan(const PredictionReservation& reservation,
                                     int64_t previousTime,
                                     bool pairReady) noexcept;
        bool onTime(const FrameGenerationSlotPlan& plan, int64_t now) const noexcept;
        void reset() noexcept;

      private:
        int64_t m_period{};
    };
} // namespace virtualdesktop_openxr
