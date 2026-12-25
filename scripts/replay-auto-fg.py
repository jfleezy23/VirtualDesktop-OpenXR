"""Replay archived fixed-mode captures without changing a running game.

The UTF-8 JSON manifest contains a captures list. Each capture has a unique
run_id, fixed mode (1 = Off), workload and either windows or a live JSONL path
relative to the manifest. Windows contain start_s, end_s and observed policy
fields. Omit unknown measurements. Use visible_stable only for a window
verified in visible, focused, settled gameplay. Disjoint windows break streaks.

For live status v1, optional start_utc/end_utc bound the input. The artifact
provides counters, not visibility, slot deadlines or an independent SDK clock.
Optional evidence intervals (from_utc, through_utc, visible_stable, workload)
must be qualified separately. Workload may change between windows.

To compare matched fixed runs, give each run a pair_id and a comparison
object with its own start_s, end_s and measured fields. Its interval can be
longer than individual shadow windows. Alternatively, comparison_window
selects one existing window by zero-based index. Only one observation per
run contributes to comparison. A capture may provide initial_mode (2 or 3,
within max_mode) to replay a recorded Auto start. Without this field the
historical 3x start is capped at max_mode. The shadow sees only the recorded
fixed mode, regardless of its startup request.
"""
import argparse
from collections import Counter
from datetime import datetime
import json
import math
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from vdxr_live_status import RATE_COUNTERS, RateTracker, Snapshot

from auto_fg_policy import AutoFgController, select_mode


def utc_seconds(value):
    stamp = datetime.fromisoformat(value)
    if stamp.utcoffset() is None:
        raise ValueError("UTC timestamps require a timezone")
    return stamp.timestamp()


def number(value):
    return type(value) in (float, int) and math.isfinite(value)


def live_windows(capture, directory, seconds=5):
    """Reduce every poll delta, including intermediate identity gaps/resets."""
    lower = utc_seconds(capture["start_utc"]) if "start_utc" in capture else -math.inf
    upper = utc_seconds(capture["end_utc"]) if "end_utc" in capture else math.inf
    evidence = [(utc_seconds(e["from_utc"]), utc_seconds(e["through_utc"]), e)
                for e in capture.get("evidence", [])]
    if lower >= upper or any(a >= b for a, b, _ in evidence):
        raise ValueError("Invalid archive interval")
    tracker = RateTracker()
    samples = []
    previous_time = None
    origin = None
    identity = None
    with (directory / capture["live"]).open(encoding="utf-8-sig") as stream:
        for line in stream:
            row = json.loads(line)
            t = utc_seconds(row["utc"]) if "utc" in row else row["utc_ns"] / 1e9
            if not number(t):
                raise ValueError("Invalid live timestamp")
            if previous_time is not None and t <= previous_time:
                raise ValueError("Live timestamps must increase")
            previous_time = t
            if not lower <= t < upper:
                continue
            snap = Snapshot("", row["session"], row.get("producer"), row.get("presenter"))
            if identity is not None and identity != snap.identity:
                raise ValueError("Each capture must describe one runtime session")
            identity = snap.identity
            if origin is None:
                origin = t
            rates = tracker.update(snap, t)
            samples.append((t, row, rates))
            if len(samples) > 1 and t - samples[0][0] >= seconds:
                yield live_window(samples, capture, evidence, origin)
                samples = samples[-1:]
    if len(samples) > 1:
        yield live_window(samples, capture, evidence, origin)


def live_window(samples, capture, evidence, origin):
    start, end = samples[0][0], samples[-1][0]
    elapsed = end - start
    window = {"start_s": start - origin, "end_s": end - origin}
    measurements = {}
    mode = capture["mode"]
    expected = 0 if mode == 1 else mode
    uniform = set()
    for _, row, _ in samples:
        s, p = row["session"], row.get("producer") or {}
        uniform.add((s["refresh_millihz"], row.get("phase"), p.get("latest_nr_enabled"),
                     p.get("coverage_percent"), p.get("processing_percent"), p.get("style"),
                     p.get("intensity_percent"), p.get("local_tone_percent"),
                     p.get("local_structure_percent"), p.get("skin_structure_percent"),
                     p.get("effective_backend"), p.get("effective_depth_mode")))
        if s["configured_fg_mode"] != expected or s["lifecycle"] != 1:
            raise ValueError("Fixed-mode/session metadata do not match the capture")
    window["workload"] = {"refresh_hz": samples[-1][1]["session"]["refresh_millihz"] / 1000}
    same_route = len(uniform) == 1 and all(
        (r.get("producer") or {}).get("effective_fg_mode") == expected and
        (expected == 0 or (r.get("producer") or {}).get("fg_context_initialized") == 1)
        for _, r, _ in samples)
    intervals = [b[0] - a[0] for a, b in zip(samples, samples[1:])]
    coverage_ok = max(intervals) <= 2.0
    covering = [e for a, b, e in evidence if a <= start and end <= b]
    if len(covering) > 1:
        raise ValueError("Ambiguous overlapping evidence intervals")
    if covering:
        external = covering[0].get("workload", {})
        if "refresh_hz" in external and external["refresh_hz"] != window["workload"]["refresh_hz"]:
            raise ValueError("External refresh differs from recorded session")
        window["workload"].update(external)
        if "visible_stable" in covering[0]:
            window["visible_stable"] = covering[0]["visible_stable"]
        route = external.get("nr_route")
        if route in ("off", "compositor", "pre_dlss"):
            same_route &= all((r.get("producer") or {}).get("latest_nr_enabled") == int(route != "off")
                              for _, r, _ in samples)
    if not same_route or not coverage_ok:
        window["visible_stable"] = False
        window["phase"] = "changed_or_unavailable" if not same_route else "sampling_gap"
        return window
    if samples[0][1].get("phase"):
        window["phase"] = samples[0][1]["phase"]
    # RateTracker validates every adjacent counter partition. Endpoints can
    # hide a restart or an interval with unknown image identity.
    for key, (channel, field) in RATE_COUNTERS.items():
        if all(rates[key] is not None for _, _, rates in samples[1:]):
            measurements[key] = samples[-1][1][channel][field] - samples[0][1][channel][field]
    window["counts"] = measurements
    if "base" in measurements:
        window["real_hz"] = measurements["base"] / elapsed
    if "pc" in measurements:
        window["handoff_hz"] = measurements["pc"] / elapsed
    if "distinct" in measurements:
        window["distinct_hz"] = measurements["distinct"] / elapsed
    if measurements.get("pc", 0) > 0 and "repeated" in measurements:
        window["repeat_fraction"] = measurements["repeated"] / measurements["pc"]
    return window


