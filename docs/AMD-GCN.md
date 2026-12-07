# AMD GCN 1-3 cards on macOS 15 and 26 (EXPERIMENTAL)

Radeon HD 7000, R7 / R9 200 and 300 series, and the FirePro cards of the same chips (Tahiti, Pitcairn, Cape Verde,
Bonaire, Hawaii, Tonga, Fiji) last had drivers from Apple in macOS 12. Those drivers still exist in Apple's own
installer. NullMoth does not ship them: `package/amdgcn/` rebuilds them on your Mac from Apple's download and installs
them under `/Library`, without writing the sealed system volume.

## Steps

1. Command Line Tools (for python3): `xcode-select --install`
2. Build the set (about 20 GB free for the time it runs; downloads 12.4 GB from Apple):
   `bash package/amdgcn/amdgcn_build.sh --dest ~/amdgcn-set`
3. Check it on this Mac: `bash package/amdgcn/install-amdgcn.sh ~/amdgcn-set --check`
4. Install: `sudo bash package/amdgcn/install-amdgcn.sh ~/amdgcn-set`, approve the kexts in System Settings, restart.
5. Undo: `sudo bash package/amdgcn/install-amdgcn.sh --uninstall`, restart.

A Mac with both a GCN 1-3 card and a Polaris card (RX 400 / 500) is refused: macOS 26's own Polaris driver and this
set use the same class names, so only one of the two can load.

## What the build does

- Downloads the macOS Monterey 12.7.4 full installer from Apple's servers (the same pinned download the Kepler set
  uses) and checks it against the SHA-256 in `package/kepler/kepler_pins.sh` before anything is read from it.
- Takes out the GCN kexts (AMD7000Controller, AMD8000Controller, AMD9000Controller, AMDRadeonX4000,
  AMDRadeonX4000HWServices), the Metal, OpenGL and video bundles, AMDShared, and the x86_64 system cache.
- Rebuilds the eight executables macOS 12 keeps only inside its system cache as stand-alone files (`unslide.py`,
  which now also reads the macOS 12 form of Objective-C method lists).
- Points every `/System/Library/Extensions` path in those executables at `/Library/GPUBundles` (`amdgcn_paths.py`),
  so the macOS 12 drivers load the macOS 12 AMDShared and compiler libraries, not macOS 26's.
- Adapts the kexts (`amdgcn_fix.py`, `kextsym.py`):
  - the three display controllers depend on the AMDSupport.kext macOS 26 ships;
  - AMDRadeonX4000 and its HWServices get their own `com.nullmoth.legacy.*` identifiers, keep only their GCN
    personalities, and name their Metal and OpenGL bundles under `/Library/GPUBundles` (as `AGM` and `AGG`, short
    links to the real bundles: the names sit in 31-character slots inside the kext);
  - four kernel symbols macOS 26 no longer exports under the macOS 12 names are rebound (the same two accelerator
    methods the Kepler set rebinds, and one vtable slot each controller's base class never defined).
- Uses macOS 26's own AMDFramebuffer.kext: its eight classes have the same layout as macOS 12's and it attaches to
  the controllers' framebuffers.
- Signs everything ad hoc and writes `SHA256SUMS`.

## Status

macOS 15.8.3 (Sequoia, measured from Apple's installer): every kernel symbol the five adapted kexts import exists in its
kernel collections; its AMDSupport (7.0.0) has the same 401 vtables, with only 11 metaclass helper tables differing in
size and none of the 25 base classes the controllers subclass; its AMDFramebuffer has the same 8 vtables. Build the set
on the Mac that will run it: the build reads that system's AMDSupport version. Not yet checked on macOS 15: the user-space
imports and Objective-C messages (measured on macOS 26 only).


Measured on macOS 26.7.1 (Intel, no GCN card in that Mac):
- every kernel symbol the five kexts import exists in macOS 26's kernel collections (after the rebinds), and
  `kmutil print-diagnostics` resolves all five kexts' dependencies against macOS 26's boot and system collections;
- the 25 AMDSupport base classes the controllers subclass have the same vtable sizes in macOS 12 and macOS 26;
- the rebuilt Metal driver, OpenGL driver, both video drivers and the shader-compiler libraries resolve every symbol
  they import on macOS 26, and the Metal driver loads with 777 of the 785 Objective-C messages it sends implemented
  (the 8 others are GPU-profiler trace calls).

Not yet measured: a real GCN card on macOS 26 (testers wanted), the full kernel link (needs Apple's Kernel Debug Kit
for the exact build), whether macOS 26 accepts these kexts from `/Library/Extensions`, and cards whose device id is
not on Apple's lists (for example R9 290 `67B1` or R7 260X `6658`).
