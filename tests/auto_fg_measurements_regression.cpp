#include "../virtualdesktop-openxr/auto_fg_measurements.h"
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace virtualdesktop_openxr;
using namespace vdxr::auto_fg;

namespace {
    void check(bool condition, const char* message) {
        if (!condition) {
            std::fprintf(stderr, "FAIL: %s\n", message);
            std::exit(1);
        }
    }
    void autoLateS1Boundary() {
        constexpr int64_t p = 1'000'000'000 / 144;
        for (unsigned mode : {2u, 3u}) {
            PredictionReservation r{};
            r.period = p;
            r.multiplier = r.autoMode = mode;
            r.valid = r.autoGameplay = true;
            r.firstTarget = 10 * p;
            r.currentTarget = r.firstTarget + (mode - 1) * p;
            const auto expiry = r.firstTarget + p / 2 + 1'000'000;
            const auto next = r.firstTarget + p;
            check(!autoS1ExpiredAt144(r, expiry - 1, expiry), "do not discard recoverable S1");
            check(autoS1ExpiredAt144(r, expiry, expiry), "B crossed the S1 cutoff");
            const auto limit = next - (mode == 3 ? 1'000'000 : 0);
            check(autoS1ExpiredAt144(r, expiry, limit - 1), "successor still has its copy budget");
            check(!autoS1ExpiredAt144(r, expiry, limit), "do not discard the ordinary S2 recovery opportunity");
            check(autoS1ExpiredAt144(r, expiry, next - 1) == (mode == 2), "only 2x proceeds directly to staged B");
            check(!autoS1ExpiredAt144(r, expiry, next), "use ordinary recovery for a deeper stall");
            check(!autoS1ExpiredAt144(r, expiry, expiry - 1), "regressing clock");
            for (int hz : {30, 60, 72, 80, 90, 96, 100, 110, 120, 143, 145, 165}) {
                auto other = r;
                other.period = 1'000'000'000 / hz;
                other.currentTarget = other.firstTarget + (mode - 1) * other.period;
                const auto t = r.firstTarget + other.period / 2 + 1'000'000;
                check(!autoS1ExpiredAt144(other, t, t), "only negotiated 144 Hz");
            }
            auto invalid = r;
            invalid.multiplier = invalid.autoMode = 4;
            check(!autoS1ExpiredAt144(invalid, expiry, expiry), "legacy Auto 4x");
            invalid = r;
            invalid.autoMode = 0;
            check(!autoS1ExpiredAt144(invalid, expiry, expiry), "fixed group");
            invalid.autoMode = mode == 2 ? 3 : 2;
            check(!autoS1ExpiredAt144(invalid, expiry, expiry), "transition mismatch");
            invalid = r;
            invalid.shouldRender = false;
            check(!autoS1ExpiredAt144(invalid, expiry, expiry), "hidden");
            invalid = r;
            invalid.autoGameplay = false;
            check(!autoS1ExpiredAt144(invalid, expiry, expiry), "loading");
            invalid = r;
            invalid.valid = false;
            check(!autoS1ExpiredAt144(invalid, expiry, expiry), "invalid reservation");
            invalid = r;
            invalid.firstTarget = 0;
            check(!autoS1ExpiredAt144(invalid, expiry, expiry), "missing target");
        }
    }

    enum class Scene {
        Light,
        NeedsTwo,
        NeedsThree,
        NeedsFour,
        Loading,
        HalfClock,
        Repeats,
        LateFirst,
        SporadicBusy,
        GpuOutage,
        RetainedReplay
    };

    // Feed actual reservations, unique image roles and individual PC handoffs.
    // Inter-group gaps represent an app that cannot supply the next source.
    // A slow transport spaces *all* SDK handoffs apart, including inside a group.
    struct Fixture {
        AutoFgMeasurements measurements;
        Governor governor;
        double now{5};
        std::uint64_t serial{1}, epoch{1};
        int lastMode{}, width{2700}, refresh{120};
        bool gpuBound{}, overBudgetAtTwo{}, nrEnabled{}, cpuSubmitsEarly{};
        double lightCpuMs{3};
        int nrRoute{}, format{87};
        std::vector<Decision> changes;
        unsigned steady{}, falseClock{}, failedDeadlines{}, expiredAtSource{}, failedWithSourceReady{};

        void group(Scene scene) {
            const unsigned mode = static_cast<unsigned>(governor.requestedMode());
            PredictionReservation reservation{};
            reservation.autoMode = reservation.multiplier = mode;
            reservation.historyEpoch = epoch;
            reservation.period = static_cast<std::int64_t>(std::llround(1e9 / refresh));
            const double slot = reservation.period * 1e-9;
            // xrWaitFrame reserves immutable deadlines before the application renders.
            reservation.firstTarget = static_cast<std::int64_t>(std::llround((now + 1.02 * slot) * 1e9));
            reservation.workload = {
                width, 2700, width, 2700, nrRoute, nrRoute ? 90 : 0, nrRoute ? 100 : 0, format, format};
            if (nrRoute == 2)
                std::fill(reservation.workload.begin() + PredictionReservation::beforeSrInputOffset,
                          reservation.workload.end(),
                          1600);
            reservation.autoGameplay = scene != Scene::Loading;
            reservation.autoNrEnabled = nrEnabled;
            reservation.valid = true;
            ++serial;

            const unsigned required = scene == Scene::NeedsTwo     ? 2
                                      : scene == Scene::NeedsThree ? 3
                                      : scene == Scene::NeedsFour  ? 4
                                                                   : 1;
            const bool appSlow = mode < required;
            const bool shortfall =
                appSlow || scene == Scene::HalfClock || scene == Scene::Repeats || scene == Scene::LateFirst;
            reservation.appGpuMs = 4; // Completed app GPU measurements with headroom.
            reservation.appCpuMs = shortfall ? mode * slot * 1000. : lightCpuMs;
            if (gpuBound) {
                // More than 90% of the proposed group fits a bounded probe.
                // The actual trial must still meet its own GPU and role budgets.
                reservation.appGpuMs = (required - .15) * slot * 1000.;
                reservation.appCpuMs = 2;
            }
            if (overBudgetAtTwo && mode == 2)
                reservation.appGpuMs = 2.4 * slot * 1000.;
            const double spacing = scene == Scene::HalfClock ? 2 * slot : slot;
            if (appSlow)
                now += (required - mode) * slot;

            std::array<AutoFgEnd, 4> ends{};
            const auto real = static_cast<unsigned>(FrameGenerationRole::real);
            const unsigned roles[][4] = {{}, {real}, {0, real}, {0, 1, real}, {0, 1, 3, real}};
            const bool busy =
                mode > 1 && (scene == Scene::GpuOutage || (scene == Scene::SporadicBusy && serial % 120 == 0));
            const bool reprime = mode > 1 && scene == Scene::SporadicBusy && serial % 120 == 1;
            const bool priming = (mode != static_cast<unsigned>(lastMode) && mode > 1) || reprime;
            lastMode = static_cast<int>(mode);
            // A missed source returns only shortly before its first actual handoff.
            reservation.sourceEndSeconds = now + spacing - (appSlow ? .30 : .15) * slot;
            if (cpuSubmitsEarly && appSlow)
                reservation.sourceEndSeconds = reservation.firstTarget * 1e-9 - .25 * slot;
            for (unsigned i = 0; i < mode; ++i) {
                now += spacing;
                const bool repeat = (scene == Scene::Repeats || busy || reprime) && i + 1 != mode;
                const bool firstLate = scene == Scene::LateFirst && i == 0 && (serial % 10 == 0);
                const double target = (reservation.firstTarget + i * reservation.period) * 1e-9;
                const double returned = now + (firstLate ? .25 * slot : 0);
                ends[i] = {
                    returned, target, .2, serial, repeat ? real : roles[mode][i], i, !repeat, true, i + 1 == mode};
                if (scene == Scene::RetainedReplay)
                    ends[i] = {returned, 0, .2, 1, real, i, false, true, false, true};
            }
            // Application CPU submission and the GPU producer fence can land on opposite sides of S1.
            const auto source = appSlow ? AutoFgSource::late : AutoFgSource::ready;
            const bool observeSource = measurements.needsSourceObservation() && !busy && !priming;
            const auto window = measurements.group(
                reservation, ends, mode, priming, !busy, observeSource ? source : AutoFgSource::unknown);
            if (window) {
                steady += window->steady;
                falseClock += window->steady && window->runtimeCadenceOk == 0;
                failedDeadlines += window->steady && window->slotDeadlinesOk == 0;
                expiredAtSource += window->steady && window->sourceLate == 1 && window->workerDeadlinesOk == -1 &&
                                   window->slotDeadlinesOk == 0 && window->missedFraction > .5;
                failedWithSourceReady += window->steady && window->workerDeadlinesOk == 0;
                const auto decision =
                    governor.observe(*window, window->nativeTrialWitness, window->unchangedVisiblePause);
                if (decision.action != Action::Hold)
                    changes.push_back(decision);
            }
        }
        void run(Scene scene, double duration) {
            const auto end = now + duration;
            while (now < end)
                group(scene);
        }
        bool requested(int mode) const {
            return std::any_of(changes.begin(), changes.end(), [=](const Decision& d) { return d.mode == mode; });
        }
    };

