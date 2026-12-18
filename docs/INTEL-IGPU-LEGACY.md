# Intel HD 4000, Haswell and Broadwell graphics on macOS 26 (EXPERIMENTAL)

Apple's last drivers for these Intel integrated GPUs exist in Apple's own installers: Haswell and Broadwell in macOS
12, Ivy Bridge in macOS 11. NullMoth does not ship them: `package/inteligpu/` rebuilds them on your Mac from Apple's
download and installs them under `/Library`, without writing the sealed system volume.

| generation | GPUs | Apple drivers | from |
|---|---|---|---|
| Ivy Bridge | HD 4000 | AppleIntelFramebufferCapri, AppleIntelHD4000Graphics (+ Metal, OpenGL, video bundles, AppleIntelIVBVA) | macOS 11.7.10 |
| Haswell | HD 4400 / 4600 / 5000 / 5100 / 5200, Iris, Iris Pro | AppleIntelFramebufferAzul, AppleIntelHD5000Graphics (+ bundles, AppleIntelHSWVA) | macOS 12.7.4 |
| Broadwell | HD 5300 / 5500 / 6000 / 6100 / 6200 | AppleIntelBDWGraphicsFramebuffer, AppleIntelBDWGraphics (+ bundles, AppleIntelBDWGraphicsVAME) | macOS 12.7.4 |
| Sandy Bridge | HD 2000 / 3000 | none: Apple never shipped a Metal driver for it | a separate kit, `package/snb` (docs/INTEL-SANDY-BRIDGE.md): kernel side only; this installer refuses it |

## Steps

1. Command Line Tools (for python3): `xcode-select --install`
2. Build the set (about 40 GB free while it runs, 10.5 GB for the finished set; downloads up to 24.8 GB from Apple):
   `bash package/inteligpu/intel_build.sh --dest ~/intel-set`
   (`--gen haswell` / `broadwell` / `ivybridge` builds one generation; Haswell and Broadwell need only the macOS 12
   installer.)
3. Check it on this Mac: `bash package/inteligpu/install-inteligpu.sh ~/intel-set --check`
4. Install: `sudo bash package/inteligpu/install-inteligpu.sh ~/intel-set`, approve the kexts in System Settings,
   restart.
5. Undo: `sudo bash package/inteligpu/install-inteligpu.sh --uninstall`, restart.

The installer finds the Mac's Intel GPU by its PCI device id and installs only that generation: the three
accelerators define the same class names, so only one can load.

## What the build does

- Downloads the macOS Monterey 12.7.4 full installer (and, for Ivy Bridge, Big Sur 11.7.10) from Apple's servers,
  the same pinned downloads the Kepler and AMD GCN sets use, and checks each against its SHA-256 in
  `package/kepler/kepler_pins.sh` before anything is read from it.
- Takes out each generation's framebuffer and accelerator kexts, its Metal, OpenGL and video bundles,
  AppleIntelGraphicsShared.bundle from the same release, and the x86_64 system cache.
- Rebuilds the executables those releases keep only inside the system cache as stand-alone files
  (`../kepler/unslide.py`): the Metal driver, the OpenGL driver and libIGIL-Metal per generation, and GPUCompiler
  3802 (libGPUCompiler, libGPUCompilerImpl, libGPUCompilerImplLazy, libLLVM) from macOS 12.7.4, which the HD 4000 /
  HD 5000 Metal compiler and libIGIL-Metal link and macOS 26 does not have (it has GPUCompiler 32023 only). One copy
  of GPUCompiler 3802 serves all three generations (`common/`).
- Points every `/System/Library/Extensions` and GPUCompiler 3802 path in the user-space files at
  `/Library/GPUBundles` (`intel_paths.py`). This is required, not cosmetic: macOS 26 ships its own
  AppleIntelGraphicsShared.bundle (for Kaby Lake and newer) holding `libigc.dylib`, `libISAProfilerDyn.dylib` and
  `libMTLIGCCompilerPlugin.dylib` under the same names, and the old drivers try the `/System` path first.
- Adapts the kexts (`intel_fix.py`, `../kepler/kextsym.py`):
  - the accelerator names its Metal, OpenGL and video bundles under `/Library/GPUBundles` (relative names in its
    personalities; the kext binaries do not carry these names);
  - kernel symbols macOS 26 exports under other names are rebound: Haswell and Broadwell need one (a reserved
    `IOAccelMemoryMap` slot that macOS 26 filled), Ivy Bridge five (the four the Kepler set rebinds, plus
    `IOAccelResource2::initSurfaceBuffer`, whose surface parameter type macOS 26 renamed from
    `IOAccelLegacySurface*` to `IOAccelSurface*`; in macOS 26 `IOAccelLegacySurface` derives from `IOAccelSurface`
    at offset 0, so the pointer passed is the same);
  - bundle identifiers stay Apple's: macOS 26's kernel collections contain none of these six kexts.
- Writes each generation's PCI device ids (from the kexts' own match lists) to `<gen>/DEVICES` for the installer,
  signs everything ad hoc and writes `SHA256SUMS`.