def observed_window(capture, window):
    start, end = window["start_s"], window["end_s"]
    if not number(start) or not number(end) or not 0 <= start < end:
        raise ValueError("Window needs a finite increasing interval")
    for field in ("mode", "run_id", "pair_id", "initial_mode"):
        if field in window and window[field] != capture.get(field):
            raise ValueError("Window contradicts fixed capture " + field)
    workload = {**capture.get("workload", {}), **window.get("workload", {})}
    observation = {**window, "mode": capture["mode"], "run_id": capture["run_id"],
                   "workload": workload, "steady_seconds": end - start}
    observation["pair_id"] = capture.get("pair_id")
    return observation


def replay(manifest, directory):
    sessions = []
    arms = []
    run_ids = set()
    max_mode = manifest.get("max_mode", 4)
    if type(max_mode) is not int or max_mode not in (1, 2, 3, 4):
        raise ValueError("max_mode must be 1..4")
    for capture in manifest["captures"]:
        run = capture["run_id"]
        mode = capture["mode"]
        if not isinstance(run, str) or not run or run in run_ids:
            raise ValueError("Every capture requires a distinct run_id")
        run_ids.add(run)
        if type(mode) is not int or mode not in (1, 2, 3, 4):
            raise ValueError("The recorded mode must be 1 (Off), 2, 3 or 4")
        if ("live" in capture) == ("windows" in capture):
            raise ValueError("Specify one window list or live-status file")
        if "comparison_window" in capture and "comparison" in capture:
            raise ValueError("Select only one comparison observation per run")
        rows = live_windows(capture, directory) if "live" in capture else capture["windows"]
        if "initial_mode" in capture and capture["initial_mode"] is None:
            raise ValueError("Omit initial_mode for a historical capture")
        controller = AutoFgController(max_mode=max_mode, initial_mode=capture.get("initial_mode"))
        initial_mode = controller.current_mode
        history = []
        previous = None
        first = None
        actions = Counter()
        for index, window in enumerate(rows):
            observation = observed_window(capture, window)
            start, end = window["start_s"], window["end_s"]
            if first is None:
                first = start
            if previous is not None and start < previous:
                raise ValueError("Windows must be chronological and non-overlapping")
            if previous is not None and start > previous:
                interruption = controller.observe(start, {"mode": mode, "workload": observation["workload"],
                                                          "steady_seconds": start - previous, "visible_stable": False})
                actions[interruption["action"]] += 1
                history.append({"start_s": previous, "end_s": start, "phase": "unobserved", "decision": interruption})
            decision = controller.observe(end, observation)
            history.append({"observation": observation, "decision": decision})
            actions[decision["action"]] += 1
            previous = end
            if index == capture.get("comparison_window"):
                arms.append(observation)
        if not history:
            raise ValueError("No complete window in capture " + run)
        if "comparison" in capture:
            arm = observed_window(capture, capture["comparison"])
            if not first <= arm["start_s"] < arm["end_s"] <= previous:
                raise ValueError("Comparison interval is outside its fixed capture")
            if any(segment.get("phase") == "unobserved" and
                   arm["start_s"] < segment["end_s"] and segment["start_s"] < arm["end_s"] for segment in history):
                raise ValueError("Comparison interval crosses an unobserved gap")
            arms.append(arm)
        if "comparison_window" in capture and not any(arm["run_id"] == run for arm in arms):
            raise ValueError("Comparison window does not exist in capture " + run)
        sessions.append({"run_id": run, "observed_mode": mode, "initial_mode": initial_mode,
                         "last_recommendation": history[-1]["decision"], "actions": dict(actions), "history": history})
    comparisons = []
    for arm in arms:
        # A pair_id identifies one repetition shared by its alternate modes.
        # Pass all repetitions. select_mode owns matching and qualification.
        case = {"workload": arm["workload"], "current_mode": arm["mode"], "max_mode": max_mode,
                "observations": arms}
        comparisons.append({"run_id": arm["run_id"], "comparison": select_mode(case)})
    return {"sessions": sessions, "manual_comparisons": comparisons}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        data = replay(json.loads(args.manifest.read_text(encoding="utf-8-sig")), args.manifest.parent)
        result = json.dumps(data, indent=2, allow_nan=False) + "\n"
    except (KeyError, OSError, TypeError, ValueError) as exc:
        parser.exit(2, str(exc) + "\n")
    if args.output:
        args.output.write_text(result, encoding="utf-8")
    else:
        print(result, end="")


if __name__ == "__main__":
    main()
