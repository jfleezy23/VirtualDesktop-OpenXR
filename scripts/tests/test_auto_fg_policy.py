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

    def test_only_a_real_epoch_change_reboots_an_established_lower_mode(self):
        requested = 3
        for _ in range(24):
            result = self.tick(requested, epoch=1)
            requested = result["requested_mode"]
        self.assertEqual(self.controller.current_mode, 1)
        self.assertEqual(self.tick(1, epoch=1, visible_stable=False)["requested_mode"], 1)
        self.assertEqual(self.tick(1, epoch=2, visible_stable=False)["requested_mode"], 3)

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

    def test_emergency_needs_repeated_new_actual_trial_measurements(self):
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