## Status

Measured offline against macOS 26.7.1 (its boot and system kernel collections, and an Intel Mac running 26.7.1
that has no Intel GPU):

Kernel side, all three generations
- None of the six kexts' identifiers is in macOS 26.7.1's kernel collections (412 kexts listed); macOS 26 ships
  Intel graphics kexts for Kaby Lake, Coffee Lake and Ice Lake only.
- `kmutil print-diagnostics` against macOS 26.7.1's collections: "Dependencies: OK" for all six with Apple's own
  OSBundleLibraries versions, so no dependency is retargeted.
- Kernel imports against macOS 26.7.1's exports: the framebuffers need none they lack (Azul 594, Broadwell 588,
  Capri 569 imports); the accelerators lacked 1 (HD 5000, Broadwell) and 5 (HD 4000) and lack 0 after the rebinds
  (1086, 1113 and 1154 imports). `kextsym.py` refuses a name that is not an import (checked).
- Every vtable whose parent lives in macOS 26 was compared slot by slot with that parent (among them 11 / 25 / 11 /
  28 / 10 / 25 with an IOKit family or IOService-level parent for Azul / HD 5000 / Broadwell framebuffer / Broadwell /
  Capri / HD 4000; the rest derive from OSObject): the only differences are the
  slots the rebinds fix (IOAccelMemoryMap slot 50; IOAccelResource2 slots 70 and 71 for HD 4000).
- Object sizes of the parent classes (from their OSMetaClass registrations) are identical in the kexts' own macOS
  release and in macOS 26.7.1 for every parent measured: 17 for Haswell / Broadwell, 18 for Ivy Bridge
  (IOAcceleratorFamily2, IOFramebuffer, AppleGraphicsDeviceControl). Not measured: the kernel's own IOService,
  IOUserClient, IOEventSource, IORangeAllocator, IOSubMemoryDescriptor, IOTimerEventSource.
- The accelerators define 31 (HD 4000), 33 (HD 5000) and 59 (Broadwell) class names that macOS 26's Kaby Lake and
  newer accelerators also define, and the three define the same names as each other: one generation per Mac, and
  never on a Mac whose GPU macOS 26 drives itself.

User space (on an Intel Mac with macOS 26.7.1, files processed exactly as the build does, test copies relinked to a
scratch folder, nothing installed)
- `intel_paths.py` rewrote all 44 Mach-O files; none still names `/System/Library/Extensions/AppleIntel...` or
  GPUCompiler 3802. Its check refuses a planted `/System/.../AppleIntelGraphicsShared.bundle` string and macOS 11's
  IGC plug-in (GPUCompiler 3902), and passes the files it fixed.
- `dlopen` (every symbol bound at load): the Metal, OpenGL and video drivers of all three generations, their
  compiler plug-ins, libIGIL-Metal, libigc, libISAProfilerDyn, libigdmd, iCBE and GPUCompiler 3802 all load; Apple's
  unmodified HD 5000 compiler plug-in does not (it names the 3802 path macOS 26 lacks), which is the check firing.
- Objective-C messages: with each Metal driver loaded, every selector it sends is implemented (HD 5000 517 of 517,
  Broadwell 528 of 528, HD 4000 455 of 455).
- `install-inteligpu.sh --check` on that Mac stops at step 1 ("no Intel HD 4000 / Haswell / Broadwell GPU"); a test
  copy pointed at the Mac's other GPU picks the generation from DEVICES and stops at step 2.

macOS 27 (Golden Gate): the same set, carried from macOS 26; kernel link and user-space checks against macOS 27.2
and the one selector 27.2 lacks are in docs/BROADWELL-FULL.md (`package/inteligpu/check27/`).

Gaps left
- `libigcHSW.dylib` does not load on its own in macOS 26, and neither does Apple's untouched copy: it binds three
  symbols at run time from whatever is already loaded. `iCBE.dylib` provides one; the providers of the other two
  (`__ShParse_usc`, a `USC_HSW` instruction constructor) were not found in either release's Intel files or in macOS
  26's OpenGL libraries. Only the IGC compiler plug-in names it. UNKNOWN whether any Metal path uses it.
- OpenCL: the OpenGL drivers name `OpenCL.framework/Libraries/libCLVMIGILPlugin.dylib`, which macOS 26 does not
  have. OpenCL on these GPUs is not expected to work.
- Not measured: a real Ivy Bridge, Haswell or Broadwell Mac on macOS 26 (testers wanted); the full kernel link
  (needs Apple's Kernel Debug Kit for the exact build); whether macOS 26 accepts these kexts from
  `/Library/Extensions`; whether macOS 26's Metal compiler service drives the GPUCompiler 3802 compiler plug-ins;
  video decode; GPUs whose device id Apple's kexts do not list (Haswell: 0412 0a26 0a2e 0d22 0d26; Ivy Bridge:
  0152 0156 0162 0166; Broadwell: 27 accelerator / 11 framebuffer ids, see `<gen>/DEVICES`).
