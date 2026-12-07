# Intel Sandy Bridge graphics (HD 2000 / HD 3000) on macOS 26 (EXPERIMENTAL, kernel half only)

Sandy Bridge never had a Metal driver. Apple's last drivers for it are in macOS 10.13.6 High Sierra: the
AppleIntelSNBGraphicsFB framebuffer, the AppleIntelHD3000Graphics OpenGL accelerator, and its OpenGL, video and GA
plug-in bundles. NullMoth does not ship them: `package/snb/` rebuilds them on your Mac from Apple's own installer and
installs them under `/Library`, without writing the sealed system volume.

That is the kernel half of a desktop. macOS 26 draws its desktop through Metal; on a GPU with no Metal driver the
desktop also needs older copies of several system frameworks (listed below), and those live on the sealed system
volume. This kit does not build or install them, so on its own it gives the framebuffer (the display driver) and
the OpenGL accelerator's kernel side, not an accelerated desktop.

## Steps

1. Command Line Tools (for python3): `xcode-select --install`
2. Build the set on the Sandy Bridge Mac itself (about 15 GB free while it runs; downloads 4.5 GB from Apple):
   `bash package/snb/snb_build.sh --dest ~/snb-set`
3. Check it on this Mac: `bash package/snb/install-snb.sh ~/snb-set --check`
4. Install: `sudo bash package/snb/install-snb.sh ~/snb-set`, approve the kexts in System Settings, restart.
5. Undo: `sudo bash package/snb/install-snb.sh --uninstall`, restart.

The installer refuses any Mac without a Sandy Bridge GPU (Intel 8086:0102, 0106, 010A, 0112, 0116, 0122, 0126)
whose device id the set's framebuffer matches, and a set built for another Mac's board-id. Apple's 10.13.6 kexts
match only 0102, 0106, 0116 and 0126 (measured below): desktop HD 3000 / HD 2000 chips (0112, 0122) and the server
part (010A) are refused unless the boot loader already presents the GPU under one of those ids.

## What the build does

- Downloads Apple's macOS High Sierra 10.13.6 (17G2208) `InstallESDDmg.pkg` (catalog product 041-91741, the newest
  10.13.6 full installer Apple's catalog lists) and checks it against the size and SHA-256 in
  `package/snb/snb_pins.sh` before anything is read from it. The download resumes up to 8 times: Apple's server
  closed the transfer part-way twice while it was pinned (curl errors 18 and 56).
- Opens `InstallESD.dmg` -> `Packages/Core.pkg` -> its pbzx `Payload` (`snb_pbzx.py`, which streams it to `cpio`)
  and takes out only the six Sandy Bridge items.
- Adapts the kexts (`snb_fix.py`):
  - AppleIntelHD3000Graphics names its OpenGL and video bundles and its GA plug-in as
    `../../../Library/GPUBundles/<name>` (relative to `/System/Library/Extensions`);
  - AppleIntelSNBGraphicsFB drives only the twelve Mac models whose board-ids are written in its binary. On any
    other board-id, one of the twelve (Mac mini 5,1, or MacBook Pro 8,1 on a MacBook; `--template` overrides) is
    overwritten in place with this Mac's board-id (`--board-id` overrides), as OpenCore Legacy Patcher does.
  - No kernel symbol is rebound: none is missing (below).
- Writes `DEVICES` (the device ids both kexts match, and the board-id), signs everything ad hoc and writes
  `SHA256SUMS`.

## Status

### Measured (macOS 26.7.1 kernel collections, offline, on a build Mac; no Sandy Bridge hardware)

Installer: `HighSierra-10.13.6-17G2208-InstallESDDmg.pkg`, 4,789,385,054 bytes, SHA-256
`b2aa48ace0d0d639ed53d1ec710232fe7716cd4e151573a0ba920a2eb2b3d66a`; `pkgutil --check-signature`: "signed Apple
Software", chain "Software Update", timestamp 2019-07-19. Its `Packages/Core.pkg` Payload is pbzx (magic `pbzx`) and
holds all six items.

Kexts (`com.apple.driver.AppleIntelSNBGraphicsFB` 10.0.4, `com.apple.driver.AppleIntelHD3000Graphics` 10.0.4):

- Kernel symbols: the framebuffer imports 522, the accelerator 429; none is missing from macOS 26.7.1's export
  list. So no rebinds.
- Dependencies: only IOGraphicsFamily, IOPCIFamily, IOACPIFamily (framebuffer) and the kernel KPIs. The accelerator
  does NOT depend on IOAcceleratorFamily2: its classes (Gen6Accelerator, IntelAccelerator, Gen6GLContext,
  Gen6Surface, ...) derive from IOGraphicsFamily's `IOAccelerator`, `IOService`, `IOUserClient` and `OSObject`, so
  the IOAcceleratorFamily2 classes macOS 26 changed (the ones the Kepler and Ivy Bridge sets rebind) do not touch it.
