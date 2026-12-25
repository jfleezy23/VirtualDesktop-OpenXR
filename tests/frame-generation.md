# Optional stereo frame generation

The Windows x64 package includes three OFXR modules for a single host. Frame generation operates on
processed real stereo pairs. Generated images never go back through NR. With compositor NR enabled,
FG requires at least 90% coverage. NR processing resolution can be adjusted separately.

## Auto FG

Use the release's matching host, three DLLs and manifest. The corresponding-source ZIP contains
the exact input trees and build recipes for all three variants. The ordinary module helper below
builds a single development module. Renaming that file cannot enable variable cadence.

| Session request | Selected module |
| --- | --- |
| Auto (experimental), setting 5 | `vdxr-frame-generation-auto.dll` |
| Fixed NVIDIA Standard | `vdxr-frame-generation-standard.dll` |
| Other fixed FG requests | `vdxr-frame-generation.dll` |

Auto requires asynchronous submission. The host reserves the active number of slots for a real
frame group. Its module can accept different group sizes within the same session. A multiplier
change affects a subsequent group. With NR enabled, the lower target is 2×. When NR is off,
Auto can also test native delivery. CPU coverage below 85% is insufficient to veto a lower trial
based on CPU time. Auto is capped at 3×. Select fixed 4× explicitly to request four slots.

Auto checks both eye fences when the NVIDIA module exposes stereo timing. Fixed 3× and Auto
at 3× can stage the second generated image after a visible replay of the first slot. The runtime
protects the retained colour and depth images and schedules the real image first. Fixed 3×
requires the generated copy to complete before the midpoint to the real frame.

For the optional NVIDIA startup and transition hints, use the NVIDIA NVAPI SDK at commit
`70d337db9186e968eab622f7e786de7e437faf3d` under `external/nvapi` on Windows x64.
The project detects `nvapi.h` and `amd64/nvapi64.lib`. Without them, these hints are omitted.
The release's corresponding-source ZIP includes the exact build instructions and input hashes.

Run the policy and archive tests from the repository root with
`python -m unittest discover -s scripts/tests -p "test_auto_fg*.py" -v`. Build each of
`tests/auto_fg_policy_regression.cpp`, `tests/auto_fg_measurements_regression.cpp`,
`tests/auto_fg_flow_observation_regression.cpp` and
`tests/auto_fg_deadline_attribution_regression.cpp` separately in an x64 developer prompt
with MSVC `/std:c++20 /EHsc /O2 /MT /W4 /WX /fp:precise /DNOMINMAX`, then run each executable.

## Controls and activation

The VDXR NR/FG Controls app offers **Off**, **OFXR 2X**, **OFXR 3X**, **OFXR 4X** and **Auto (experimental)**.
Globals save automatically to the 64-bit runtime registry view. Game-scope edits
remain drafts until **Save game profile**, which saves the setup for that executable. A weights-only edit preserves other inherited settings.
Profiles are selected automatically by the actual game executable's normalized full path;
Controls uses local store metadata to label saved profiles and can be closed during play. **Reset game profile**
removes the overrides and restores global inheritance. Use the game process EXE rather
than a launcher. See the [Controls guide](../docs/NR-FG-CONTROLS.md) for profile semantics.

FG mode, backend and the per-game NVIDIA flow preset are captured at session start. Restart the game to apply these
changes; saved NR enable, coverage, processing and appearance controls remain live.
The selector shows the saved request, not a
claim that generation is currently active. Changing FG does not reset NR
settings. Installing the package does not enable FG or change the registry.

The backend selector independently saves `FrameGenerationBackend` in the same
64-bit registry view: 0 (or absent) selects NVIDIA optical flow at half input resolution, and 1 requests FidelityFX
at full optical-flow input resolution. NVIDIA uses Medium by default, with Fast and Slow selectable per game. Both require a game restart. V2 advertises
the required `VDXRFG_CREATE_FIDELITYFX_FULL` capability without changing any ABI
layout. A host requesting it rejects V1-only or older V2 modules before GPU
allocation rather than masking the required flag or retrying NVIDIA. Unsupported
or malformed saved values disable FG for the session; the real/NR path remains.
This is an existing color-only backend option, not OFXR's newer DLSS hybrid path.

