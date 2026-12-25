#include "../virtualdesktop-openxr/auto_fg_policy.h"
#include <cstdio>
#include <cstdlib>

using namespace vdxr::auto_fg;

namespace {
    void check(bool condition, const char* message) {
        if (!condition) {
            std::fprintf(stderr, "FAIL: %s\n", message);
            std::exit(1);
        }
    }

    Window good(int mode) {
        Window w;
        w.mode = mode;
        w.epoch = 1;
        w.nrEnabled = 0;
        w.durationSeconds = 2;
        w.refreshHz = 120;
        w.steady = true;
        w.runtimeCadenceOk = 1;
        w.distinctHz = 119;
        w.p99GapMs = 10;
        w.repeatFraction = w.missedFraction = .005;
        w.p95RealAgeMs = 22;
        return w;
    }

    struct Replay {
        Governor governor;
        double time{};
        Decision tick(Window w, double skipped = 0, bool witness = false) {
            time += skipped + w.durationSeconds;
            w.endSeconds = time;
            return governor.observe(w, witness, false, [] { return NativePrimeFence::Ready; });
        }
    };

    void nrRetryAfterSourceStall() {
        // At 144 Hz the source can stall during a clean 3x probe, then recover
        // to a rate adequate for 3x but still too slow for 2x.
        for (double hz : {90., 96., 100., 120., 144., 1.e9 / 6944444.}) {
            const double slot = 1000. / hz;
            Replay r{Governor(3, 2)};
            auto clean = good(2);
            clean.nrEnabled = 1;
            clean.refreshHz = clean.distinctHz = hz;
            clean.p99GapMs = slot;
            clean.repeatFraction = clean.missedFraction = 0;
            clean.measuredGroups = static_cast<unsigned>(hz);
            clean.slotDeadlinesOk = clean.workerDeadlinesOk = clean.qualityOk = 1;
            clean.gpuHeadroomOk = clean.currentGpuBudgetOk = 1;
            clean.sourceLate = 0;
            clean.appCpuP75Ms = slot;
            r.tick(clean);

            auto slow = clean;
            slow.appLimited = 1;
            slow.appCpuP75Ms = 2.6 * slot;
            slow.measuredGroups = static_cast<unsigned>(.71 * hz);
            slow.p99GapMs = 3 * slot;
            slow.distinctHz = .55 * hz;
            slow.slotDeadlinesOk = slow.qualityOk = 0;
            slow.workerDeadlinesOk = slow.sourceLate = -1;
            slow.repeatFraction = slow.missedFraction = .23;
            auto shortfall = slow;
            shortfall.nrShortfall = true;
            shortfall.durationSeconds = 1.06;
            shortfall.measuredGroups = static_cast<unsigned>(.38 * hz);
            check(r.tick(shortfall).action == Action::Probe, "shortfall admits original 3x trial");

            auto smooth = clean;
            smooth.mode = 3;
            smooth.appLimited = 1;
            smooth.nrSustained = true;
            smooth.appCpuP75Ms = slow.appCpuP75Ms;
            smooth.measuredGroups = static_cast<unsigned>(2 * hz / 3);
            auto spike = slow;
            spike.mode = 3;
            spike.sourceLate = spike.workerDeadlinesOk = 1;
            spike.appCpuP75Ms = 7 * slot;
            spike.measuredGroups = static_cast<unsigned>(.4 * hz);
            spike.p99GapMs = 12 * slot;
            spike.distinctHz = .5 * hz;
            check(r.tick(smooth).action == Action::Hold && r.tick(spike).action == Action::Revert,
                  "source stall must still roll back");
            auto blocked = r;
            const auto restored = r.tick(slow);
            check(restored.mode == 2 && r.tick(slow).mode == 2 && r.tick(slow).mode == 2,
                  "require three fresh windows");
            const auto decision = r.tick(slow);
            if (hz <= 120) {
                check(decision.mode == 2, "lower refresh cannot bypass cooldown");
                for (int i = 0; i < 3; ++i)
                    check(r.tick(slow).mode == 2, "preserve the full lower-rate cooldown");
                check(r.tick(slow).action == Action::Probe, "ordinary retry remains available");
                continue;
            }
            check(decision.action == Action::Probe && decision.mode == 3 && r.governor.stableMode() == 2,
                  "restored 144 Hz capacity permits one earlier provisional measurement");
            auto drained = blocked;
            drained.tick(slow, .05559); // Measured drain of the last 3x group at 144 Hz.
            drained.tick(slow);
            drained.tick(slow);
            check(drained.tick(slow).action == Action::Probe, "one outgoing group may drain at rollback");
            auto interrupted = blocked;
            interrupted.tick(slow, .080);
            for (int i = 0; i < 4; ++i)
                check(interrupted.tick(slow).mode == 2, "a long gap cancels the exception");

            auto queued = r;
            check(queued.tick(slow).mode == 3, "draining 2x cannot grade 3x");
            for (int i = 0; i < 3; ++i)
                check(queued.tick(smooth).action == Action::Hold, "3x must still settle before grading");
            check(queued.tick(smooth).action == Action::Recommend, "3x can qualify after the drain");
            auto unproven = r;
            unproven.tick(smooth);
            auto unknown = smooth;
            unknown.workerDeadlinesOk = -1;
            check(unproven.tick(unknown).action == Action::Revert, "3x requires confirmed worker timing");
            auto failed = r;
            for (int i = 0; i < 3; ++i)
                check(r.tick(smooth).action == Action::Hold && r.governor.stableMode() == 2, "full 3x proof required");
            check(r.tick(smooth).action == Action::Recommend && r.governor.stableMode() == 3, "sustained 3x qualifies");
            // Once lighter play resumes the recovered 3x mode must also
            // retain the recent successful 2x measurement.
            auto light = smooth;
            light.nrRoomForTwo = true;
            light.nrSustained = false;
            light.appLimited = 0;
            light.appCpuP75Ms = slot;
            auto loading = r;
            auto pause = light;
            pause.interrupted = pause.longPause = true;
            loading.tick(pause);
            check(loading.tick(light).mode == 3 && loading.tick(light).mode == 3,
                  "loading invalidates the old 2x measurement");
            auto lightTrial = r;
            check(lightTrial.tick(light).action == Action::Hold && lightTrial.tick(light).action == Action::Probe &&
                      lightTrial.governor.requestedMode() == 2 && lightTrial.governor.stableMode() == 3,
                  "early NR retry must preserve normal two-window 2x recovery");
            for (int i = 0; i < 3; ++i)
                check(lightTrial.tick(clean).action == Action::Hold, "2x return must still settle and qualify");
            check(lightTrial.tick(clean).action == Action::Recommend && lightTrial.governor.stableMode() == 2,
                  "validate restored 2x");

            auto relief = failed;
            relief.tick(smooth);
            check(relief.tick(light).action == Action::Revert, "relief ends early retry");
            for (int i = 0; i < 3; ++i)
                check(relief.tick(slow).mode == 2, "normal evidence required after relief");
            check(relief.tick(slow).action == Action::Probe, "relief is not a second delivery failure");
            failed.tick(smooth);
            check(failed.tick(spike).action == Action::Revert, "second failure must revert");
            for (int i = 0; i < 14; ++i)
                check(failed.tick(slow).mode == 2, "second failure keeps 30 seconds of backoff");
            check(failed.tick(slow).action == Action::Probe, "normal 30 second retry");
            for (int fault = 0; fault < 6; ++fault) {
                auto test = blocked;
                test.tick(slow);
                test.tick(slow);
                auto bad = slow;
                switch (fault) {
                case 0:
                    bad.interrupted = true;
                    break;
                case 1:
                    bad.currentGpuBudgetOk = -1;
                    break;
                case 2:
                    bad.workerDeadlinesOk = 0;
                    break;
                case 3:
                    bad.measuredGroups = 90;
                    break;
                case 4:
                    bad.appCpuP75Ms = 3.2 * slot;
                    break;
                case 5:
                    bad.longPause = true;
                    break;
                }
                check(test.tick(bad).mode == 2, "weak evidence cancels early retry");
                for (int i = 0; i < 4; ++i)
                    check(test.tick(slow).mode == 2, "later pressure cannot revive discarded evidence");
            }
        }
    }