    void electiveBudget() {
        for (const bool nr : {false, true}) {
            for (const int hz : {90, 96, 100, 120, 144}) {
                Fixture f;
                f.refresh = hz;
                f.nrEnabled = nr;
                f.nrRoute = nr ? 1 : 0;
                f.lightCpuMs = 19;
                f.run(Scene::Light, 38);
                check(f.requested(2) == (hz <= 100), "19 ms fits two slots only at the lower refresh rates");
                check(!f.requested(1) && !f.requested(4), "CPU observation alone never admits native or emergency");
                f.lightCpuMs = 3;
                f.run(Scene::Light, 40);
                check(f.governor.stableMode() == (nr ? 2 : 1), "lower modes become available when work eases");
            }
        }
    }

    void downAndUp(int hz) {
        Fixture f;
        f.refresh = hz;
        f.run(Scene::Loading, 40);
        check(f.changes.empty() && f.steady == 0, "startup loading cannot supply steady evidence");
        f.run(Scene::Light, 55);
        check(f.requested(2) && f.requested(1) && f.governor.stableMode() == 1,
              "real handoffs drive 3x to 2x to native");
        f.changes.clear();
        f.run(Scene::NeedsTwo, 36);
        check(f.governor.stableMode() == 2 && f.requested(2) && !f.requested(3),
              "sustained native shortfall restores 2x");
        f.changes.clear();
        f.run(Scene::NeedsThree, 40);
        check(f.governor.stableMode() == 3 && f.requested(3) && !f.requested(4), "sustained 2x shortfall restores 3x");
        check(f.expiredAtSource > 0, "all expired positions count against delivery despite unknown worker capacity");
    }

    void configuredNrFloor() {
        Fixture f;
        f.nrEnabled = true;
        f.nrRoute = 1;
        f.run(Scene::Light, 55);
        check(f.governor.stableMode() == 2 && !f.requested(1), "configured compositor NR holds 2x");
        f.changes.clear();
        f.nrRoute = 0;
        f.run(Scene::Light, 55);
        check(f.governor.stableMode() == 2 && !f.requested(1), "NR route outage cannot open a native trial");
        f.run(Scene::NeedsThree, 40);
        check(f.requested(3) && f.governor.stableMode() == 3, "app pressure can promote from the NR minimum");
        f.run(Scene::Light, 50);
        check(f.governor.stableMode() == 2, "lighter workload returns to the NR minimum");
        f.changes.clear();
        f.nrEnabled = false;
        f.run(Scene::Light, 55);
        check(f.governor.stableMode() == 1 && !f.requested(3), "explicit NR off reaches native without a 3x detour");
        f.nrEnabled = true;
        f.nrRoute = 1;
        f.group(Scene::Light);
        check(f.governor.requestedMode() == 2, "explicit NR on clamps native to 2x on the first eligible group");
        f.nrEnabled = false;
        f.nrRoute = 0;
        ++f.width;
        f.group(Scene::Light);
        check(f.governor.requestedMode() == 3, "simultaneous output resize preserves the new-workload bootstrap");
    }

    void disableNrDuringUpwardTrial() {
        for (int route : {1, 2}) {
            Fixture f;
            f.nrEnabled = true;
            f.nrRoute = route;
            f.run(Scene::Light, 45);
            check(f.governor.stableMode() == 2 && !f.requested(1), "observed NR route sustains 2x minimum");
            const double deadline = f.now + 30;
            while (f.now < deadline && f.governor.requestedMode() == 2)
                f.group(Scene::NeedsThree);
            check(f.governor.stableMode() == 2 && f.governor.requestedMode() == 3 && f.expiredAtSource,
                  "late sources under NR qualify an upward trial");
            f.nrEnabled = false;
            f.nrRoute = 0;
            f.group(Scene::Light);
            check(f.governor.requestedMode() == 2, "disabling either active NR route cancels the old upward trial");
            f.changes.clear();
            f.run(Scene::Light, 40);
            check(f.governor.stableMode() == 1 && !f.requested(3), "fresh NR-off evidence allows native");
        }
    }

    void exceptionalFourAndReset(int hz) {
        for (bool nr : {false, true}) {
            Fixture capped;
            capped.refresh = hz;
            capped.nrEnabled = nr;
            capped.nrRoute = nr ? 1 : 0;
            capped.run(Scene::NeedsFour, 100);
            check(capped.steady && !capped.requested(4) && capped.governor.stableMode() <= 3,
                  "Auto caps both trials and stable decisions at 3x under sustained pressure");
        }
        Fixture f;
        f.governor = Governor(4); // Replay the historical emergency policy explicitly.
        f.refresh = hz;
        const auto deadline = f.now + 90;
        while (f.now < deadline && f.governor.stableMode() != 4)
            f.group(Scene::NeedsFour);
        unsigned probes = 0;
        for (const auto& d : f.changes)
            probes += d.action == Action::Probe && d.mode == 4;
        check(probes >= 2 && f.governor.stableMode() == 4, "two independent 3x/4x comparisons confirm emergency mode");
        check(f.expiredAtSource > 0, "source-late 3x gets no credit for reserved slots it missed");
        auto outage = f;
        outage.changes.clear();
        outage.run(Scene::GpuOutage, 30);
        check(outage.governor.stableMode() == 3 && outage.requested(3) && !outage.requested(4),
              "visible loss of synthesis revokes qualified 4x even when too few groups finish for a new trial");
        f.width += 64; // Change a real workload key without changing history epoch.
        f.group(Scene::NeedsFour);
        check(f.governor.stableMode() == 3 && f.governor.requestedMode() == 3,
              "resolution change invalidates 4x evidence");
    }

