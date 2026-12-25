# VDXR NR/FG Controls

**Controls 2026.12.25.1** is the Windows x64 settings app for
[VDXR NR/FG 2026.12.25.1](https://github.com/jfleezy23/VirtualDesktop-OpenXR/releases/tag/nr-fg-2026.12.25.1).
Use it to choose the runtime, save a game's neural rendering (NR) and PC frame generation (FG)
settings, and see what a running game is doing. Frame generation works with NR off.

[Set up a game](#automatic-game-profiles) · [Choose a mode](#frame-generation-modes) ·
[Read live status](#live-runtime-status) · [Tune NR](#nr-coverage-and-processing) ·
[Return to stock](#switch-between-stock-and-custom-vdxr)

## Get started

1. Use the [Quickstart](NR-FG-QUICKSTART.md) and the [side-by-side setup](SIDE-BY-SIDE-RUNTIME.md)
   to install and register the custom runtime. Keep Streamer's official runtime in place.
   Controls does not install runtime DLLs.
2. Extract the **whole Controls ZIP** to its own folder. Keep `_internal` beside
   `VDXR-NR-FG-Controls.exe`. Run the EXE and accept the Windows administrator prompt.
   This unsigned community app saves settings for the machine. No separate Python installation is needed.
3. Choose **VDXR** in Streamer and **Custom VDXR** in Controls. When using OFXR, turn **SSW Off**
   in Virtual Desktop and disable other FG layers.
4. For a first comparison, select the game's EXE. Leave **Enable NR** off and choose **OFXR 2×**,
   **NVIDIA (default)** and **Standard**. Click **Save game profile**, then launch the game as usual.
   If it is already running, close it fully and relaunch.

Opening Controls preserves existing settings. On a fresh installation, NR and FG start off.
NVIDIA is selected, the default reconstruction request is **Depth assist**, and NR coverage
and processing resolution both start at 100%. **Auto (experimental)** is opt-in.

![Example NR and OFXR settings](images/controls-overview.png)

*Screenshots show an earlier layout. The current app also offers Auto, model weights and image quality
controls. Profile examples use fictional titles and artwork.*

## Automatic game profiles

Use **Settings scope** to choose **Globals**, a saved game or **Add game EXE…**.
Pick the EXE that renders the game. A launcher can start a different executable.
If the game is running, check its full path in **Live runtime**.

| Scope or action | What gets saved |
| --- | --- |
| **Globals** | NR and FG changes save automatically. Image quality has separate Apply buttons. |
| **Add game EXE…** | Opens a draft using the game's current settings. Selecting an EXE writes nothing. |
| **Save game profile** | Saves the displayed NR and FG setup for this executable, including inherited values. Changing only the model weights saves just that choice. |
| **Reset game profile** | Removes the game's overrides immediately. The game inherits Globals again, with **Medium** flow and **Stock B** weights. |
| **Reset NR settings** in Globals | Disables NR and restores its appearance defaults, 100% coverage and 100% processing. Runtime, FG and game profiles stay intact. |

A normal profile save captures the NR switch, five appearance controls, coverage, processing,
FG mode, backend, reconstruction request and NVIDIA flow preset. You can save a new profile without
edits to keep the current setup for that game. Later global edits affect settings the profile
still inherits. Model weights are stored separately when you change them. Unsaved edits remain
drafts. Switching scope or closing the app offers Save, Discard or Cancel.

![Game picker with example titles and covers](images/controls-game-picker.png)

The picker uses local store metadata for titles and artwork when available. The runtime matches
the full executable path. Two copies in different folders can have different profiles. Moving
a game requires selecting the new EXE. An update at the same path keeps the existing profile.

Profiles apply when that EXE uses Custom VDXR. You can close Controls after saving and use
your regular launch command or shortcut. You do not need to select the profile before each launch.

## Frame generation modes

Choose **Frame generation → Mode** in Globals or a game profile. Save if editing a game, then
restart the game. Leave NR off to use the ordinary stereo images. With compositor NR on, keep
**NR coverage (%) at 90 or higher** for FG eligibility.

| Mode | What to expect |
| --- | --- |
| **Off** | Uses real frames. NR can remain on. |
| **OFXR 2×** | Requests one generated image between real frames. A useful first comparison. |
| **OFXR 3×** | Requests two generated images. Try it if 2× falls short and motion still looks good. |
| **OFXR 4×** | Requests three generated images. Check controller response and rapid head turns carefully. |
| **Auto (experimental)** | Tries different multipliers during play as the workload changes. |

The multiplier describes how many image positions are available per real frame. The game still
renders the real frames. Late or unsupported submissions can use real or repeated images, and
some generated images can miss their deadlines.

### When to use Auto

Try **Auto (experimental)** in one game if its rendering cost varies between quiet and demanding
scenes. Start with **NVIDIA (default)** and **Standard**. Save the profile and relaunch, then
compare the same scenes with a fixed mode. Check how motion looks and how quickly controls respond.

Auto uses the requested refresh rate and NR setting to choose a starting point.

| Requested rate | NR off | NR on |
| --- | --- | --- |
| 90, 96 or 100 Hz | 2× | 3× |
| 120 or 144 Hz | 3× | 3× |

Auto measures active stereo gameplay and keeps the proven mode through loading screens.
With NR off it can choose native, 2× or 3×. With NR on it targets 2× or 3×. GPU memory
can narrow those choices. For 4×, select **OFXR 4×** manually in the game profile.

In Auto at 3× and in fixed 3×, a late NR image can cause the first generated slot to repeat
the previous image. If the second generated image is ready in time, VDXR can still use it
before the new real image. Fixed 3× keeps its three slots.

Auto can revert a trial if the extra images add too much delay. A trial can briefly disturb
otherwise steady motion. A higher rate can also make controller actions feel later. If a game
already runs consistently, a fixed mode avoids those transitions. Heavy load can still cause
repeats, and neither Auto nor a fixed mode guarantees the headset's refresh rate.
Switching back to a fixed mode or **Off** takes effect after saving and restarting the game.

### Which DLL handles each mode

Keep `virtualdesktop-openxr.dll`, `CUSTOM-RUNTIME.json` and **all three FG DLLs** from the
same release in `%ProgramFiles%\VDXR-NR-FG\OpenXR`. The host selects the module at runtime.

| Request | FG module |
| --- | --- |
| Auto, regardless of the selected backend or reconstruction request | `vdxr-frame-generation-auto.dll` |
| Fixed 2×, 3× or 4× with NVIDIA and **Standard** | `vdxr-frame-generation-standard.dll` |
| Other fixed configurations, including depth requests and FidelityFX | `vdxr-frame-generation.dll` |

A fixed NVIDIA depth request stays on the base module even when a frame falls back to color only.
If the Standard DLL is missing, the host can fall back to the base module for fixed NVIDIA Standard.
Keep the original filenames. Controls checks the custom host and Auto DLL before offering Auto.
If the option is missing, verify the complete runtime set and reopen Controls. A previously saved
Auto choice can still be shown as unavailable. Select a fixed mode if you need FG on that installation.

### Optical-flow backend and preset

**NVIDIA (default)** is the starting point. **FidelityFX (full resolution)** is experimental.
Compare motion around moving objects and newly visible edges. An unsupported backend can leave
FG unavailable for the session.

In a game profile with NVIDIA selected, **NVIDIA flow preset** offers **Fast**, **Medium** and
**Slow**. Medium is the default. Fast can reduce optical-flow work at a motion-quality cost.
Slow can use more GPU time. Save and restart the game after changing the preset.

![Example 4× game profile with the NVIDIA Slow preset](images/controls-game-profile.png)

## Requested reconstruction mode

- **Standard** uses color only. No game depth is required.
- **Depth assist** requests help from game depth on NVIDIA. This is the default for an unset request.
- **Depth reconstruction (experimental)** requests reconstruction when the NVIDIA path and usable
  game depth support it.

When the backend or available depth cannot support the request, the runtime can use color-only FG.
The saved selection alone cannot confirm which path a frame used. See the
[reconstruction mode guide](DEPTH-MODES.md).

## Live runtime status

Launch the game normally and allow two samples for rates to appear. If several sessions are active,
select the game on the **Live runtime** card. This selection is independent of the profile editor.
Stock VDXR does not publish this custom status.

| Readout | How to interpret it |
| --- | --- |
| **Configured FG** | The session's startup request. **Configured FG Auto** stays the same while the multiplier changes. |
| **effective FG** | In Auto, the multiplier for the latest captured group. It can show **off** during native rendering, startup or a bypass. |
| **NR active** and **synthetic active** | Recent NR processing and synthetic handoffs respectively. A saved switch alone cannot confirm either. |
| **App accepted** | Application frames accepted per second. |
| **PC submissions** | Successful PC handoffs to Virtual Desktop per second, including repeats. |
| **Distinct images** | PC handoffs per second after removing repeated known image identities. This is based on source and role, without comparing pixels. |
| **Early prepared** and **used** | Early optical-flow preparations and how many FG consumed. Eligible D3D11 sessions with NR and NVIDIA FG can use this path. |
| **Latest FG route** | How the latest frame entered FG. Priming, busy, ineligible or unavailable can explain why no synthetic image appeared. |
| **Guides provided to FG** | Depth inputs bound for FG. Their presence alone cannot establish usable depth or a visible improvement. |
| **Saved running EXE** | Settings for the running game. **FG restart pending** compares mode, backend and reconstruction with the startup request. |

A large gap between **PC submissions** and **Distinct images** can indicate repeated images.
These counters measure PC activity. They cannot measure headset scanout or end-to-end latency.
Missing or inconsistent samples can show **unavailable**. The restart indicator does not cover
flow presets or NR model weights. Restart after changing either, even if the startup request matches.

## Controls and when they apply

| Control | Range or scope | When it applies |
| --- | --- | --- |
| Runtime | Stock VDXR or Custom VDXR | Next game launch |
| Enable NR | On or off | During play after saving |
| NR style (0–2) | Numbered style selection | During play after saving |
| NR strength, Local tone, Structure detail, Skin detail | 0–100 each | During play after saving |
| NR processing resolution (%) | 50–100% | During play after saving |
| NR coverage (%) | 0–100% requested, 10% effective minimum | During play after saving |
| NR model weights | Game profile only | Restart the game |
| FG mode, backend, requested reconstruction | Globals or game profile | Restart the game |
| NVIDIA flow preset | NVIDIA game profile only | Restart the game |
| CAS sharpening (%) | Globals only, 0–100% | During play after Apply |
| FSR render scale (%) | Globals only, 50–100% | Restart the game after Apply |

The NR sliders are disabled while NR is off. Global coverage and processing changes save after
a short pause while dragging. In game scope, click **Save game profile**. Check the status line
after a change. If a save fails, reopen the scope and verify the displayed values.

## NR coverage and processing

NR requires compatible NVIDIA hardware and your own compatible, licensed `nvngx_dlssnr.dll`
beside the host. Neither the runtime nor Controls includes or downloads NVIDIA NR binaries,
model weights, private FP8 components or third-party game or streaming binaries.

For compositor NR, start with 100% coverage and 80% processing. Compare with 100% processing
at the same game resolution. Check faces, hair, dark areas and motion before settling on a pair.

- **Coverage** selects a centered rectangle in each eye. A value of 95% selects 95% of the
  width and 95% of the height. The runtime preserves the original image and alpha outside it.
- **Processing** scales the width and height within that rectangle. At 95% coverage and 80%
  processing, the nominal work area is `(0.95 × 0.80)²`, about 58% of a full eye. Actual cost
  also depends on model work, scaling and synchronization.
- At reduced processing, the runtime reconstructs the result at native size. With partial
  coverage, the effect fades inside the crop boundary. Full coverage has no crop edge.
  At 100% processing the runtime uses native NR. Zero NR strength preserves the original RGB.

The sliders control compositor NR independently of game pixel density and FSR render scale.
On a supported native DLSS path that runs NR before upscaling, the game chooses the input size.
The appearance controls still apply. The displayed compositor percentages do not establish
the model's actual working dimensions on that path.

## NR model weights

Leave **NR model weights** at **Stock B** unless you have independently supplied the compatible
optional files. The two **StrongB** choices and **FP8 Two-pass-in-one** are per-game requests.
Selecting a name does not install a model or prove that it loaded.

Choose the game, change **NR model weights**, click **Save game profile** and fully restart the game.
Changing only the weights preserves all other inherited settings. If the optional files are missing
or incompatible, the runtime can fall back to Stock B or bypass NR. To return to the default,
choose **Stock B**, save and relaunch.

## Image quality

Select **Globals** with **Custom VDXR** active. Each **Apply** button saves only its own value.

- **CAS sharpening (%)** changes sharpening during play. Zero turns sharpening off.
- **FSR render scale (%)** changes the render scale per eye dimension. 100% is native.
  Restart the game after applying a change.

## Switch between stock and custom VDXR

Keep **VDXR** selected in Streamer. Close the game, choose **Stock VDXR** to use the official
runtime or **Custom VDXR** to use the separate installation, then relaunch. The choice saves
immediately and preserves NR, FG and controller settings. A running game keeps its loaded runtime.

A runtime-only installation changes the next-launch redirect and leaves SteamVR routes alone.
An optional prepared launch-library setup can also switch its matching routes and restart Streamer.
If prompted, reconnect the headset. The normal install does not prepare launch libraries.
See the [side-by-side guide](SIDE-BY-SIDE-RUNTIME.md).

Controls checks the managed host path and the adjacent manifest before selecting Custom VDXR.
An unfamiliar override is identified separately. The runtime selector uses the 64-bit
`HKEY_LOCAL_MACHINE\SOFTWARE\VirtualDesktop-OpenXR` key. Profiles and appearance settings use
`HKEY_LOCAL_MACHINE\SOFTWARE\Virtual Desktop, Inc.\OpenXR`.

## Scope and troubleshooting

- If a change has no effect, check the selected runtime, the running EXE path and the game's
  saved overrides. Native Oculus or OpenVR games may need a compatible translation path.
  See the [game routing guide](GAME-COMPATIBILITY.md).
- If settings are disabled, check **Custom VDXR** and the status line. Missing or invalid settings
  can show a fallback without overwriting the stored request. Invalid required settings can disable
  NR or FG. **Reset game profile** removes game overrides. A mismatched profile identity blocks edits
  and reset to protect another executable's settings.
- If motion shows ghosting or input feels delayed, compare with FG **Off** after a restart.
  You can leave NR enabled. For lost NR detail, try 100% processing or toggle NR off.
- Streaming codecs, bandwidth, display refresh and SSW remain in Virtual Desktop or headset settings.
  Removing the extracted Controls folder leaves the runtime and saved preferences in place.

## Build and local verification

A source build requires Windows x64, Python 3.13 and Tcl/Tk. Use a fresh output directory.
The full regression command also needs the Windows SDK **10.0.26100.0** with FXC.

```powershell
python -m venv bin/controls-build-env
bin/controls-build-env/Scripts/python -m pip install --require-hashes -r scripts/controls-build-requirements.txt
bin/controls-build-env/Scripts/python scripts/build-controls.py --output bin/controls-build
python -m unittest discover -s scripts/tests -v
```

The build produces a folder bundle, ZIP, source copies, license notices and `BUILD.json`.
The installed NR and VR libraries are excluded. To run the EXE's isolated check, open an
elevated terminal in the extracted folder and specify a new result path.

```powershell
.\VDXR-NR-FG-Controls.exe --self-test C:\Temp\vdxr-controls-test.json
```

A successful check exits with code 0 and writes a nonempty JSON result with `passed` set to `true`.
The process maps its settings to a temporary registry key and removes it afterward.
It does not load a graphics backend or change the machine's runtime settings.

The application is MIT licensed. Included Python, Tcl and Tk notices cover the bundled interpreter
and GUI components. See the [upstream Tcl notice](https://github.com/tcltk/tcl/blob/core-8-6-15/license.terms).
