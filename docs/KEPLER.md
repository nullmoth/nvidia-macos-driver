# Kepler cards on macOS 26 (EXPERIMENTAL)

GeForce GTX 600 / 700 and GT 710 / 730 (GK104, GK106, GK107, GK110, GK208) last had drivers from Apple in macOS 11.
Those drivers still exist in Apple's own installers. NullMoth does not ship them: `package/kepler/` rebuilds them on
your Mac from Apple's downloads and installs them under `/Library`, without writing the sealed system volume.

## Steps

1. Command Line Tools (for python3): `xcode-select --install`
2. Build the set (about 30 GB free for the time it runs; downloads 24.8 GB from Apple):
   `bash package/kepler/kepler_build.sh --dest ~/kepler-set`
3. Check it on this Mac: `bash package/kepler/install-kepler.sh ~/kepler-set --check`
4. Install: `sudo bash package/kepler/install-kepler.sh ~/kepler-set`, approve the kexts in System Settings, restart.
5. Undo: `sudo bash package/kepler/install-kepler.sh --uninstall`, restart.

## What the build does

- Downloads macOS Big Sur 11.7.10 and Monterey 12.7.4 full installers from Apple's servers; each is checked against
  the SHA-256 in `kepler_pins.sh` before anything is read from it.
- Takes out the five Kepler kexts, the four GeForce bundles and the x86_64 system caches.
- macOS 11 keeps the bundles' executables inside its system cache. `unslide.py` rebuilds each one as a stand-alone
  file: every pointer the cache records is turned back into a relocation or a symbol import, Objective-C data the cache
  pre-arranged is put back in the form the runtime arranges itself, and the file layout follows the memory layout
  (macOS 26's loader requires that). The Metal 3802 compiler library comes from the macOS 12 cache the same way.
- Rebinds 4 of GeForce.kext's inherited methods to their macOS 26 names (`kextsym.py`).
- Points the shader compiler at `/Library/GPUBundles/GeForceKepler/libLLVM.dylib` and GeForce.kext's Metal, OpenGL and
  video bundle names at `/Library/GPUBundles`, then signs everything ad hoc.

## Status

Measured on macOS 26.7.1 (Intel, no Kepler card): all five rebuilt executables load together; the 50 Metal driver
classes attach to macOS 26's Metal classes; every one of the 443 Objective-C messages the Metal driver sends has an
implementation. Every kernel symbol the five kexts import exists in macOS 26's kernel collections (GeForce.kext after
`kextsym.py` rebinds 4 parent methods that macOS 26 keeps in the same vtable slots under new names).
Not yet measured: a real Kepler card on macOS 26 (testers wanted), the full kernel link (needs Apple's Kernel Debug
Kit for the exact build), and whether macOS 26 accepts Apple-identifier kexts from `/Library/Extensions`.