    void gpuLimitedUpwardAndLoadReset() {
        Fixture f;
        f.gpuBound = true;
        f.run(Scene::Light, 50);
        check(f.governor.stableMode() == 1, "light GPU workload reaches native");
        f.changes.clear();
        f.run(Scene::NeedsTwo, 55);
        check(f.governor.stableMode() == 2 && f.requested(2), "GPU-bound native game can recover at 2x");
        f.changes.clear();
        f.run(Scene::NeedsThree, 55);
        check(f.governor.stableMode() == 3 && f.requested(3) && !f.requested(4), "GPU-bound 2x can recover at 3x");
        f.run(Scene::Light, 100);
        check(f.governor.stableMode() == 1, "lighter game returns to native");
        f.changes.clear();
        f.group(Scene::Loading);
        check(f.governor.stableMode() == 1, "one ineligible group cannot reboot established native");
        f.run(Scene::Loading, 8);
        check(f.governor.requestedMode() == 1 && !f.requested(3), "sustained loading preserves qualified native");
        f.changes.clear();
        f.run(Scene::NeedsThree, 40);
        check(f.governor.stableMode() == 3 && !f.requested(4), "new heavy workload holds its measured 3x target");
    }

    void transportAndSlotFailures() {
        Fixture clock;
        clock.run(Scene::HalfClock, 70);
        check(clock.steady > 0 && clock.falseClock > 0 && !clock.requested(4),
              "half-rate SDK cannot authorize escalation");
        Fixture repeated;
        repeated.run(Scene::Repeats, 70);
        check(repeated.steady > 0 && repeated.failedDeadlines > 0 && !repeated.requested(4) &&
                  repeated.governor.stableMode() == 3,
              "repeated role identities and failed slots are not app-only pressure");
        Fixture first;
        first.run(Scene::LateFirst, 70);
        check(first.steady > 0 && first.failedDeadlines > 0 && first.failedWithSourceReady > 0 && !first.requested(4),
              "first-slot failures cannot hide in pooled multi-slot counts");
    }

    void actualTrialGpuBudget() {
        Fixture f;
        f.governor = Governor(2);
        f.run(Scene::Light, 35);
        check(f.governor.stableMode() == 1, "qualified native baseline");
        f.changes.clear();
        f.gpuBound = f.overBudgetAtTwo = true;
        f.run(Scene::NeedsTwo, 20);
        check(f.requested(2) && f.governor.stableMode() == 1, "2x trial cannot borrow a third GPU slot");
        bool reverted = false;
        for (const auto& d : f.changes)
            reverted |= d.action == Action::Revert && d.mode == 1;
        check(reverted, "over-budget trial actually restored native");
    }

    void gpuSourceMissWithEarlyCpuEnd(int hz) {
        check(autoFgSourceAtDeadline(2., 1.7, 1.8, true) == AutoFgSource::ready &&
                  autoFgSourceAtDeadline(2., 2., 2.1, false) == AutoFgSource::late,
              "only fenced work witnessed on the applicable side of S1 has known readiness");
        for (bool complete : {true, false})
            check(autoFgSourceAtDeadline(2., 1.9, 2.1, complete) == AutoFgSource::unknown,
                  "a fence read straddling S1 supplies no timing evidence");
        check(autoFgSourceAtDeadline(2., 2.1, 2.2, true) == AutoFgSource::unknown &&
                  autoFgSourceAtDeadline(2., 1.8, 1.9, false) == AutoFgSource::unknown,
              "a late first observation of completion or early pending work has unknown completion time");
        Fixture f;
        f.refresh = hz;
        f.gpuBound = f.cpuSubmitsEarly = f.nrEnabled = true;
        f.nrRoute = 1;
        f.run(Scene::Light, 45);
        check(f.governor.stableMode() == 2, "light compositor NR reaches its floor");
        f.changes.clear();
        f.run(Scene::NeedsThree, 55);
        check(f.requested(3) && f.governor.stableMode() == 3,
              "GPU-bound NR can promote from 2x when the CPU calls End before the source finishes");
    }

    void unknownGpuSourceAttribution() {
        AutoFgMeasurements measurements;
        PredictionReservation r{};
        r.period = 10000000;
        r.autoMode = r.multiplier = 3;
        r.autoGameplay = r.valid = true;
        r.appGpuMs = 29;
        bool checked{};
        for (unsigned group = 1; group <= 100; ++group) {
            r.firstTarget = 1000000000 + group * 30000000LL;
            const double target = r.firstTarget * 1e-9;
            r.sourceEndSeconds = target - .003;
            const std::array<AutoFgEnd, 4> ends{{
                {target + .003, target, .1, group, 0, 0, true, true, false},
                {target + .009, target + .01, .1, group, 1, 1, true, true, false},
                {target + .019, target + .02, .1, group, 2, 2, true, true, true},
            }};
            const auto w = measurements.group(r, ends, 3, false, true);
            if (w && w->steady) {
                check(w->runtimeCadenceOk == 1 && w->slotDeadlinesOk == 0 && w->appLimited == 1 &&
                          w->workerDeadlinesOk == -1 && w->sourceLate == -1,
                      "a missed S1 and an early CPU End cannot alone blame the worker or source GPU");
                checked = true;
            }
        }
        check(checked, "unknown source exercised a measured gameplay window");
    }

    void earlyReplayBeforeSourceDeadline() {
        for (bool validFence : {false, true}) {
            bool pending = true; // Initial observation found pending GPU input before S1.
            AutoFgSource source = AutoFgSource::unknown;
            unsigned reads{};
            // First End replays the retained frame ahead of S1; two more handoffs follow.
            for (double end : {1.99, 2.01, 2.02}) {
                if (takeAutoFgSourceRecheck(pending, 2., end)) {
                    check(end == 2.01, "the first postdeadline End owns the recheck");
                    ++reads;
                    if (validFence)
                        source = autoFgSourceAtDeadline(2., end, end, false);
                }
            }
            check(reads == 1 && !pending && source == (validFence ? AutoFgSource::late : AutoFgSource::unknown),
                  "an early replay preserves the late-source observation and failed reads cannot repeat");
        }
    }

