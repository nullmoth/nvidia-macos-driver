# Wine / CrossOver native NVK

This runtime lets compatible x64 Wine builds send Vulkan directly to this
driver's native NVK renderer. For D3D11 games, the included DXVK DLLs translate
D3D11 to Vulkan first:

| Provider | Game rendering path |
|---|---|
| DXVK + MoltenVK | D3D11 → DXVK → Vulkan → MoltenVK → Metal → NVMTL → NVK → NVIDIA GPU |
| DXVK + native NVK | D3D11 → DXVK → Wine's Vulkan bridge → native NVK → NVIDIA GPU |

It removes MoltenVK's Vulkan-to-Metal conversion and NVMTL's Metal/AIR-to-SPIR-V
translation from game rendering. Wine, DXVK and NVK shader compilation remain.
Finished frames are copied on the GPU into a Metal drawable for macOS presentation;
this is not zero-copy, but it does not read back/upload pixels through the CPU.
Fewer translation stages can reduce conversion overhead. A controlled FPS gain
over MoltenVK has **not** been measured.

## Requirements

- This fork's driver and a matching Wine/NVK runtime, on Intel macOS **15.5+** or
  **Tahoe 26**, with a supported NVIDIA GPU.
- An **x64 Windows D3D11 or D3D12** game and a compatible macOS Wine Vulkan
  bridge. D3D12/DLSS require the matching new provider. 32-bit games, HDR and
  cross-process external GPU-handle sharing are not supported by this integration.
- The matching `d3d11.dll` and `dxgi.dll` from the driver provider. DXVK **3.2**
  includes the shared-resource fixes previously carried by the 3.1.1 fork.

**Verified:** ZZZ and Honkai: Star Rail Global D3D11 gameplay on RTX 2060 SUPER /
Tahoe 26.7.1 using YAAGL's Wine 11.0-1 build, including characters, scenery,
UI and FPS overlay. Windows Vulkan readback/presentation and D3D11
depth/blend/shared-texture probes also pass.
Genshin Impact startup and in-world rendering are also user-confirmed on an
RTX 4060 Laptop GPU with **Steam Patch and Timeout fix enabled**; the screenshot
shows native NVK/Mesa 26.3.0-devel, characters, scenery and UI.
CN gameplay, commercial CrossOver releases, other Wine builds
and physical Sequoia hardware have **not** been qualified.

**D3D12/DLSS require the 2.6.4 Wine/NVK provider or newer.** Older D3D11-only
providers cannot use these features. ZZZ D3D12 and DLSS
Quality are confirmed on RTX 2060 SUPER / Tahoe 26.7.1;
the instructions below continue to use the verified D3D11 route.

## Setup with YAAGL