4X requires the matching new host and module with the separately negotiated V3 API.
V1/V2 layouts and role indices stay unchanged. V3 adds S3 at role index 3/bit 8,
retaining S1/S2/B at indices 0/1/2. Presentation order is S1, S2, S3, B, with
synthetic fractions 1/4, 1/2 and 3/4. All published roles share the full completion
fence, and retirement still waits for every host consumer. An unsupported 4X request
fails closed to the ordinary path rather than silently selecting another multiplier.

Turn Virtual Desktop's headset-side SSW off for OFXR tests. Keep any external
OFXR generation layer off for these comparisons. SSW is a separate 2X mechanism;
this package adds optional PC-side 2X, 3X and 4X. Do not stack generators.

The initial integration accepts one complete color-only stereo projection with
matching RGBA eye dimensions, runtime-owned asynchronous submission and valid
prediction. Depth submission, mixed/overlay layers, static/protected inputs,
unsupported formats/layouts, or enabled NR with coverage below 90% preserve the complete ordinary path. NR-off FG supports DirectX 11 and DirectX 12 without initializing NGX or the NR backend. Missing optional DLL or presentation allocation failure
disables FG for the session and preserves NR. Uncertain GPU ownership stops the
operation while retaining resources; it is never permission to unload live work.

Each synthesized role has its own presentation chain. GPU input-consumption,
output-readiness and host-consumer retirement are separate. Application frame IDs
do not become compositor IDs; the worker owns consecutive native Wait/Begin/End
cycles. Missed deadlines use real frames and reset history. They do not replay
synthetic slots at changed fractions.

Real-frame fallback copies retained final color before waiting for synthesis.
The worker closes next-frame preprocessing admission until all selected current
output copies are queued, then reopens it while retaining the context lease
through the first native handoff. Each prepared role has a distinct SDK image
and authoritative copy-completion fence. Host callers must keep captured source
contents unchanged until the real copy is queued; the runtime admission gate
enforces that contract. Long module stalls can still delay later retirement.
When the final NR eyes share one horizontally adjacent packed texture, capture
and real-frame presentation each use one bounded subresource copy. Separate,
cropped nonadjacent or differently ordered eyes keep their independent copies.
Device/description reuse is limited to identical live texture pointers within
one capture; each eye's bounds, pose and FOV are still validated.
Destination completion uses one retained GPU event, with bounded waits and an
authoritative fence recheck after each wake. This avoids timer polling that can
sleep past a synthetic slot's remaining render lead. An unready or missed group
retains preprocessing admission until retirement rather than provoking a BUSY
capture/reset in the next producer.

## Reproducible builds and bounded checks

GPU timing is off by default with the optional V2 module interface. For a
development capture, start the runtime ETW trace before launching the game:
FG samples trace enablement when creating its backend. Restart the game to
change that instrumentation choice. Diagnostic fixtures explicitly request
timing; ordinary gameplay does not submit timestamp markers or their resolve.
Zero timing fields in V2 without timing enabled mean unavailable measurements.
V1-only modules retain their previous timing behavior.

With diagnostic timing enabled, FidelityFX publishes the completed whole
synthesis span; NVIDIA-only pack/flow/composition subdivisions remain unavailable
(zero). Only initialized span queries are resolved/read for FidelityFX. Prime and
other paths without a complete timing resolve never publish pending samples.
Reset discards both cached and pending samples and clears published timing fields
until a new pair completes. Polling drains up to six samples (cached plus pending
for each of three slots), discards failed samples, and retains the newest valid
completed timing across repeated polls.

V2 also negotiates host-owned real frames. The host already protects and copies
the real stereo image, so the module omits its unused outer real-image repack.
Ordinary host-owned pairs also skip the private backend real-image copy; prime
and legacy output semantics, command-list submissions and fence ordering remain.
The optical-flow pack carries its nominal scale separately from allocation
padding. Both camera endpoints sample within the active view; reduced NVIDIA
inputs use matching target-center coverage for cropped views. GPU fixtures
check full/three-quarter/half scale, padded dimensions, both eyes and view edges.
Synthetic pixels, input-consumption/output-readiness fences, retained banks and
retirement remain unchanged. A prime ticket may advertise no packed roles while
still owning GPU work and requiring retirement. For 2X/3X, the host accepts older
V1-only modules; a present but invalid V2 export fails closed. 4X requires V3.