    void adaptiveEntryAndRetention() {
        for (int hz : {90, 96, 100, 120, 144}) {
            for (bool nr : {false, true}) {
                const int seed = nr || hz > 100 ? 3 : 2;
                check(startingMode(1e9 / std::round(1e9 / hz), nr) == seed, "clock rounding at startup");
                Replay r;
                r.governor = Governor(3, seed);
                auto w = good(seed);
                w.refreshHz = hz;
                w.nrEnabled = nr;
                w.distinctHz = hz;
                w.p99GapMs = 1000. / hz;
                check(r.tick(w).mode == seed, "worker matches first requested mode");
                check(startingMode(hz, nr, 2) == 2 && startingMode(hz, nr, 1) == 1, "respect allocated capacity");
                w.lowerGpuLimited = true;
                for (int j = 0; j < 8; ++j)
                    check(r.tick(w).mode == seed, "lower mode exceeds measured GPU budget");
                w.lowerGpuLimited = false;
                for (int j = 0; j < 25; ++j) {
                    w.mode = r.governor.requestedMode();
                    r.tick(w);
                }
                const int saved = nr ? 2 : 1;
                check(r.governor.stableMode() == saved, "reach the light gameplay floor");
                ++w.epoch;
                w.interrupted = true;
                check(r.tick(w).mode == saved, "same-rate geometry change retains qualified mode");
                w.refreshHz = hz == 120 ? 96 : 120;
                check(r.tick(w).mode == startingMode(w.refreshHz, nr), "new clock gets a new starting guess");
            }
        }
        check(startingMode(0, false) == 3 && startingMode(Unknown, false) == 3 && startingMode(120, false, 4) == 3,
              "unknown rate and archived ceiling");
    }

    void sustainedCpuDemand() {
        Replay native;
        for (int j = 0; j < 25; ++j)
            native.tick(good(native.governor.requestedMode()));
        check(native.governor.stableMode() == 1, "native before CPU pressure");
        auto cpu = good(1);
        cpu.distinctHz = 52;
        cpu.measuredGroups = 104;
        cpu.appCpuP75Ms = 19;
        cpu.repeatFraction = 0;
        cpu.missedFraction = .2;
        cpu.p99GapMs = 19.6;
        cpu.appLimited = cpu.currentGpuBudgetOk = cpu.gpuHeadroomOk = 1;
        cpu.cpuProbe = 3;
        auto high = good(3);
        high.measuredGroups = 80;
        high.distinctHz = 120;
        high.appCpuP75Ms = 19;
        high.p99GapMs = 8.5;
        high.repeatFraction = high.missedFraction = 0;
        high.qualityOk = high.currentGpuBudgetOk = high.workerDeadlinesOk = high.slotDeadlinesOk = 1;
        high.sourceLate = 0;
        high.p95RealAgeMs = 55;
        high.cpuProbe = 3;
        auto trial = native;
        check(trial.tick(cpu, 0, true).mode == 1, "one window cannot jump from native");
        check(trial.tick(cpu, 0, true).mode == 3 && trial.governor.stableMode() == 1,
              "two sustained, clocked gameplay intervals can try 3x");
        auto burst = native;
        auto mixed = cpu;
        mixed.distinctHz = 116;
        mixed.measuredGroups = 232;
        mixed.p99GapMs = 21;
        mixed.cpuProbe = 0;
        burst.tick(mixed, 0, true);
        burst.tick(cpu, 0, true);
        check(burst.tick(cpu, 0, true).mode == 3, "two clean windows after a mixed spike");
        for (int i = 0; i < 4; ++i)
            burst.tick(high);
        check(burst.governor.stableMode() == 3, "an older near-target spike cannot poison a 3x trial");
        for (double age : {19., 40., 500.}) {
            Replay near;
            near.governor = Governor(3, 2);
            auto moderate = cpu;
            moderate.mode = 2;
            moderate.measuredGroups = 111;
            moderate.distinctHz = 111;
            moderate.appCpuP75Ms = 17.85;
            moderate.p99GapMs = 18.5;
            moderate.p95RealAgeMs = 12;
            moderate.missedFraction = 0;
            moderate.workerDeadlinesOk = moderate.slotDeadlinesOk = moderate.qualityOk = 1;
            moderate.sourceLate = 0;
            near.tick(moderate);
            check(near.tick(moderate).mode == 3, "measure borderline 3x demand early");
            auto probe = high;
            probe.distinctHz = 117;
            probe.measuredGroups = 78;
            probe.p95RealAgeMs = age;
            for (int i = 0; i < 4; ++i)
                near.tick(probe);
            check(near.governor.stableMode() == (age == 19. ? 3 : 2),
                  "less than ten percent short must respect the real-age budget");
        }
        {
            // A single near-two-period tail in an otherwise healthy 3x trial
            // needs fresh evidence before either approving 3x or abandoning it.
            auto confirm = trial;
            auto clean = high;
            clean.gpuHeadroomOk = 1;
            for (int i = 0; i < 3; ++i)
                confirm.tick(clean); // Settling, then two complete windows.
            auto marginal = clean;
            marginal.p99GapMs = 2.001 * 1000. / marginal.refreshHz;
            const auto tailDecision = confirm.tick(marginal);
            check(tailDecision.action == Action::Hold && tailDecision.mode == 3 && confirm.governor.stableMode() == 1,
                  "one marginal 3x tail needs one clean window");
            for (int caseIndex = 0; caseIndex < 5; ++caseIndex) {
                auto easing = confirm;
                auto light = clean;
                light.cpuProbe = 0;
                light.appCpuP75Ms = 2;
                if (caseIndex == 1)
                    light.p99GapMs = 1.6 * 1000. / light.refreshHz;
                if (caseIndex == 2)
                    light.p99GapMs = 2.02 * 1000. / light.refreshHz;
                if (caseIndex == 3)
                    light.repeatFraction = .01;
                if (caseIndex == 4)
                    light.appCpuP75Ms = 19; // Too few heavy groups, but still expensive at p75.
                check(easing.tick(light).mode == 1, "return to native if the 3x trial cannot continue");
                easing.tick(cpu, 0, true);
                easing.tick(cpu, 0, true);
                check((easing.tick(cpu, 0, true).mode == 3) == (caseIndex < 2),
                      "only confirmed relief with intact delivery can avoid the 3x backoff");
            }
            auto drainingTail = trial;
            drainingTail.tick(cpu);
            for (int i = 0; i < 3; ++i)
                drainingTail.tick(clean);
            check(drainingTail.tick(marginal).mode == 3 && drainingTail.tick(clean).action == Action::Recommend,
                  "a draining native window before activation cannot invalidate later clean evidence");
            auto second = confirm;
            auto paused = confirm;
            auto reordered = confirm;
            check(confirm.tick(clean).action == Action::Recommend && confirm.governor.stableMode() == 3,
                  "three clean windows plus one bounded tail can qualify");
            check(second.tick(marginal).mode == 1, "no second chance on another long tail");
            check(reordered.tick(cpu).mode == 1, "mode change cancels tail confirmation");
            auto pause = clean;
            pause.interrupted = true;
            check(paused.tick(pause).mode == 1, "loading cannot confirm a marginal trial");
        }
        auto cancel = trial;
        auto failed = trial;
        auto relief = high;
        relief.cpuProbe = 0;
        relief.appCpuP75Ms = 2.;
        cancel.tick(relief);
        check(cancel.tick(relief).mode == 1, "pressure ended during 3x activation");
        auto draining = trial;
        draining.tick(cpu);
        auto transition = high;
        transition.qualityOk = 0;
        check(draining.tick(transition).mode == 3, "a draining native bin cannot settle 3x");
        for (int i = 0; i < 3; ++i)
            draining.tick(high);
        check(draining.governor.stableMode() == 3, "three real 3x bins qualify after draining");
        auto miss = high;
        miss.distinctHz = 112;
        failed.tick(miss);
        for (int j = 0; j < 3 && failed.governor.requestedMode() == 3; ++j)
            failed.tick(miss);
        check(failed.governor.requestedMode() == 1, "a partial 3x cannot win an accelerated trial");
        for (int i = 0; i < 4; ++i)
            check(failed.tick(cpu, 0, true).mode != 3, "failed 3x observes cooldown");
        check(failed.governor.requestedMode() == 2, "a failed 3x must leave the normal 2x route available");
        for (int i = 0; i < 3; ++i)
            check(trial.tick(high).action == Action::Hold, "3x must be measured before commitment");
        check(trial.tick(high).action == Action::Recommend && trial.governor.stableMode() == 3, "3x qualified");

        for (auto fence : {NativePrimeFence::Pending,
                           NativePrimeFence::Unavailable,
                           NativePrimeFence::DeviceRemoved,
                           NativePrimeFence::Unsupported}) {
            auto r = native;
            r.tick(cpu, 0, true);
            auto x = cpu;
            x.endSeconds = r.time + 2.;
            check(r.governor.observe(x, true, false, [&] { return fence; }).mode == 1, "direct jump requires a fence");
        }
        // A single decision cannot observe two different fence completions.
        auto pending = native;
        for (int j = 0; j < 3; ++j) {
            auto x = cpu;
            x.endSeconds = (pending.time += 2.);
            int reads = 0;
            auto result = pending.governor.observe(
                x, true, false, [&] { return ++reads == 1 ? NativePrimeFence::Pending : NativePrimeFence::Ready; });
            check(reads <= 1 && result.mode == 1, "a pending fence cannot be read twice in one window");
        }
        auto lost = native;
        auto pause = good(1);
        pause.interrupted = true;
        pause.steady = false;
        auto unclocked = cpu;
        unclocked.runtimeCadenceOk = 0;
        lost.tick(pause);
        for (int i = 0; i < 2; ++i)
            check(lost.tick(unclocked).mode == 1, "no escalation during load or short recovery");
        check(lost.tick(unclocked).mode == 2, "CPU can request a clock check, never assume 3x");
        auto restored = lost;
        auto two = high;
        two.mode = 2;
        two.measuredGroups = 104;
        two.distinctHz = 104;
        two.p99GapMs = 16.67;
        two.p95RealAgeMs = 24.;
        two.appLimited = two.gpuHeadroomOk = 1;
        for (int expected : {2, 2, 3})
            check(restored.tick(two).mode == expected, "two good clock bins needed after settling");
        restored.tick(two);
        check(restored.tick(transition).mode == 3, "draining 2x cannot grade recovered 3x");
        for (int i = 0; i < 3; ++i)
            restored.tick(high);
        check(restored.governor.stableMode() == 3, "recovered 3x qualifies after its own three bins");
        auto broken = good(2);
        broken.runtimeCadenceOk = 0;
        lost.tick(broken);
        check(lost.tick(broken).mode == 1, "a failed clock check rolls back");
        auto blip = pause;
        blip.durationSeconds = .03;
        for (int cycle = 0; cycle < 3; ++cycle) {
            lost.tick(blip);
            for (int j = 0; j < 12; ++j)
                check(lost.tick(unclocked).mode == 1, "a repeated input cannot revive a failed discovery");
        }
        blip.longPause = true;
        lost.tick(blip);
        for (int expected : {1, 1, 2})
            check(lost.tick(unclocked).mode == expected, "a sustained load allows fresh clock evidence");

        // Even two timely handoffs per group can have a quantized two-slot
        // tail. Require a clean target rate and a strictly shorter gap.
        for (int fault = 0; fault < 5; ++fault) {
            auto r = native;
            auto base = cpu;
            base.appCpuP75Ms = 16.8;
            base.cpuProbe = 2;
            base.measuredGroups = 118;
            base.distinctHz = 59;
            base.p99GapMs = 16.95;
            base.p95RealAgeMs = .4;
            for (int i = 0; i < 3; ++i)
                r.tick(base, 0, true);
            check(r.governor.requestedMode() == 2, "near-half native source gets a 2x trial");
            auto twice = high;
            twice.mode = 2;
            twice.cpuProbe = 0;
            twice.appCpuP75Ms = 16.8;
            twice.measuredGroups = fault == 1 ? 115 : 118;
            twice.distinctHz = twice.measuredGroups;
            twice.p99GapMs = 16.666;
            twice.p95RealAgeMs = fault == 2 ? 30. : 23.;
            if (fault == 3)
                twice.missedFraction = .001;
            if (fault == 4)
                twice.sourceLate = -1;
            for (int i = 0; i < 4 && r.governor.requestedMode() == 2; ++i)
                r.tick(twice);
            check(r.governor.stableMode() == (fault ? 1 : 2), "only a bounded clean 2x beats the age cost");
        }
    }

