# Broadwell graphics (HD 5300 - Iris Pro 6200) with full Metal and display on macOS 27 and macOS 26

Target: Intel Broadwell integrated graphics (Mesa id tables "bdw": HD 5300 / 5500 / 5600 / 6000, Iris 6100, Iris Pro
6200), system-wide Metal and the display, on macOS 27.2 through Golden Gate and on macOS 26. First machine: a tester's
laptop with HD 5500 (8086:1616, BDW GT2), Tahoe 26.7.2 beside Golden Gate 27.2 (26B123).

## Route chosen: Apple's own Broadwell driver (package/inteligpu), the same set on macOS 26 and macOS 27

Two routes were measured.

| | (a) Apple's Broadwell driver, rebuilt (package/inteligpu) | (b) NMXGPU (Linux i915) + Mesa hasvk + the NullMoth Metal plugin |
|---|---|---|
| display | Apple's AppleIntelBDWGraphicsFramebuffer: a real IOFramebuffer WindowServer already knows | none: NMXGPU never published a framebuffer on Broadwell; the desktop stays on the firmware framebuffer, and on boots where GPUWrangler records it as `fb0:0` WindowServer flushes the screen through an accelerator with no pipe and the panel stays on boot text |
| Metal | Apple's Broadwell Metal driver + its IGC compiler + GPUCompiler 3802 | works system-wide on the tester's laptop (clear + 1024-element compute read back exact, no overrides) |
| WindowServer | composites through the accelerator (Apple's design) | firmware framebuffer, software composition |
| on this laptop already | both kexts loaded in Golden Gate 27.2's auxiliary collection and WindowServer started on the accelerator ~2 s into boot (earlier test with OpenCore Legacy Patcher's copies of the same Apple binaries); that boot then panicked at 43 s with `pmap_recycle_page: page 0xa0827000`, later proven to be an unrelated diagnostic (`a2xbusydump`, since removed from every kit) - the same page panicked a later NMXGPU boot too. The route was never retried on a clean boot | Metal-only, as above |
| what is missing | proof on the GPU itself (only the laptop can show it) | a display pipe for gen8 in NMXGPU (the IOFramebuffer bridge exists, `xkpi/xnu/nmx_fb.cpp`, but never lit a Broadwell output), plus shipping hasvk and teaching the plugin to pick it |

(a) is the only route that gives the display, and every piece of it that can be checked without the GPU passes on
macOS 27.2 (below). (b) stays the fallback for Metal alone if Apple's accelerator misbehaves on 27.

## What is built

Nothing new is shipped: NullMoth ships none of Apple's files, and the set is the one `package/inteligpu/intel_build.sh`
already builds on the user's Mac. What changed on this branch: `install-inteligpu.sh` now says how macOS 27 gets the
set instead of a bare "macOS 26 only"; `package/inteligpu/check27/` holds the two offline macOS 27 gates below.

Reference build (`intel_build.sh --gen broadwell`, this branch, from Apple's Monterey 12.7.4 21H1123 installer,
pin-checked; `INTELIGPU_OK`, exit 0): 89 files, broadwell 2.5 GB + common 2.7 GB, SHA256SUMS
`5f923cff0ebea1714dc16280c6c6982f1aa8e3bceae2e1cfe77e8e0ec293fb2a`. Main files (sha256):

| file | sha256 |
|---|---|
| AppleIntelBDWGraphics.kext (executable) | c2912576ff9f531d4e26b6dd4cc19e06a1bd17c275b60c8116a80188a2401a25 |
| AppleIntelBDWGraphicsFramebuffer.kext (executable) | d048c51d0e27beff156bf614ec97e4371445d7e217bfa54a40ece3495dfbfee6 |
| AppleIntelBDWGraphicsMTLDriver | 68b2c3e3e3d1e230bc275e8ebb7480198b31d870cd44caa16e18a0228f3ce448 |
| libMTLIGCCompilerPlugin.dylib | 63dff2740d5e8ee58d9f6ab288babe2195befa95f0538383c66b5ddba2de4fd4 |
| libigc.dylib | 1cff6b1f96d14a285c368e4a3d69d708eab21e30ee08868d4968090d95d6bcc3 |
| libIGIL-Metal.dylib | 25576cd33c5c649913a0c1892c3fc6817218a99c0a62c0f8b5126a2e75d95093 |
| IntelLegacyGPUCompiler/libLLVM.dylib (GPUCompiler 3802) | 5fe98d938ea18a0f0c7089250e7b17f25d96ff28210f5b4abc598d3ca300eb99 |