Use PowerShell on Windows with Git, CMake, Python and the pinned MSVC/Windows SDK
installed. The default v145 selects MSVC14.51.36231 and SDK10.0.26100.0; explicit v143 selects
14.44.35207. The normal runtime remains C++17 with precise floating point;
the optional synthesis module uses C++20. Use fresh ignored output directories.

~~~powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts/Build-NrFrameGeneration.ps1 -Toolset v145 -OutputDirectory ./bin/fg-ordinary-example
powershell.exe -NoProfile -ExecutionPolicy Bypass -File scripts/Build-NrFrameGeneration.ps1 -Toolset v145 -PrivateRuntime -OutputDirectory ./bin/fg-private-example
python tests/build-fg-runtime-fixtures.py bin/fg-private-example/runtime nr_fg_early_dispatch_regression nr_fg_worker_regression nr_fg_runtime_regression nr_fg_delay_regression nr_intermediate_commit_regression nonnr_input_regression nonnr_copy_preprocess_regression
python tests/run-fg-regressions.py --suite all --module-directory bin/fg-private-example/module/Release --runtime-cohort bin/fg-private-example/runtime --backend-template C:/path/to/private-backend --output-directory bin/fg-check-example
~~~

If Visual Studio is installed elsewhere, supply `-MsBuildPath` with its `MSBuild/Current/Bin/MSBuild.exe` path.
The linked fixture builder accepts `--installation` with the same installation's root (containing `VC/` and `MSBuild/`).
The runtime helper discovers VS 2026 through `vswhere`. For a custom installation, pass `--installation` to the linked fixture builder.

The private backend template must contain the matched local test
LibOVRRT64_1.dll and the installed nvngx_dlssnr.dll. The runner copies these
into an isolated output directory; it does not register a runtime or write real
NR settings. Never install a private runtime. Private cohorts are explicitly
compiled with LOAD_LOCAL_LIBOVR; ordinary cohorts use the VD backend.

Build-time source and artifact receipts are required. A current primary test
source alone is insufficient: included helpers, runtime headers, objects and
module inputs must match. Each child has a 60-second limit and must exit
successfully with a nonempty PASS marker and no failure/assertion markers.
GPU checks require NVIDIA hardware; WARP or initialization failure is not a
passing substitute. Run controlled cadence tests without competing GPU suites.

The retained test suite exercises C/C++ ABI rejection, real moving-pixel 2X/3X/4X,
gamma/alpha, cropped-eye and opposite-eye isolation, D3D11/D3D12 transfer,
blocked consumer/stale ticket, initialization and queue Signal faults,
prediction quantization, actual post-NR/upscaler capture, native role
presentation, late output, active/pending capacity, discard recovery,
metadata discontinuities, shutdown, recoverable startup, later native-slot
faults, allocation rollback and unsupported-composition bypass.
Packed-eye checks count native device, description, identity and copy calls with
positive controls, then independently compare both the captured FG input and
real presentation pixels. Offset crops, gaps, overlaps, reversed eyes, separate
textures, differing Y offsets and mip/array backing preserve subresource-zero
behavior. Invalid second-eye bounds/pose and foreign-device inputs still reject
before any capture copy. Build receipts include this fixture so stale tests
cannot validate a later source change.
GPU-delay checks preserve the original producer dependency while independently
blocking synthesis, force a later NR-style wait between native submissions,
check S2/B destination readiness and advancing SDK indices, and verify that an
unfinished current NR source remains a dependency. They never perform a
blocking output readback before the deadline observation.
Event checks cover repeated timeouts, stale notifications, native event/wait
failures and an injected post-wait device-removal sentinel. They do not remove
the physical graphics device.

Win32 verification reaches an inherited NR SDK link limitation: this branch
only has NVIDIA's x64 NGX static library. The optional generator is x64 only.
No successful 32-bit NR link is claimed; the installed stock 32-bit VD DLL is
not replaced.

