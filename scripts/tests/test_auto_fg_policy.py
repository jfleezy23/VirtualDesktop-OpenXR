import copy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from auto_fg_policy import AutoFgController, select_mode


WORKLOAD = {"game": "test game", "scene": "repeatable route", "nr_route": "compositor",
            "refresh_hz": 120, "output_size": [3000, 3000], "nr_input_size": [2700, 2700],
            "fg_backend": "NVIDIA", "fg_preset": "fast", "configuration_id": "test fixture A"}


def sample(mode, pair=1, **kwargs):
    return dict({"workload": WORKLOAD.copy(), "mode": mode, "pair_id": f"pair-{pair}", "run_id": f"run-{mode}-{pair}",
                 "steady_seconds": 15, "visible_stable": True, "runtime_hz": 120, "distinct_hz": 119,
                 "p99_gap_ms": 10, "p95_real_age_ms": 27, "repeat_fraction": 0.005, "missed_fraction": 0.005,
                 "gpu_headroom_ok": True, "current_gpu_budget_ok": True, "slot_deadlines_ok": True,
                 "quality_ok": True, "app_limited": True}, **kwargs)


def pair(mode, **kwargs):
    return [sample(mode, i, **kwargs) for i in (1, 2)]


def slow(mode):
    return pair(mode, distinct_hz=95, p99_gap_ms=25)


def decide(current, observations, **kwargs):
    return select_mode(dict({"current_mode": current, "workload": WORKLOAD, "observations": observations}, **kwargs))


class FixedCaptureSelectionTests(unittest.TestCase):
    def test_select_lowest_adequate_even_if_higher_nearly_perfect(self):
        observations = pair(1) + pair(2) + pair(3) + pair(4, distinct_hz=120)
        for rows in (observations, list(reversed(observations))):
            self.assertEqual(decide(4, rows)["recommended_mode"], 1)
        self.assertEqual(decide(3, slow(1) + pair(2) + pair(3))["recommended_mode"], 2)

    def test_paced_real_fps_and_one_run_cannot_claim_a_better_mode(self):
        trace = [{"mode": 3, "game_fps": 39.53, "workload": WORKLOAD, "distinct_hz": 117.48}]
        result = decide(3, trace)
        self.assertEqual((result["action"], result["recommended_mode"], result["modes"]["4"]), ("hold", 3, "unknown"))
        self.assertEqual(decide(3, [sample(3), sample(2)])["action"], "hold")

    def test_incomplete_mismatched_and_duplicate_evidence_abstains(self):
        for mutate in ("nr_route", "scene", "configuration_id", "refresh_hz", "output_size", "nr_input_size", "fg_preset"):
            lower = pair(2)
            lower[1]["workload"][mutate] = "different"
            self.assertEqual(decide(3, lower + pair(3))["action"], "hold", mutate)
        lower = pair(2)
        lower[1]["run_id"] = lower[0]["run_id"]
        self.assertEqual(decide(3, lower + pair(3))["modes"]["2"], "unknown")
        lower = pair(2)
        lower[1]["pair_id"] = lower[0]["pair_id"]
        self.assertEqual(decide(3, lower + pair(3))["modes"]["2"], "unknown")
        self.assertEqual(decide(3, pair(2) + pair(3), workload={})["action"], "hold")

    def test_load_clock_mismatch_nonfinite_delayed_or_mixed_data(self):
        for key, bad in (("visible_stable", False), ("runtime_hz", 90), ("steady_seconds", 1),
                         ("distinct_hz", float("inf")), ("p99_gap_ms", float("nan")), ("p95_real_age_ms", None),
                         ("slot_deadlines_ok", None), ("quality_ok", False)):
            lower = pair(2)
            lower[0][key] = bad
            self.assertEqual(decide(3, lower + pair(3))["recommended_mode"], 3, key)

    def test_probe_is_explicit_and_does_not_adopt_unobserved_mode(self):
        result = decide(3, pair(3))
        self.assertEqual((result["action"], result["recommended_mode"], result["probe_mode"]), ("probe", 3, 2))
        self.assertEqual(result["modes"]["2"], "unknown")

    def test_nr_off_can_be_compared_without_invented_nr_input(self):
        off = {**WORKLOAD, "nr_route": "off", "nr_input_size": None}
        rows = pair(2, workload=off) + pair(3, workload=off)
        self.assertEqual(decide(3, rows, workload=off)["recommended_mode"], 2)

    def test_normal_promotion_is_adjacent_attributable_and_paired(self):
        self.assertEqual(decide(1, slow(1) + pair(2))["recommended_mode"], 2)
        self.assertEqual(decide(1, slow(1) + pair(3))["recommended_mode"], 1)
        self.assertEqual(decide(1, slow(1) + pair(2), max_mode=1)["recommended_mode"], 1)
        low = slow(1)
        low[0]["app_limited"] = None
        self.assertEqual(decide(1, low + pair(2))["recommended_mode"], 1)
        alt = pair(2)
        alt[1]["pair_id"] = "different repeat"
        self.assertEqual(decide(1, slow(1) + alt)["recommended_mode"], 1)

    def test_emergency_needs_both_wins_no_age_regression_and_independent_safer_modes(self):
        rows = slow(1) + slow(2) + slow(3) + pair(4)
        self.assertEqual(decide(3, rows)["recommended_mode"], 4)
        self.assertEqual(decide(3, rows[2:])["recommended_mode"], 3)
        self.assertEqual(decide(3, rows, max_mode=3)["recommended_mode"], 3)
        for key, value in (("p95_real_age_ms", 36), ("slot_deadlines_ok", False), ("quality_ok", False),
                           ("current_gpu_budget_ok", False), ("p99_gap_ms", None), ("repeat_fraction", 0.2)):
            comparison = copy.deepcopy(rows)
            comparison[-1][key] = value
            self.assertEqual(decide(3, comparison)["recommended_mode"], 3, key)
        self.assertEqual(decide(3, slow(1) + slow(2) + pair(3, distinct_hz=95) + pair(4))["recommended_mode"], 3)
        # Pair two improves by 24 Hz, but pair one by 9 Hz against 15 Hz measured variation.
        rows[4]["distinct_hz"] = 110
        self.assertEqual(decide(3, rows)["recommended_mode"], 3)

    def test_one_slot_of_extra_real_age_requires_both_cadence_and_tail_improvement(self):
        self.assertEqual(decide(2, slow(2) + pair(3, p95_real_age_ms=35))["recommended_mode"], 3)
        self.assertEqual(decide(2, slow(2) + pair(3, p95_real_age_ms=36))["recommended_mode"], 2)
        self.assertEqual(decide(2, pair(2, distinct_hz=100) + pair(3, p95_real_age_ms=29))["recommended_mode"], 2)
        self.assertEqual(decide(3, pair(2, gpu_headroom_ok=False) + pair(3))["recommended_mode"], 2)