    void completedS1AndDelayedSdkEnd() {
        enum class Observation {
            ready,
            atDeadline,
            late,
            wrongTicket,
            absent,
            replay,
            advanced,
            unknown,
            lateProducer,
            lateFence,
            partial
        };
        for (unsigned mode : {2u, 3u, 4u}) {
            for (auto observation : {Observation::ready,
                                     Observation::atDeadline,
                                     Observation::late,
                                     Observation::wrongTicket,
                                     Observation::absent,
                                     Observation::replay,
                                     Observation::advanced,
                                     Observation::unknown,
                                     Observation::lateProducer,
                                     Observation::lateFence,
                                     Observation::partial}) {
                AutoFgMeasurements measurements;
                PredictionReservation r{};
                r.period = 10000000;
                r.autoMode = r.multiplier = mode;
                r.autoGameplay = r.valid = true;
                bool checked{};
                for (unsigned serial = 1; serial < 180; ++serial) {
                    r.firstTarget = 1000000000LL + serial * mode * 10000000LL;
                    const double target = r.firstTarget * 1e-9;
                    r.sourceEndSeconds = target - .003;
                    std::array<AutoFgEnd, 4> ends{};
                    for (unsigned slot = 0; slot < mode; ++slot) {
                        constexpr FrameGenerationRole synth[] = {FrameGenerationRole::synthetic1,
                                                                 FrameGenerationRole::synthetic2,
                                                                 FrameGenerationRole::synthetic3};
                        const auto role = slot + 1 == mode ? FrameGenerationRole::real : synth[slot];
                        const double deadline = target + .01 * slot;
                        ends[slot] = {deadline + (slot == 0 ? .003 : 0.),
                                      deadline,
                                      .1,
                                      serial,
                                      static_cast<unsigned>(role),
                                      slot,
                                      true,
                                      true,
                                      role == FrameGenerationRole::real};
                    }
                    auto& s1 = ends[0];
                    s1.readyS1 = {serial, target - .001};
                    if (observation == Observation::atDeadline)
                        s1.readyS1.seconds = target;
                    if (observation == Observation::late)
                        s1.readyS1.seconds = target + .001;
                    if (observation == Observation::wrongTicket)
                        s1.readyS1.serial = serial + 1;
                    if (observation == Observation::absent) {
                        s1.role = static_cast<unsigned>(FrameGenerationRole::real);
                        s1.currentReal = true;
                        s1.expectedRole = false;
                    }
                    if (observation == Observation::replay)
                        s1.replay = true;
                    if (observation == Observation::advanced) {
                        s1.role = static_cast<unsigned>(FrameGenerationRole::synthetic2);
                        s1.expectedRole = false;
                    }
                    if (observation == Observation::unknown)
                        s1.readyS1 = {};
                    if (observation == Observation::lateProducer)
                        r.sourceEndSeconds = target;
                    const auto source =
                        observation == Observation::lateFence ? AutoFgSource::late : AutoFgSource::unknown;
                    const unsigned count = observation == Observation::partial ? mode - 1 : mode;
                    const auto w = measurements.group(r, ends, count, false, true, source);
                    if (w && w->steady) {
                        int expected = -1;
                        if (observation == Observation::ready || observation == Observation::partial)
                            expected = 0;
                        else if (observation == Observation::lateProducer || observation == Observation::lateFence)
                            expected = 1;
                        check(w->sourceLate == expected,
                              "only a witnessed and delivered current-ticket S1 can attribute an early source despite "
                              "a late SDK End");
                        check(w->slotDeadlinesOk == 0 && w->missedFraction > 0,
                              "source readiness must never count a late/missing S1 as on-time");
                        if (observation == Observation::partial)
                            check(w->missedFraction >= 2. / mode - 1e-6,
                                  "a late delivered S1 and an absent last position both count as misses");
                        checked = true;
                    }
                }
                check(checked, "exercised delayed End over a complete measurement window");
            }
        }
    }

    void fullyReplayedEmergencyWindow(int hz) {
        Fixture f;
        f.governor = Governor(4);
        f.refresh = hz;
        f.nrEnabled = true;
        f.nrRoute = 1;
        const auto deadline = f.now + 100;
        while (f.now < deadline && f.governor.stableMode() != 4)
            f.group(Scene::NeedsFour);
        check(f.governor.stableMode() == 4, "establish measured emergency mode before replaying");
        f.changes.clear();
        f.run(Scene::RetainedReplay, 8);
        check(f.governor.stableMode() == 3 && f.requested(3),
              "a whole window replaying retained B revokes 4x even with no fresh-image gap percentile");
    }

    void omittedS1Accounting() {
        for (unsigned mode : {2u, 3u}) {
            AutoFgMeasurements measurements;
            PredictionReservation r{};
            r.period = 1'000'000'000 / 144;
            r.autoMode = r.multiplier = mode;
            r.valid = r.autoGameplay = true;
            bool checked{};
            for (unsigned serial = 1; serial <= 160; ++serial) {
                r.firstTarget = 1'000'000'000 + serial * mode * r.period;
                r.currentTarget = r.firstTarget + (mode - 1) * r.period;
                r.sourceEndSeconds = r.firstTarget * 1e-9 - .004;
                std::array<AutoFgEnd, 4> ends{};
                for (unsigned slot = 1; slot < mode; ++slot) {
                    const bool real = slot + 1 == mode;
                    using Role = FrameGenerationRole;
                    const auto role = real ? Role::real : slot == 1 ? Role::synthetic2 : Role::synthetic3;
                    const auto target = (r.firstTarget + slot * r.period) * 1e-9;
                    ends[slot - 1] = {
                        target - .001, target, .1, serial, static_cast<unsigned>(role), slot, true, true, real};
                }
                const auto w = measurements.group(r, ends, mode - 1, false, true);
                if (w && w->steady) {
                    check(w->repeatFraction == 0 && std::abs(w->missedFraction - 1. / mode) < 1e-8 && !w->qualityOk &&
                              w->slotDeadlinesOk == 0,
                          "missing S1 must count once without losing or renumbering fresh tail positions");
                    checked = true;
                }
            }
            check(checked, "omitted S1 accounting window");
        }
    }

    void skippedExpiredPositions() {
        AutoFgMeasurements measurements;
        PredictionReservation r{};
        r.period = 10000000;
        r.autoMode = r.multiplier = 3;
        r.autoGameplay = r.valid = true;
        r.appCpuMs = 28;
        r.appGpuMs = 5;
        bool checked{};
        for (unsigned group = 1; group <= 100; ++group) {
            r.firstTarget = 1000000000 + group * 30000000LL;
            const double s1 = r.firstTarget * 1e-9;
            r.sourceEndSeconds = s1 + .012; // S1 and S2 have already expired.
            std::array<AutoFgEnd, 4> ends{};
            ends[0] = {
                s1 + .019, s1 + .020, .1, group, static_cast<unsigned>(FrameGenerationRole::real), 2, true, true, true};
            const auto w = measurements.group(r, ends, 1, false, true);
            if (w && w->steady) {
                check(w->sourceLate == 1 && w->workerDeadlinesOk == -1 && w->slotDeadlinesOk == 0 &&
                          std::abs(w->missedFraction - 2. / 3.) < 1e-8 && w->runtimeCadenceOk != 1,
                      "skipped S1 and S2 count as misses without implying worker capacity or clock");
                checked = true;
            }
        }
        check(checked, "skipped-slot window measured");
    }