    void empiricalNativeTrial() {
        Replay native;
        for (int i = 0; i < 25 && native.governor.stableMode() != 1; ++i)
            native.tick(good(native.governor.requestedMode()));
        check(native.governor.stableMode() == 1, "native fixture reached qualified native via normal descent");
        auto slow = good(1);
        slow.distinctHz = 99;
        slow.p99GapMs = 18;
        slow.repeatFraction = 0;
        slow.appLimited = 0;
        const auto observe = [&slow](Replay& r) { return r.tick(slow, 0, true); };
        auto spaced = native;
        auto longWindow = slow;
        longWindow.durationSeconds = 3.1;
        for (int i = 0; i < 2; ++i)
            check(spaced.tick(longWindow, 0, true).mode == 1, "six seconds alone cannot replace three windows");
        check(observe(spaced).mode == 2, "three consecutive windows with positive native evidence admit only 2x");
        auto debt = native;
        unsigned reads{};
        NativePrimeFence fence = NativePrimeFence::Pending;
        auto tick = [&](Window w, bool evidence) {
            debt.time += w.durationSeconds;
            w.endSeconds = debt.time;
            return debt.governor.observe(w, evidence, false, [&] {
                ++reads;
                return fence;
            });
        };
        for (int i = 0; i < 2; ++i)
            check(tick(slow, true).mode == 1 && !reads, "no fence query before sustained evidence");
        check(tick(slow, true).action == Action::Hold && reads == 1, "pending previous fence holds native");
        fence = NativePrimeFence::Unavailable;
        check(tick(slow, true).action == Action::Hold && reads == 2, "missing fence never admits synthesis");
        check(tick(good(1), true).mode == 1 && reads == 2, "native recovery abandons the queued probe without reads");
        fence = NativePrimeFence::Ready;
        for (int i = 0; i < 2; ++i)
            check(tick(slow, true).mode == 1 && reads == 2, "needs fresh sustained evidence after recovery");
        check(tick(slow, true).action == Action::Probe && reads == 3, "qualifying window reads once then starts 2x");
        auto known = slow;
        known.appLimited = known.gpuHeadroomOk = 1;
        auto ordinary = native;
        for (int i = 0; i < 3; ++i)
            ordinary.tick(known);
        check(ordinary.governor.requestedMode() == 2, "ordinary attributed promotion does not require new evidence");
        for (const auto status : {NativePrimeFence::Pending,
                                  NativePrimeFence::DeviceRemoved,
                                  NativePrimeFence::Unavailable,
                                  NativePrimeFence::Unsupported,
                                  NativePrimeFence::Ready}) {
            for (const bool measured : {false, true}) {
                auto r = native;
                unsigned gateReads = 0;
                auto w = measured ? known : slow;
                auto run = [&](const Window& input) {
                    auto sample = input;
                    r.time += sample.durationSeconds;
                    sample.endSeconds = r.time;
                    return r.governor.observe(sample, true, false, [&] {
                        ++gateReads;
                        return status;
                    });
                };
                run(w);
                run(w);
                check(!gateReads, "unqualified windows never query the application fence");
                const auto result = run(w);
                const bool allowed =
                    status == NativePrimeFence::Ready || (measured && status == NativePrimeFence::Unsupported);
                check(gateReads == 1 && (result.action == Action::Probe) == allowed,
                      "the common gate checks both native admissions once; only a measured unsupported API bypasses");
            }
        }
        auto mixed = native;
        observe(mixed);
        mixed.tick(known, 0, true);
        check(observe(mixed).action == Action::Probe, "an attributed valid window can corroborate missing timing");
        for (int variant = 0; variant < 12; ++variant) {
            auto inhibited = native;
            auto veto = slow;
            bool witness = true;
            switch (variant) {
            case 0:
                witness = false;
                break;
            case 1:
                veto.gpuHeadroomOk = 0;
                break;
            case 2:
                veto.gpuHeadroomOk = 1;
                break;
            case 3:
                veto.repeatFraction = .01;
                break;
            case 4:
                veto.p95RealAgeMs = 0;
                break;
            case 5:
                veto.p95RealAgeMs = Unknown;
                break;
            case 6:
                veto.distinctHz = .94 * veto.refreshHz;
                break;
            case 7:
                veto.steady = false;
                break;
            case 8:
                veto.interrupted = true;
                break;
            case 9:
                veto.runtimeCadenceOk = 0;
                break;
            case 10:
                veto.distinctHz = 0;
                break;
            case 11:
                veto.mode = 2;
                break;
            }
            observe(inhibited);
            observe(inhibited);
            check(inhibited.tick(veto, 0, witness).mode == 1, "veto interrupts empirical streak");
            check(observe(inhibited).mode == 1 && observe(inhibited).mode == 1,
                  "two windows after setback cannot resume an old streak");
            check(observe(inhibited).mode == 2, "three new windows qualify after setback");
        }
        for (const int nr : {-1, 1}) {
            auto enabled = native;
            auto w = slow;
            w.nrEnabled = nr;
            enabled.tick(w, 0, true);
            w.mode = 2;
            for (int i = 0; i < 15; ++i)
                check(enabled.tick(w, 0, true).mode == 2, "NR and unknown NR cannot promote from 2x without GPU");
        }
        auto probe = good(2);
        probe.qualityOk = probe.slotDeadlinesOk = probe.currentGpuBudgetOk = 1;
        for (int variant = 0; variant < 6; ++variant) {
            auto trial = spaced;
            trial.tick(probe);
            auto target = probe;
            switch (variant) {
            case 0:
                target.slotDeadlinesOk = 0;
                break;
            case 1:
                target.currentGpuBudgetOk = -1;
                break;
            case 2:
                target.qualityOk = 0;
                break;
            case 3:
                target.p95RealAgeMs += 20;
                break;
            case 4:
                target.distinctHz = 90;
                break;
            case 5:
                break;
            }
            Decision result{Action::Hold, 2, "start"};
            for (int i = 0; i < 3 && result.action == Action::Hold; ++i)
                result = trial.tick(target, 0, true);
            if (variant == 5) {
                check(result.action == Action::Recommend && result.mode == 2, "measured improvements qualify 2x");
            } else {
                check(result.action == Action::Revert && result.mode == 1, "unqualified empirical probe rolls back");
                for (int i = 0; i < 7; ++i)
                    check(observe(trial).mode == 1, "ordinary failed-probe cooldown applies to empirical admission");
            }
        }
    }