class ChronologicalGovernorTests(unittest.TestCase):
    def setUp(self):
        self.controller = AutoFgController()
        self.t = 0

    def tick(self, mode, seconds=2, **kwargs):
        self.t += seconds
        kwargs.setdefault("workload", {**WORKLOAD, "nr_route": "off", "nr_input_size": None})
        return self.controller.observe(self.t, sample(mode, steady_seconds=seconds, **kwargs))

    def test_explicit_start_obeys_cap_and_legacy_defaults(self):
        for cap in (1, 2, 3, 4):
            self.assertEqual(AutoFgController(max_mode=cap).current_mode, min(3, cap))
        for cap, seed in ((1, 2), (2, 3), (3, True), (3, 2.0), (3, "2"), (3, 0), (3, 1), (4, 4)):
            with self.subTest(cap=cap, seed=seed), self.assertRaises(ValueError):
                AutoFgController(max_mode=cap, initial_mode=seed)
        for hz in (90, 96, 100):
            for seed in (2, 3):
                controller = AutoFgController(initial_mode=seed)
                result = controller.observe(2, {"mode": 2, "workload": {"refresh_hz": hz, "nr_route": "off"},
                                                "visible_stable": False, "steady_seconds": 2})
                self.assertEqual((result["requested_mode"], result["recommended_mode"]), (seed, seed))

        # A first loading sample need not describe the settings at session creation.
        controller = AutoFgController(initial_mode=2)
        result = controller.observe(2, sample(2, visible_stable=False, steady_seconds=2))
        self.assertEqual(result["recommended_mode"], 2)

    def test_only_explicit_lower_gpu_limit_blocks_descent(self):
        self.controller = AutoFgController(initial_mode=2)
        for _ in range(8):
            self.assertEqual(self.tick(2, lower_gpu_limited=True)["requested_mode"], 2)
        for bad in (1, "true", None, False):
            self.assertEqual(self.tick(2, lower_gpu_limited=bad)["requested_mode"], 2)
        self.assertEqual(self.tick(2)["probe_mode"], 1)

    def test_replay_cpu_probe_requires_two_windows_and_ongoing_demand(self):
        off = dict(workload={**WORKLOAD, "refresh_hz": 90, "nr_route": "off", "nr_input_size": None},
                   runtime_hz=90, repeat_fraction=0, worker_deadlines_ok=True, source_late=False)
        stressed = dict(off, distinct_hz=75, p99_gap_ms=24, missed_fraction=.15, app_cpu_p75_ms=26,
                        measured_groups=75)
        for probe in (None, "3", 3.0, True, 1, 2, 4):
            with self.subTest(probe=probe):
                self.controller = AutoFgController(initial_mode=2)
                for _ in range(2):
                    self.assertEqual(self.tick(2, cpu_probe=probe, **stressed)["requested_mode"], 2)
        self.controller = AutoFgController(initial_mode=2)
        self.assertEqual(self.tick(2, cpu_probe=3, **stressed)["requested_mode"], 2)
        self.assertEqual(self.tick(2, cpu_probe=3, **stressed)["probe_mode"], 3)
        relief = dict(off, distinct_hz=90, p99_gap_ms=11.3, missed_fraction=0, app_cpu_p75_ms=3,
                      measured_groups=60, app_limited=False)
        self.assertEqual(self.tick(3, **relief)["requested_mode"], 3)
        self.assertEqual(self.tick(3, **relief)["requested_mode"], 2)

    def test_replay_native_cpu_probe_after_interruption_and_return_on_relief(self):
        mode = 3
        for _ in range(28):
            mode = self.tick(mode)["requested_mode"]
        self.assertEqual(mode, 1)
        self.assertEqual(self.tick(1, visible_stable=False)["requested_mode"], 1)
        for expected in (1, 1, 2):
            result = self.tick(1, runtime_hz=0, distinct_hz=82, p99_gap_ms=13.3, measured_groups=164,
                               p95_real_age_ms=2, app_cpu_p75_ms=11.5, repeat_fraction=0, missed_fraction=.32,
                               native_prime_fence=3, cpu_probe=2)
            self.assertEqual(result["requested_mode"], expected)
        light = dict(measured_groups=120, app_cpu_p75_ms=2, repeat_fraction=0, missed_fraction=0,
                     distinct_hz=120, p99_gap_ms=8.5, worker_deadlines_ok=True, source_late=False, app_limited=False)
        self.assertEqual(self.tick(2, **light)["requested_mode"], 2)  # Settling.
        self.assertEqual(self.tick(2, cpu_probe=True, **light)["requested_mode"], 2)
        relief = self.tick(2, cpu_probe=1, **light)
        self.assertEqual((relief["action"], relief["requested_mode"]), ("revert", 1))

    def test_nr_shortfall_is_explicit_and_requires_sustained_work_during_trial(self):
        nr, stressed = self.nr_floor_and_pressure()
        for invalid in (None, 1, "yes", False):
            self.assertEqual(self.tick(2, 1.05, nr_shortfall=invalid, **stressed)["requested_mode"], 2)
        for veto in (dict(current_gpu_budget_ok=False), dict(gpu_headroom_ok=None),
                     dict(worker_deadlines_ok=False), dict(runtime_hz=72), dict(measured_groups=6),
                     dict(app_cpu_p75_ms=2), dict(p95_real_age_ms=None)):
            self.assertEqual(self.short_sample(**dict(stressed, **veto))["requested_mode"], 2)
        self.assertEqual(self.tick(2, 1.05, nr_shortfall=True, **stressed)["probe_mode"], 3)
        self.tick(3, **nr)
        self.assertEqual(self.tick(3, app_cpu_p75_ms=3, **nr)["action"], "revert")
        self.assertEqual(self.short_sample(**stressed)["requested_mode"], 2)
        for _ in range(8):
            self.tick(2, **nr)
        self.assertEqual(self.tick(2, 1.05, nr_shortfall=True, **stressed)["probe_mode"], 3)
        for _ in range(4):
            d = self.tick(3, app_cpu_p75_ms=28, nr_sustained=True, **dict(nr, p95_real_age_ms=72))
        self.assertEqual(d["recommended_mode"], 3)

    def nr_floor_and_pressure(self):
        nr = dict(workload={**WORKLOAD, "refresh_hz": 90}, runtime_hz=90, distinct_hz=89.95,
                  p99_gap_ms=11.3, worker_deadlines_ok=True, app_limited=False,
                  repeat_fraction=0, missed_fraction=0)
        mode = 3
        for _ in range(20):
            mode = self.tick(mode, **nr)["requested_mode"]
        self.assertEqual(mode, 2)
        slow = dict(nr, distinct_hz=62, p99_gap_ms=22.5, app_limited=True, measured_groups=36,
                    slot_deadlines_ok=None, quality_ok=None, worker_deadlines_ok=None,
                    app_cpu_p75_ms=28, repeat_fraction=.1, missed_fraction=.1)
        return nr, slow

    def short_sample(self, offset=1.05, **kwargs):
        # Supplemental samples may overlap a regular bin. Only an accepted
        # early probe actually consumes that bin.
        return self.controller.observe(self.t + offset, sample(2, steady_seconds=1.05, nr_shortfall=True, **kwargs))

    def test_gapped_short_sample_cannot_promote(self):
        _, slow = self.nr_floor_and_pressure()
        self.assertEqual(self.short_sample(10, **slow)["requested_mode"], 2)

    def test_ordinary_interval_may_surround_or_overlap_short_sample(self):
        for offset in (.25, 1.65):
            self.setUp()
            _, slow = self.nr_floor_and_pressure()
            self.assertEqual(self.short_sample(offset, **slow)["probe_mode"], 3)

    def test_rejected_short_sample_does_not_consume_a_trial_bin(self):
        nr, slow = self.begin_short_nr_probe()
        for _ in range(2):
            self.tick(3, nr_sustained=True, app_cpu_p75_ms=28, **nr)
        self.assertEqual(self.short_sample(**slow)["requested_mode"], 3)
        self.assertEqual(self.tick(3, nr_sustained=True, app_cpu_p75_ms=28, **nr)["action"], "recommend")

    def begin_short_nr_probe(self):
        nr, slow = self.nr_floor_and_pressure()
        self.assertEqual(self.tick(2, 1.05, nr_shortfall=True, **slow)["probe_mode"], 3)
        self.tick(3, **nr)
        return nr, slow

    def test_visible_pause_cancels_pre_pause_fast_descent_evidence(self):
        nr, slow = self.begin_short_nr_probe()
        interrupted = self.tick(3, 2.68, unchanged_visible_pause=True, visible_stable=False, **nr)
        self.assertEqual((interrupted["action"], interrupted["requested_mode"]), ("revert", 2))
        for _ in range(8):
            # Respect the retry timer without requalifying 2x.
            self.tick(2, **dict(nr, distinct_hz=86.0))
        self.assertEqual(self.tick(2, 1.05, nr_shortfall=True, **slow)["probe_mode"], 3)
        for _ in range(4):
            d = self.tick(3, nr_sustained=True, app_cpu_p75_ms=28, **dict(nr, p95_real_age_ms=72))
        self.assertEqual(d["recommended_mode"], 3)
        for i in range(5):
            d = self.tick(3, app_cpu_p75_ms=3, nr_room_for_two=True, **nr)
            self.assertEqual(d["requested_mode"], 3 if i < 4 else 2)

    def test_previous_nr_floor_expires_before_light_play(self):
        nr, _ = self.begin_short_nr_probe()
        for _ in range(46):
            self.tick(3, nr_sustained=True, app_cpu_p75_ms=28, **dict(nr, p95_real_age_ms=72))
        for _ in range(2):
            self.assertEqual(self.tick(3, app_cpu_p75_ms=3, nr_room_for_two=True, **nr)["requested_mode"], 3)

    def test_early_descent_cannot_qualify_with_unknown_worker_or_gpu(self):
        for missing in ("worker_deadlines_ok", "current_gpu_budget_ok"):
            self.setUp()
            nr, _ = self.begin_short_nr_probe()
            for _ in range(3):
                self.tick(3, nr_sustained=True, app_cpu_p75_ms=28, **dict(nr, p95_real_age_ms=72))
            for _ in range(2):
                d = self.tick(3, app_cpu_p75_ms=3, nr_room_for_two=True, **nr)
            self.assertEqual(d["probe_mode"], 2)
            self.tick(2, **nr)
            result = self.tick(2, **{**nr, missing: None})
            self.assertEqual((result["action"], result["requested_mode"]), ("revert", 3))

    def test_ended_spike_does_not_block_ordinary_nr_promotion(self):
        nr, slow = self.begin_short_nr_probe()
        self.assertEqual(self.tick(3, app_cpu_p75_ms=3, **nr)["action"], "revert")
        self.tick(2, **nr)  # Normal settling interval.
        self.assertEqual(self.short_sample(**slow)["requested_mode"], 2)
        for expected in (2, 2, 3):
            d = self.tick(2, **dict(slow, measured_groups=70, slot_deadlines_ok=False))
            self.assertEqual(d["requested_mode"], expected)

    def test_attributed_worker_failure_disqualifies_early_probe(self):
        nr, _ = self.begin_short_nr_probe()
        for _ in range(3):
            d = self.tick(3, nr_sustained=True, app_cpu_p75_ms=28, **dict(
                nr, worker_deadlines_ok=False, p95_real_age_ms=30, p99_gap_ms=13, missed_fraction=4 / 180))
            if d["action"] == "revert":
                break
        self.assertEqual(d["action"], "revert")

    def test_single_repeat_requires_the_normal_real_age_check(self):
        for age in (30, 72):
            self.setUp()
            nr, _ = self.begin_short_nr_probe()
            for i in range(3):
                lost = 1 / 180 if i == 1 else 0
                d = self.tick(3, nr_sustained=True, app_cpu_p75_ms=28, **dict(
                    nr, p95_real_age_ms=age, repeat_fraction=lost, missed_fraction=lost, distinct_hz=89.95 - lost * 90))
            self.assertEqual(d["action"], "recommend" if age == 30 else "revert")

    def test_early_nr_descent_needs_two_clean_intervals_and_cannot_shorten_startup(self):
        nr = dict(workload={**WORKLOAD, "refresh_hz": 90}, runtime_hz=90, distinct_hz=89.95,
                  p99_gap_ms=11.3, worker_deadlines_ok=True, app_limited=False, repeat_fraction=0,
                  missed_fraction=0, app_cpu_p75_ms=3, nr_room_for_two=True)
        for _ in range(3):
            self.assertEqual(self.tick(3, **nr)["requested_mode"], 3)
        for weak in (False, 1, "yes", None):
            self.setUp()
            clean, _ = self.begin_short_nr_probe()
            for _ in range(3):
                d = self.tick(3, nr_sustained=True, app_cpu_p75_ms=28, **dict(clean, p95_real_age_ms=72))
            self.assertEqual(d["action"], "recommend")
            for i in range(5):
                d = self.tick(3, **dict(nr, nr_room_for_two=True if i % 2 == 0 else weak))
                self.assertEqual(d["requested_mode"], 2 if i == 4 else 3)

    def test_resume_probe_is_explicit_and_still_needs_fresh_gameplay(self):
        requested = 3
        for _ in range(35):
            requested = self.tick(requested)["requested_mode"]
        self.assertEqual(requested, 1)
        slow = dict(runtime_hz=0, distinct_hz=42, p99_gap_ms=24, repeat_fraction=0.,
                    measured_groups=84, gpu_headroom_ok=False, app_limited=True, native_prime_fence=3)
        for invalid in (None, True, 1, 4, "3"):
            self.assertEqual(self.tick(1, resume_probe=invalid, **slow)["requested_mode"], 1)
        for expected in (1, 1, 3):
            self.assertEqual(self.tick(1, resume_probe=3, **slow)["requested_mode"], expected)

    def test_nr_workload_floor_keeps_legacy_capture_route_and_explicit_setting_distinct(self):
        for route, fields, expected in (
            ("compositor", {}, 2), ("pre_dlss", {}, 2), ("off", {}, 1),
            ("unrecorded", {}, 2), ("off", {"nr_enabled": True}, 2),
        ):
            with self.subTest(route=route, fields=fields):
                self.setUp()
                requested = 3
                for _ in range(50):
                    result = self.tick(requested, workload={**WORKLOAD, "nr_route": route}, **fields)
                    requested = result["requested_mode"]
                    self.assertGreaterEqual(requested, expected)
                self.assertEqual(self.controller.current_mode, expected)

    def test_nr_toggle_without_scene_change_uses_the_current_legal_mode(self):
        requested = 3
        for _ in range(35):
            requested = self.tick(requested, workload=WORKLOAD)["requested_mode"]
        self.assertEqual(requested, 2)
        self.assertEqual(self.tick(2)["requested_mode"], 2)
        for _ in range(20):
            requested = self.tick(requested)["requested_mode"]
        self.assertEqual(requested, 1)
        self.assertEqual(self.tick(1, workload=WORKLOAD)["requested_mode"], 2)
        self.assertEqual(self.tick(2, workload={**WORKLOAD, "nr_route": "unrecorded"})["requested_mode"], 3)
        self.assertEqual(self.tick(2, workload={**WORKLOAD, "scene": "new scene", "nr_route": "off"})["requested_mode"], 3)

    def test_loading_and_partial_counter_windows_hold_bootstrap(self):
        for _ in range(12):
            self.assertEqual(self.tick(3, visible_stable=False, distinct_hz=30)["action"], "hold")
        for _ in range(10):
            self.assertEqual(self.tick(3, p99_gap_ms=None)["requested_mode"], 3)
        self.assertEqual(self.controller.current_mode, 3)

    def test_legacy_interruption_without_nr_does_not_change_native_selection(self):
        requested = 3
        for _ in range(30):
            requested = self.tick(requested, epoch=8)["requested_mode"]
        self.assertEqual(requested, 1)
        for workload in ({}, {"nr_route": "unknown"}):
            result = self.tick(1, epoch=8, visible_stable=False, workload=workload)
            self.assertEqual((result["action"], result["requested_mode"]), ("hold", 1))
        self.assertEqual(self.tick(1, visible_stable=False, workload={})["requested_mode"], 1)
        self.assertEqual(self.tick(1, epoch=8)["requested_mode"], 1)
        self.assertEqual(self.tick(1, epoch=8, workload={})["requested_mode"], 2)

    def test_unknown_refresh_at_nr_toggle_preserves_last_known_clock(self):
        requested = 3
        for _ in range(30):
            requested = self.tick(requested, epoch=7)["requested_mode"]
        self.assertEqual(requested, 1)
        self.assertEqual(self.tick(1, epoch=7, nr_enabled=True, workload={})["requested_mode"], 2)
        self.assertEqual(self.tick(2, epoch=7, nr_enabled=True,
                                   workload={**WORKLOAD, "refresh_hz": 90})["requested_mode"], 3)

    def test_explicit_epoch_and_inferred_scene_cannot_collide_on_legacy_gaps(self):
        for baseline, boundary in (
            ({"epoch": 2}, {"workload": {**WORKLOAD, "scene": "new room", "nr_route": "unrecorded"}}),
            ({}, {"epoch": 1, "workload": {}}),
        ):
            with self.subTest(baseline=baseline, boundary=boundary):
                self.setUp()
                requested = 3
                for _ in range(30):
                    requested = self.tick(requested, **baseline)["requested_mode"]
                self.assertEqual(requested, 1)
                self.assertEqual(self.tick(1, visible_stable=False, **boundary)["requested_mode"], 3)

    def test_partial_scene_change_breaks_nr_retention_even_with_unknown_route(self):
        for changed in ({"scene": "new room"}, {"output_size": [2000, 1500]}, {"configuration_id": "new preset"}):
            with self.subTest(changed=changed):
                self.setUp()
                requested = 3
                for _ in range(30):
                    requested = self.tick(requested, epoch=12)["requested_mode"]
                self.assertEqual(requested, 1)
                same = self.tick(1, visible_stable=False, workload={"scene": WORKLOAD["scene"], "nr_route": "unknown"})
                self.assertEqual(same["requested_mode"], 1)
                row = self.tick(1, epoch=12, visible_stable=False, workload={**changed, "nr_route": "unknown"})
                self.assertEqual(row["requested_mode"], 3)

    def test_lower_budget_resets_only_the_elective_descent_streak(self):
        for cpu in [12] * 4 + [19] * 7 + [12] * 4:
            self.assertEqual(self.tick(3, app_cpu_p75_ms=cpu)["action"], "hold")
        self.assertEqual(self.tick(3, app_cpu_p75_ms=12)["requested_mode"], 2)

    def test_real_downshift_from_3_to_2_to_native_without_gpu_readback(self):
        actions = []
        requested = 3
        for _ in range(30):
            result = self.tick(requested, gpu_headroom_ok=None, quality_ok=None, slot_deadlines_ok=None)
            requested = result["requested_mode"]
            if result["action"] != "hold":
                actions.append((result["action"], result["recommended_mode"], requested))
        self.assertEqual(actions, [("probe", 3, 2), ("recommend", 2, 2), ("probe", 2, 1), ("recommend", 1, 1)])

    def test_lower_trial_needs_actual_good_delivery_even_if_next_gpu_budget_is_tight(self):
        for _ in range(5):
            self.tick(3)
        for _ in range(4):
            result = self.tick(2, gpu_headroom_ok=False)
        self.assertEqual((result["action"], result["recommended_mode"]), ("recommend", 2))

    def test_lower_trial_cannot_certify_a_mode_with_unknown_real_handoff_age(self):
        for _ in range(5):
            self.tick(3)
        for _ in range(4):
            result = self.tick(2, p95_real_age_ms=None)
        self.assertEqual((result["action"], result["recommended_mode"]), ("revert", 3))
        self.assertEqual(decide(3, pair(2) + pair(3, p95_real_age_ms=None))["recommended_mode"], 3)

    def test_promotion_can_spend_at_most_one_slot_for_gains_in_both_metrics(self):
        for candidate_age, baseline_tail, expected in ((35, 27, 2), (36, 27, 1), (35, 10, 1)):
            self.controller = AutoFgController(max_mode=2)
            self.t, requested = 0, 2
            for _ in range(10):
                result = self.tick(requested)
                requested = result["requested_mode"]
            self.assertEqual(self.controller.current_mode, 1)
            for _ in range(9):
                metrics = {"distinct_hz": 95, "p99_gap_ms": baseline_tail} if requested == 1 else {"p95_real_age_ms": candidate_age}
                result = self.tick(requested, **metrics)
                requested = result["requested_mode"]
            self.assertEqual(self.controller.current_mode, expected)

    def test_same_rate_epoch_retains_qualified_mode_and_new_rate_reseeds(self):
        requested = 3
        for _ in range(24):
            result = self.tick(requested, epoch=1)
            requested = result["requested_mode"]
        self.assertEqual(self.controller.current_mode, 1)
        self.assertEqual(self.tick(1, epoch=1, visible_stable=False)["requested_mode"], 1)
        self.assertEqual(self.tick(1, epoch=2, visible_stable=False)["requested_mode"], 1)
        off = {**WORKLOAD, "nr_route": "off", "nr_input_size": None, "refresh_hz": 96}
        self.assertEqual(self.tick(1, epoch=2, workload=off, visible_stable=False)["requested_mode"], 2)
        self.assertEqual(self.tick(2, epoch=2, visible_stable=False)["requested_mode"], 3)

    def test_replay_prior_fence_and_continuous_visible_prime_gap(self):
        requested = 3
        for _ in range(24):
            requested = self.tick(requested, epoch=1)["requested_mode"]
        self.assertEqual((self.controller.current_mode, requested), (1, 1))
        slow = dict(epoch=1, distinct_hz=95, p99_gap_ms=24, repeat_fraction=0.,
                    gpu_headroom_ok=None, app_limited=False, native_trial_witness=True)
        for _ in range(4):
            result = self.tick(1, native_prime_fence=2, **slow)
            self.assertEqual(result["requested_mode"], 1)
        self.assertEqual(self.tick(1, native_prime_fence=3, **slow)["requested_mode"], 2)
        setback = self.tick(2, epoch=2, unchanged_visible_pause=True, visible_stable=False)
        self.assertEqual((setback["action"], setback["requested_mode"]), ("revert", 1))

    def test_fixed_archive_and_invalid_epochs_never_confirm_a_trial(self):
        for _ in range(25):
            result = self.tick(3)
            self.assertEqual(result["recommended_mode"], 3)
        self.setUp()
        for _ in range(5):
            result = self.tick(3)
        self.assertEqual(result["probe_mode"], 2)
        self.assertEqual(self.tick(2, visible_stable=False)["action"], "revert")
        self.setUp()
        for _ in range(5):
            self.tick(3, epoch=1)
        self.assertEqual(self.tick(2, epoch=2)["action"], "revert")

    def test_worse_trial_reverts_and_backs_off(self):
        for _ in range(5):
            self.tick(3)
        self.tick(2)  # transition window
        result = self.tick(2, distinct_hz=90, p99_gap_ms=28)
        self.assertEqual((result["action"], result["requested_mode"]), ("revert", 3))
        for _ in range(7):
            self.assertEqual(self.tick(3)["requested_mode"], 3)

    def test_auto_ceiling_excludes_even_temporary_four(self):
        requested = 3
        for _ in range(70):
            result = self.tick(requested, distinct_hz=90, p99_gap_ms=30, app_work_floor_ms=22)
            requested = result["requested_mode"]
            self.assertLessEqual(requested, 3)
            self.assertLessEqual(result["recommended_mode"], 3)

    def test_emergency_needs_repeated_new_actual_trial_measurements(self):
        self.controller = AutoFgController(max_mode=4)  # Explicit historical replay.
        actions = []
        requested = 3
        for _ in range(35):
            metrics = {"distinct_hz": 90, "p99_gap_ms": 30, "app_work_floor_ms": 22} if requested == 3 else {}
            result = self.tick(requested, **metrics)
            requested = result["requested_mode"]
            if result["action"] != "hold":
                actions.append((result["action"], requested))
            if result["recommended_mode"] == 4:
                break
        self.assertEqual(actions, [("probe", 4), ("revert", 3), ("probe", 4), ("recommend", 4)])

    def test_no_emergency_from_paced_fps_or_absent_capacity(self):
        for kwargs in ({"app_limited": None}, {"p95_real_age_ms": None}, {"slot_deadlines_ok": None},
                       {"gpu_headroom_ok": False}, {"runtime_hz": 90}):
            self.setUp()
            self.controller = AutoFgController(max_mode=4)
            metrics = {"distinct_hz": 90, "p99_gap_ms": 30, "app_work_floor_ms": 22, **kwargs}
            for _ in range(20):
                result = self.tick(3, **metrics)
                self.assertNotEqual(result["requested_mode"], 4, kwargs)

    def test_sustained_synthesis_overload_can_be_relieved_by_a_lower_mode(self):
        for _ in range(5):
            result = self.tick(3, distinct_hz=80, worker_deadlines_ok=False, slot_deadlines_ok=False,
                               app_limited=False, app_cpu_p75_ms=19)
        self.assertEqual((result["action"], result["requested_mode"]), ("probe", 2))
        for _ in range(4):
            result = self.tick(2)
        self.assertEqual((result["action"], result["recommended_mode"]), ("recommend", 2))

    def test_actual_lower_trial_can_prove_a_base_supply_shortfall(self):
        for groups, next_trial in ((69, 4), (112, 2), (None, 2), (-1, 2), (True, 2), (2**32 + 69, 2)):
            self.setUp()
            self.controller = AutoFgController(max_mode=4)
            pressure = dict(distinct_hz=103, app_cpu_p75_ms=28, measured_groups=69)
            for _ in range(8):
                result = self.tick(3, **pressure)
            self.assertEqual(result["requested_mode"], 2)
            for _ in range(2):
                result = self.tick(2, distinct_hz=42, measured_groups=groups, app_cpu_p75_ms=28,
                                   repeat_fraction=.39, missed_fraction=.39, quality_ok=False, slot_deadlines_ok=False)
            self.assertEqual(result["action"], "revert")
            for _ in range(20):
                result = self.tick(3, **pressure)
                if result["action"] == "probe":
                    break
            self.assertEqual(result["requested_mode"], next_trial, groups)
            self.assertEqual(result["recommended_mode"], 3)

    def test_boundary_65fps_at_72hz_backs_off_until_workload_really_improves(self):
        self.controller = AutoFgController(max_mode=2)
        requested, probe_times = 2, []
        workload = {**WORKLOAD, "refresh_hz": 72, "nr_route": "off", "nr_input_size": None}
        for _ in range(100):
            result = self.tick(requested, workload=workload, runtime_hz=72, distinct_hz=65 if requested == 1 else 72)
            requested = result["requested_mode"]
            self.assertEqual(result["recommended_mode"], 2)
            if result["action"] == "probe":
                probe_times.append(self.t)
        self.assertGreaterEqual(len(probe_times), 3)
        intervals = [b - a for a, b in zip(probe_times, probe_times[1:])]
        self.assertTrue(all(a < b for a, b in zip(intervals, intervals[1:])))
        for _ in range(150):
            result = self.tick(requested, workload=workload, runtime_hz=72, distinct_hz=72)
            requested = result["requested_mode"]
            if self.controller.current_mode == 1:
                break
        self.assertEqual(self.controller.current_mode, 1)

    def test_without_application_floor_a_measured_lower_failure_can_unlock_emergency(self):
        self.controller = AutoFgController(max_mode=4)
        requested, events = 3, []
        for _ in range(52):
            metrics = {"distinct_hz": 90, "p99_gap_ms": 30} if requested < 4 else {}
            result = self.tick(requested, **metrics)
            requested = result["requested_mode"]
            if result["action"] != "hold":
                events.append((result["action"], requested))
            if self.controller.current_mode == 4:
                break
        self.assertEqual(events, [("probe", 2), ("revert", 3), ("probe", 4), ("revert", 3), ("probe", 4), ("recommend", 4)])
        result = self.tick(4, slot_deadlines_ok=False)
        self.assertEqual((result["action"], result["requested_mode"]), ("revert", 3))


if __name__ == "__main__":
    unittest.main()