    void beforeSrGeometry() {
        AutoFgMeasurements measurements;
        PredictionReservation r{};
        r.autoMode = r.multiplier = 1;
        r.autoGameplay = r.valid = true;
        r.period = 10000000;
        r.workload = {2000, 1800, 2000, 1800, 2, 0, 0, 87, 87};
        r.autoNrEnabled = true;
        std::uint64_t serial = 1000;
        const auto group = [&](int inputWidth) {
            auto offset = PredictionReservation::beforeSrInputOffset;
            for (int i = 0; i < 2; ++i) {
                r.workload[offset++] = inputWidth;
                r.workload[offset++] = inputWidth ? 900 : 0;
            }
            std::array<AutoFgEnd, 4> ends{};
            const auto now = ++serial * .01;
            ends[0] = {now, now, .1, serial, static_cast<unsigned>(FrameGenerationRole::real), 0, true, true, true};
            return measurements.group(r, ends, 1, false, true);
        };
        for (int i = 0; i < 250; ++i) {
            const auto w = group(0);
            check(w && !w->steady && w->nrEnabled == 1, "unknown initial pre-SR geometry preserves configured NR");
        }
        const auto acquired = group(1000);
        check(acquired && !acquired->steady, "first observed pre-SR pair starts a new workload");
        bool sawSteady{};
        for (int i = 0; i < 300; ++i) {
            const auto w = group(i % 8 == 0 ? 0 : 1000);
            if (!w)
                continue;
            check(w->epoch == acquired->epoch, "an isolated unknown input never reports a changed route or size");
            sawSteady |= w->steady;
        }
        check(sawSteady, "occasional missed pre-SR eyes leave steady windows available");
        const auto resized = group(1100);
        check(resized && resized->epoch != acquired->epoch && !resized->steady,
              "a real pre-SR input-size change resets evidence at a constant projection size");
        unsigned sparseWindows{};
        for (int i = 0; i < 550; ++i) {
            const auto w = group(i % 24 == 0 ? 1100 : 0);
            if (!w)
                continue;
            check(w->epoch == resized->epoch && !w->steady,
                  "one observed pair per 240 ms maintains the epoch but cannot qualify a stable workload");
            ++sparseWindows;
        }
        check(sparseWindows >= 2, "sparse geometry was checked across consecutive completed windows");
        for (int i = 0; i < 251; ++i) {
            const auto w = group(0);
            if (i > 30)
                check(w && !w->steady && w->nrEnabled == 1, "extended missing input geometry preserves configured NR");
        }
        r.workload[4] = 0;
        r.autoNrEnabled = false;
        const auto disabled = group(0);
        check(disabled && !disabled->steady, "disabling pre-SR changes the configured workload");
        r.workload[4] = 2;
        r.autoNrEnabled = true;
        const auto reenabled = group(0);
        check(reenabled && !reenabled->steady, "re-enabling pre-SR needs fresh geometry");
    }

    void cpuPressureEvidence() {
        for (int hz : {90, 96, 100, 120, 144}) {
            for (int variant = 0; variant <= 9; ++variant) {
                AutoFgMeasurements measurements;
                PredictionReservation r{};
                r.autoMode = r.multiplier = 1;
                r.autoGameplay = r.valid = r.shouldRender = r.autoReleasedStereo = true;
                r.reason = PredictionReservationReason::usable;
                r.period = 1'000'000'000 / hz;
                const double slot = r.period * 1e-9;
                std::array<AutoFgEnd, 4> ends{};
                double now = 20.;
                bool observed = false;
                for (unsigned i = 1; i < 400; ++i) {
                    const bool light = variant == 7 && now > 21.80;
                    const double gap = slot * (light ? 1. : variant == 1 ? 1.6 : 2.32);
                    now += gap;
                    r.appCpuMs = light ? 2. : gap * 1000. - .2;
                    r.appGpuMs = 2.;
                    r.firstTarget = r.currentTarget = r.returnedDisplayTime = static_cast<int64_t>(now * 1e9);
                    r.sourceEndSeconds = now - .00035;
                    r.nativeId = i;
                    r.nativeAppFenceValue = i;
                    ends[0] = {now,
                               r.firstTarget / 1e9,
                               .19,
                               i,
                               static_cast<unsigned>(FrameGenerationRole::real),
                               0,
                               true,
                               true,
                               true,
                               false};
                    if (variant == 2)
                        r.autoReleasedStereo = false;
                    if (variant == 3)
                        r.nativeId = 1;
                    if (variant == 4)
                        r.currentTarget = 0;
                    if (variant == 5)
                        r.nativeAppFenceValue = 0;
                    if (variant == 6)
                        ends[0].sdkMs = .6 * slot * 1000.;
                    if (variant == 8 && i == 9)
                        r.nativeId = INT64_MAX;
                    if (variant == 9)
                        r.nativeId = 1 + i % 10;
                    auto w = measurements.group(r, ends, 1, false, true);
                    if (!w || !w->measuredGroups)
                        continue;
                    if (variant == 7)
                        check(!w->appLimited, "recent light frames veto stale pressure");
                    else
                        check(w->cpuProbe == (variant == 0 || variant == 8 ? 3
                                              : variant == 1               ? 2
                                                                           : 0),
                              "CPU pressure requires matching, timely released stereo");
                    observed = true;
                    break;
                }
                check(observed, "observed complete CPU pressure window");
            }
        }
    }

    void nativeTrialWitness() {
        for (int variant = 0; variant <= 12; ++variant) {
            AutoFgMeasurements measurements;
            PredictionReservation r{};
            r.autoMode = r.multiplier = 1;
            r.autoGameplay = r.valid = true;
            r.period = 13'888'889;
            std::array<AutoFgEnd, 4> ends{};
            double now = 20;
            bool sawWindow = false;
            for (int i = 1; i < 1500; ++i) {
                now += i <= 160 || variant != 12 ? r.period * 1e-9 : .0278;
                r.firstTarget = static_cast<int64_t>(now * 1e9);
                r.sourceEndSeconds = now - .006;
                r.appGpuMs = 0;
                ends[0] = {now,
                           now,
                           .2,
                           static_cast<unsigned>(i),
                           static_cast<unsigned>(FrameGenerationRole::real),
                           0,
                           true,
                           true,
                           true,
                           false};
                if (variant == 1 && i % 30 == 0)
                    ends[0].currentReal = false;
                if (variant == 2 && i % 30 == 0)
                    ends[0].serial -= 2;
                if (variant == 3 && i % 30 == 0)
                    ends[0].role = 0;
                if (variant == 4 && i % 30 == 0)
                    ends[0].expectedRole = false;
                if (variant == 5 && i % 30 == 0)
                    ends[0].replay = true;
                if (variant == 6 && i % 30 == 0)
                    ends[0].sdkMs = 0;
                if (variant == 7)
                    ends[0].sdkMs = 22;
                if (variant == 8 && i % 30 == 0)
                    r.appGpuMs = 32;
                if (variant == 11 && i % 5 == 0)
                    r.appGpuMs = i % 50 == 0 ? 32 : 4;
                if (variant == 9 && i % 30 == 0)
                    r.sourceEndSeconds = now;
                const bool primed = variant == 10 && i % 30 == 0;
                if (auto w = measurements.group(r, ends, 1, primed, true);
                    w && w->measuredGroups && (variant != 12 || i > 900)) {
                    check(w->gpuHeadroomOk == -1, "the empirical measurement case has sparse GPU evidence");
                    check(w->nativeTrialWitness == (variant == 0),
                          "fresh identities, live clock, age, SDK and GPU evidence required");
                    sawWindow = true;
                    break;
                }
            }
            check(sawWindow, "each witness test evaluated a completed window");
        }
    }