- Base-class vtables, 10.13.6 (IOGraphicsFamily.kext from the same installer) vs macOS 26.7.1 (kernel
  collections), slots from the vtable symbol to the next symbol: `IOFramebuffer` 351 / 351, `IOAccelerator`
  267 / 267, `IOGraphicsDevice` 272 / 272, `IODisplay` 299 / 299. Every inherited slot of every vtable in both kexts
  (the 39 classes whose parent maps to a macOS 26 class) names the same method as macOS 26's parent at that index (`IOService` 267, `IOUserClient` 301,
  `IOEventSource` 56, `OSMetaClass` 27), with one exception: slot 12 of `AppleIntelFramebuffer` is the reserved
  `OSMetaClassBase::_RESERVEDOSMetaClassBase3`, which macOS 26 filled with `IOService::Dispatch(IORPC)`. The old name
  is still exported, and the kernel linker gives a child's reserved slot the parent's entry. Kernel-side
  acceleration is therefore not blocked by class layout.
- `kmutil print-diagnostics -a x86_64 -B BootKernelExtensions.kc -S SystemKernelExtensions.kc` (macOS 26.7.1):
  "Dependencies: OK" for both kexts, as shipped and after `snb_fix.py`. Control: the same kext with an invented
  dependency added reports "Unable to resolve dependencies ... 'com.nullmoth.no.such.family' ... was not found".
  kmutil exits 0 in both cases, so the installer reads its text, not its exit code.
- Bundle identifiers: neither is in macOS 26.7.1's kernel collections.
- Class names: 7 of the 39 also exist in macOS 26.7.1: `AppleIntelFramebuffer`, `AppleIntelMEIDriver`,
  `MEIClientList`, `MEICompletion`, `MEIEventSource`, `MEIDriverIOEventSource` (AppleIntelKBL/CFL/ICLLP
  framebuffers) and `IntelAccelerator` (AppleIntelKBLGraphics, AppleIntelICLGraphics). Those macOS 26 kexts already
  share these names with each other; only one can load. No personality in macOS 26.7.1's kernel collections lists a
  Sandy Bridge display id or the 6-series management engine 8086:1C3A (searched for each; the same search finds 7
  `0x0300` display-class matches), so on a Sandy Bridge Mac they do not load and the names do not collide.
- Board-ids: all twelve appear exactly once in the framebuffer binary. `snb_fix.py` changes 15 bytes for an
  unlisted board (one id overwritten), changes nothing for a listed one, and stops on a too-long id or a binary
  whose twelve ids are not all present.
- Device ids matched (Apple's own lists): framebuffer 0102 0106 0116 0126 (plus 1106 and 1601, not Sandy Bridge
  display ids); accelerator 0102 0106 0116 0126 (plus 0601). Two framebuffer entries are written without `0x`.

