"""Offline comparison of fixed-mode captures and replay of the runtime Auto FG governor.

select_mode compares independently repeated captures of one workload. A pair_id
identifies the same controlled repetition across settings; each run_id must name
one actual capture. AutoFgController feeds chronological windows to the runtime
C++ header, using the locally installed C++17 compiler for its replay bridge.
Neither entry point modifies runtime settings.
"""

import ctypes
import functools
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import weakref


def _number(value):
    return type(value) in (int, float) and math.isfinite(value)


def _mode(value):
    return type(value) is int and 1 <= value <= 4


def _label(value):
    return isinstance(value, str) and bool(value.strip()) and value.strip().lower() not in {
        "unknown", "unavailable", "mixed", "missing", "n/a", "?"
    }


_WORKLOAD_LABELS = ("game", "scene", "nr_route", "fg_backend", "fg_preset", "configuration_id")
_WORKLOAD_KEYS = frozenset((*_WORKLOAD_LABELS, "refresh_hz", "output_size", "nr_input_size"))


def _workload_fields(workload):
    if not isinstance(workload, dict):
        return {}
    fields = {key: workload[key] for key in _WORKLOAD_LABELS if _label(workload.get(key))}
    refresh = workload.get("refresh_hz")
    if _number(refresh) and refresh > 0:
        fields["refresh_hz"] = refresh
    for key in ("output_size", "nr_input_size"):
        size = workload.get(key)
        if key == "nr_input_size" and fields.get("nr_route", "").lower() == "off" and size is None:
            fields[key] = None
        elif isinstance(size, (list, tuple)) and len(size) == 2 and all(type(n) is int and n > 0 for n in size):
            fields[key] = tuple(size)
    return fields


def _workload_key(workload):
    fields = _workload_fields(workload)
    return fields if fields.keys() == _WORKLOAD_KEYS else None


def _stable_clock(row, hz, minimum_seconds):
    duration = row.get("steady_seconds")
    clock = row.get("runtime_hz")
    return (row.get("visible_stable") is True and _number(duration) and duration >= minimum_seconds
            and _number(clock) and abs(clock - hz) <= 0.015 * hz)


def _grade(row, hz, lower):
    if not _stable_clock(row, hz, 10):
        return "unknown"
    required = ("distinct_hz", "p99_gap_ms", "repeat_fraction", "missed_fraction", "p95_real_age_ms")
    if not all(_number(row.get(key)) for key in required):
        return "unknown"
    distinct, gap, repeats, missed, age = (row[key] for key in required)
    if not (0 <= distinct <= hz * 1.05 and gap > 0 and age > 0 and 0 <= repeats <= 1 and 0 <= missed <= 1):
        return "unknown"
    flags = [] if lower else ["current_gpu_budget_ok"]
    if row["mode"] > 1:
        flags += ["slot_deadlines_ok", "quality_ok"]
    if any(row.get(key) is False for key in flags):
        return "unsafe"
    if not all(row.get(key) is True for key in flags):
        return "unknown"
    slot = 1000 / hz
    if distinct >= 0.97 * hz and gap <= 2 * slot and repeats <= 0.025 and missed <= 0.025:
        return "adequate"
    if distinct < 0.94 * hz or gap > 2.4 * slot or repeats > 0.05 or missed > 0.05:
        return "inadequate"
    return "borderline"


def _paired_benefit(before, after, hz, emergency):
    # Every pair must beat both the resolution floor and the observed run-to-run
    # spread of either mode. A large win in one run cannot average out a loss.
    pairs = before.keys()

    def gains(key, floor, direction):
        lhs = [row[key] for row in before.values()]
        rhs = [row[key] for row in after.values()]
        margin = max(floor, max(lhs) - min(lhs), max(rhs) - min(rhs))
        gain = min(direction * (after[pair][key] - before[pair][key]) for pair in pairs)
        return gain, margin

    gain, hz_margin = gains("distinct_hz", hz * 0.015, 1)
    shorter, gap_margin = gains("p99_gap_ms", 100 / hz, -1)
    both_improve = gain > hz_margin and shorter > gap_margin
    age_allowance = 1000 / hz if both_improve else 1.0
    if any(after[pair]["p95_real_age_ms"] > before[pair]["p95_real_age_ms"] + age_allowance for pair in pairs):
        return False
    if emergency:
        return both_improve
    return ((gain > hz_margin or shorter > gap_margin) and gain >= -0.005 * hz and shorter >= -50 / hz)