Reproducibility: against an earlier build of the same kit on a macOS 27.2 host, every signed Mach-O hashes
differently; with the ad-hoc signatures removed the two kext executables differ in 2 header bytes (offset 1874-1875,
the size field signature removal leaves) and share LC_UUID 53260436-E31A-3005-BE28-4E68A1AC388D. The difference is
the signer, not the content.

## What is proven offline

Where: an Apple silicon build host on macOS 26.5 (kmutil still builds x86_64 collections there) and an Apple silicon
reference Mac on macOS 27.2 26B123. Golden Gate 27.2's x86_64 shared cache is the 27.2 Rosetta cache: the
`dyld_shared_cache_x86_64.map` of a Golden Gate 27.2 copy and of the reference Mac's
`/System/Volumes/Preboot/Cryptexes/Rosetta/System/Library/dyld/` both hash
`c6c29f1ad3ca8f6775091fcb3a7ded32f8d040ce1ea6e70472d676750f854621`. So an x86_64 process under Rosetta there binds
against exactly the Metal, IOAccelerator, Foundation and libobjc a Golden Gate PC runs.

1. Kernel collection link (release gate) against two macOS 27.2 26B123 boot + system collection pairs (boot
   `7147d808...`/`de7681c1...`, system `03dff057...`), the kexts root-owned, `kmutil create -n aux -a x86_64`:

   ```
   both-k272                want OK   got OK   rc=0 3375104 B, 2 BDW ids listed
   fbonly-k272              want OK   got OK   rc=0 2424832 B, 1 BDW ids listed
   control-k272             want FAIL got FAIL rc=31  Failed to bind '_nullmothIOLogNotExported' in 'com.apple.driver.AppleIntelBDWGraphics'
   both-kc27                want OK   got OK   rc=0 3375104 B, 2 BDW ids listed
   fbonly-kc27              want OK   got OK   rc=0 2424832 B, 1 BDW ids listed
   control-kc27             want FAIL got FAIL rc=31  (same)
   bdw-klink3: 6 as wanted, 0 not
   ```
   `kmutil print-diagnostics -a x86_64` against the same pair: "Dependencies: OK" for both kexts.
   Finding: Apple's unmodified 12.7.4 accelerator also links into 27.2 (rc=0). Its one import 27.2 lacks
   (`IOAccelMemoryMap::_RESERVEDIOAccelMemoryMap0`) is referenced only from a vtable, and kmutil fills vtable slots
   from the parent class, so the rebind is about the name, not the link. A renamed vtable-only import also linked;
   only a renamed code import (`_IOLog`) is refused, which is why the control renames that one.
   macOS 27.2's own kmutil cannot run this gate: "unsupported arch: x86_64". `check27/check27_link.sh SET KCDIR`
   is the same gate for any macOS 26 Mac with sudo.

