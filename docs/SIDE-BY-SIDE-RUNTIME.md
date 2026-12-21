# Keep a custom runtime alongside Virtual Desktop Streamer

The bundled VDXR runtime has an upstream development hook that can forward OpenXR
loader negotiation to another runtime DLL. This keeps Streamer's official runtime
and manifest in place while a custom build lives in a separate protected folder.
It does not disable Streamer updates or replace the streaming backend.

## Required build and layout

Use an x64 **ReleaseBundle** build containing the self-redirect guard in
`virtualdesktop-openxr/framework/entry.cpp`. An older ReleaseBundle without this
guard will recursively follow its own redirect. Do not enable the hook for an
unguarded build. Switching to the standalone `Release` configuration also changes
the settings registry key and is not equivalent to this setup.

The installation uses:

```text
C:\Program Files\VDXR-NR-FG\OpenXR\
    virtualdesktop-openxr.dll
    vdxr-frame-generation.dll
    vdxr-frame-generation-standard.dll
    vdxr-frame-generation-auto.dll
    CUSTOM-RUNTIME.json
    nvngx_dlssnr.dll            (separately supplied, licensed NR component)
```

Keep the host, three FG modules and metadata together. The Auto module can switch multipliers
in one session. Fixed NVIDIA Standard uses the Standard module. Other fixed configurations
use the base module. Supply the licensed NR component separately if desired. Keep the folder
protected by normal Program Files permissions. Do not redirect to a build directory
that unprivileged programs can modify.

## Install from the release

Use the matching runtime and Controls ZIPs from the [Quickstart](NR-FG-QUICKSTART.md).
Verify both ZIPs against the release's checksums. The runtime package supplies the guarded DLLs
and their matching `CUSTOM-RUNTIME.json`.

1. Close VR games. Keep Virtual Desktop Streamer's **official** runtime installed.
   If you previously replaced its DLL with a community build, restore the original
   vendor backup or reinstall/update Streamer first. Otherwise the Stock choice
   would still run that replacement. Do not copy the new DLLs over Streamer's files.
2. Extract the runtime ZIP. Its four DLLs and `CUSTOM-RUNTIME.json` are at the ZIP
   root. Using File Explorer, create `%ProgramFiles%\VDXR-NR-FG\OpenXR` and copy
   those **five files** into it, accepting administrator access. Keep the normal
   Program Files permissions. For an existing managed installation, use the upgrade
   procedure below instead of overwriting it while a game is running.
3. If using NR, copy your separately supplied, compatible licensed
   `nvngx_dlssnr.dll` beside them. No NR DLL is included or downloaded. FG with NR
   off does not require it.
4. Open **64-bit PowerShell as Administrator** and run the following block. It
   verifies all four DLLs against the supplied metadata, then records the host
   location for Controls. It does not activate the redirect or change NR/FG
   settings. Stop on any error.

```powershell
$ErrorActionPreference = 'Stop'
if (![Environment]::Is64BitProcess) { throw 'Open 64-bit PowerShell as Administrator.' }
if (!(Get-Command Get-FileHash -ErrorAction SilentlyContinue)) {
    Import-Module (Join-Path $PSHOME 'Modules\Microsoft.PowerShell.Utility\Microsoft.PowerShell.Utility.psd1')
}
$hostPath = Join-Path $env:ProgramFiles 'VDXR-NR-FG\OpenXR\virtualdesktop-openxr.dll'
$manifestPath = Join-Path (Split-Path $hostPath) 'CUSTOM-RUNTIME.json'
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
$hostHash = (Get-FileHash -LiteralPath $hostPath -Algorithm SHA256).Hash.ToLowerInvariant()
if ($manifest.schema -ne 1 -or $manifest.self_redirect_guard -ne $true -or
    $manifest.host_sha256 -cne $hostHash) {
    throw 'The runtime host and metadata do not match. Recheck the download.'
}
$modules = @{
    'vdxr-frame-generation.dll'          = $manifest.fg_sha256
    'vdxr-frame-generation-standard.dll' = $manifest.standard_fg_sha256
    'vdxr-frame-generation-auto.dll'     = $manifest.auto_fg_sha256
}
foreach ($name in $modules.Keys) {
    $modulePath = Join-Path (Split-Path $hostPath) $name
    $actual = (Get-FileHash -LiteralPath $modulePath -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -cne $modules[$name]) { throw "Wrong or missing $name. Recheck the download." }
}
$base = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
    [Microsoft.Win32.RegistryHive]::LocalMachine,
    [Microsoft.Win32.RegistryView]::Registry64)
$key = $null
try {
    $key = $base.CreateSubKey('SOFTWARE\VirtualDesktop-OpenXR')
    $existing = $key.GetValue('custom_runtime_path')
    if ($existing -and $existing -ine $hostPath) {
        throw 'Another managed runtime is registered. Preserve it before changing this installation.'
    }
    $key.SetValue('custom_runtime_path', $hostPath, [Microsoft.Win32.RegistryValueKind]::String)
} finally {
    if ($key) { $key.Dispose() }
    $base.Dispose()
}
```

5. Extract the **whole** Controls ZIP and open `VDXR-NR-FG-Controls.exe`, keeping
   `_internal` beside it. Accept the administrator prompt. Choose **Custom VDXR**
   in the Runtime card, keep **VDXR** selected in Streamer, then launch a game
   through its supported VDXR route. For OFXR, turn VD's SSW off. For the first FG
   comparison, leave NR off and choose **OFXR 2× / NVIDIA**. To add NR with its separately supplied
   component, enable it, set processing resolution to **80%** and keep coverage at
   **100%**. Fresh NR settings use native 100%
   processing and NR off; installation preserves existing preferences.