def select_mode(case):
    """Recommend a measured fixed mode, nominate a lower trial, or retain the incumbent.

    1 represents native, 2..4 the fixed FG multipliers. Unknown evidence has no
    vote. The stronger emergency rule needs repeated matched evidence for all
    lower modes and a two-metric win over 3. A probe never changes recommended_mode.
    """
    current = case["current_mode"]
    cap = case.get("max_mode", 4)
    if not _mode(current) or not _mode(cap):
        raise ValueError("current_mode and max_mode must be integers in 1..4")
    statuses = {str(mode): "unknown" for mode in range(1, 5)}

    def result(action, reason, recommended=current, probe=None):
        return {"action": action, "recommended_mode": recommended, "probe_mode": probe, "reason": reason, "modes": statuses}

    target = _workload_key(case.get("workload"))
    if target is None:
        return result("hold", "incomplete workload identity")
    hz = case["workload"]["refresh_hz"]
    runs = {mode: {} for mode in range(1, 5)}
    ambiguous = set()
    run_modes = {}
    for row in case.get("observations", []):
        if not isinstance(row, dict) or _workload_key(row.get("workload")) != target or not _mode(row.get("mode")):
            continue
        mode, run, pair = row["mode"], row.get("run_id"), row.get("pair_id")
        if not _label(run) or not _label(pair):
            ambiguous.add(mode)
            continue
        if run in run_modes:
            ambiguous.update((mode, run_modes[run]))
        if pair in runs[mode]:
            ambiguous.add(mode)
        run_modes[run] = mode
        runs[mode][pair] = row

    for mode, observations in runs.items():
        if len(observations) < 2 or mode in ambiguous:
            continue
        grades = {_grade(row, hz, mode < current) for row in observations.values()}
        statuses[str(mode)] = grades.pop() if len(grades) == 1 else "mixed"

    incumbent = runs[current]
    if not incumbent or current in ambiguous or not all(_stable_clock(row, hz, 10) for row in incumbent.values()):
        return result("hold", "incumbent has no reliable visible matched baseline")
    for mode in range(1, min(current, cap + 1)):
        if (statuses[str(mode)] == "adequate" and incumbent.keys() == runs[mode].keys()
                and all(_number(row.get("p95_real_age_ms")) and row["p95_real_age_ms"] > 0 and
                        runs[mode][pair]["p95_real_age_ms"] <= row["p95_real_age_ms"] + 1 for pair, row in incumbent.items())):
            return result("recommend", "lower fixed mode sustained distinct cadence and tails in matched runs", mode)
    if statuses[str(current)] == "adequate":
        if current > 1 and current - 1 <= cap and not runs[current - 1] and current - 1 not in ambiguous:
            return result("probe", "measure the next lower mode", probe=current - 1)
        return result("hold", "incumbent sustains target")
    if current >= cap or statuses[str(current)] != "inadequate":
        return result("hold", "insufficient evidence for a higher mode within the limit")
    if not all(row.get("app_limited") is True for row in incumbent.values()):
        return result("hold", "shortfall lacks independent application-work attribution")
    candidate = current + 1
    if statuses[str(candidate)] != "adequate" or runs[candidate].keys() != incumbent.keys():
        return result("hold", "higher mode lacks repeated adequate paired captures")
    emergency = candidate == 4
    if emergency and any(statuses[str(mode)] != "inadequate" or runs[mode].keys() != incumbent.keys() for mode in (1, 2)):
        return result("hold", "emergency mode lacks paired lower-mode failures")
    if not _paired_benefit(incumbent, runs[candidate], hz, emergency):
        return result("hold", "gain does not clear variation and latency requirements")
    return result("recommend", "paired improvement with qualified delivery, slots and latency", candidate)


class _Window(ctypes.Structure):
    _fields_ = [(key, ctypes.c_double) for key in (
        "end", "duration", "refresh", "distinct", "gap", "repeats", "missed", "age", "work_floor"
    )] + [("epoch", ctypes.c_uint64), ("mode", ctypes.c_int), ("steady", ctypes.c_bool)] + [
        (key, ctypes.c_int) for key in ("clock_ok", "app_limited", "gpu_ok", "slot_ok", "quality_ok",
                                        "current_gpu_ok", "worker_deadlines_ok", "source_late")
    ] + [("interrupted", ctypes.c_bool), ("nr_enabled", ctypes.c_int), ("app_cpu_p75_ms", ctypes.c_double),
         ("measured_groups", ctypes.c_uint), ("resume_probe", ctypes.c_int), ("nr_shortfall", ctypes.c_bool),
         ("nr_sustained", ctypes.c_bool), ("nr_room_for_two", ctypes.c_bool),
         ("cpu_probe", ctypes.c_int), ("lower_gpu_limited", ctypes.c_bool),
         ("long_pause", ctypes.c_bool)]