2. User space on 27.2 (`check27/check27_userspace.sh SET WORK broadwell`, x86_64 under Rosetta, 27.2 26B123): the
   Metal driver, libMTLIGCCompilerPlugin, libigc, libIGIL-Metal, libISAProfilerDyn, libigdmd and GPUCompiler 3802
   (libGPUCompiler, Impl, ImplLazy, libLLVM) all load with every symbol bound (10 LOAD-OK); the OpenGL, VA and VAME
   drivers load (no Objective-C in them). Selectors:

   ```
   NOT-IMPLEMENTED pageoffRequired
   NOT-IMPLEMENTED nullmothPlantedNoSuchSelector:withThing:  (planted control)
   SELCHECK selectors=528 implemented=527 missing=1 classes=10481
   control: libIGIL-Metal unrelocated -> LOAD-FAIL (names /Library/GPUBundles, absent on the test Mac)
   CHECK27_USERSPACE_FAILED broadwell
   ```
   The one gap, `pageoffRequired`: sent from `-[MTLIGAccelBuffer newTextureWithDescriptor:offset:bytesPerRow:]`
   (a linear texture made from a buffer) to the object at `MTLIOAccelResource._res + 0xc8` when that is non-nil, and
   on YES the driver calls `IOAccelResourcePageoff`. No x86_64 image of 27.2 implements the selector (its name occurs
   only in libobjc's selector table); macOS 26's x86_64h cache (25G241) still carries it. Effect on 27.2: an app that
   makes a texture from a buffer whose resource has that object set gets an unrecognized-selector exception. The
   receiver class is not identified yet (UNKNOWN); the fix is a one-method category on it, answering the way macOS 26
   does, loaded with the driver. Everything else the driver sends is implemented.
   Closed by `package/inteligpu/compat/LegacyMetalCompat.c`: the Intel kit's build adds it to each Metal driver
   (`add_dylib.py`), and its constructor gives `MTLResourceAllocationInfo` a `pageoffRequired` that answers NO. The
   same selector is missing on macOS 26 too (measured on the NVIDIA test PC: 0 of 10,039 classes define it), so the kit
   carries the shim on every macOS it installs on.

3. Not provable offline here: no pixel. Neither route can render without the GPU (the NMX rig's drm-shim is Mesa's
   noop shim and executes nothing), so clear / compute / triangle pixels are laptop-only. Precedent on 27 for Apple's
   legacy compile path: Apple's own x86_64-only AMD Bronze Metal driver compiled through macOS 27's x86_64
   MTLCompilerService on a real Intel Mac, which is the path this driver's IGC plug-in uses.

## What only the laptop can show (UNKNOWN until it runs)

- Whether Apple's Broadwell accelerator initialises the GPU and WindowServer composites through it on 27.2 and 26.7.2
  without a GPU hang (earlier boot reached "WindowServer on the accelerator" and then died of the unrelated panic).
- Whether macOS 27.2's Metal compiler service drives the 12.7.4 IGC compiler plug-in (the selectors and symbols are
  there; the out-of-process compile path is exercised only by a real pipeline build).
- The framebuffer on this panel: ig-platform-id 0x16260006 with stolenmem 19 MB / fbmem 9 MB (what 1401's engine sets
  for Broadwell laptops). A framebuffer-only Golden Gate boot on 11-22 stalled with no log; that boot still carried
  the `a2xbusydump` diagnostic, so it is not evidence either way.
- Sleep/wake, brightness, external outputs, video decode (VA bundles load; decode untested).
- 4 GB RAM: Apple's driver takes 19 MB stolen + 9 MB framebuffer memory; memory pressure under WindowServer untested.

## Install wiring (one button)

macOS 26 already has the button: the 1401 Mac app's "Intel HD 4000 - Iris Pro 6200" panel runs
`nullmoth-setup.sh --gpukit inteligpu:on` (pinned kit tarball, `intel_build.sh` on the user's Mac from Apple's
download, `install-inteligpu.sh`, SIP 0xA03 through OpenCore). macOS 27 then takes the same files from macOS 26
through Golden Gate's package for Apple's drivers (`kit/driver_apple/install-apple.sh`), which today carries the
kexts but not the set's /Library/GPUBundles half. Proposed changes (not made here; they belong to the app repositories):