6. To compare with the official runtime, choose **Stock VDXR** and relaunch the game.
   Runtime-only selection does not require restarting Streamer or Controls. Optional prepared
   launch-library selection can restart Streamer and ask you to reconnect the headset.

See the [Controls guide](NR-FG-CONTROLS.md) for live activity, saved profiles and the Runtime selector.

### Optional prepared launch libraries

The normal installation above does not create separate Stock/Custom launch libraries or convert
native game launch routes. Automatic NR/FG profiles remain separate: the custom runtime applies a saved
profile when its matching executable launches, without Controls staying open.

If an installation already has a protected, validated launch-library configuration, its compatible
Controls component can coordinate the launch routes and runtime selection. Close all VR games first;
follow the resulting restart/reconnect status. Keep the whole Controls package, including its helper
and source folders. Runtime selection alone does not establish that this optional setup exists.

Use Controls from the same Windows account that prepared the launch libraries, accepting its
administrator prompt in that account. Streamer can run either under your account or through
Virtual Desktop's verified SYSTEM service in your desktop session. Process checks support both
arrangements. A restart starts from your normal desktop session; Virtual Desktop may then broker
the resulting process through its service. A different account or an unverified process is rejected.

The packaged metadata has schema `1`, `self_redirect_guard: true`, the exact host
`host_sha256`, `fg_sha256`, `standard_fg_sha256`, `auto_fg_sha256` and `source_revision`. It binds the guarded DLL to the supplied
metadata; it is not a digital signature. Do not manufacture this marker for an
older DLL or copy it from a different build. The Controls app checks the hash
without loading runtime code. `source_revision` identifies the publication snapshot,
not necessarily the source compiled into the supplied DLL. The corresponding-source
ZIP includes `SOURCE-MANIFEST.json` and `HOST-BUILD.json` for the retained inputs.
Read `BUILD-SOURCE.md` for the build recipe and its limits. Controls
retains its own original build provenance.

### Upgrade an existing managed installation

Close all VR games, select **Stock VDXR** in Controls, then close Controls. Back up the existing
external host, all existing FG DLLs and `CUSTOM-RUNTIME.json`. Copy all four DLLs and the manifest
from the matching new runtime package into the custom OpenXR folder. Preserve the separately licensed NR DLL
and the folder's permissions. Existing executable-bound NR/FG profiles are preserved.
If no processing preference exists, NR uses native 100% processing. Extract the new Controls app
into a fresh folder and update your shortcut to its EXE. The saved `custom_runtime_path` remains valid
when the installation path stays the same. Rerun the registration block above to check all four DLLs.
Select Custom, restart Streamer, then reconnect the headset and launch a game.

## Selection

The 64-bit registry value is:

```text
Key:   HKEY_LOCAL_MACHINE\SOFTWARE\VirtualDesktop-OpenXR
Name:  redirect_to
Type:  REG_SZ
Value: C:\Program Files\VDXR-NR-FG\OpenXR\virtualdesktop-openxr.dll
```

The setup above records `custom_runtime_path` at that key and places
`CUSTOM-RUNTIME.json` beside the host DLL. The updated NR/FG Controls app uses
that metadata to verify the guarded installation before enabling Custom VDXR.
It retains this installation information when Stock VDXR removes `redirect_to`.

For normal use, select **Stock VDXR** or **Custom VDXR** in the Controls app's
Runtime card. Changes save immediately. Streamer and the Controls app can stay
open; an already running game keeps its loaded runtime until it exits. The
dropdown in Streamer remains Automatic / SteamVR / VDXR; no fourth menu entry is
registered by this arrangement.

Setting it requires administrator access. Close VR games before changing the
selection. Keep **VDXR** selected in Streamer. Leave the official OpenXR DLLs,
runtime JSON files, Streamer installation `Path`, and Khronos `ActiveRuntime`
registration unchanged. Do not run `Install-Runtime.ps1` for this arrangement.

Normal launches that already reach VDXR enter the official bundled runtime, which
hands off to the external DLL. The external build detects its own negotiation
export and continues locally instead of redirecting again. Its streaming backend
is still loaded from the installed Virtual Desktop Streamer.

ReleaseBundle continues to read NR, FG and controller settings from the existing
`HKEY_LOCAL_MACHINE\SOFTWARE\Virtual Desktop, Inc.\OpenXR` key. The NR/FG Controls
app needs no settings migration. Existing native Oculus or SteamVR routes are not
automatically converted into OpenXR by this hook.

## Updates and verification

Streamer can update its own files without overwriting the external folder. This is
a source-implemented development hook, not a promise that every future Streamer
version will support every older custom runtime. The official runtime forwards
only when the target exports the required entry points and its `getVersion()` is
at least the official runtime's version. A newer official runtime can therefore
decline the redirect and use stock VDXR.

After an update, verify the selected dispatch module and actual game process use
the external DLL. File presence or a saved registry value alone does not establish
that the custom runtime loaded. Check that the FG module and NR component are
also available before judging their output. Preserve NR coverage at 100% and the
existing appearance settings when testing this configuration.

## Return to stock

Close VR games. Remove only the `redirect_to` value from the 64-bit key above, or
restore its prior value if one existed. The next VDXR launch uses the official
runtime. No runtime DLL replacement or NR/FG settings reset is required. Keep the
external files until no process is using them.