    void priorNativeApplicationFence() {
        using State = NativePrimeFence;
        PredictionReservation r{};
        r.autoGameplay = r.shouldRender = r.valid = true;
        r.autoMode = r.multiplier = 1;
        r.period = 13'888'889;
        r.historyEpoch = 12;
        r.nativeAppFenceValue = 205;
        r.nativeAppFenceDomain = 86;
        r.nativeAppFenceIssued = 1;
        AutoFgEnd e{1.01, 1.009, .2, 93, static_cast<unsigned>(FrameGenerationRole::real), 0, true, true, true, false};
        const auto previous = NativePrimeFenceSample::from(r, e, 1);
        ++e.serial;
        ++r.nativeAppFenceValue;
        r.nativeAppFenceIssued += .014;
        const auto current = NativePrimeFenceSample::from(r, e, 1);
        unsigned reads{};
        uint64_t complete = 204;
        const auto read = [&] {
            ++reads;
            return complete;
        };
        check(previous.check(current, 1.027, 72., 86, read) == State::Pending, "one completion behind native N-1");
        complete = 205;
        check(previous.check(current, 1.027, 72., 86, read) == State::Ready,
              "completed prior work allows synthesis even though current frame remains outstanding");
        complete = UINT64_MAX;
        check(previous.check(current, 1.027, 72., 86, read) == State::DeviceRemoved, "driver removal is explicit");
        for (int i = 0; i < 8; ++i) {
            auto next = current;
            double now = 1.027;
            auto domain = next.domain;
            if (i == 0)
                ++next.serial;
            if (i == 1)
                ++next.history;
            if (i == 2)
                ++next.period;
            if (i == 3)
                ++domain;
            if (i == 4)
                next.value = previous.value;
            if (i == 5)
                now += .002;
            if (i == 6)
                next.issued = previous.issued;
            if (i == 7)
                next = {};
            check(previous.check(next, now, 72., domain, read) == State::Unavailable && reads == 3,
                  "stale, discontinuous or missing evidence does not query the driver");
        }
        for (int i = 0; i < 7; ++i) {
            auto a = r;
            auto b = e;
            if (i == 0)
                a.autoNrEnabled = true;
            if (i == 1)
                a.autoMode = 0;
            if (i == 2)
                a.autoMode = 3;
            if (i == 3)
                a.autoGameplay = false;
            if (i == 4)
                b.replay = true;
            if (i == 5)
                b.visible = false;
            if (i == 6)
                b.expectedRole = false;
            check(NativePrimeFenceSample::from(a, b, 1).value == 0, "only productive focused native packets qualify");
        }
    }

    void nativeTrialSetbackAndRealWorkloadChanges() {
        for (int variant = 0; variant < 8; ++variant) {
            Fixture f;
            f.run(Scene::Light, 52);
            check(f.governor.stableMode() == 1 && f.governor.requestedMode() == 1, "native baseline holds");
            for (int i = 0; i < 2200 && f.governor.requestedMode() == 1; ++i)
                f.group(Scene::NeedsTwo);
            check(f.governor.requestedMode() == 2 && f.governor.stableMode() == 1, "actual 1x to 2x probe");
            f.group(Scene::NeedsTwo); // Prime the new mode first, as in the captured handoff.
            f.now += variant == 6 ? .30 : .639;
            if (variant == 1)
                ++f.width;
            if (variant == 2)
                ++f.format;
            if (variant == 3)
                ++f.epoch;
            if (variant == 4)
                f.refresh = 96;
            if (variant == 5)
                f.nrEnabled = true;
            f.group(variant == 7 ? Scene::Loading : Scene::NeedsTwo);
            if (variant == 0 || variant == 6 || variant == 7) {
                check(f.governor.requestedMode() == 1 && f.changes.back().action == Action::Revert,
                      "same-workload prime stall returns the trial to last qualified native, never bootstrap 3x");
                f.run(Scene::NeedsTwo, 13);
                check(f.governor.requestedMode() == 1, "prime gap starts the existing failed-probe backoff");
            } else if (variant == 5)
                check(f.governor.requestedMode() >= 2, "NR floor still reacts to a simultaneous toggle");
            else
                check(f.governor.requestedMode() == (variant == 4 ? 2 : 1) &&
                          f.governor.stableMode() == f.governor.requestedMode(),
                      "discard the active trial, reseed only when the rate changes");
        }
    }

    // Match the 90 Hz NR step. The game needs 28 ms, so real 2x frames arrive
    // two or three slots apart. A retained image is not a fresh S1.
    enum class StepFault {
        None,
        Marginal,
        Loading,
        Worker,
        ReadyReplay,
        Sparse,
        NoClock,
        Spike,
        Prime,
        Near,
        TooSlow,
        MissingReal,
        Sdk,
        CleanSlow,
        Slight,
        LongTail,
        SlotSlip,
        UnrelatedGap,
        Overrun,
        Light,
        HeavyGpu,
        MissingGpu
    };
    void nrGroup(Fixture& f, StepFault fault = StepFault::None) {
        const unsigned mode = f.governor.requestedMode();
        PredictionReservation r{};
        r.autoMode = r.multiplier = mode;
        r.period = 11111111;
        r.valid = r.shouldRender = r.autoNrEnabled = true;
        r.autoGameplay = fault != StepFault::Loading;
        r.historyEpoch = f.epoch;
        r.workload = {2700, 2700, 2700, 2700, 1, 90, 100, 87, 87};
        const auto serial = ++f.serial;
        const auto slot = r.period * 1.e-9;
        const bool two = mode == 2;
        const bool uniform = fault == StepFault::CleanSlow || fault == StepFault::Slight;
        const bool relief = fault == StepFault::Light || fault == StepFault::HeavyGpu || fault == StepFault::MissingGpu;
        const bool miss = two && !uniform && !relief && fault != StepFault::Marginal && serial % 3 == 1;
        const bool spike = fault == StepFault::Spike && serial % 3;
        const bool light = relief || spike || fault == StepFault::Near;
        r.appCpuMs = light ? 4. : fault == StepFault::TooSlow ? 38. : 28.;
        r.appGpuMs = fault == StepFault::Sparse && serial % 5 != 0 ? 0 : .15;
        const double dt = (fault == StepFault::NoClock ? 1.55 : 1.) * slot;
        const bool slip = fault == StepFault::SlotSlip && serial % 20 == 0;
        if (slip || (fault == StepFault::LongTail && serial % 20 == 0) ||
            (fault == StepFault::Overrun && serial % 5 == 0))
            r.appCpuMs = 34.;
        if (fault == StepFault::HeavyGpu || (fault == StepFault::MissingGpu && serial % 4 == 0))
            r.appGpuMs = fault == StepFault::HeavyGpu ? 26. : 0.;
        if (two && (slip || (fault == StepFault::UnrelatedGap && serial % 20 == 0))) {
            // A game frame that just misses its third slot can span four slots.
            f.now += 2.05 * dt;
        } else if (uniform && two) {
            r.appCpuMs = fault == StepFault::CleanSlow ? 28. : 26.2;
            f.now += r.appCpuMs * .001 - 2 * dt;
        } else if (fault == StepFault::Marginal) {
            // 39 groups/s. Too fast for accelerated admission but still
            // below the ordinary threshold. Keep the regular evidence clock.
            r.appCpuMs = 24.9;
            f.now += .0257 - 2 * dt;
        } else if (two && !relief && serial % 5 < 3)
            f.now += slot;
        r.firstTarget = static_cast<int64_t>(std::llround((f.now + dt + .0003) * 1e9));
        r.sourceEndSeconds = f.now + mode * dt - (two ? .027 : .072);
        std::array<AutoFgEnd, 4> ends{};
        const auto real = static_cast<unsigned>(FrameGenerationRole::real);
        for (unsigned i = 0; i < mode; ++i) {
            f.now += dt;
            const bool last = i + 1 == mode;
            auto& e = ends[i];
            e = {
                f.now, f.now + .0003, fault == StepFault::Sdk ? 25. : .4, serial, last ? real : i, i, true, true, last};
            if ((miss && i == 0) || (last && fault == StepFault::MissingReal))
                e = {f.now, 0, .4, serial - 1, real, i, false, true, false, true};
        }
        if (fault == StepFault::ReadyReplay && ends[0].replay) {
            // The ready signal belongs to the new pair even when the SDK
            // sees the previous image in the synthetic slot.
            ends[0].seconds += .006;
            ends[0].readyS1 = {serial, r.firstTarget * 1e-9 - .001};
        }
        const auto source = fault == StepFault::Worker && f.measurements.needsSourceObservation()
                                ? AutoFgSource::ready
                                : AutoFgSource::unknown;
        const auto w = f.measurements.group(r, ends, mode, fault == StepFault::Prime, true, source, &f.governor);
        if (w) {
            const auto d = f.measurements.observe(f.governor, *w, true, MissingNativePrimeFence{});
            if (d.action != Action::Hold)
                f.changes.push_back(d);
        }
    }

