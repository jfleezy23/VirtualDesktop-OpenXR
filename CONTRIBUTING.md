# Contributing

Target `main` for every pull request, including runtime, NR, FG, Controls and documentation changes.
It is the only branch used for releases. The `stable` branch preserves the legacy Standard runtime.
For installation, use the [latest release](https://github.com/jfleezy23/VirtualDesktop-OpenXR/releases/latest).

Keep changes small and explain the failure or behavior they address. Preserve upstream attribution, `LICENSE`
and `THIRD_PARTY`. Keep unrelated cleanup separate from behavior changes.

Before merging, provide meaningful regression evidence: a behavior-changing fix should have a test that fails for the
original failure and passes with the fix, including relevant positive controls. Rebuild runtime headers, objects, and
linked fixtures together. Old object cohorts are not evidence for current source. Have an independent read-only reviewer
challenge correctness, resource ownership, error paths, and test blind spots; resolve or explicitly adjudicate each finding.
This is a review gate, not a requirement for a particular review service.

## Updating an existing clone

The former `experimental-nr` branch is now `main`. Existing installs and release tags are unchanged.
For a clone of this fork with the old local branch and no local `main`, run these commands from the repository root.
Replace `origin` with the remote for **this fork** if you also track upstream. If you originally cloned only
the old branch, run `git remote set-branches origin main` first to update that single-branch fetch rule.

```sh
git fetch origin
git branch -m experimental-nr main
git branch --set-upstream-to=origin/main main
git remote set-head origin -a
```

If a local `main` already exists, inspect `git branch -vv` before renaming anything. Keep any unrelated local
branch and its commits under a distinct name. Update scripts that fetch raw files or Git refs to use `main`.

## Source checks

Use Python 3.13 and clang-format **22.1.1**. The upstream `.clang-format` remains authoritative for first-party C/C++.
Format complete new first-party C/C++ files and changed hunks in existing files; review any surrounding construct adjusted
by the formatter. Do not reformat inherited vendor code or whole inherited files to satisfy a changed-line check.
The tooling regressions also require Windows PowerShell 5.1 and Visual Studio 2026 with v145 and v143 C++ tools, to exercise real native
argument handling and a small MSBuild project in paths containing spaces.

```powershell
python -m pip install clang-format==22.1.1
python -m unittest discover -s scripts/tests -p 'test_*.py' -v
python -m compileall -q scripts/check-hygiene.py scripts/tests
python scripts/check-hygiene.py
git diff --check 925dc598c524cb48b37fa4b0a2bff471f75fc5c4
```

The CLI and CI use the same upstream NR commit, `925dc598c524cb48b37fa4b0a2bff471f75fc5c4`, for source hygiene.
It includes the inherited vendor imports. If a shallow clone lacks this commit, fetch the missing history first.
Use `--base <commit-or-ref>` for a different local comparison.

`--clang-format <executable>` selects an installed formatter. The check reads current working-tree text, normalizes
line endings to LF, and includes untracked, unignored files. It checks all tracked paths for case collisions, added text
for whitespace, common credential patterns and personal machine paths, and new or changed binary/generated artifacts.
Unchanged inherited binaries are allowed. Vendor paths are excluded only from formatting. This heuristic credential screen
does not replace review of the patch and history or a dedicated secret scan when publication warrants one.

Keep generated objects, DLLs, installers, symbols, traces, reports, local settings, model data, credentials, and personal
machine paths out of commits. Never add a proprietary NR DLL to the repository. Use ignored `bin/` for build evidence.
Review `git status`, staged paths, and `git diff --cached --check` before committing.

## Core builds and diagnostics

`main` defaults to Visual Studio 2026, MSVC **14.51.36231** (v145), and Windows SDK **10.0.26100.0**.
Install those C++ tools plus Git, Python and NuGet. The helper selects VS 2026 through `vswhere`; `-MsBuildPath`
selects an explicit installation. `-Toolset v143` remains available for deliberate legacy comparisons.

```powershell
git submodule update --init --recursive
nuget restore VirtualDesktop-OpenXR.sln
$env:VDXR_DXC_PATH = & scripts/Setup-Dxc.ps1 -OutputDirectory (Join-Path $env:TEMP ('vdxr-dxc-' + [guid]::NewGuid().ToString('N')))
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/Build-CommunityRuntime.ps1 -Configuration ReleaseBundle -Platform x64
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/Build-CommunityRuntime.ps1 -Configuration ReleaseBundle -Platform x64 -Analyze
```

The helper builds only `virtualdesktop-openxr.vcxproj`, with explicit `SolutionDir`, isolated output and intermediate
folders under `bin/community/`, and `/fp:precise`. It disables inherited pre/post build version editing and signing,
generates `commit.h` in the intermediate folder, and exits nonzero on MSBuild failure. Analyzer builds use `/analyze`
without whole-program optimization. Do not use a bare solution build as a substitute: the upstream solution also requires
installer tooling. A core project build does not validate an installer.

D3D12 NR preprocessing requires the pinned DXC 1.9.2609.5 compiler. `Setup-Dxc.ps1` downloads the official
Microsoft archive into a new directory and verifies the archive and all three compiler DLL/executable hashes.
Reuse that compiler path for later builds through `VDXR_DXC_PATH` or the build helper's `-DxcPath` parameter.
Shader compilation fails if the selected tools differ; it does not silently fall back to an older compiler.
D3D11 shaders retain their existing compilation path.

The x64 project and NR/FG build helper also default to v145. CI uses the VS 2026 runner and the pinned
compiler for both candidate and diagnostic baseline; comparisons never mix compiler generations. The runtime remains
C++17 with `/fp:precise`, and the synthesis module remains C++20. This compiler policy does not enable fast math,
PGO, new CPU instruction requirements, or change the installed NR model and appearance settings.

Use the [retained frame-generation build recipe](docs/build-retained-fg.md) for the checkpoint's qualified
DXC/grid/depth variant. It records the exact cache flags, external compiler/dependency inputs, and PGO-disabled build
command. The generic NR/FG build helper retains its existing defaults.

## Community validation

Pushes and pull requests to `main` run [Community validation](.github/workflows/community-validation.yml).
It builds and analyzes **Release** and **ReleaseBundle** on x64. Win32 NR remains unsupported.
For compiler diagnostics, CI compares the same toolchain and configuration against the pull request base or
previous push commit. A manual run on `main` or the first push that creates `main` uses the checked-out commit's first parent.
CI rejects new diagnostics and increases in their counts while ignoring shifted line numbers.

The workflow tests input, settings changes and runtime redirection using fresh x64 ReleaseBundle objects
and matching headers. It also checks the standalone runtime. It has read-only repository access.
Maintainers verify and publish the runtime and Controls separately from CI.

The linked CPU fixtures and runtime DLL import the Vulkan loader even though these tests do not create a Vulkan session.
Headless CI stages the x64 loader and its license from [LunarG's runtime components](https://vulkan.lunarg.com/sdk/home/),
pinned to version 1.4.341.0 and verified by SHA256, beside the test executables under ignored `bin/` paths. This does not
install a driver or replace a system DLL. For local CPU tests, provide an appropriate Vulkan loader too.
The watcher fixture uses a temporary key under HKCU and a process-private registry mapping, restores that mapping, and
removes its owned key after watcher teardown; it does not require an installed Streamer or change production settings.
The linked CPU fixture helper rejects an inherited developer prompt whose compiler differs from its selected toolset;
use the matching x64 Native Tools prompt rather than mixing old and new whole-program objects.

## Hardware tests

Follow [tests/README.md](tests/README.md) and [tests/vr_input_README.md](tests/vr_input_README.md) for each fixture's requirements.
Run real-GPU and NR tests locally on compatible hardware with separately supplied vendor components, in bounded sequential
processes, and require the documented `PASS:` markers as well as exit success. Preserve and restore settings if a test needs
them. Record the source revision, build cohort, tool versions, backend, test case, and relevant limitations.

GitHub-hosted CPU tests do not establish native GPU/backend coverage, headset image quality, streaming latency, or Khronos
conformance. Keep those claims tied to the actual scope of fresh evidence.