1. Golden Gate, `kit/driver_apple/install-apple.sh`, after the Kepler block (the `GeForce*.bundle` / `GeForceKepler`
   loop): when CARRY holds `com.apple.driver.AppleIntelBDWGraphics`, `com.apple.driver.AppleIntelHD5000Graphics` or
   `com.apple.driver.AppleIntelHD4000Graphics`, add `$GBDIR/<accelerator>{MTLDriver,GLDriver,VADriver}.bundle`, the
   generation's VA bundle (`AppleIntelBDWGraphicsVAME`, `AppleIntelHSWVA`, `AppleIntelIVBVA`),
   `$GBDIR/AppleIntelGraphicsShared.bundle` and `$GBDIR/IntelLegacyGPUCompiler` to GBUNDLES (placed in macOS 27's
   `/Library/GPUBundles`, where the kext's `MetalPluginName ../../../Library/GPUBundles/...` points), and say so when
   they are missing.
2. Same file, the VENDORS line of the CARRY loop: an `AppleIntel` vendor whose only carried ids are those three
   legacy accelerators (and their framebuffers) must not also pull macOS 26's `/System/Library/Extensions/AppleIntel*.bundle`
   (the Kaby Lake and newer drivers) or rebuild their programs from the shared cache: nothing on a Broadwell machine
   uses them, and macOS 26's `AppleIntelGraphicsShared.bundle` holds `libigc.dylib` under the same name as the set's.
3. Golden Gate, `mac/Resources/nullmoth-golden-gate.sh`, `apple_graphics_ids()`: also read
   `/Library/Extensions/AppleIntel*Graphics*.kext` (the set's kexts live there, not in `/System`), so a machine whose
   macOS 26 has the set installed but not yet running still stages on the `apple` path. `accelerated_ids()` already
   catches it once macOS 26 runs it.
4. Boot arguments and kexts on that path, already right in Beta 8 and to keep: no `nmxintel*` / `nmxfb_pipe`
   (`only.test`), WhateverGreen kept on 27 (`gfx_27`), the `a2xbusydump` diagnostic stripped. NMXGPU may stay staged:
   it claims an Intel GPU only when asked (`nmxintel`), and Broadwell is not in its "Apple drives it" list, so it must
   not be asked.
5. OpenCore (1401's engine, `config_prodigy.py`, Broadwell branch): laptop ig-platform-id 0x16260006, stolenmem
   0x01300000, fbmem 0x00900000. Its `native_supported_ids` lacks 1616 (HD 5500), so the engine spoofs it to 1626;
   Apple's 12.7.4 framebuffer and accelerator both match 1616 themselves (`broadwell/DEVICES`), so the spoof is not
   needed (harmless: 1626 is matched too). SIP: the kit's 0xA03; AMFI: Golden Gate's `amfi=0x80` already lets the
   ad-hoc-signed bundles into WindowServer.
6. Test arms to add with them: `mac/tools/test_install_apple_pc.py` - a PC whose macOS 26 runs AppleIntelBDWGraphics
   from /Library/Extensions carries the six /Library/GPUBundles entries and no `/System/.../AppleIntelKBL*` bundle
   (mutant: drop the new block, the arm must fail).

## First 5 steps on the laptop

Main runs these, in order; each stops on failure. Steps 1-2 are on the laptop's macOS 26, nothing on 27 changes
until step 4.

1. Read the machine state (macOS 26): `ioreg -rc IOPCIDevice -l | grep -E '"device-id" = <16160000>|ig-platform-id'; nvram boot-args; csrutil status; df -g /`
   - want device-id 1616, ig-platform-id present, no `a2xbusydump`, >= 25 GB free; run the step-3 probe once now
     (it must find no Intel Metal device: the control).
2. Build + install the set on macOS 26 with the existing button: `sudo /bin/bash nullmoth-setup.sh --gpukit inteligpu:on`
   (the 1401 app's panel runs the same), approve the kexts, restart into macOS 26. Gate:
   `kextstat | grep -c AppleIntelBDW` = 2 and `system_profiler SPDisplaysDataType | grep -E "Metal|Kernel Extension"`
   shows Metal supported. This alone is the first real Broadwell-on-26 result.
3. A Metal pixel test on 26 with no overrides (the earlier probe: a cleared target reads back 64,128,191,255 and 1024
   compute results are i*3+7; add one rendered triangle read back at its centre and outside it). Negative control: the
   same probe run in step 1, before the set was installed, must report no Intel Metal device.
4. With the install-apple.sh change above in place, refresh Golden Gate from macOS 26 (Liberator's refresh), then
   check the 27 volume before booting it: `ls <GG data>/Library/GPUBundles` shows the 5 bundles +
   IntelLegacyGPUCompiler, `<GG data>/Library/NullMoth/golden-gate/apple/added.list` lists both kexts, the GG boot-args
   carry no `nmxintel`, `nmxfb_pipe` or `a2xbusydump`; the way back is the OpenCore picker (macOS 26 stays default).
5. Boot Golden Gate once (`bless --nextonly` on the GG volume), then from macOS 26 read its log as in the 11-23 note
   (copy diagnostics to a .logarchive): want `auxkcload` 2 of 2, ws-gate "accelerator after ~N s", GPUWrangler fb
   index, no WindowServer crash, and the step-3 probe's result file written by the boot-time map job.