1. Install the matching driver and extract [YAAGL NVK](https://github.com/HighDelay/yaagl-nvk/releases).
2. Open the game's supplied Start command; use the NVIDIA NVK backend.
3. For ZZZ, Settings → Game exposes **D3D12 (vkd3d-proton)** and **DLSS support**
   separately. Both default off. YAAGL's DLSS setting requires D3D12 and an RTX GPU;
   select the actual DLSS quality inside the game. The launcher installs the
   matching components in its private prefix and registers NGX with backups.
4. Settings → General → **DXVK / NVK HUD** controls the overlay on the next
   game launch. D3D11 uses DXVK's device/FPS/frame-time HUD; D3D12 uses the
   native presentation FPS/ms box.
5. YAAGL NVK 0.2.1 defaults **Steam Patch** and **Timeout fix** on for ZZZ and GI;
   keep both off for the verified HSR configuration. Existing saved choices stay
   in place; use **Apply Recommended Settings** to update an older GI profile.
   Launch through YAAGL's full patch/preparation flow. A direct
   `wine steam.exe Game.exe` shortcut is
   not equivalent and crashed during testing. GI/HSR retain their D3D11 routes.

YAAGL takes NVK, DXVK, vkd3d and NGX/NVAPI from the installed driver provider.
Its archives contain no graphics runtime or Wine. Wine downloads on first setup.
Old driver providers continue to work for D3D11, but requested new features fail
with an update message before prefix DLLs are changed.

## Wine MSync

Use **`WINEMSYNC=1`** with a macOS Wine build that supports Mach-based
synchronization. The verified YAAGL Wine 11.0-1 build supports MSync and does
not implement the older `WINEESYNC` setting. YAAGL NVK 0.2.1 enables MSync for
all launchers, from prefix initialization and registry helpers through games
and wineserver commands; its Start command needs no extra environment override.

For standalone Wine or a compatible CrossOver build, set `export WINEMSYNC=1`
in the dedicated launch shell **before the first Wine command**. Keep it set for
prefix setup, DLL/NGX setup or restore helpers, prerequisites and game launches.
The examples below use that shell setting. Do not start the same prefix with
different synchronization modes at once. Before switching, close its applications
and stop only that prefix's matching wineserver, for example
`env WINEPREFIX="$nvk_prefix" /path/to/matching/wineserver -k`.
For CrossOver, use its bottle's **Quit All Applications** command first.

In the user's ZZZ D3D11/DXVK comparison on RTX 2060 SUPER / Tahoe 26.7.1 /
Wine 11.0-1, enabling MSync and restarting the session changed the reported
**1080p High** range from **41–50 FPS to 60–74 FPS**. Logs and process samples
confirmed MSync was active. This is a user-reported comparison, not an automated
benchmark or a guaranteed gain for every game. It does not qualify commercial
CrossOver; check that its selected Wine build supports MSync.

## Wine presentation resource reuse

Wine/NVK frontends built from the current source reuse completed presentation
resources by default. This takes effect with an updated driver/provider; updating
YAAGL alone does not change an older provider. No launcher setting is required.

For troubleshooting, set `export WINE_NVK_PRESENT_REUSE=0` in the launch shell
before starting Wine or YAAGL, then restart the game. Unset the variable to restore
the default. The bridge reads it when creating a Vulkan device. This option is
specific to the Wine frontend. Minecraft's frontend uses `NULLMOTH_PRESENT_REUSE`.

Reuse retains up to three completed IOSurface imports and their command resources,
with a 128 MiB allocation limit per swapchain. It releases the drawable after every
present and keeps the GPU completion wait. See the
[measurement and validation details](README.md#wine-presentation-resource-reuse).

## Asynchronous Wine presentation

Updated Wine/NVK providers present through a bounded worker by default when a
separate copy queue is available. The worker acquires drawables and waits for the
GPU copy while application submissions continue. It retains at most two jobs;
GPU completion, publication ordering and timeout quarantine remain required.
With VSync off, the worker can replace an older pending frame with a newer
frame. The game does not wait for that frame's rendering to finish. The worker
paces copies to the display refresh, and immediate swapchains get at least four
images. Set `export NULLMOTH_PRESENT_MAILBOX=0` before launching Wine to keep
ordered presentation for immediate swaps. `NULLMOTH_MAILBOX_SYNC=1` restores the
rendering wait. `NULLMOTH_MAILBOX_VSYNC=0` removes the display pacing.

For troubleshooting, set `export WINE_NVK_ASYNC_PRESENT=0` before launching Wine
or YAAGL, then restart the game. Unset it to restore the default. The synchronous
fallback also applies when there is no separate copy queue or worker creation
fails. No YAAGL update or per-game setting is required. This setting is independent
of `WINEMSYNC=1` and `WINE_NVK_PRESENT_REUSE`.

See the [behavior and measurement limits](README.md#asynchronous-wine-presentation).

## Standalone Wine

Install a driver release that includes the Wine/NVK runtime, or extract a matching
standalone runtime. Driver packages install the compact provider at
`/Library/GPUBundles/nvmtl/wine`. It contains the libraries and DXVK pair, **not
Wine itself**. YAAGL downloads its Wine installation separately on first setup.
Close applications in the prefix before installing or restoring the DLL pair.

Download **Wine Crossover 11.0-1 osx64** from
[YAAGL's Wine releases](https://github.com/yaagl/anime-game-wine/releases).
Choose the [unsigned release](https://github.com/yaagl/anime-game-wine/releases/tag/wine-crossover-11.0-1):
`wine-crossover-11.0-1-osx64.tar.xz` (without `-signed`), SHA-256
`6695910d290505712177c48db1963d9028a2f73efe3199d1cb94d7e15cf645d7`.
Extract the complete archive into a dedicated folder and keep its `wine/bin`,
`wine/lib` and `wine/share` directories together. Use the extracted `wine/bin/wine`;
this unsigned option needs no manual re-signing step or YAAGL-NVK download.

The [signed release](https://github.com/yaagl/anime-game-wine/releases/tag/wine-crossover-11.0-1-signed)
is also available. YAAGL's automatic setup and the game validation described above
use that archive with YAAGL's private-loader preparation; the unsigned archive
has not been separately retested here.

Create a dedicated 64-bit prefix with this Wine executable:

```sh
nvk_runtime=/Library/GPUBundles/nvmtl/wine
nvk_wine_root=/absolute/path/to/extracted/wine
nvk_wine="$nvk_wine_root/bin/wine"
nvk_prefix="$HOME/Library/Application Support/Wine/NVK"
export WINEMSYNC=1
"$nvk_runtime/bin/nvk-runtime" check "$nvk_runtime"
env WINEPREFIX="$nvk_prefix" WINEARCH=win64 "$nvk_wine" wineboot.exe --init
"$nvk_runtime/bin/nvk-runtime" install "$nvk_runtime" "$nvk_prefix"
```

Install any game prerequisites in this same prefix. YAAGL also prepares
title-specific Wine certificate prerequisites; games that need its patch/setup
flow should continue using that launcher. For standalone use, launch a D3D11
executable with the runtime selected **for this process only**:

```sh
cd /absolute/path/to/game
env WINEPREFIX="$nvk_prefix" \
  DYLD_LIBRARY_PATH="$nvk_runtime/lib" \
  WINEDLLOVERRIDES='d3d11,dxgi=n' \
  DXVK_CONFIG='dxvk.enableDescriptorBuffer = False' \
  DXVK_HUD='devinfo,fps,frametimes,scale=1.25' \
  DXVK_LOG_LEVEL=info DXVK_LOG_PATH="$nvk_prefix" \
  "$nvk_wine" ./Game.exe
```

Select the game's D3D11 renderer if it offers several backends. Append unrelated
DLL overrides to `WINEDLLOVERRIDES` if your game needs them. Remove game-local
`d3d11.dll` / `dxgi.dll` overrides from this test setup, or they may supersede the
matched system32 pair. Do not mix DXMT/D3DMetal/ReShade DLLs into this NVK setup.

Keep `dxvk.enableDescriptorBuffer = False`: the tested descriptor-buffer path
rendered scenery but lost ZZZ characters and HUD text; descriptor sets fixed both.
Use `DXVK_HUD=0` to hide the overlay. Do not export `DYLD_LIBRARY_PATH` globally or
replace Wine's/CrossOver's installed MoltenVK library.

## CrossOver — opt-in compatibility test

Commercial CrossOver is **not tested**. Its Wine version, library validation or
Vulkan loader may differ; these steps describe a scoped test, not guaranteed
compatibility with every release. If it still loads MoltenVK or rejects the
provider, use the Wine archive linked in [Standalone Wine](#standalone-wine)
rather than modifying CrossOver.app.

1. Duplicate the game's **64-bit** bottle for the NVK test. Close its applications.
2. Select **Wine** as its graphics backend (or disable the DXVK/DXMT/D3DMetal
   toggles on older releases), so CrossOver does not install a different DLL pair.
3. From the bottle, use **Open Shell**. CodeWeavers documents this under
   [Bottle Commands](https://support.codeweavers.com/en_US/crossover-mac-user-guide).
   Keep that shell's CrossOver environment and use the actual bottle directory
   shown by CrossOver if your bottles are stored elsewhere.
4. In that shell, install the runtime DLLs and launch through CrossOver's Wine:

```sh
nvk_runtime=/Library/GPUBundles/nvmtl/wine
nvk_bottle='My Game NVK'
nvk_prefix="$HOME/Library/Application Support/CrossOver/Bottles/$nvk_bottle"
nvk_cx_wine='/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wine'
export WINEMSYNC=1
"$nvk_runtime/bin/nvk-runtime" install "$nvk_runtime" "$nvk_prefix"
cd "$nvk_prefix/drive_c/path/to/game"
env WINEPREFIX="$nvk_prefix" \
  DYLD_LIBRARY_PATH="$nvk_runtime/lib" \
  WINEDLLOVERRIDES='d3d11,dxgi=n' \
  DXVK_CONFIG='dxvk.enableDescriptorBuffer = False' \
  DXVK_HUD='devinfo,fps,frametimes,scale=1.25' \
  DXVK_LOG_LEVEL=info DXVK_LOG_PATH="$nvk_prefix" \
  "$nvk_cx_wine" --bottle "$nvk_bottle" --cx-app ./Game.exe
```

Change the app path if CrossOver is installed elsewhere. Continue using this
scoped command for the NVK test; an ordinary GUI launch does not select this
provider automatically. No CrossOver installation files are replaced.

## D3D12 and DLSS

First complete [Standalone Wine](#standalone-wine) or the
[CrossOver setup](#crossover--opt-in-compatibility-test) above, including prefix
initialization, the matched DXVK pair and the native-provider launch environment.
This section adds optional D3D12/DLSS components; it does not replace that setup.
Keep `WINEMSYNC=1` exported in the same launch shell for the setup/restore helpers
and game commands below.

These commands require a driver provider that reports `supports_d3d12: true`
and, for DLSS, `supports_dlss: true` (2.6.4 Wine/NVK or newer). A launcher update
alone cannot add them to an older provider. Use a separate initialized
64-bit prefix or duplicate bottle and close its applications before setup.

### D3D12

Keep the `nvk_runtime`, `nvk_prefix` and `nvk_wine` variables from the Wine setup
above. Install both the existing DXGI dependency and the matched D3D12 pair:

```sh
"$nvk_runtime/bin/nvk-runtime" install-d3d12 "$nvk_runtime" "$nvk_prefix"
cd /absolute/path/to/game
env WINEPREFIX="$nvk_prefix" \
  DYLD_LIBRARY_PATH="$nvk_runtime/lib" \
  WINEDLLOVERRIDES='d3d11,dxgi,d3d12,d3d12core=n' \
  VKD3D_CONFIG=nodxr WINE_NVK_HUD=fps,frametimes DXVK_HUD=0 \
  "$nvk_wine" ./Game.exe
```

Choose the game's D3D12 backend and its own launch arguments. ZZZ's verified
YAAGL route uses `-use-d3d12` and removes `-force-d3d11`. These generic commands
supply graphics components; they do not replace a game's required launcher,
patches or other setup. Ray tracing is disabled for this tested configuration.

Providers containing vkd3d-nvk `3.1-nvk.2` select descriptor sets automatically
for NVK on macOS. This avoids the missing ZZZ player character seen with
descriptor buffers; no extra environment variable or YAAGL update is needed.
Other drivers and Wine hosts retain their existing binding path. The
`skip_driver_workarounds` diagnostic option bypasses this policy and upstream's
other driver workarounds; keep it unset for normal play. The patched pair is
part of the locally staged driver candidate, pending complete package testing.

When updating an existing D3D12 prefix from the earlier DLL pair, close the
game and launcher first. Restore the previous helper-managed setup once using
the matching prefix and Wine executable:

```sh
"$nvk_runtime/bin/nvk-runtime" restore "$nvk_runtime" "$nvk_prefix" "$nvk_wine"
```

Then reopen YAAGL and launch normally; it installs the updated provider pair.
For YAAGL, `nvk_prefix` is its `launcher-data/wineprefix-nvk` directory and
`nvk_wine` is its `launcher-data/wine-nvk/bin/wine` executable. Standalone users
can rerun `install-d3d12`, or `install-dlss` when applicable. The restore preserves
the original-file backups and registry rollback rules; it briefly restores
the original DXVK files before the same driver-supplied DXVK pair is reapplied.
No launcher update is required. An already installed graphics pair is never
silently overwritten; a changed DLL or backup must be resolved first.

### Optional DLSS Super Resolution

The provider includes the unmodified NVIDIA Wine NGX pair (`nvngx.dll` and
`_nvngx.dll`) and DXVK-NVAPI (`nvapi64.dll`). Keep the game's original
`nvngx_dlss.dll`. The helper registers the core library in this prefix and backs
up its exact original `NGXCore\FullPath` value and DLLs. Supply the Wine
executable used by this prefix:

```sh
"$nvk_runtime/bin/nvk-runtime" install-dlss "$nvk_runtime" "$nvk_prefix" "$nvk_wine"
cd /absolute/path/to/game
env WINEPREFIX="$nvk_prefix" \
  DYLD_LIBRARY_PATH="$nvk_runtime/lib" \
  WINEDLLOVERRIDES='d3d11,dxgi,d3d12,d3d12core,nvapi64,nvngx,_nvngx=n' \
  DXVK_ENABLE_NVAPI=1 WINE_NVK_EXPERIMENTAL=dlss \
  VKD3D_CONFIG=nodxr WINE_NVK_HUD=fps,frametimes DXVK_HUD=0 \
  "$nvk_wine" ./Game.exe
```

For a **D3D11 game**, `install-d3d12` is not needed. The DXVK pair from the
standard setup plus `install-dlss` is enough. Omit the D3D12 DLLs and
`VKD3D_CONFIG` from the launch:

```sh
env WINEPREFIX="$nvk_prefix" \
  DYLD_LIBRARY_PATH="$nvk_runtime/lib" \
  WINEDLLOVERRIDES='d3d11,dxgi,nvapi64,nvngx,_nvngx=n' \
  DXVK_ENABLE_NVAPI=1 WINE_NVK_EXPERIMENTAL=dlss \
  "$nvk_wine" ./Game.exe
```

D3D11 DLSS SR passed the bounded probe but has not been tested in a game. A
game that shuts NGX down before closing may crash on exit; see
[status](README.md#d3d12-and-dlss).

Then enable DLSS and choose its quality in the game. `WINE_NVK_EXPERIMENTAL`
reaches Wine child processes and is forwarded to Mesa before it initializes.
Setting `NVK_EXPERIMENTAL=dlss` alone was lost in the tested child launch path.
This exposes experimental precompiled GPU support; it does not fabricate GPU
capabilities. DLSS SR is verified on RTX 2060 SUPER.

On an RTX 5070 using NVIDIA's 310.9.16 Windows models, install the SM 12.0
kernels from the extracted driver package with `sudo ./install.sh --dlss=wine`.
This also builds kernels from the pinned Windows super-resolution model. The
game or application supplies its Windows model DLLs.

DXVK-NVAPI 0.9.2 can identify this card as Ada on NVK. For the RTX 5070,
set `DXVK_NVAPI_GPU_ARCH=GB200` in the game's launch environment to select
its Blackwell architecture. With the stock NVAPI DLL, a 720p D3D12 test on
macOS 15.7.7 verified 160 consecutive DLSS-G 2× interpolations by reading
back the generated pixels.

Turn off DLSS inside the game before returning to D3D11 or launching without
NGX. To remove only NGX/NVAPI and restore the original registry value, leaving
the graphics DLLs installed:

```sh
"$nvk_runtime/bin/nvk-runtime" restore-dlss "$nvk_runtime" "$nvk_prefix" "$nvk_wine"
```

### CrossOver D3D12 / DLSS

Use the duplicate bottle and Open Shell described above. Pass CrossOver's
matching bottle arguments to registry-aware setup/restore, for example:

```sh
"$nvk_runtime/bin/nvk-runtime" install-dlss "$nvk_runtime" "$nvk_prefix" \
  "$nvk_cx_wine" --bottle "$nvk_bottle"
```

For D3D12 without DLSS, use `install-d3d12` instead; it needs no Wine argument.
Launch with the corresponding D3D12 or DLSS environment above, substituting
`"$nvk_cx_wine" --bottle "$nvk_bottle" --cx-app ./Game.exe` for the last line.
Keep other bottle arguments/environment from Open Shell. The helper verifies
Wine's `C:\windows\system32` resolves to the requested prefix before changing
NGX. No files inside CrossOver.app are replaced. Commercial CrossOver remains
untested; use the Wine archive linked in [Standalone Wine](#standalone-wine)
if its loader rejects the native provider.

## Verify, update and restore

The DXVK HUD/log should identify **NVK / NVIDIA** and the log should say
`Binding model: Legacy`. A D3D11 app may see an emulated AMD PCI vendor because
of DXVK's normal NVAPI workaround; that alone does not identify the Vulkan GPU.
For provider diagnostics, add `DYLD_PRINT_LIBRARIES=1` to the same launch command
and capture stderr. The Windows process must load this runtime's
`libnvk_wine.dylib` and `libnvk_renderer.dylib`. Its local `libMoltenVK.dylib`
is an alias to the NVK frontend, not the MoltenVK renderer. A generic
`VK_ICD_FILENAMES` setting alone does not select it in the verified Wine build.

The helper validates hashes, signatures and architectures. DXVK, vkd3d and
NGX/NVAPI have independent original-file backups and rollback journals. To switch runtime
versions that change the DLL pair, including the upgrade from DXVK 3.1.1 to 3.2,
close the prefix's applications and restore the graphics DLLs once.

```sh
"$nvk_runtime/bin/nvk-runtime" restore "$nvk_runtime" "$nvk_prefix" "$nvk_wine"
```

Reopen YAAGL and launch as usual, or rerun your standalone installation command
to install the new pair. For YAAGL, use the game's `launcher-data/wineprefix-nvk`
and `launcher-data/wine-nvk/bin/wine` for the prefix and Wine executable.

For CrossOver DLSS restore, pass `"$nvk_cx_wine" --bottle "$nvk_bottle"` instead
of `"$nvk_wine"`. If DLSS was never installed, Wine arguments may be omitted.
Restore also works after the runtime was updated or its manifest became invalid.
Unexpected changes to installed DLLs or backups are refused before either DLL is
replaced. After restoring, use your normal Wine/CrossOver launch again. Minecraft's
runtime and the system's default Vulkan provider are independent of this setup.