    void switchBoundaries() {
        Replay r;
        for (int i = 0; i < 4; ++i)
            check(r.tick(good(3)).action == Action::Hold, "warmup");
        check(r.tick(good(3)).mode == 2, "trial lower");
        check(r.tick(good(2), .15).action == Action::Hold, "drain/prime interval at requested switch");
        for (int i = 0; i < 2; ++i)
            check(r.tick(good(2)).action == Action::Hold, "separate probe samples");
        check(r.tick(good(2)).action == Action::Recommend && r.governor.stableMode() == 2, "adopt measured 2x");
        for (int i = 0; i < 5; ++i)
            r.tick(good(2));
        check(r.governor.requestedMode() == 1, "then test native");
        r.tick(good(1), .2);
        check(r.tick(good(1), .2).action == Action::Revert, "unexplained mid-trial discontinuity reverts");
        check(r.governor.stableMode() == 2, "preserve last qualified lower mode");
        r.governor.reset();
        check(r.governor.stableMode() == 3 && r.governor.requestedMode() == 3, "session reset");
    }

    void nrFloorChangesDuringNativeTrial() {
        Replay r;
        r.governor = Governor(2);
        for (int i = 0; i < 5; ++i)
            r.tick(good(2));
        check(r.governor.requestedMode() == 1, "NR off admits a native trial");
        auto enabled = good(1);
        enabled.nrEnabled = 1;
        const auto changed = r.tick(enabled);
        check(changed.action == Action::Revert && changed.mode == 2, "enabling NR cancels an in-flight native trial");
        enabled.mode = 2;
        for (int i = 0; i < 50; ++i)
            check(r.tick(enabled).mode == 2, "NR keeps the minimum even after long periods of headroom");
        enabled.distinctHz = 80;
        enabled.workerDeadlinesOk = 0;
        for (int i = 0; i < 25; ++i)
            check(r.tick(enabled).mode == 2, "worker pressure also respects the NR minimum");
        auto off = good(2);
        check(r.tick(off).action == Action::Hold, "NR toggle starts fresh evidence in the established 2x mode");
        for (int i = 0; i < 4; ++i)
            check(r.tick(off).mode == 2, "old NR windows cannot qualify a native trial");
        for (int i = 0; i < 12; ++i)
            r.tick(good(r.governor.requestedMode()));
        check(r.governor.stableMode() == 1, "disabling NR permits a measured descent to native");
        enabled.mode = 1;
        check(r.tick(enabled).mode == 2, "enabling NR while settled at native restores the supported minimum");
        r.governor = Governor(1);
        for (int i = 0; i < 15; ++i)
            check(r.tick(enabled).mode == 1, "native-only capacity takes precedence over the NR minimum");

        Replay down;
        enabled = good(3);
        enabled.nrEnabled = 1;
        for (int i = 0; i < 5; ++i)
            down.tick(enabled);
        check(down.governor.requestedMode() == 2, "3x starts a legal trial under NR");
        check(down.tick(good(2)).action == Action::Revert && down.governor.requestedMode() == 3,
              "disabling NR mid-trial discards evidence from the old workload");
    }

    void loadingAndWrongMode() {
        Replay r;
        auto loading = good(3);
        loading.steady = false;
        loading.distinctHz = 30;
        for (int i = 0; i < 100; ++i)
            check(r.tick(loading).action == Action::Hold, "loading never escalates");
        for (int i = 0; i < 5; ++i)
            r.tick(good(3));
        check(r.governor.requestedMode() == 2, "lower trial nominated");
        bool timedOut = false;
        for (int i = 0; i < 10; ++i)
            timedOut |= r.tick(good(3)).action == Action::Revert;
        check(timedOut && r.governor.stableMode() == 3, "archive of incumbent cannot confirm trial");
        for (int i = 0; i < 7; ++i)
            check(r.tick(good(3)).action == Action::Hold, "failed probe cooldown");
    }

    void emergencyEvidence() {
        // Capping upward escalation must not disable a lower-mode trial.
        for (int nr : {0, 1}) {
            Replay live, archive;
            archive.governor = Governor(4);
            bool tried{};
            for (int i = 0; i < 20 && !tried; ++i) {
                auto w = good(3);
                w.nrEnabled = nr;
                w.distinctHz = 90;
                w.p99GapMs = 30;
                w.appLimited = w.gpuHeadroomOk = w.currentGpuBudgetOk = w.slotDeadlinesOk = w.qualityOk = 1;
                const auto old = archive.tick(w);
                const auto capped = live.tick(w);
                check(capped.mode == old.mode && capped.action == old.action,
                      "3x ceiling must preserve the original timing of 2x trials under sustained pressure");
                tried = old.action == Action::Probe && old.mode == 2;
            }
            check(tried, "the control must actually enter a 2x trial");
        }

        Replay r;
        r.governor = Governor(4); // Historical pressure thresholds.
        int emergencyTrials = 0, downTrials = 0;
        for (int i = 0; i < 80 && r.governor.stableMode() != 4; ++i) {
            auto w = good(r.governor.requestedMode());
            if (w.mode != 4) {
                w.distinctHz = 90;
                w.p99GapMs = 30;
            }
            w.appLimited = w.gpuHeadroomOk = w.currentGpuBudgetOk = w.slotDeadlinesOk = w.qualityOk = 1;
            const auto d = r.tick(w);
            if (d.action == Action::Probe && d.mode == 4)
                ++emergencyTrials;
            if (d.action == Action::Probe && d.mode == 2)
                ++downTrials;
        }
        check(downTrials == 1 && emergencyTrials == 2 && r.governor.stableMode() == 4,
              "measured lower failure plus two independent paired emergency trials");
        auto pacing = r;
        auto throttled = good(4);
        throttled.appCpuP75Ms = 30; // Can include throttling at the current real-frame rate.
        for (int i = 0; i < 20 && pacing.governor.requestedMode() == 4; ++i)
            pacing.tick(throttled);
        check(pacing.governor.requestedMode() == 3, "observed CPU span cannot pin an emergency mode");
        auto changed = good(4);
        auto toggled = r;
        changed.nrEnabled = 1;
        check(toggled.tick(changed).action == Action::Revert && toggled.governor.requestedMode() == 3,
              "NR toggle invalidates 4x qualification even when the rest of the workload is unchanged");
        ++changed.epoch;
        check(r.tick(changed).action == Action::Revert && r.governor.requestedMode() == 3,
              "new workload invalidates emergency qualification");
    }