Whole build: `snb_build.sh --pkg-dir <folder holding the pinned installer> --board-id <an unlisted board-id>` ran
end to end and printed `SNB_OK`: 31 files (14 MB), `SHA256SUMS` verifies, all six items pass `codesign -v`, the
temporary folder was removed, and `kmutil print-diagnostics` against macOS 26.7.1's collections still reports
"Dependencies: OK" for both built kexts. It also prints "Authenticating extension failed: Bad code signature" for
the ad-hoc signature (Apple's unmodified signatures do not get that line); whether macOS 26 then loads them depends
on the Mac's security settings: UNKNOWN. `install-snb.sh --check` on a Mac that is not macOS 26 stops at step 1
("this set is for macOS 26") and changes nothing.

User-space bundles (universal i386 + x86_64, ordinary files in 10.13, so nothing is rebuilt from a cache):
AppleIntelHD3000GraphicsGLDriver (121 imports; links OpenGL's libGLProgrammability, libGLImage, libCoreVMClient,
GPUSupport's libGPUSupport, IOSurface), AppleIntelHD3000GraphicsVADriver (83; Carbon, ApplicationServices,
IOSurface), AppleIntelSNBVA (21), AppleIntelHD3000GraphicsGA (22).

### Not measured (UNKNOWN)

- A real Sandy Bridge Mac on macOS 26: nothing here has been loaded or booted.
- The full kernel link (needs Apple's Kernel Debug Kit for 26.7.1), and whether macOS 26 loads these kexts from
  `/Library/Extensions` into the auxiliary collection.
- Whether the user-space bundles resolve their imports on macOS 26: no macOS 26 x86_64 system cache was available
  offline. OpenCore Legacy Patcher replaces OpenGL.framework and GPUSupport.framework with 10.14.3 copies, which
  suggests macOS 26's own do not serve these drivers.
- Whether OpenGL and the IOKit plug-in loader follow a relative `../../../Library/GPUBundles/` name for these older
  bundle keys (`IOGLBundleName`, `IODVDBundleName`, `IOCFPlugInTypes`); the Metal key is the one measured for the
  Ivy Bridge and later sets. `GPUCompanionBundles` is left as Apple wrote it.
- AppleIntelSNBVA is not named by the kext; 10.13's AppleGVA framework found it. macOS 26's AppleGVA has no Sandy
  Bridge path, so video decode needs the 10.13.6 AppleGVA (below).
- What macOS 26's WindowServer does with this framebuffer and no Metal device, without the framework half.

## The non-Metal desktop on macOS 26: everything beyond the kexts

From OpenCore Legacy Patcher's public patch definitions (`sys_patch/patchsets/hardware/graphics/
intel_sandy_bridge.py`, which applies `shared_patches/non_metal.py` and `high_sierra_gva.py` on macOS 26 (Darwin
25), plus `docs/PATCHEXPLAIN.md`). "Source" is the macOS release whose Apple file it uses; "-25" means it is
rebuilt or patched for Darwin 25. Every item writes the sealed system volume, which needs System Integrity
Protection and the volume seal off, a root-volume snapshot, and (for kernel collection changes) a Kernel Debug
Kit; OpenCore Legacy Patcher's boot loader also disables library validation for these files. None of that is
NullMoth's to do.

| path | item | source | can the kit fetch it from Apple? |
|---|---|---|---|
| /S/L/Extensions | IOSurface.kext, plus two `addMemoryRegion` jump patches at fixed offsets 0xdb52 / 0xdbc6 (PATCHEXPLAIN: "fixes immediate logout on login") | 10.15.7 | the file yes (10.15.7 full installers 19H2 / 19H4 / 19H15 are in the catalog; which build the offsets fit: UNKNOWN); but it replaces macOS 26's IOSurface 393.5.8, which is in the BOOT kernel collection (measured), so it cannot be installed from /Library |
| /S/L/PrivateFrameworks/SkyLight.framework | SkyLight + SkyLightOriginal | 26.7-25 | NO as a file: it is a wrapper compiled from shim source (Moraea's, now kept in an AGPL-3.0 fork) that re-exports a binary-patched 10.14.6 SkyLight beside macOS 26's own. The patches are fixed offsets into build 18G9323, a security update; the catalog's 10.14.6 full installer is 18G103 (offsets UNKNOWN there) |
| /S/L/Frameworks/QuartzCore.framework | QuartzCore | 26.7-25 | NO as a file: same wrapper method over a downgraded QuartzCore (10.14.6, 10.15.7 or 11 copy) |
| /S/L/Frameworks/CoreDisplay.framework | CoreDisplay (merged) | 10.14.4-25 | the 10.14.4 binary yes (18E2034 full installer, catalog product 041-88800); the wrapper and its one binary patch are built, not fetched |
| /S/L/Frameworks/IOSurface.framework | IOSurface (merged) | 10.15.7-25 | 10.15.7 binary yes (the shim build uses 19H1922, a security update, and renames one symbol rather than patching offsets; 19H15 untested); wrapper built |
| /S/L/Frameworks/OpenGL.framework | OpenGL (merged) | 10.14.3 | no 10.14.3 full installer in the catalog; 10.14.4 / 10.14.5 / 10.14.6 are (interchangeable: UNKNOWN) |
| /S/L/PrivateFrameworks/GPUSupport.framework | GPUSupport (merged) | 10.14.3 | as OpenGL |
| /S/L/PrivateFrameworks/AppleGVA.framework | AppleGVA (merged, video decode) | 10.13.6 | yes, this kit's own installer (not taken out yet) |
| /S/L/PrivateFrameworks/AppleGVACore.framework | AppleGVACore (merged) | 10.15.7 | yes (10.15.7 full installer) |
| /S/L/CoreServices | iconservicesagent | 26.0 | macOS 26.0's own binary; whether Apple still serves a 26.0 installer: UNKNOWN |
| /S/L/ExtensionKit/Extensions | WallpaperMacintoshExtension.appex, WallpaperSequoiaExtension.appex | 26.7-25 | patched macOS 26 files (wallpapers only) |
| /System/Applications | Photo Booth.app | 11.7.9 | Big Sur 11.7.10 (the Kepler pin) is close; 11.7.9 itself UNKNOWN |
| /S/L/Extensions (removed) | IOAcceleratorFamily2, IOGPUFamily, AppleParavirtGPU, AppleAfterburner, every AMD / Intel / NVIDIA Metal driver (KBL, SKL, CFL, ICL, Capri, Azul, BDW, HD4000/5000, X4000/5000/6000, GeForce) | n/a | removal from the sealed volume and the kernel collections: not possible from /Library |
| /S/L/Extensions (kit) | the six Sandy Bridge items | 10.13.6 | YES, this kit |

Conclusion: the kernel half is clean on paper (no missing symbols, no shifted parent classes, dependencies resolve).
The desktop half is a set of patched and wrapped system frameworks that replace files on the sealed volume, one of
them a boot-collection kext. It can be assembled from Apple's own downloads plus open shim source, but it cannot
be installed the way NullMoth's other sets are, without turning off the seal. That is the decision this kit leaves
open.
