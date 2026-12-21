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
        Fixture f;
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
        f.group(Scene::Loading);
        check(f.governor.stableMode() == 1, "one ineligible group cannot reboot established native");
        f.run(Scene::Loading, 8);
        check(f.governor.requestedMode() == 3 && !f.requested(4), "sustained loading refreshes 3x bootstrap");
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
            if (variant == 0 || variant == 6) {
                check(f.governor.requestedMode() == 1 && f.changes.back().action == Action::Revert,
                      "same-workload prime stall returns the trial to last qualified native, never bootstrap 3x");
                f.run(Scene::NeedsTwo, 13);
                check(f.governor.requestedMode() == 1, "prime gap starts the existing failed-probe backoff");
            } else if (variant == 5)
                check(f.governor.requestedMode() >= 2, "NR floor still reacts to a simultaneous toggle");
            else
                check(f.governor.requestedMode() == 3,
                      "changed resolution, format, history or refresh still bootstraps");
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
    priorNativeApplicationFence();
    nativeTrialSetbackAndRealWorkloadChanges();
    nativeTrialWitness();
    for (int hz : {90, 120, 144}) {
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
    gpuLimitedUpwardAndLoadReset();
    transportAndSlotFailures();
    beforeSrGeometry();
    busyGroupsAndRepriming();
    std::puts("PASS: fixed reservations and per-role delivery drive the Auto FG governor");
}