    void overloadedAutoCeiling() {
        // A 120 Hz stereo city capture fell from 105 to 70 fresh frames/s on a blind 2x trial.
        // Scale the same pressure to each refresh and also check genuine relief.
        for (int nr : {0, 1}) {
            for (double hz : {72., 80., 90., 96., 100., 110., 120., 144.}) {
                Replay r;
                auto w = good(3);
                w.nrEnabled = nr;
                w.refreshHz = hz;
                w.distinctHz = hz * .875;
                w.appCpuP75Ms = 3360. / hz;
                w.measuredGroups = static_cast<unsigned>(w.distinctHz * 2 / 3);
                w.appLimited = w.gpuHeadroomOk = w.currentGpuBudgetOk = w.slotDeadlinesOk = w.workerDeadlinesOk = 1;
                w.sourceLate = 0;
                w.repeatFraction = w.missedFraction = 0;
                w.p99GapMs = 2040. / hz;
                for (int i = 0; i < 60; ++i)
                    check(r.tick(w).mode == 3,
                          "do not cut fresh throughput when real frames are already slower than 3x");
                auto relief = r;
                auto jam = w;
                jam.workerDeadlinesOk = 0;
                for (int i = 0; i < 5; ++i)
                    relief.tick(jam);
                check(relief.governor.requestedMode() == 2, "worker relief remains available after a CPU overload");
                auto fast = good(3);
                fast.nrEnabled = nr;
                fast.refreshHz = hz;
                fast.distinctHz = hz;
                fast.appCpuP75Ms = 1000. / hz;
                fast.p99GapMs = 1200. / hz;
                for (int i = 0; i < 4; ++i)
                    check(r.tick(fast).mode == 3, "overload must not count toward elective descent");
                check(r.tick(fast).mode == 2, "light load still admits 2x after ten measured seconds");

                // Unknown or contradictory evidence and genuine synthesis trouble retain the previous policy.
                for (int kind = 0; kind < 9; ++kind) {
                    Replay b;
                    auto other = w;
                    if (kind == 0)
                        other.appCpuP75Ms = Unknown;
                    if (kind == 1)
                        other.appCpuP75Ms = 3000. / hz;
                    if (kind == 2)
                        other.workerDeadlinesOk = 0;
                    if (kind == 3)
                        other.measuredGroups = 0;
                    if (kind == 4)
                        other.distinctHz = other.measuredGroups;
                    if (kind == 5)
                        other.measuredGroups = static_cast<unsigned>(hz * 2 / 3 + 1);
                    if (kind == 6)
                        other.measuredGroups = 7;
                    if (kind == 7)
                        other.appCpuP75Ms = 1.03 * 3 * (1000. / hz);
                    if (kind == 8)
                        other.workerDeadlinesOk = -1;
                    for (int i = 0; i < 10 && b.governor.requestedMode() == 3; ++i)
                        b.tick(other);
                    check(b.governor.requestedMode() == 2, "retain useful trial or worker relief");
                }
            }
        }
    }

    void applicationThrottle() {
        Replay paced;
        auto three = good(3);
        three.appCpuP75Ms = 25;
        for (int i = 0; i < 44; ++i)
            check(paced.tick(three).mode == 3, "do not immediately chase an apparent application limiter");
        check(paced.tick(three).mode == 2, "a cadence-tracking render span cannot permanently pin 3x");
        auto bad = good(2);
        bad.qualityOk = 0;
        paced.tick(bad);
        check(paced.tick(bad).action == Action::Revert, "failed limiter test restores 3x");
        for (int i = 0; i < 100; ++i)
            check(paced.tick(three).mode == 3, "do not keep probing a disproven limiter");
        three.appCpuP75Ms = 12;
        for (int i = 0; i < 5; ++i)
            paced.tick(three);
        check(paced.governor.requestedMode() == 2, "actual load relief re-enables descent");
    }

    void lowerTrialThroughput() {
        for (int variant = 0; variant < 12; ++variant) {
            Replay r;
            r.governor = Governor(4);
            auto three = good(3);
            three.appLimited = three.gpuHeadroomOk = three.slotDeadlinesOk = 1;
            three.distinctHz = 103;
            three.appCpuP75Ms = 28;
            three.measuredGroups = variant == 7 ? 0 : 69;
            for (int i = 0; i < 8; ++i)
                r.tick(three);
            check(r.governor.requestedMode() == 2, "CPU work alone cannot skip the lower-mode comparison");
            auto two = good(2);
            two.distinctHz = 42;
            two.missedFraction = two.repeatFraction = .39;
            two.appLimited = two.currentGpuBudgetOk = 1;
            two.qualityOk = two.slotDeadlinesOk = 0;
            two.appCpuP75Ms = variant == 1 ? 12 : 28;
            two.measuredGroups = variant == 2 ? 112 : variant == 3 ? 0 : 69;
            if (variant == 4)
                two.workerDeadlinesOk = 0;
            if (variant == 5)
                two.currentGpuBudgetOk = -1;
            if (variant == 6)
                two.p95RealAgeMs = Unknown;
            if (variant == 8) {
                two.measuredGroups = 20;
                two.appCpuP75Ms = 60;
            }
            if (variant == 9) {
                two.measuredGroups = 10;
                two.durationSeconds = .25;
            }
            if (variant == 10)
                two.sourceLate = 0;
            if (variant == 11)
                two.measuredGroups = 7;
            r.tick(good(2)); // Ignore the first settling window.
            check(r.tick(two).action == Action::Revert, "inadequate 2x must revert to 3x");
            for (int i = 0; i < 20 && r.governor.requestedMode() == 3; ++i)
                r.tick(three);
            check(r.governor.requestedMode() == (variant ? 2 : 4),
                  "a measured 2x throughput deficit avoids repeating the same disruptive lower trial");
        }
    }

    void replayOnlyLowerTrial() {
        for (unsigned missing = 0; missing < 7; ++missing) {
            Replay r;
            r.governor = Governor(4);
            for (int i = 0; i < 5; ++i)
                r.tick(good(3));
            auto lost = good(2);
            lost.appLimited = lost.sourceLate = 1;
            lost.distinctHz = 0;
            lost.repeatFraction = lost.missedFraction = 1;
            lost.p99GapMs = lost.p95RealAgeMs = Unknown;
            if (missing == 1)
                lost.runtimeCadenceOk = 0;
            if (missing == 2)
                lost.steady = false;
            if (missing == 3)
                lost.sourceLate = -1;
            if (missing == 4)
                lost.workerDeadlinesOk = 0;
            if (missing == 5)
                lost.appLimited = 0;
            if (missing == 6)
                lost.repeatFraction = .5;
            r.tick(lost); // Settling.
            check(r.tick(lost).action == Action::Revert, "replaying an entire trial cannot qualify it");
            auto pressure = good(3);
            pressure.appLimited = pressure.gpuHeadroomOk = pressure.slotDeadlinesOk = 1;
            pressure.appCpuP75Ms = 28;
            pressure.distinctHz = 97;
            for (int i = 0; i < 20 && r.governor.requestedMode() == 3; ++i)
                r.tick(pressure);
            check(r.governor.requestedMode() == (missing ? 2 : 4),
                  "only verified application deadline failure counts against the lower mode");
        }
    }