## Quality and performance acceptance

GPU/call-order fixtures do not prove delivery to a physical headset, sustained
game throughput or improved motion-to-photon latency. The source core produces
synthetic colors in the current real frame's camera plane; do not interpolate
the submitted pose to a different plane. Depth-unaware translation and
disocclusions need visual acceptance.

Use a compatible OpenXR title with identical scene, refresh, resolution and NR settings
in fresh Off/2X/3X/4X sessions. With NR enabled, keep coverage at least 90% for FG eligibility.
Verify stereo fusion, face/hair detail in motion,
occlusions and controller response. Record real/generated/repeated/dropped
frames, GPU times, queue age and actual native presentation cadence. Compare
SSW separately with OFXR off. A higher FPS counter alone proves no latency gain.
Acceptance for each additional game and setting remains dependent on those observations.

### Original October 27 release validation scope

The exact MSVC 14.51 release binary inputs passed **225 module checks**, **110 native
checks**, **165 Python tests** and **70 Controls self-test assertions**. Both NVIDIA and
FidelityFX passed 4X fixtures at **4096 × 4096 per eye**. Those fixture results establish
the exercised contracts, rather than game throughput or delivery to a physical headset.

The recorded Moss headset check used **NVIDIA 4X with NR at 90% coverage / 85% processing**
and passed stereo, controller and motion checks. This is a bounded game observation;
it does not establish a 4X game-FPS gain, motion-to-photon latency improvement, universal
compatibility or artifact-free motion. FidelityFX remains experimental at full resolution.
See the [original release notes](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.10.27/docs/releases/2026.10.27.md) for the public release scope.

## Source, licenses and rollback

OFXR is pinned to 07449429c139e5d2070b6f0855ed5323de7cee00
(V443 / 0.2.13.2); FidelityFX is pinned to
c6efa6bf7f2027b3ec94f28578bb5965eabb9e55 (1.1.4).
Retained source manifests record upstream files and hashes.
scripts/prepare-fg-vendor.py emits the initialization ownership derivative
and corresponding patch; vendor source is otherwise kept intact.
The retained LGPL3, companion full GPL3, NVIDIA header notices and AMD notice
accompany the optional module. The full GPL3 text is copied from GNU GCC's
COPYING3. Do not redistribute the installed proprietary NR vendor DLL.

Before upgrading, close games and back up the complete runtime folder and Controls version.
Install the matching host, three FG modules and manifest together. Keep any separately licensed
NR component in place. To revert, restore the complete earlier set and use its matching app.
If returning to a release without Auto, select a supported fixed mode or Off first and save
it for any profiles that used Auto. See the [side-by-side guide](../docs/SIDE-BY-SIDE-RUNTIME.md).

## Early-output readiness qualification

V4 adds authoritative per-role readiness while retaining the V3 creation/submission
payloads and the full-completion ticket. V1/V2/V3 callers retain their original
whole-transaction contract. Early S1 readiness never permits retirement, reset or
resource reuse before full completion and consumer settlement.

The module CTest suite includes `fg_early_*`, `nr_fg_early_*` and V4 moving-pixel
cases. Test gates hold the tail after the early shared signal, prove both-eye S1
pixels and consumer completion, preserve the tail's separate wait, and exercise
a failure after S1. Keep the NVIDIA 3X joint-composition path and 2X unsplit path
in the same qualification matrix.

Build `nr_fg_early_handoff_regression` with the existing linked runtime-fixture
builder against a matching **private** runtime cohort. Arguments are:

```text
<private-backend-folder> <module.dll> <2|3|4> <120|144> <nvidia|fidelityfx-full> <scenario>
```

`early-tail` checks 17 groups, exact native IDs and roles, every slot interval, and
ordered GPU handoff markers. `late-tail` applies to split paths and checks real
fallback without parking it behind the tail. `future-input` forces the next
producer's unresolved dependency between native slots: current copies must
complete ahead of it, while later same-context native markers deliberately remain
blocked until that dependency is released. This exposes the existing overlap
limit; it does not prove the private SDK's internal GPU queues are independent.
`blocked-marker-control` and `burst-control` **must fail** their named handoff or
interval assertion, proving that completed CPU calls and correct counts alone
cannot qualify delivery. Release all GPU/CPU gates before joining on failures.

