"""Archive ingestion, fixed-run identity and honest missing-data handling."""
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest

SCRIPTS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
spec = importlib.util.spec_from_file_location("replay_auto_fg", SCRIPTS / "replay-auto-fg.py")
replay = importlib.util.module_from_spec(spec)
spec.loader.exec_module(replay)


def snapshot(second):
    return {"utc_ns": (1000 + second) * 1_000_000_000,
            "session": {"process_id": 5, "session_id": 7, "creation_filetime": 9,
                        "lifecycle": 1, "configured_fg_mode": 3, "refresh_millihz": 90000},
            "producer": {"accepted_base_frames": second * 30, "successfully_processed_nr_pairs": 0,
                         "early_preparations": 0, "early_consumptions": 0, "fg_context_initialized": 1,
                         "latest_nr_enabled": 1, "effective_fg_mode": 3},
            "presenter": {"successful_pc_handoffs": second * 90, "distinct_image_handoffs": second * 89,
                          "repeated_image_handoffs": second, "successful_synthetic_handoffs": second * 60,
                          "distinct_identity_available": 1}}


class ArchiveTests(unittest.TestCase):
    def reduce(self, rows, **fields):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            (directory / "polls").write_text("\n".join(json.dumps(x) for x in rows))
            return list(replay.live_windows({"live": "polls", "mode": 3, **fields}, directory))

    def test_real_distinct_and_total_are_separate_and_intervals_do_not_overlap(self):
        first, second = self.reduce([snapshot(i) for i in range(8)])
        self.assertEqual((first["start_s"], first["end_s"], second["start_s"], second["end_s"]), (0, 5, 5, 7))
        self.assertEqual(first["counts"]["base"], 150)
        self.assertEqual(second["counts"]["base"], 60)
        self.assertEqual(first["real_hz"], 30)
        self.assertEqual(first["distinct_hz"], 89)
        self.assertEqual(first["handoff_hz"], 90)
        for key in ("runtime_hz", "visible_stable", "p99_gap_ms", "missed_fraction", "slot_deadlines_ok"):
            self.assertNotIn(key, first)

    def test_unclassified_handoff_or_counter_reset_between_good_endpoints(self):
        for field, value in (("distinct_identity_available", 0), ("repeated_image_handoffs", 0)):
            rows = [snapshot(i) for i in range(6)]
            rows[3]["presenter"][field] = value
            window, = self.reduce(rows)
            self.assertNotIn("distinct_hz", window)
            self.assertNotIn("repeat_fraction", window)
            self.assertEqual(window["real_hz"], 30)

    def test_reject_session_restart_out_of_order_record_or_wrong_actual_mode(self):
        for dataset in ([snapshot(1), snapshot(1)], [snapshot(2), snapshot(1)]):
            with self.assertRaises(ValueError):
                self.reduce(dataset)
        rows = [snapshot(i) for i in range(6)]
        rows[2]["session"]["creation_filetime"] += 1
        with self.assertRaises(ValueError):
            self.reduce(rows)
        rows[2] = snapshot(2)
        rows[3]["session"]["configured_fg_mode"] = 4
        with self.assertRaises(ValueError):
            self.reduce(rows)

    def test_partial_visibility_route_changes_and_sampling_gaps(self):
        rows = [snapshot(i) for i in range(6)]
        evidence = {"from_utc": "1970-01-01T00:16:40Z", "through_utc": "1970-01-01T00:16:44Z",
                    "visible_stable": True, "workload": {"nr_route": "pre_dlss"}}
        window, = self.reduce(rows, evidence=[evidence])
        self.assertNotIn("visible_stable", window)
        self.assertNotIn("nr_route", window["workload"])
        evidence["through_utc"] = "1970-01-01T00:16:45Z"
        window, = self.reduce(rows, evidence=[evidence])
        self.assertIs(window["visible_stable"], True)
        rows[2]["producer"]["latest_nr_enabled"] = 0
        window, = self.reduce(rows, evidence=[evidence])
        self.assertIs(window["visible_stable"], False)
        self.assertNotIn("distinct_hz", window)
        window, = self.reduce([snapshot(0), snapshot(5)], evidence=[evidence])
        self.assertEqual(window["phase"], "sampling_gap")

    def test_recorded_start_is_independent_of_fixed_mode_and_legacy_archive_default(self):
        capture = {"run_id": "legacy", "mode": 3, "workload": {"nr_route": "off", "refresh_hz": 90},
                   "windows": [{"start_s": 0, "end_s": 2, "visible_stable": False}]}
        seeded = {**capture, "run_id": "seeded", "initial_mode": 2}
        legacy, current = replay.replay({"max_mode": 3, "captures": [capture, seeded]}, Path("."))["sessions"]
        self.assertEqual((legacy["initial_mode"], legacy["last_recommendation"]["requested_mode"]), (3, 3))
        self.assertEqual((current["initial_mode"], current["last_recommendation"]["requested_mode"]), (2, 2))
        self.assertEqual(current["observed_mode"], 3)
        with self.assertRaises(ValueError):
            replay.replay({"max_mode": 1, "captures": [seeded]}, Path("."))
        with self.assertRaises(ValueError):
            replay.replay({"captures": [{**seeded, "initial_mode": None}]}, Path("."))
        with self.assertRaises(ValueError):
            replay.observed_window(seeded, {**seeded["windows"][0], "initial_mode": 3})

    def test_fixed_mode_cannot_supply_evidence_for_shadow_trial(self):
        workload = {"game": "fixture", "scene": "one", "refresh_hz": 90, "output_size": [64, 64],
                    "nr_input_size": [64, 64], "nr_route": "compositor", "fg_backend": "fixture",
                    "fg_preset": "normal", "configuration_id": "one"}
        measurements = {"visible_stable": True, "runtime_hz": 90, "p99_gap_ms": 12, "distinct_hz": 90,
                        "repeat_fraction": 0, "missed_fraction": 0}
        windows = [{"start_s": i, "end_s": i + 5, **measurements} for i in range(0, 35, 5)]
        capture = {"run_id": "fixed-three", "mode": 3, "workload": workload, "windows": windows}
        session, = replay.replay({"captures": [capture]}, Path("."))["sessions"]
        self.assertEqual(session["actions"]["probe"], 1)
        self.assertEqual(session["actions"]["revert"], 1)
        self.assertNotIn("recommend", session["actions"])
        self.assertEqual(session["last_recommendation"]["recommended_mode"], 3)

    def test_recorded_gaps_interrupt_and_adjacent_or_duplicate_runs_do_not_become_pairs(self):
        capture = {"run_id": "one", "mode": 2, "windows": [{"start_s": 0, "end_s": 2}, {"start_s": 4, "end_s": 6}],
                   "comparison_window": 0}
        result = replay.replay({"captures": [capture]}, Path("."))
        self.assertEqual(result["sessions"][0]["history"][1]["phase"], "unobserved")
        self.assertEqual(len(result["manual_comparisons"]), 1)
        self.assertTrue(all(x == "unknown" for x in result["manual_comparisons"][0]["comparison"]["modes"].values()))
        with self.assertRaises(ValueError):
            replay.replay({"captures": [capture, capture]}, Path("."))
        capture["windows"][1]["start_s"] = 1
        with self.assertRaises(ValueError):
            replay.replay({"captures": [capture]}, Path("."))

    def test_manual_longer_interval_must_belong_to_same_contiguous_capture(self):
        capture = {"run_id": "one", "mode": 3, "comparison": {"start_s": 0, "end_s": 15},
                   "windows": [{"start_s": i, "end_s": i + 5} for i in (0, 5, 10)]}
        self.assertEqual(len(replay.replay({"captures": [capture]}, Path("."))["manual_comparisons"]), 1)
        capture["windows"].pop(1)
        with self.assertRaisesRegex(ValueError, "unobserved"):
            replay.replay({"captures": [capture]}, Path("."))
        capture["comparison"]["end_s"] = 20
        with self.assertRaisesRegex(ValueError, "outside"):
            replay.replay({"captures": [capture]}, Path("."))