    void settlingAndSourceAttribution() {
        Replay r;
        for (int i = 0; i < 5; ++i)
            r.tick(good(3));
        auto settling = good(2);
        settling.steady = false;
        settling.runtimeCadenceOk = 0;
        check(r.tick(settling, .30).action == Action::Hold && r.governor.requestedMode() == 2,
              "visible transition drain with unknown clock cannot abort the first settling window");
        for (int i = 0; i < 3; ++i)
            r.tick(good(2));
        check(r.governor.stableMode() == 2, "only actual qualified post-settle windows adopt the lower mode");
        for (int i = 0; i < 5; ++i)
            r.tick(good(2));
        auto loading = good(1);
        loading.interrupted = true;
        check(r.tick(loading).action == Action::Revert, "genuine loss of gameplay interrupts even during settling");

        Replay heavy;
        heavy.governor = Governor(2);
        auto sourceLate = good(2);
        sourceLate.distinctHz = 80;
        sourceLate.sourceLate = sourceLate.appLimited = 1;
        sourceLate.gpuHeadroomOk = sourceLate.slotDeadlinesOk = sourceLate.qualityOk = 0;
        for (int i = 0; i < 15; ++i)
            check(heavy.tick(sourceLate).mode == 2, "a tight next-GPU budget on a late source never sends it downward");
    }
    void partialNativeBenefit(bool mixed) {
        Replay native;
        for (int i = 0; i < 25 && native.governor.stableMode() != 1; ++i)
            native.tick(good(native.governor.requestedMode()));
        check(native.governor.stableMode() == 1, "native before load increases");
        auto slow = good(1);
        slow.distinctHz = 52;
        slow.measuredGroups = 104;
        slow.p99GapMs = 19.35;
        slow.p95RealAgeMs = .35;
        slow.repeatFraction = slow.missedFraction = 0;
        slow.appLimited = slow.gpuHeadroomOk = 1;
        for (int i = 0; i < 3; ++i)
            if (mixed && i == 0) {
                auto transition = slow;
                transition.distinctHz = 60.85;
                transition.measuredGroups = 122;
                native.tick(transition);
            } else {
                native.tick(slow);
            }
        check(native.governor.requestedMode() == 2, "2x trial for sustained native slowdown");
        for (int variant = 0; variant <= 12; ++variant) {
            Replay r = native;
            auto w = good(2);
            w.distinctHz = 102;
            w.measuredGroups = 102;
            w.p99GapMs = 12.2;
            w.p95RealAgeMs = 14;
            w.repeatFraction = w.missedFraction = 0;
            w.appLimited = w.workerDeadlinesOk = w.currentGpuBudgetOk = w.slotDeadlinesOk = w.qualityOk = 1;
            w.sourceLate = 0;
            r.tick(w); // discard settling
            for (int i = 0; i < 3 && r.governor.requestedMode() == 2; ++i) {
                auto v = w;
                if (i == 1) {
                    switch (variant) {
                    case 1:
                        v.workerDeadlinesOk = 0;
                        break;
                    case 2:
                        v.p99GapMs = 15;
                        break;
                    case 3:
                        v.p95RealAgeMs = Unknown;
                        break;
                    case 4:
                        v.currentGpuBudgetOk = -1;
                        break;
                    case 5:
                        v.distinctHz = 89;
                        break;
                    case 6:
                        v.interrupted = true;
                        break;
                    case 7:
                        v.sourceLate = 1;
                        break;
                    case 8:
                        v.missedFraction = .005;
                        break;
                    case 9:
                        v.qualityOk = 0;
                        break;
                    case 10:
                        v.repeatFraction = .01;
                        break;
                    case 11:
                        v.runtimeCadenceOk = 0;
                        break;
                    case 12:
                        v.measuredGroups = 75;
                        break;
                    }
                }
                r.tick(v);
            }
            check(r.governor.stableMode() == (variant == 0 ? 2 : 1), "strong bounded 2x gain or return to native");
        }
    }
    Window pressureSample(int hz, int nr, int mode, double ratio) {
        auto w = good(mode);
        w.nrEnabled = nr;
        w.refreshHz = hz;
        w.measuredGroups = static_cast<unsigned>(2 * hz * ratio / mode);
        w.distinctHz = hz * ratio;
        w.p99GapMs = (mode == 2 ? 1.48 : 1.04) * 1000. / hz;
        w.p95RealAgeMs = mode == 2 ? 14. : 55.;
        w.repeatFraction = w.missedFraction = 0;
        w.appLimited = w.workerDeadlinesOk = w.currentGpuBudgetOk = w.gpuHeadroomOk = 1;
        w.slotDeadlinesOk = w.qualityOk = 1;
        w.sourceLate = 0;
        return w;
    }

    void provisionalTwo() {
        Replay r;
        for (int i = 0; i < 25 && r.governor.stableMode() != 1; ++i)
            r.tick(good(r.governor.requestedMode()));
        auto slow = pressureSample(120, 0, 1, .435);
        slow.measuredGroups = 104;
        slow.p99GapMs = 19.36;
        slow.p95RealAgeMs = .36;
        slow.appCpuP75Ms = 19;
        for (int i = 0; i < 3; ++i)
            r.tick(slow);
        check(r.governor.requestedMode() == 2, "native pressure probes 2x first");
        auto two = pressureSample(120, 0, 2, .85);
        two.appCpuP75Ms = 19;
        two.p99GapMs = 16.7;
        two.p95RealAgeMs = 24;
        r.tick(two); // settling
        for (int i = 0; i < 7; ++i) {
            auto rejected = r;
            auto w = two;
            switch (i) {
            case 0:
                w.distinctHz = 110;
                w.measuredGroups = 110;
                break;
            case 1:
                w.p99GapMs = 12.2;
                break;
            case 2:
                w.gpuHeadroomOk = -1;
                break;
            case 3:
                w.appLimited = 0;
                break;
            case 4:
                w.p99GapMs = 17.2;
                break;
            case 5:
                w.workerDeadlinesOk = -1;
                break;
            case 6:
                w.sourceLate = 1;
                break;
            }
            rejected.tick(two);
            for (int j = 0; j < 2 && rejected.governor.requestedMode() == 2; ++j)
                rejected.tick(w);
            check(rejected.governor.requestedMode() == 1, "weak or inconsistent 2x never wins by default");
        }
        auto high = r;
        for (int i = 0; i < 2; ++i)
            check(r.tick(two).action == Action::Hold, "need all 2x windows");
        check(r.tick(two).action == Action::Probe && r.governor.requestedMode() == 3 && r.governor.stableMode() == 1,
              "2x may justify testing 3x without becoming a fallback");
        auto three = pressureSample(120, 0, 3, 1.);
        three.appCpuP75Ms = 19;
        three.appLimited = 0;
        auto pending = r;
        check(pending.tick(two).action == Action::Hold && pending.governor.requestedMode() == 3,
              "a final old-mode bin cannot grade the requested mode");
        auto stuck = pending;
        check(stuck.tick(two).action == Action::Revert && stuck.governor.stableMode() == 1,
              "old-mode delivery cannot keep a stale comparison alive");
        for (int i = 0; i < 3; ++i)
            check(pending.tick(three).action == Action::Hold, "settling starts with the first actual 3x bin");
        check(pending.tick(three).action == Action::Recommend, "delayed activation still qualifies on fresh evidence");

        auto near = two;
        near.measuredGroups = 108;
        near.distinctHz = 108;
        for (int i = 0; i < 3; ++i)
            high.tick(near);
        check(high.governor.requestedMode() == 3 && high.governor.stableMode() == 1, "exact 10% deficit");
        auto recovered = three;
        recovered.distinctHz = 119;
        recovered.measuredGroups = 79;
        for (int i = 0; i < 4; ++i)
            high.tick(recovered);
        check(high.governor.stableMode() == 3, "a clean recovery can fall just short of perfect refresh");

        auto retry = r;
        retry.tick(three);
        auto bad = three;
        bad.currentGpuBudgetOk = 0;
        check(retry.tick(bad).action == Action::Revert, "3x budget failure");
        for (int delay : {14, 15, 16}) {
            auto again = retry;
            for (int i = 0; i < 8; ++i) {
                auto bin = i < 4 ? slow : two;
                if ((i == 0 && delay < 16) || (i == 4 && delay == 14))
                    bin.durationSeconds = 1;
                again.tick(bin);
                if (i != 7)
                    check(again.governor.requestedMode() != 3, "no early admission during 3x cooldown");
            }
            check(again.governor.requestedMode() == (delay < 15 ? 1 : 3) && again.governor.stableMode() == 1,
                  "check retry eligibility on the handoff, after all three measured windows");
            if (delay == 14) {
                auto strict = two;
                strict.p99GapMs = 12.2;
                for (int i = 0; i < 8; ++i)
                    again.tick(i < 4 ? slow : strict);
                check(again.governor.stableMode() == 2, "3x cooldown alone must not penalize 2x");
            }
        }
        // The collector can settle in one second. The second retry has
        // thirty seconds of backoff. Do not schedule a whole extra trial
        // because a seven-second 2x comparison ended one second too soon.
        auto shortBins = retry;
        for (int i = 0; i < 8; ++i)
            shortBins.tick(i < 4 ? slow : two);
        check(shortBins.governor.requestedMode() == 3, "first retry at 16 seconds");
        shortBins.tick(three);
        shortBins.tick(bad);
        const double failedAt = shortBins.time;
        int blockedTrials = 0;
        for (int attempt = 0; attempt < 2; ++attempt) {
            for (int i = 0; i < 10 && shortBins.governor.requestedMode() == 1; ++i) {
                auto w = slow;
                if (attempt && !i)
                    w.durationSeconds = 1;
                shortBins.tick(w);
            }
            for (int i = 0; i < 4; ++i) {
                auto w = two;
                if (!i)
                    w.durationSeconds = 1;
                if (shortBins.tick(w).action == Action::Revert)
                    ++blockedTrials;
            }
        }
        check(blockedTrials == 1 && shortBins.time - failedAt >= 30 && shortBins.time - failedAt <= 32 &&
                  shortBins.governor.requestedMode() == 3,
              "short settling does not miss the second retry");

        // A succession of actual 3x failures lengthens its own cooldown.
        // A blocked 2x handoff must neither inherit it nor alternate forever.
        auto repeated = r;
        for (int delay : {15, 30, 60, 120, 240}) {
            repeated.tick(three);
            repeated.tick(bad);
            int blocked = 0;
            const double start = repeated.time;
            while (repeated.governor.requestedMode() != 3 && repeated.time - start < delay + 16) {
                const auto d = repeated.tick(repeated.governor.requestedMode() == 1 ? slow : two);
                if (d.action != Action::Revert)
                    continue;
                ++blocked;
                if (delay == 60 && blocked == 1) {
                    for (int spike : {1, 10}) {
                        auto shift = repeated;
                        for (int i = 0; i < 20 && shift.governor.requestedMode() == 1; ++i) {
                            auto w = slow;
                            if (i == spike) {
                                w.measuredGroups = 208;
                                w.distinctHz = 104;
                            }
                            shift.tick(w);
                        }
                        auto clean = two;
                        clean.p99GapMs = 12.2;
                        for (int i = 0; i < 4; ++i)
                            shift.tick(clean);
                        check(shift.governor.stableMode() == 2, "old pressure cannot veto a fresh clean 2x comparison");
                    }
                    auto lighter = repeated;
                    for (int i = 0; i < 9; ++i)
                        lighter.tick(slow);
                    auto less = slow;
                    less.distinctHz = 56;
                    less.measuredGroups = 112;
                    less.appCpuP75Ms = 17.6;
                    less.p99GapMs = 18.2;
                    lighter.tick(less);
                    lighter.tick(less);
                    check(lighter.governor.requestedMode() == 2, "fresh pressure survives a hold boundary");
                }
                auto changed = repeated;
                auto faster = slow;
                faster.measuredGroups = 112;
                faster.distinctHz = 56;
                faster.p99GapMs = 18.2;
                auto strict = two;
                strict.p99GapMs = 12.2;
                for (int i = 0; i < 8; ++i)
                    changed.tick(i < 4 ? faster : strict);
                check(changed.governor.stableMode() == 2, "changed native load must reopen strict 2x");
            }
            check(repeated.governor.requestedMode() == 3 && repeated.governor.stableMode() == 1 &&
                      repeated.time - start >= delay && repeated.time - start < delay + 16 && blocked <= delay / 30,
                  "bound identical retries while respecting the 3x cooldown");
        }
        r.tick(three);
        for (int i = 0; i < 2; ++i)
            check(r.tick(three).action == Action::Hold && r.governor.stableMode() == 1, "no early 3x commitment");
        for (int i = 0; i < 6; ++i) {
            auto failed = r;
            auto w = three;
            switch (i) {
            case 0:
                w.currentGpuBudgetOk = 0;
                break;
            case 1:
                w.p99GapMs = 16.5;
                break;
            case 2:
                w.interrupted = true;
                break;
            case 3:
                w.appCpuP75Ms = 3;
                break;
            case 4:
                w.missedFraction = .005;
                break;
            case 5:
                w.measuredGroups = 40;
                break;
            }
            check(failed.tick(w).action == Action::Revert && failed.governor.requestedMode() == 1,
                  "failed 3x returns to the last qualified mode");
        }
        check(r.tick(three).action == Action::Recommend && r.governor.stableMode() == 3,
              "3x earns promotion on its own clean full-rate delivery");
    }