`FG_NativeTiming` and `FG_ProducerContext` events are enabled only by the existing
ETW provider. They record native Wait/Begin/Commit/End phases, context acquisition,
readiness/copies and same-ID prediction drift without GPU readbacks. Trace-off
adds no extra SDK prediction calls. These controlled-clock tests establish
scheduler and GPU ordering, not physical headset scanout or a fixed VD submission
margin. Check real native calls separately with a bounded game capture, then
stop the ETW session for normal play.

### Earlier-handoff release validation

The 2026.10.27.1 tested binary inputs passed 243 module CTests, 74 native runtime cases,
54 strict handoff outcomes (30 positives and 24 deliberately rejecting controls), and
166 tooling tests. Controlled clocks cover 120/144 Hz on both backends; six enabled
trace runs contain 306 native phase records. The unchanged Controls executable passed
70 self-test assertions.

Moss headset checks at 120 Hz with NVIDIA and NR on covered 2X/3X/4X; the user confirmed
smooth motion, stereo and controls. Captures contained 1,280 complete generated groups
at 2X, 1,189 at 3X and a short startup window of 79 at 4X. These are bounded observations,
not sustained throughput or scanout qualification. Some native Begin/End delays remain.
See the [current release notes](../docs/releases/2026.10.27.1.md).

### Closed-cycle 4X recovery

Build `nr_fg_closed_cycle_recovery_regression` and `nr_fg_recovery_copy_regression`
with `build-fg-runtime-fixtures.py` against a matching successful runtime cohort.
The builder reuses the public asynchronous-worker and interop helpers and links
the isolated SDK loader. Supply the controlled backend directory and the actual
FG module explicitly; no private source paths are required.

```text
nr_fg_closed_cycle_recovery_regression.exe <backend-directory> <module.dll> <refresh> <scenario>
nr_fg_recovery_copy_regression.exe <backend-directory> <module.dll> <refresh> <scenario>
```

The first driver supports `normal`, `skip-s1`, `skip-s1-s2`, `skip-all`, and
`after-s1-pending-s2`. Each runs three changing real GPU groups. A strict native
ledger checks matching Wait/Begin/End IDs, omitted original slots, original role
fractions, the next full group boundary, captured history, and bank retirement.
`skip-all` also proves that B's actual consumer marker completes while synthesis
remains held and that the ticket cannot retire early. `normal` rejects spurious
timeline reanchoring at the final B. The midgroup case closes S1 before omitting
S2 and retaining S3; it never supersedes an open Begin.

The second driver supports `pending-s1`, `precompleted-late-s1`,
`admission-normal`, and `admission-skip-s1`. It holds an actual consumer fence to
distinguish a queued copy from a completed image, and checks shared-context
admission at Wait, Begin, and End. Its SDK callbacks add no copy-completion waits.
The already-ready late control completes its destination before publication.
Both drivers also accept `--ledger-negative` without GPU/backend arguments to
check rejection of stale IDs, unmatched phases, open-cycle supersession, and
replay. These are fixture-sensitivity controls, not production GPU coverage.

Run the recovery cases at 72, 80, 90, 96, 100, 120, and 144 Hz. Keep existing
`nr_fg_worker_regression` controls alongside them: 3X `normal` and
`query-wait-slot-late`, 4X `normal` (including the already-begun bootstrap), and
4X `begin-pending-s1`, `begin-ready-s2`, and `begin-at-b-s1`.
The presenter suite also runs `hud-quad` at 2X, 3X and 4X. Its
`hud-quad-expired` case publishes one eligible, closed Hubris 3X group
after the real frame's deadline. The fixture checks the original native IDs,
real stereo and HUD pixels, and subsequent groups' synthetic output.
All gates release and both GPU domains drain before resource owners unwind.
These tests establish scheduler, pixel, and ownership behavior with a controlled
SDK; they do not establish physical scanout or general pacing improvements.