    void nrShortfall() {
        Fixture ready;
        ready.refresh = 90;
        ready.nrEnabled = true;
        ready.nrRoute = 1;
        ready.run(Scene::Light, 48);
        check(ready.governor.stableMode() == 2 && ready.governor.requestedMode() == 2, "qualified NR floor");
        ready.changes.clear();

        for (auto caseType : {StepFault::LongTail, StepFault::SlotSlip, StepFault::CleanSlow}) {
            for (unsigned offset = 0; offset < 20; ++offset) {
                auto f = ready;
                f.serial += offset;
                while (f.governor.requestedMode() == 2 && f.now < ready.now + 1.4)
                    nrGroup(f, caseType);
                check(f.governor.requestedMode() == 3,
                      caseType != StepFault::CleanSlow
                          ? "one slow game frame in twenty must not hide persistent pressure"
                          : "2x can lose a fifth of target without repeating any S1");
                const double admitted = f.now;
                while (f.now - admitted < 8.6 && f.governor.requestedMode() == 3)
                    nrGroup(f, caseType);
                check(f.governor.stableMode() == 3, "sustained pressure must qualify the early trial");
            }
        }
        for (int phase = 0; phase < 20; ++phase) {
            auto f = ready;
            f.run(Scene::Light, .1 * phase);
            const double start = f.now;
            while (f.now - start < 1.4 && f.governor.requestedMode() == 2)
                nrGroup(f);
            check(f.governor.requestedMode() == 3 && f.governor.stableMode() == 2 && f.now - start >= 1. &&
                      f.now - start < 1.4,
                  "confirmed NR shortfall must start a reversible trial within 1.4 seconds");
            const auto admitted = f;
            const double probe = f.now;
            while (f.now - probe < 7.5)
                nrGroup(f);
            check(f.governor.stableMode() == 2 && f.governor.requestedMode() == 3, "retain full proof at 3x");
            while (f.now - probe < 8.5)
                nrGroup(f);
            check(f.governor.stableMode() == 3, "higher FPS and cleaner pacing earn the age tradeoff");
            if (phase == 0) {
                auto down = f;
                const auto relief = f.now;
                while (down.now < relief + 6.5 && down.governor.requestedMode() == 3)
                    nrGroup(down, StepFault::Light);
                check(down.governor.requestedMode() == 2 && down.governor.stableMode() == 3 &&
                          down.now - relief >= 3.8 && down.now - relief < 6.5,
                      "two verified headroom bins permit a 2x trial");
                auto turn = f;
                while (turn.now < down.now - .125)
                    nrGroup(turn, StepFault::Light);
                while (turn.now < down.now + .1)
                    nrGroup(turn);
                check(turn.governor.requestedMode() == 3, "the heavy tail of a light interval vetoes descent");
                auto failed = down;
                while (failed.governor.requestedMode() == 2 && failed.now < down.now + 9)
                    nrGroup(failed, StepFault::HeavyGpu);
                check(failed.governor.requestedMode() == 3 && failed.governor.stableMode() == 3,
                      "failed early descent cannot qualify when 2x exceeds GPU budget");
                for (int j = 0; j < 210; ++j)
                    nrGroup(failed, StepFault::Light);
                check(failed.governor.requestedMode() == 3, "do not immediately retry failed descent");
                for (int j = 0; j < 300; ++j)
                    nrGroup(down, StepFault::Light);
                check(down.governor.stableMode() == 3, "normal trial verification still required at 2x");
                for (int j = 0; j < 110; ++j)
                    nrGroup(down, StepFault::Light);
                check(down.governor.stableMode() == 2, "2x can qualify with enough capacity");
                for (auto fault : {StepFault::HeavyGpu, StepFault::MissingGpu, StepFault::Loading}) {
                    auto veto = f;
                    if (fault == StepFault::Loading) {
                        veto.run(Scene::Loading, 3);
                        veto.run(Scene::Light, 6);
                    } else {
                        for (int j = 0; j < 210; ++j)
                            nrGroup(veto, fault);
                    }
                    check(veto.governor.requestedMode() == 3,
                          "GPU pressure, sparse evidence and loading forbid early 2x");
                }
            }
            f.run(Scene::Light, 21);
            check(f.governor.stableMode() == 2, "go back to 2x during light NR");
            for (double burst : {.8, 1., 1.5, 2., 4.}) {
                auto test = ready;
                test.run(Scene::Light, .1 * phase);
                const double onset = test.now;
                while (test.now - onset + .034 <= burst)
                    nrGroup(test);
                if (burst <= 1.)
                    check(test.governor.requestedMode() == 2, "no short spike promotion");
                test.run(Scene::Light, 11);
                check(test.governor.requestedMode() == 2 && test.governor.stableMode() == 2,
                      "recovered workload cannot keep an unnecessary 3x");
            }
            auto sporadic = admitted;
            while (sporadic.now - probe < 8.5 && sporadic.governor.requestedMode() == 3)
                nrGroup(sporadic, StepFault::Spike);
            check(sporadic.governor.requestedMode() == 2 && sporadic.governor.stableMode() == 2,
                  "one expensive game frame out of three cannot justify staying at 3x");
            f = admitted;
            f.now += 2.68;
            f.group(Scene::Light);
            check(f.governor.requestedMode() == 2 && f.governor.stableMode() == 2, "interrupted trial keeps 2x");
            for (int j = 0; j < 70; ++j)
                nrGroup(f);
            check(f.governor.requestedMode() == 2, "3x cooldown respected");
        }
        for (auto fault : {StepFault::Loading,
                           StepFault::Worker,
                           StepFault::ReadyReplay,
                           StepFault::Sparse,
                           StepFault::NoClock,
                           StepFault::Spike,
                           StepFault::Prime,
                           StepFault::Near,
                           StepFault::TooSlow,
                           StepFault::MissingReal,
                           StepFault::Sdk,
                           StepFault::Slight,
                           StepFault::Overrun,
                           StepFault::UnrelatedGap}) {
            auto f = ready;
            // Start just after a healthy window, before the ordinary source check is armed.
            for (int j = 0; j < 100 && f.steady == ready.steady; ++j)
                f.group(Scene::Light);
            check(f.steady > ready.steady && !f.measurements.needsSourceObservation(), "fresh light bin");
            for (int j = 0; j < 120; ++j)
                nrGroup(f, fault);
            check(f.changes.empty(), "insufficient NR evidence cannot fast-track 3x");
        }
        // A prior end just precedes the retry boundary. The next source
        // time is already past it. Do not lose a whole second to that split.
        auto boundary = ready;
        while (boundary.governor.requestedMode() == 2 && boundary.now - ready.now < 2)
            nrGroup(boundary);
        while (boundary.governor.requestedMode() == 3 && boundary.now - ready.now < 10)
            nrGroup(boundary, StepFault::Spike);
        check(boundary.governor.requestedMode() == 2, "temporary pressure reverted");
        const double retry = boundary.now + 15;
        while (boundary.now < retry - .1)
            boundary.group(Scene::Light);
        boundary.now = retry - .003 - 2. / 90;
        boundary.group(Scene::Light);
        boundary.serial += (5 - boundary.serial % 5) % 5; // Next pair spans three slots.
        check(!boundary.governor.watchNrShortfall(boundary.now) &&
                  boundary.governor.watchNrShortfall(boundary.now + .006),
              "split eligibility boundary");
        while (boundary.now < retry + 1.4 && boundary.governor.requestedMode() == 2)
            nrGroup(boundary);
        check(boundary.governor.requestedMode() == 3 && boundary.now >= retry + 1.,
              "first full post-cooldown interval can start a trial");
        auto marginal = ready;
        while (marginal.now - ready.now < 9 && marginal.governor.requestedMode() == 2)
            nrGroup(marginal, StepFault::Marginal);
        check(marginal.governor.requestedMode() == 3 && marginal.now - ready.now >= 5.5,
              "declined NR shortcuts must preserve ordinary pressure");
        auto f = ready;
        for (int j = 0; j < 25; ++j)
            nrGroup(f);
        f.run(Scene::Loading, 6);
        for (int j = 0; j < 25; ++j)
            nrGroup(f);
        check(f.changes.empty(), "loading must discard the partial NR streak");
    }