    void preferFreshFrames() {
        for (int hz : {90, 96, 100, 120, 144}) {
            for (int nr : {0, 1}) {
                for (int variant = 0; variant <= 8; ++variant) {
                    const auto sample = [=](int mode, double ratio) { return pressureSample(hz, nr, mode, ratio); };
                    Replay r;
                    for (int i = 0; i < 28 && r.governor.stableMode() != 2; ++i)
                        r.tick(sample(r.governor.requestedMode(), 1));
                    check(r.governor.stableMode() == 2, "qualified 2x before real load increase");
                    const auto under = sample(2, variant == 1 ? .93 : .85);
                    for (int i = 0; i < 8 && r.governor.requestedMode() == 2; ++i)
                        r.tick(under);
                    check(r.governor.requestedMode() == 3, "allow measured 3x trial");
                    for (int i = 0; i < 4 && r.governor.requestedMode() == 3; ++i) {
                        auto trial = sample(3, 1.);
                        if (i == 2) {
                            switch (variant) {
                            case 2:
                                trial.interrupted = true;
                                break;
                            case 3:
                                trial.qualityOk = 0;
                                break;
                            case 4:
                                trial.currentGpuBudgetOk = 0;
                                break;
                            case 5:
                                trial.slotDeadlinesOk = 0;
                                break;
                            case 6:
                                trial.p95RealAgeMs = Unknown;
                                break;
                            case 7:
                                trial.workerDeadlinesOk = -1;
                                break;
                            case 8:
                                trial.p99GapMs = 1.6 * 1000. / hz;
                                break;
                            }
                        }
                        r.tick(trial);
                    }
                    check(r.governor.stableMode() == (variant == 0 ? 3 : 2),
                          "real FPS deficit beats age only after a sustained healthy delivery gain");
                }
            }
        }
    }

    void uncertainSourcePressure() {
        for (int hz : {90, 96, 100, 120, 144}) {
            for (int nr : {0, 1}) {
                const auto sample = [=](int mode, double ratio) { return pressureSample(hz, nr, mode, ratio); };
                Replay r;
                for (int i = 0; i < 28 && r.governor.stableMode() != 2; ++i)
                    r.tick(sample(r.governor.requestedMode(), 1));
                check(r.governor.stableMode() == 2, "qualified 2x before real load increase");
                const auto rising = [&](double first, double middle, double last, int expected) {
                    Replay test = r;
                    for (double rate : {first, middle, last})
                        test.tick(sample(2, rate));
                    check(test.governor.requestedMode() == 3, "allow trial to measure cost");
                    for (int i = 0; i < 4; ++i)
                        test.tick(sample(3, 1.));
                    check(test.governor.stableMode() == expected, "age matters if 2x is already recovering");
                };
                rising(.9375, .85, .85, 3);
                rising(.85, .85, .9375, 2);
                rising(.85, .9375, .85, 2);
                auto slow = sample(2, .62);
                slow.appCpuP75Ms = 2.52 * 1000. / hz;
                slow.measuredGroups = static_cast<unsigned>(.78 * hz);
                slow.p99GapMs = 3000. / hz;
                slow.sourceLate = slow.workerDeadlinesOk = -1;
                slow.slotDeadlinesOk = slow.qualityOk = 0;
                slow.repeatFraction = slow.missedFraction = .20;
                auto blocked = [&](auto alter) {
                    Replay test = r;
                    auto w = slow;
                    alter(w);
                    for (int i = 0; i < 7; ++i)
                        check(test.tick(w).mode != 3, "no 3x trial without corroborated 2x pressure");
                };
                blocked([](Window& w) { w.workerDeadlinesOk = 0; });
                blocked([](Window& w) { w.appCpuP75Ms = Unknown; });
                blocked([](Window& w) { w.appCpuP75Ms = 3050. / w.refreshHz; });
                blocked([](Window& w) { w.appCpuP75Ms = 1900. / w.refreshHz; });
                blocked([](Window& w) { w.sourceLate = 0; });
                blocked([](Window& w) { w.currentGpuBudgetOk = 0; });
                blocked([](Window& w) { w.gpuHeadroomOk = -1; });
                blocked([](Window& w) { w.p95RealAgeMs = Unknown; });
                blocked([](Window& w) { w.runtimeCadenceOk = 0; });
                // A loader can still submit fresh stereo pictures sporadically.
                // This workload produces only 18 real groups/s at 90 Hz.
                blocked([](Window& w) {
                    w.measuredGroups = static_cast<unsigned>(.40 * w.refreshHz);
                    w.distinctHz = .32 * w.refreshHz;
                    w.p99GapMs = 6000. / w.refreshHz;
                });
                blocked([](Window& w) { w.measuredGroups = 7; });
                blocked([](Window& w) { w.distinctHz = w.measuredGroups / w.durationSeconds; });
                blocked([](Window& w) { w.measuredGroups = static_cast<unsigned>(w.refreshHz); });
                check(r.tick(slow).mode == 2 && r.tick(slow).mode == 2, "short loss holds mode");
                auto mixing = r;
                check(mixing.tick(sample(2, .85)).mode == 2, "normal pressure starts a separate streak");
                for (int i = 0; i < 2; ++i)
                    check(mixing.tick(slow).mode == 2, "no admission with mixed attribution");
                check(mixing.tick(slow).action == Action::Probe, "three uninterrupted bins after changing attribution");
                auto pause = slow;
                pause.interrupted = true;
                check(r.tick(pause).mode == 2, "load clears 2x pressure");
                for (int i = 0; i < 2; ++i)
                    check(r.tick(slow).mode == 2, "no stale pressure across load");
                check(r.tick(slow).action == Action::Probe && r.governor.stableMode() == 2,
                      "three fresh slow bins admit a reversible 3x trial");
                auto ok = sample(3, 1.);
                r.tick(ok);
                auto bad = r;
                auto miss = ok;
                miss.slotDeadlinesOk = 0;
                check(bad.tick(miss).action == Action::Revert, "3x must actually meet deadlines");
                for (int i = 0; i < 3; ++i)
                    r.tick(ok);
                check(r.governor.stableMode() == 3, "clean 3x recovery confirmed with slower real handoff");
            }
        }
    }

