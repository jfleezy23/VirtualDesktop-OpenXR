# VDXR with neural rendering and Auto frame generation

Run compatible OpenXR games through Virtual Desktop on Windows. This community fork adds optional
neural rendering (NR), **OFXR 2×, 3× and 4× frame generation** and profiles for individual games.

**New in 2026.12.20.1** · [Auto FG](docs/NR-FG-CONTROLS.md#when-to-use-auto) can adjust the multiplier
during play. Try it on one game or keep using a fixed rate. NR and FG work independently.

**[Download NR + OFXR for Windows](https://github.com/jfleezy23/VirtualDesktop-OpenXR/releases/tag/nr-fg-2026.12.20.1)** ·
[Install and try it](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.12.20.1/docs/NR-FG-QUICKSTART.md) ·
[Controls guide](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.12.20.1/docs/NR-FG-CONTROLS.md) ·
[Game routing help](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.12.20.1/docs/GAME-COMPATIBILITY.md)

[Runtime ZIP](https://github.com/jfleezy23/VirtualDesktop-OpenXR/releases/download/nr-fg-2026.12.20.1/VDXR-NR-FG-Windows-x64-2026.12.20.1.zip) · [Controls ZIP](https://github.com/jfleezy23/VirtualDesktop-OpenXR/releases/download/nr-fg-2026.12.20.1/VDXR-NR-FG-Controls-Windows-x64-2026.12.20.1.zip)

## Choose a starting point

| Goal | Settings |
| --- | --- |
| A predictable first comparison | **OFXR 2×**, NVIDIA, Medium, Standard, NR off |
| Vary the multiplier as scenes get heavier | **Auto (experimental)** in the game's profile |
| Add neural rendering | Supply the licensed NR component, enable NR and try 100% coverage at 80% processing |
| Compare with the original picture | Turn NR and FG off, save the profile and relaunch |

**Auto** usually starts at 3×, tries less generation when the game can sustain it and uses 4× only under
heavier load. With NR off it can also try native rendering. The new recovery path helps keep fresh
stereo images moving when NR finishes late. [Read the results and limits](docs/releases/2026.12.20.1.md#what-we-measured).

**Controls 2026.12.20.2** shows the configured and effective modes separately. Choose the actual game EXE,
set **Frame generation → Mode**, then **Save game profile**. Profiles override Globals. A per-game model
choice is optional. Keep **Stock B** unless you already have the additional files.

**Upgrade the complete set** of four runtime DLLs and the manifest together. The Auto and fixed NVIDIA
Standard modes use separate modules. Install the matching Controls app to see the Auto option.
[Follow the upgrade instructions](docs/SIDE-BY-SIDE-RUNTIME.md#upgrade-an-existing-managed-installation).

**Compositor NR processing resolution (50–100%)** and **coverage (10–100%)** are independent.
For FG with compositor NR, keep coverage at **90% or higher**. Supported combinations include mixed
settings such as **95% coverage / 80% processing** or **90% / 85%**. Reduced processing reconstructs NR inside the
selected coverage at native output size. Game pixel density and saved face/hair/detail controls stay separate.
Fresh settings remain **NR Off, FG Off, 100% processing and 100% coverage**. See the
[release notes](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.12.20.1/docs/releases/2026.12.20.1.md)
for upgrade details.

![VDXR NR/FG Controls illustration](https://raw.githubusercontent.com/jfleezy23/VirtualDesktop-OpenXR/nr-fg-2026.12.20.1/docs/images/controls-overview.png)

*Earlier layout. The [game picker and profile guide](docs/NR-FG-CONTROLS.md#automatic-game-profiles) shows how to save per-game presets.*

## What you need

- A Windows x64 PC, the headset version of [Virtual Desktop](https://www.vrdesktop.net/) and its installed Streamer.
- A game that reaches VDXR through OpenXR. Steam or Oculus ownership alone does not establish compatibility.
- For NR: compatible NVIDIA hardware and a separately supplied, compatible licensed `nvngx_dlssnr.dll` beside the host DLL in `%ProgramFiles%\VDXR-NR-FG\OpenXR`.
  **No proprietary NR DLL or neural model is included or downloaded.** NR was tested on an RTX 4090;
  support for every NVIDIA GPU is not established. FG with NR off does not need the NR component.
- Current graphics drivers and the [Microsoft Visual C++ v14 x64 Redistributable](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist/).
  The standalone Controls package needs no Python installation.

This uses Virtual Desktop's Windows streaming connection. It does not install a Steam Frame or ALVR streaming
runtime; Frame Launcher's existing SteamVR route remains separate.

## Try it

1. Download the dated **runtime** and **Controls** ZIPs from the
   [release](https://github.com/jfleezy23/VirtualDesktop-OpenXR/releases/tag/nr-fg-2026.12.20.1).
   Follow the [dated quickstart](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.12.20.1/docs/NR-FG-QUICKSTART.md)
   to install the matching runtime DLLs and metadata in `%ProgramFiles%\VDXR-NR-FG\OpenXR`.
   Streamer's original files stay in place.
2. Extract the **entire** Controls ZIP, keep `_internal` beside the EXE, and run **VDXR-NR-FG-Controls.exe**.
   Select **Custom VDXR** there and **VDXR** in Streamer. Turn Virtual Desktop's **SSW Off** for OFXR.
3. Choose **Globals**, or use **Add game EXE…** for the actual game executable. For a first FG comparison, leave NR
   off and select **OFXR 2× / NVIDIA / Standard**. NVIDIA flow uses **Medium** by default. In game scope,
   click **Save game profile**. A saved game
   profile takes precedence over Globals. Existing preferences survive installation.
4. Relaunch the game after changing runtime, FG mode, backend or reconstruction request. Check both eyes,
   controllers and head motion. Then try Auto or compare 3× and 4× separately. To add NR, supply the licensed component
   and enable NR. For compositor NR, try **100% coverage / 80% processing** with FG.
   Saved NR controls remain adjustable during play. For early optical flow, use a compatible D3D11 game and
   look for the **used** count under **Early prepared / used** in **Live runtime** to rise.

If the game still uses SteamVR or native Oculus, follow the
[game routing guide](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.12.20.1/docs/GAME-COMPATIBILITY.md).
Some titles need a compatible translation layer or a title-specific fix; routing to VDXR does not guarantee an NR
visual benefit. If interpolation is unsuitable, choose **FG Off**, save if editing a game profile, and restart.
To return to the official runtime,
close the game, select **Stock VDXR**, then launch again.

## Branches and development

[Download the latest release](https://github.com/jfleezy23/VirtualDesktop-OpenXR/releases/latest) for the Windows runtime and Controls.
All development and releases use [`main`](https://github.com/jfleezy23/VirtualDesktop-OpenXR/tree/main).
The [`stable` branch](https://github.com/jfleezy23/VirtualDesktop-OpenXR/tree/stable) preserves the legacy Standard runtime for reference.

To rebuild a dated NR/FG release, use the corresponding-source ZIP attached to that release. It contains the sources
used for the shipped binaries. The guides describe the current controls. Illustrations show an earlier layout.

For source builds, start with [CONTRIBUTING.md](CONTRIBUTING.md). NR/FG build requirements and regression scope are
in the [dated FG development guide](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.12.20.1/tests/frame-generation.md).
Binary downloads include matching corresponding source and license notices; branch source may advance later.

## Credits and licenses

This fork is maintained by [jfleezy23](https://github.com/jfleezy23) and builds on [VirtualDesktop-OpenXR](https://github.com/mbucchia/VirtualDesktop-OpenXR).
Thanks to **Matthieu Bucchianeri**, **Guy Godin**, **Kyle Hendry**, and the Virtual Desktop team for the original runtime
and platform. Their authorship, the runtime's [MIT license](LICENSE), and inherited [third-party notices](THIRD_PARTY)
are retained. Additional upstream contributors include Vladimir Dranyonkov, Sarah Heinzen, Jonas Holderman,
Heather Kemp, Mathias Peter Nordskog and Pavel Skakov. The accessibility contributions were sponsored by Microsoft.

Thanks to **janblade** for [F5 Superior Scaling in OptiScaler DLSSNR Multipass](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass),
which inspired the spatial and perceptual-transfer approach. This runtime's implementation is independently
written using [Björn Ottosson's published Oklab transforms](https://bottosson.github.io/posts/oklab/).
No F5 GPL implementation was copied; this is not F5's full temporal pipeline.

The optional synthesis module builds on [djules75/OFXR-Bridge](https://github.com/djules75/OFXR-Bridge) and includes
**LGPL-3.0** code. AMD FidelityFX and NVIDIA interface notices accompany it. See the
[module notice](https://github.com/jfleezy23/VirtualDesktop-OpenXR/blob/nr-fg-2026.12.20.1/nr-frame-generation/NOTICE.md)
for component terms and corresponding source. The runtime's MIT license does not replace those terms.

This is an independent community project, provided as-is, with no Khronos conformance claim. For original runtime
documentation, visit the [upstream wiki](https://github.com/mbucchia/VirtualDesktop-OpenXR/wiki).
Support its author through [Matthieu's GitHub sponsorship page](https://github.com/sponsors/mbucchia).