    void holdThroughLoad() {
        for (const auto hz : {90, 96, 100, 120, 144}) {
            for (int scenario : {0, 1, 2, 3}) {
                Fixture f;
                f.refresh = hz;
                f.nrEnabled = scenario == 1 || scenario == 2;
                f.nrRoute = f.nrEnabled ? 1 : 0;
                f.run(Scene::Light, 52);
                const int keep = f.nrEnabled ? 2 : 1;
                check(f.governor.stableMode() == keep, "establish a stable pre-load rate");
                f.changes.clear();
                if (scenario == 0 || scenario == 1) {
                    f.now += 2.68; // No submissions while a level opens.
                } else {
                    const bool enabled = f.nrEnabled;
                    f.nrEnabled = !enabled; // A loading layer can report another NR state.
                    f.run(Scene::Loading, 8);
                    f.nrEnabled = enabled;
                }
                f.run(Scene::Light, 6);
                check(f.governor.stableMode() == keep && f.changes.empty(),
                      "same scene must survive an unmeasurable pause");
                f.run(Scene::Loading, 2);
                ++f.width;
                f.group(Scene::Light);
                check(f.governor.requestedMode() == keep,
                      "same-rate resize retains the qualified mode, not its samples");
            }
        }
    }

    void interruptedAndDelayedRecovery() {
        for (int variant : {0, 1, 2, 3, 4}) {
            Fixture f;
            f.gpuBound = true;
            f.run(Scene::Light, 55);
            check(f.governor.stableMode() == 1, "native before interrupted probe");
            if (variant == 0 || variant == 1) {
                for (int i = 0; i < 800 && f.governor.requestedMode() == 1; ++i)
                    f.group(Scene::NeedsTwo);
                check(f.governor.requestedMode() == 2, "native nominated 2x before interruption");
                f.group(Scene::NeedsTwo);
            }
            f.run(Scene::Loading, 2);
            if (variant == 2)
                f.run(Scene::Light, 5); // First seconds after loading are cheap.
            if (variant == 3) {
                for (int i = 0; i < 650 && f.governor.requestedMode() == 1; ++i)
                    f.group(Scene::NeedsThree);
                check(f.governor.requestedMode() == 3, "3x probe is in flight");
                f.run(Scene::Repeats, 5); // Probe fails, then source recovers.
            }
            if (variant == 4) {
                ++f.epoch; // Returning from an invisible layer renewed the FG history.
                f.group(Scene::Light);
                check(f.governor.requestedMode() == 1, "visibility loss clears samples without escalating");
                continue;
            }
            const int need = variant == 0 ? 2 : 3;
            f.run(need == 2 ? Scene::NeedsTwo : Scene::NeedsThree, 60);
            if (f.governor.stableMode() != need)
                std::fprintf(
                    stderr, "interrupted variant=%d need=%d got=%d%c", variant, need, f.governor.stableMode(), 10);
            check(f.governor.stableMode() == need, "recovery cannot lose its only opportunity on an interrupted probe");
        }
    }

    void heavyLevelAfterLoad() {
        for (const auto hz : {90, 96, 100, 120, 144}) {
            for (int required : {2, 3}) {
                for (const auto nr : {false, true}) {
                    Fixture f;
                    f.gpuBound = true;
                    f.nrEnabled = nr;
                    f.nrRoute = nr ? 1 : 0;
                    f.refresh = hz;
                    f.run(Scene::Light, 55);
                    const int stable = nr ? 2 : 1;
                    const Scene scene = required == 2 ? Scene::NeedsTwo : Scene::NeedsThree;
                    check(f.governor.stableMode() == stable, "light baseline for second level");
                    f.changes.clear();
                    f.run(Scene::Loading, 8);
                    check(f.changes.empty(), "loading cannot change a multiplier");
                    f.run(scene, 5);
                    check(f.changes.empty(), "fresh post-load data must last at least six seconds");
                    f.run(Scene::Loading, 1);
                    f.run(scene, 5);
                    check(f.changes.empty(), "load resets even a partially accrued pressure streak");
                    f.run(scene, 26);
                    if (f.governor.stableMode() != required)
                        std::fprintf(stderr, "hz=%d nr=%d need=%d got=%d\n", hz, nr, required, f.governor.stableMode());
                    check(f.governor.stableMode() == required,
                          "subsequent gameplay can legitimately need a higher rate");
                }
            }
        }
    }

    void busyGroupsAndRepriming() {
        Fixture sporadic;
        sporadic.run(Scene::SporadicBusy, 35);
        check(sporadic.requested(2), "isolated GPU-busy and reprime groups do not starve lower trials");
        check(!sporadic.requested(4), "isolated missing synthesis cannot authorize emergency");
        Fixture outage;
        outage.run(Scene::GpuOutage, 60);
        check(outage.steady == 0 && !outage.requested(4),
              "sustained missing synthesis is not a stable decision window");
    }
} // namespace

int main() {
    autoLateS1Boundary();
    omittedS1Accounting();
    priorNativeApplicationFence();
    nativeTrialSetbackAndRealWorkloadChanges();
    cpuPressureEvidence();
    nativeTrialWitness();
    for (int hz : {90, 96, 100, 120, 144}) {
        downAndUp(hz);
        exceptionalFourAndReset(hz);
        gpuSourceMissWithEarlyCpuEnd(hz);
        fullyReplayedEmergencyWindow(hz);
    }
    electiveBudget();
    actualTrialGpuBudget();
    unknownGpuSourceAttribution();
    earlyReplayBeforeSourceDeadline();
    completedS1AndDelayedSdkEnd();
    configuredNrFloor();
    disableNrDuringUpwardTrial();
    skippedExpiredPositions();
    nrShortfall();
    holdThroughLoad();
    heavyLevelAfterLoad();
    interruptedAndDelayedRecovery();
    gpuLimitedUpwardAndLoadReset();
    transportAndSlotFailures();
    beforeSrGeometry();
    busyGroupsAndRepriming();
    std::puts("PASS: fixed reservations and per-role delivery drive the Auto FG governor");
}
