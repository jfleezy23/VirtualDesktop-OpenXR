# Try VDXR NR and OFXR frame generation

The [Windows x64 release 2026.12.25.1](https://github.com/jfleezy23/VirtualDesktop-OpenXR/releases/tag/nr-fg-2026.12.25.1)
pairs the custom VDXR runtime with **Controls 2026.12.25.1**. You can use PC-side frame generation (FG)
with or without neural rendering (NR). **Auto (experimental)** is optional. You can try it in one game
while keeping your other games on their existing settings.

## Before installing

Connect your headset through Virtual Desktop and its Windows Streamer. Use a compatible OpenXR game,
current graphics drivers with the Vulkan loader and the
[Microsoft Visual C++ v14 x64 Redistributable](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist/).
Controls runs without a separate Python installation.

**You can start with NR off.** NR requires compatible NVIDIA hardware and a separately supplied,
licensed `nvngx_dlssnr.dll`. The release supplies no NVIDIA NR DLL, model weights, FP8 package
or third-party game or streaming binaries. Controls does not download them.

## Install once

1. Close VR games. Download both ZIPs from the
   [release](https://github.com/jfleezy23/VirtualDesktop-OpenXR/releases/tag/nr-fg-2026.12.25.1)
   and verify them against the published SHA-256 checksums.
   - `VDXR-NR-FG-Windows-x64-2026.12.25.1.zip` contains the runtime.
   - `VDXR-NR-FG-Controls-Windows-x64-2026.12.25.1.zip` contains Controls build **2026.12.25.1**.
2. Follow the [side-by-side setup](SIDE-BY-SIDE-RUNTIME.md) to install and register the runtime.
   Keep **all five files below together** in `%ProgramFiles%\VDXR-NR-FG\OpenXR`.
   Leave Streamer's official files in place. For an upgrade, back up the old set and replace it as a unit.

   ```text
   virtualdesktop-openxr.dll
   vdxr-frame-generation.dll
   vdxr-frame-generation-standard.dll
   vdxr-frame-generation-auto.dll
   CUSTOM-RUNTIME.json
   ```

3. If you use NR, place your compatible licensed `nvngx_dlssnr.dll` beside the host.
   Preserve your independently supplied NR files when upgrading.
4. Extract the **entire Controls ZIP** into its own folder. Keep `_internal` beside
   `VDXR-NR-FG-Controls.exe`. Open the EXE and accept the Windows administrator prompt.
   This unsigned community app edits settings. It does not install the runtime.
5. Restart Streamer after replacing runtime files and reconnect the headset. Select **VDXR** in
   Streamer and **Custom VDXR** in Controls. The runtime selection applies on the next game launch.
   Keep your usual game launch commands and shortcuts.

## First comparison

1. Turn **SSW Off** in Virtual Desktop and disable any separate FG layer.
2. Under **Settings scope**, choose a saved game or click **Add game EXE…** and pick the executable
   that renders the game. Leave **Enable NR** off for this comparison.
3. Under **Frame generation**, choose **OFXR 2×**, **NVIDIA (default)** and **Standard**.
   This combination uses color only and works without game depth. Click **Save game profile**.
4. Launch the game normally. Check both eyes, controller response, moving objects and head turns.
   Compare with **Off** in the same scene. Save and relaunch after each FG change.

If you want a default for games without overrides, choose **Globals**. Global NR and FG settings
save automatically. A fresh setup starts with NR and FG off, NVIDIA selected, **Depth assist** as
the default reconstruction request and both NR percentages at 100%. Upgrading preserves saved settings.

![Example NR and FG settings in Controls](images/controls-overview.png)

*Earlier Controls layout. The current Mode menu also offers Auto on a verified installation.*

## Try Auto for one game

Use Auto when frame rate changes substantially between scenes. A fixed multiplier is easier to compare
when a game runs steadily or when you want consistent controller response.

1. Select the game in **Settings scope**. Under **Frame generation → Mode**, choose
   **Auto (experimental)**. Keep **NVIDIA (default)** and **Standard** for a first comparison.
2. Click **Save game profile**, then fully close and relaunch the game.
3. Play through a demanding scene and a lighter one. In **Live runtime**, look for **Configured FG Auto**,
   then compare **effective FG**, **PC submissions** and **Distinct images**.

Auto tops out at **3×**. With NR off, it starts at 2× at 90, 96 and 100 Hz and at 3× at
120 and 144 Hz. It can also try native rendering. With NR on, it starts at 3× and can try 2×.
The runtime checks gameplay over several seconds and keeps the proven mode through loading screens.
For a direct comparison, select **OFXR 3×**, save and relaunch the same scene. Fixed **4×** remains
available manually with NR on or off.

It can return to a lower multiplier when additional frames make the real image too old.
A higher submission rate can come with more latency, repeated images or visible artifacts.
No multiplier guarantees the headset's refresh rate. For steadier timing, switch back to a fixed
mode or **Off**, save the profile and relaunch.

If Auto is missing, check **Custom VDXR**, the matching host, Auto DLL and manifest, then reopen
Controls. Keep all three FG DLLs installed. The [Controls guide](NR-FG-CONTROLS.md#frame-generation-modes)
explains how the runtime chooses among them.

## Add NR

With the licensed component installed, select **Enable NR**. For compositor NR, start with
**NR coverage (%)** at **100** and **NR processing resolution (%)** at **80**.
Compare 80% with 100% processing at the same game resolution. Keep **coverage at 90% or higher**
to use compositor NR with FG. The processing percentage can be lower.

Save any game-profile changes. The NR switch, appearance and both percentages can update during play.
Keep **NR model weights** at **Stock B** unless you already have the compatible optional files.
Changing weights requires a game restart. See the [Controls guide](NR-FG-CONTROLS.md#nr-model-weights).

## Check the game's route

The Virtual Desktop overlay can confirm that the game uses VDXR. To check the custom session, select
the running game in [Live runtime](NR-FG-CONTROLS.md#live-runtime-status) and allow two samples for rates.
Look for **NR active** or **synthetic active**. The PC counters cannot tell you which images the headset
displayed. Controls can be closed during play.

A game that uses OpenVR or a native Oculus API may need a compatible translation path.
See the [game routing guide](GAME-COMPATIBILITY.md). Selecting VDXR leaves separate SteamVR routes alone.

## If something looks wrong

- **Changes have no effect.** Check the running game's full EXE path. A saved profile overrides Globals.
  Use **Reset game profile** to restore inheritance, or edit and save the matching profile.
- **Motion looks unstable.** Choose **Off** under Frame generation, save and relaunch. NR can stay on.
- **NR loses detail.** Return processing to 100% at the same coverage, or turn NR off for comparison.
- **Custom VDXR fails to load.** Close the game and select **Stock VDXR**. Check the
  [side-by-side guide](SIDE-BY-SIDE-RUNTIME.md) before trying Custom again.
  Restore Streamer's official files first if an older installation replaced them.

## Source and licenses

The host retains its MIT license. The FG modules include OFXR code under LGPL-3.0 and retain AMD
FidelityFX and NVIDIA interface notices. See the
[module notice](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.12.25.1/nr-frame-generation/NOTICE.md)
and the corresponding source in the release. Thanks to
[janblade's F5 project](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass) for the spatial
and perceptual transfer inspiration and to [Björn Ottosson](https://bottosson.github.io/posts/oklab/)
for the Oklab transforms. The runtime implementation was written independently.