    void reuseMeasuredTwo() {
        for (const int hz : {90, 96, 100, 120, 144}) {
            const double slot = 1000. / hz;
            const auto sample = [=](int mode) {
                auto w = pressureSample(hz, 0, mode, mode == 1 ? .435 : mode == 2 ? .85 : 1.);
                w.appCpuP75Ms = 2.28 * slot;
                if (mode == 1) {
                    w.p95RealAgeMs = .35;
                    w.p99GapMs = 2.33 * slot;
                }
                return w;
            };
            const auto native = [&](int cap) {
                Replay r;
                r.governor = Governor(cap);
                for (int i = 0; i < 30 && r.governor.stableMode() != 1; ++i) {
                    auto light = pressureSample(hz, 0, r.governor.requestedMode(), 1.);
                    light.p95RealAgeMs = 8;
                    r.tick(light);
                }
                check(r.governor.stableMode() == 1, "light load qualifies native");
                return r;
            };
            const auto admitTwo = [&](Replay r) {
                for (int i = 0; i < 3; ++i)
                    r.tick(sample(1));
                check(r.governor.requestedMode() == 2, "native pressure admits 2x first");
                auto settle = sample(2);
                settle.appLimited = 0;
                settle.gpuHeadroomOk = -1;
                r.tick(settle);
                return r;
            };
            const auto two = admitTwo(native(3));
            const auto advance = [&](Replay& r) {
                for (int i = 0; i < 2; ++i)
                    check(r.tick(sample(2)).action == Action::Hold, "no handoff before three 2x bins");
                const auto d = r.tick(sample(2));
                check(d.action == Action::Probe && d.mode == 3 && r.governor.stableMode() == 2,
                      "a proven 2x shortfall should begin 3x without six duplicate seconds");
            };
            auto r = two;
            advance(r);
            auto third = r;
            auto settle = sample(3);
            settle.qualityOk = 0;
            settle.workerDeadlinesOk = 0;
            for (int i = 0; i < 3; ++i) {
                const auto d = r.tick(i ? sample(3) : settle);
                check(d.action == Action::Hold && r.governor.stableMode() == 2,
                      "3x must settle and qualify separately");
            }
            check(r.tick(sample(3)).action == Action::Recommend && r.governor.stableMode() == 3,
                  "qualified 3x recovered target despite older real frames");
            for (int i = 0; i < 8; ++i) {
                auto pressure = sample(3);
                pressure.distinctHz = .85 * hz;
                check(r.tick(pressure).mode == 3, "remember 2x pressure after an immediate 3x probe");
            }

            auto veto = [&](auto alter) {
                auto test = two;
                for (int i = 0; i < 3; ++i) {
                    auto v = sample(2);
                    if (i == 1)
                        alter(v);
                    test.tick(v);
                }
                check(test.governor.requestedMode() == 2 && test.governor.stableMode() == 2,
                      "mixed trial evidence may qualify 2x only");
                for (int i = 0; i < 2; ++i)
                    check(test.tick(sample(2)).mode == 2, "rejected shortcut cannot leave pressure credit");
                check(test.tick(sample(2)).action == Action::Probe, "ordinary new 2x pressure still qualifies");
            };
            veto([](Window& w) { w.gpuHeadroomOk = -1; });
            veto([](Window& w) { w.appLimited = 0; });
            veto([](Window& w) { w.appCpuP75Ms = Unknown; });
            veto([&](Window& w) { w.appCpuP75Ms = 2 * slot; });
            veto([&](Window& w) { w.appCpuP75Ms = 3 * slot; });
            veto([&](Window& w) { w.distinctHz = .91 * hz; });
            auto capped = admitTwo(native(2));
            for (int i = 0; i < 3; ++i)
                capped.tick(sample(2));
            check(capped.governor.requestedMode() == 2, "no trial above cap");

            auto interrupted = third;
            auto loading = sample(3);
            loading.interrupted = true;
            check(interrupted.tick(loading).action == Action::Revert && interrupted.governor.stableMode() == 2,
                  "loading during a chained trial returns to qualified 2x");
            for (int i = 0; i < 7; ++i)
                check(interrupted.tick(sample(2)).mode == 2, "a failed 3x trial retains its retry delay");
            check(interrupted.tick(sample(2)).mode == 3, "3x retry allowed on new pressure after cooldown");
            auto gap = two;
            gap.tick(sample(2));
            gap.tick(sample(2));
            loading.mode = 2;
            check(gap.tick(loading).mode == 1, "loading before 2x settles discards partial evidence");
            auto poor = third;
            poor.tick(sample(3));
            for (int i = 0; i < 3; ++i) {
                auto weak = sample(3);
                weak.p99GapMs = 1.6 * slot;
                poor.tick(weak);
            }
            check(poor.governor.stableMode() == 2 && poor.governor.requestedMode() == 2,
                  "3x must beat 2x spacing, improving on native alone is insufficient");

            // A failed post-load native to 3x trial can leave 3x on cooldown
            // while a faster 2x trial finishes. Exercise both settling windows.
            auto backoff = native(3);
            for (int i = 0; i < 3; ++i) {
                auto heavy = sample(1);
                heavy.resumeProbe = 3;
                heavy.gpuHeadroomOk = 0;
                backoff.tick(heavy);
            }
            check(backoff.governor.requestedMode() == 3, "native GPU pressure admitted 3x");
            loading.mode = 3;
            check(backoff.tick(loading).mode == 1, "failed 3x trial rolls back to native");
            auto shortSettle = sample(1);
            shortSettle.durationSeconds = 1.;
            backoff.tick(shortSettle);
            for (int i = 0; i < 3; ++i)
                backoff.tick(sample(1));
            shortSettle.mode = 2;
            backoff.tick(shortSettle);
            for (int i = 0; i < 3; ++i)
                backoff.tick(sample(2));
            check(backoff.governor.requestedMode() == 2 && backoff.governor.stableMode() == 2,
                  "a valid partial win cannot bypass an active 3x cooldown");
        }
    }

    void transitionBoundaries() {
        const auto test = [](double first, double next, double hz, bool expect2) {
            Replay r;
            for (int i = 0; i < 25 && r.governor.stableMode() != 1; ++i)
                r.tick(good(r.governor.requestedMode()));
            auto slow = good(1);
            slow.p99GapMs = 19.35;
            slow.p95RealAgeMs = .35;
            slow.repeatFraction = slow.missedFraction = 0;
            slow.appLimited = slow.gpuHeadroomOk = 1;
            for (const double h : {first, next, next}) {
                slow.distinctHz = h;
                slow.measuredGroups = static_cast<unsigned>(2 * h);
                r.tick(slow);
            }
            auto fast = good(2);
            fast.distinctHz = hz;
            fast.measuredGroups = static_cast<unsigned>(hz);
            fast.p99GapMs = 10;
            fast.p95RealAgeMs = 14;
            fast.repeatFraction = fast.missedFraction = 0;
            fast.appLimited = fast.gpuHeadroomOk = fast.workerDeadlinesOk = fast.currentGpuBudgetOk = 1;
            fast.slotDeadlinesOk = fast.qualityOk = 1;
            fast.sourceLate = 0;
            for (int i = 0; i < 4 && r.governor.requestedMode() == 2; ++i)
                r.tick(fast);
            check(r.governor.stableMode() == (expect2 ? 2 : 1), "one mixed bin cannot determine native throughput");
            return r;
        };
        test(69, 52, 102, true);
        test(77.5, 52, 102, true);
        test(95, 52, 102, true);
        test(103, 52, 102, false);
        test(25, 62, 96, false);
        test(58, 58, 116, true);
        test(58, 58, 116.5, true);
    }
} // namespace

int main() {
    nrRetryAfterSourceStall();
    adaptiveEntryAndRetention();
    sustainedCpuDemand();
    reuseMeasuredTwo();
    provisionalTwo();
    preferFreshFrames();
    uncertainSourcePressure();
    transitionBoundaries();
    partialNativeBenefit(false);
    partialNativeBenefit(true);
    empiricalNativeTrial();
    switchBoundaries();
    nrFloorChangesDuringNativeTrial();
    loadingAndWrongMode();
    emergencyEvidence();
    replayOnlyLowerTrial();
    lowerTrialThroughput();
    overloadedAutoCeiling();
    applicationThrottle();
    settlingAndSourceAttribution();
    std::puts("PASS: Auto FG governor mode boundaries, startup, rollback and paired emergency trials");
}
