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
        Replay r;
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
} // namespace

int main() {
    empiricalNativeTrial();
    switchBoundaries();
    nrFloorChangesDuringNativeTrial();
    loadingAndWrongMode();
    emergencyEvidence();
    replayOnlyLowerTrial();
    lowerTrialThroughput();
    applicationThrottle();
    settlingAndSourceAttribution();
    std::puts("PASS: Auto FG governor mode boundaries, startup, rollback and paired emergency trials");
}
