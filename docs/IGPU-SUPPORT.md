# Integrated graphics: what works, on which macOS, and how we know

Evidence labels as in docs/AMD-SUPPORT.md. **measured (n/N)** counts first-login reports since 1 November 2026 from
machines whose ONLY graphics is the iGPU (no NVIDIA or AMD card), n of them with Metal on the iGPU. Machines with a
card beside the iGPU are left out: there "Metal" names whichever GPU macOS picked as the default.

## Intel

| Generation | macOS 15 | macOS 26 | macOS 27 (Liberator) |
|---|---|---|---|
| Sandy Bridge (HD 2000 / 3000) | non-Metal desktop through OpenCore Legacy Patcher 3.0's root patches (community; its Sandy Bridge patchset applies from macOS 13 on with no upper limit, and 3.0 adds macOS 26; pre-release), which 1401 already routes these machines to (the OCLP path, SIP lowered by the user's choice) | same; NullMoth's `package/snb` (docs/INTEL-SANDY-BRIDGE.md) is a kernel-side alternative that leaves the sealed volume alone: both kexts link into a macOS 26.7.1 kernel collection (offline-checked) | none |
| Ivy Bridge, Haswell, Broadwell (HD 4000 - Iris Pro 6200) | none | Apple's macOS 12 drivers rebuilt by `package/inteligpu` (docs/INTEL-IGPU-LEGACY.md): every kext import resolves on macOS 26 after its rebinds and kmutil reports dependencies OK, the rebuilt Metal drivers load and implement every Objective-C message they send (measured on macOS 26.7.1 without the GPU): the full kit build ran end to end (INTELIGPU_OK, all three generations) and every generation's kexts link into a real macOS 26.7.1 kernel collection; Metal compiles through Apple's own GPUCompiler plug-in. OpenGL shader compiling on Haswell needs a parser macOS 26 no longer ships (not checked further): offline-checked; Broadwell measured 6/6 (how those machines got their driver is not in the reports) | carried from the Mac's macOS 26 where it runs them; all three generations' kexts link into a macOS 27.2 kernel collection (offline-checked) |
| Skylake, Kaby / Amber Lake, Coffee / Comet Lake (HD / UHD 5xx-6xx) | Apple, native: Kaby 5/5, Coffee/Comet 39/44 | Apple, native: Kaby 5/5, Coffee/Comet 79/81 | carried from macOS 26 (Apple's driver) |
| Ice Lake (Iris Plus G4 / G7) | Apple, native: measured 1/1 | Apple, native | carried from macOS 26 |
| Tiger Lake (Iris Xe) | community: WhateverXe 0.8.7 (Apple's own Tiger Lake driver; 1401 pins it, opt-in); measured 0/4 | same; measured 24/31 | none (WhateverXe's graphics package stops before 27) |
| Alder Lake (UHD 7xx / Iris Xe) | same as Tiger Lake (15.8 only, not 15.9+); measured 3/4 | same; measured 27/40 | none |
| Raptor Lake (UHD 7xx / Iris Xe) | same; measured 0/5 | same; measured 40/79 | none |
| Rocket Lake (UHD 750) | NullMoth's Rocket Lake port of WhateverXe 0.8.7 (`package/rocketlake`, docs/ROCKET-LAKE.md), opt-in with -wex-rkl on a 500-series chipset: builds, every import resolves on macOS 26, WhateverXe's own tests add no failure: offline-checked, not yet on a machine; 68 reports with a card beside it, none with Metal on Intel | same | none |
| Meteor / Arrow Lake (Arc iGPU) | GuC no longer fails with the display kept off (the cause of the field's "Enabling uc failed (-5)", fixed); NullMoth's xe kernel port (Linux 6.14 xe, MIT): the kernel driver links on macOS 15.8.3 and 26 (every import resolves, kmutil dependencies OK): offline-checked, not yet on a machine; Metal on it goes through Mesa's Intel Vulkan driver, whose xe backend creates a device and a compute pipeline on every Meteor, Arrow and Lunar Lake id against a fake xe kernel (offline-checked); these chips go to xe with the boot argument nmxintelxe=1 | same; measured 2/2 (driver source not in the reports) | none |
| Lunar Lake | NullMoth's xe kernel port (Linux 6.14 xe, MIT): the kernel driver links on macOS 15.8.3 and 26 (every import resolves, kmutil dependencies OK): offline-checked, not yet on a machine; Metal on it goes through Mesa's Intel Vulkan driver, whose xe backend creates a device and a compute pipeline on every Meteor, Arrow and Lunar Lake id against a fake xe kernel (offline-checked) | same | none |
| Arc A-series (DG2) and Arc B-series (Battlemage), Panther Lake | NullMoth's kernel port (i915 for DG2, xe for Battlemage and Panther Lake) claims every id; Mesa's Intel Vulkan driver creates a device and a compute pipeline on all 25 DG2 ids (i915) and all 26 Battlemage / Panther Lake ids (xe, Battlemage with its VRAM) against a fake kernel: offline-checked, not yet on a card | same | none |

The Tiger / Alder / Raptor Lake machines without Metal on macOS 26 are the open gap: WhateverXe is opt-in, its Mac app
switch installs the graphics package after the first start, and those reports do not say whether it was turned on.

## AMD

See docs/AMD-SUPPORT.md (Vega iGPUs: NullMoth's NMVegaAPU kit or the user's own NootedRed; RDNA 2 iGPUs: NullMoth's
RDNA2iGPU bring-up kit; RDNA 3 iGPUs: the RDNA 3 port's next target).