def _msvc_environment():
    if shutil.which("cl"):
        return os.environ.copy()
    installer = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    install = subprocess.check_output([str(installer), "-latest", "-products", "*", "-requires",
                                       "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
                                      encoding="utf-8").strip()
    if not install:
        raise RuntimeError("chronological Auto FG replay requires an installed C++17 compiler")
    setup = Path(install) / "VC/Auxiliary/Build/vcvars64.bat"
    # Read the VC compiler environment once. Source/output paths are passed
    # directly to cl, never interpolated into a shell command.
    command = "call vcvars64.bat >nul && set"
    output = subprocess.check_output([os.environ["ComSpec"], "/d", "/u", "/c", command], cwd=setup.parent, encoding="utf-16le")
    return dict(line.split("=", 1) for line in output.splitlines() if "=" in line and not line.startswith("="))


@functools.lru_cache(maxsize=1)
def _replay_library():
    root = Path(__file__).resolve().parents[1]
    source = root / "tests/auto_fg_policy_replay.cpp"
    header = root / "virtualdesktop-openxr/auto_fg_policy.h"
    digest = hashlib.sha256(source.read_bytes() + header.read_bytes() + platform.machine().encode()).hexdigest()[:24]
    build = Path(tempfile.gettempdir()) / "vdxr-auto-fg-replay" / digest
    build.mkdir(parents=True, exist_ok=True)
    library = build / ("replay.dll" if os.name == "nt" else "replay.so")
    if not library.exists():
        with tempfile.TemporaryDirectory(dir=build) as tmp:
            output = Path(tmp) / library.name
            env = None
            if os.name == "nt":
                env = _msvc_environment()
                compiler = shutil.which("cl.exe", path=next(value for key, value in env.items() if key.upper() == "PATH"))
                args = [compiler, "/nologo", "/std:c++17", "/EHsc", "/W4", "/LD", str(source), f"/Fe:{output}"]
            else:
                args = ["c++", "-std=c++17", "-O2", "-fPIC", "-shared", str(source), "-o", str(output)]
            compiled = subprocess.run(args, cwd=tmp, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if compiled.returncode:
                raise RuntimeError(f"could not build replay governor: {compiled.stdout.decode(errors='replace')}")
            try:
                output.rename(library)
            except FileExistsError:  # Another replay process published the identical build.
                pass
    dll = ctypes.CDLL(str(library))
    dll.replay_create.argtypes = [ctypes.c_int]
    dll.replay_create.restype = ctypes.c_void_p
    dll.replay_create_seeded.argtypes = [ctypes.c_int, ctypes.c_int]
    dll.replay_create_seeded.restype = ctypes.c_void_p
    dll.replay_destroy.argtypes = [ctypes.c_void_p]
    dll.replay_destroy.restype = None
    dll.replay_observe.argtypes = [ctypes.c_void_p, ctypes.POINTER(_Window)] + [ctypes.POINTER(ctypes.c_int)] * 3
    dll.replay_observe.restype = ctypes.c_char_p
    dll.replay_observe_evidence.argtypes = [ctypes.c_void_p, ctypes.POINTER(_Window), ctypes.c_bool, ctypes.c_bool,
                                            ctypes.c_int] + [ctypes.POINTER(ctypes.c_int)] * 3
    dll.replay_observe_evidence.restype = ctypes.c_char_p
    return dll


class AutoFgController:
    """Chronological shadow driver. Each call supplies the actual fixed mode observed.

    Recorded epoch changes and changes to known workload fields start a new
    generation. A trial needs measurements of the requested mode to qualify.
    Archives default to 3x within the cap unless an initial_mode is recorded.
    """

    def __init__(self, max_mode=3, initial_mode=None):
        if not _mode(max_mode):
            raise ValueError("max_mode must be an integer in 1..4")
        if initial_mode is not None and (type(initial_mode) is not int or initial_mode not in (2, 3)
                                         or initial_mode > max_mode):
            raise ValueError("initial_mode must be 2 or 3 and cannot exceed max_mode")
        self.current_mode = min(3, max_mode) if initial_mode is None else initial_mode
        self._dll = _replay_library()
        self._handle = (self._dll.replay_create(max_mode) if initial_mode is None
                        else self._dll.replay_create_seeded(max_mode, initial_mode))
        if not self._handle:
            raise MemoryError("could not create replay governor")
        self._release = weakref.finalize(self, self._dll.replay_destroy, self._handle)
        self._epoch = 0
        self._recorded_epoch = None
        self._workload = {}
        self._nr_enabled = -1

    def observe(self, elapsed_seconds, observation):
        def number(key):
            value = observation.get(key)
            return value if _number(value) else math.nan

        def flag(key):
            value = observation.get(key)
            return int(value) if type(value) is bool else -1

        workload = observation.get("workload") or {}
        fields = _workload_fields(workload)
        nr_enabled = flag("nr_enabled")
        if "nr_enabled" not in observation and isinstance(workload, dict):
            # Older captures identify the NR route without a separate enablement field.
            route = workload.get("nr_route")
            if isinstance(route, str):
                nr_enabled = {"off": 0, "compositor": 1, "pre_dlss": 1}.get(route.strip().lower(), -1)
        explicit_epoch = observation.get("epoch")
        has_epoch = type(explicit_epoch) is int and 0 <= explicit_epoch < (1 << 64)
        recorded_boundary = has_epoch and explicit_epoch != self._recorded_epoch
        if has_epoch:
            self._recorded_epoch = explicit_epoch
        if nr_enabled >= 0 and self._nr_enabled >= 0 and nr_enabled != self._nr_enabled:
            # The governor handles a setting-only toggle, including its resulting route/size change.
            self._workload.pop("nr_route", None)
            self._workload.pop("nr_input_size", None)
        changed = any(key in self._workload and self._workload[key] != value for key, value in fields.items())
        if recorded_boundary or changed:
            # Recorded epoch labels and inferred scene changes share one monotonic generation.
            self._epoch += 1
            self._workload.clear()
            self._nr_enabled = -1
        self._workload.update(fields)
        interrupted = observation.get("visible_stable") is False
        if interrupted and "nr_enabled" not in observation and nr_enabled < 0:
            # An interruption can omit configuration without breaking the current generation.
            nr_enabled = self._nr_enabled
        self._nr_enabled = nr_enabled
        end = elapsed_seconds if _number(elapsed_seconds) else math.nan
        duration = number("steady_seconds")
        clock = number("runtime_hz")
        hz = fields.get("refresh_hz", math.nan)
        clock_ok = int(abs(clock - hz) <= hz * 0.015) if math.isfinite(clock) and math.isfinite(hz) else -1
        groups = observation.get("measured_groups")
        probe = observation.get("resume_probe")
        cpu_probe = observation.get("cpu_probe")
        window = _Window(end, duration, hz, number("distinct_hz"), number("p99_gap_ms"), number("repeat_fraction"),
                         number("missed_fraction"), number("p95_real_age_ms"), number("app_work_floor_ms"),
                         self._epoch, observation.get("mode") if _mode(observation.get("mode")) else 0,
                         (fields.keys() == _WORKLOAD_KEYS or has_epoch) and observation.get("visible_stable") is True,
                         clock_ok, flag("app_limited"), flag("gpu_headroom_ok"), flag("slot_deadlines_ok"), flag("quality_ok"),
                         flag("current_gpu_budget_ok"), flag("worker_deadlines_ok"), flag("source_late"),
                         interrupted, nr_enabled, number("app_cpu_p75_ms"),
                         groups if type(groups) is int and 0 < groups <= 0xffffffff else 0,
                         probe if type(probe) is int and probe in (2, 3) else 0,
                         observation.get("nr_shortfall") is True, observation.get("nr_sustained") is True,
                         observation.get("nr_room_for_two") is True,
                         cpu_probe if type(cpu_probe) is int and cpu_probe in (1, 2, 3) else 0,
                         observation.get("lower_gpu_limited") is True, observation.get("long_pause") is True)
        action, requested, stable = (ctypes.c_int() for _ in range(3))
        if {"native_trial_witness", "unchanged_visible_pause", "native_prime_fence"} & observation.keys():
            # Older captures omit all three fields and retain their original ABI/decision path.
            fence = observation.get("native_prime_fence")
            fence = fence if type(fence) is int and 0 <= fence <= 5 else 1
            reason = self._dll.replay_observe_evidence(
                self._handle, ctypes.byref(window), observation.get("native_trial_witness") is True,
                observation.get("unchanged_visible_pause") is True and not changed, fence,
                ctypes.byref(action), ctypes.byref(requested), ctypes.byref(stable))
        else:
            reason = self._dll.replay_observe(self._handle, ctypes.byref(window), ctypes.byref(action),
                                              ctypes.byref(requested), ctypes.byref(stable))
        self.current_mode = stable.value
        return {"action": ("hold", "probe", "revert", "recommend")[action.value], "recommended_mode": self.current_mode,
                "probe_mode": requested.value if requested.value != self.current_mode else None,
                "requested_mode": requested.value, "reason": reason.decode()}


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: python scripts/auto_fg_policy.py CASE.json")
    case = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8-sig"))
    print(json.dumps(select_mode(case), indent=2, allow_nan=False))
