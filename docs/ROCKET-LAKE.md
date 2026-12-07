# Rocket Lake port for WhateverXe 0.8.7

Patch: `rkl-port.patch` (git diff against tag 0.8.7, commit 9092eb4). Every changed file carries a
"Rocket Lake port" comment; WhateverXe's BSD-3 notices are untouched. Nothing was installed, loaded or pushed.

## What it does

Rocket Lake (UHD 750/730; 4C80 4C8A 4C8B 4C8C 4C90 4C9A) runs on the same path as Alder Lake-S:
Apple's Tiger Lake driver with the Combo-only desktop display adapter, plus Rocket Lake coordinates.

- **Off by default.** RKL behaves exactly like 0.8.7 unless the iGPU property `wex-rocket-lake` = `01000000`
  is present (the boot argument `-wex-rkl` sets it). It also needs a 500-series PCH (Tiger Lake-H PCH, ISA bridge
  `0x43xx`/`0xA08x` & 0xFF80). 400-series boards (Z490/B460/H410) stay closed: Linux uses a different GMBUS map and
  hotplug bank there, and the Tiger Lake driver only programs the 500-series layout.
- **Safe first step:** `-wex-rkl-readout` (without `-wex-rkl`) records `RKLIdentity`, `RKLGTBoot`,
  `RKLGTSmallContract` and `RKLDisplayBoot` on the iGPU and changes nothing else (only ForceWake is written).
- **GT:** the small-GT backend (one slice, two DSS, 32/24 EU), the same fuse contract as ADL-S UHD 770/730.
- **Display, from Linux v6.12 i915 (MIT):**
  - VBT uses PHY-based mapping: A, B, C, D map to DDI A, B, TC1, TC2. There is no DDI C and no Type-C.
  - The donor's three Combo slots carry PHY A, PHY B and PHY C (TC1). PHY D (TC2) is excluded because it needs a
    fourth clock slot.
  - GMBUS pins 1, 2, 9, 10; HPD bits 16, 17, 24, 25 (TGP).
  - DPLL0, DPLL1 and DPLL4 (`0x46018`/`0x164294`) through one DPCLKA register. Clock-off is bit phy+10 and the select
    shift is 0/2/4/27.
  - Buffer translations come from the existing RKL tables. The DCO-fraction workaround 22010492432 is skipped, because
    Linux does not list RKL for it.
- **No PW_2 on RKL.** The donor's PW_2 request is kept out of hardware. Its state and PG2 fuse bit are emulated for
  the donor only.
- **Clock mux view.** The donor's DPCLKA view (PHY C off = bit 24, TC clocks gated) is translated to the RKL bits on
  every donor read and write.
- **Donor clock patches.** Five byte patches go to `enableClocks`/`disableClocks`/`hwDoGMBusRequest`, at the same
  offsets as ADL-S. They map DDI 0/1/3 to slots 0/1/2, send TC1 down the PHY C path with DPLL4, and allow GMBUS 9/10.

## Proven offline

- `python3 tools/build.py --release` builds both kexts (Lilu 1.7.2, MacKernelSDK). `nm -u` resolves against the Tahoe
  26.7.1 KC exports plus Lilu, with two exceptions: `IOService::_RESERVEDIOService0/1`, which official 0.8.7 also
  imports. The patch adds one import, `_gIOServicePlane`, which the KC exports. `plutil -lint` passes for both
  Info.plists.
- `tools/test.py`: 222 pass and 7 fail, against 221 pass and 7 fail for unmodified 0.8.7 on the same arm64 host. The
  failing set is identical in both. Three of those 7 (`provider_binding`, `compat_producer`, `compat_exports`) are
  x86-only; they pass for both trees when built with `-arch x86_64` under Rosetta. 82 donor/accelerator replays are
  skipped, because no exact `c004fc1a` donor is available. The Graphics payload copies differ by signature.
- New CPU test `tests/rocket_lake.py` passes with 11 named arms. It checks IDs, PHY/VBT/GMBUS/HPD coordinates, PCH
  classes, PW_2 emulation, the DPCLKA view in both directions, the RKL clock layout, probe binding, and that
  ADL-S/RPL-S values are unchanged.
- The patch anchors match the Graphics 0.4.6 donor byte for byte. Its `__TEXT` is identical in the Big Sur and Tahoe
  payloads. The patched code disassembles to the intended instructions, and the following `jae` reads the new flags.

## Only a real RKL machine can show

- Whether the RKL PW_2/FUSE bits read as zero (assumed); the real PG3/PG4 distribution timing.
- Whether 0x9140 reports VCS2 present on RKL (Linux: VCS0 only). If it does, the donor may schedule onto a missing
  VCS2.
- Whether the donor's Tiger Lake GT programming, workarounds and URB setup are correct for RKL's GT (Linux lists no
  RKL-only GT workarounds beyond the TGL/ADL-S set).
- DMC firmware: WhateverXe does not load DMC (Linux uses `rkl_dmc_ver2_03.bin`). The donor's own DC-state handling
  on RKL is UNKNOWN.
- Whether the native DDI-B path, PHY C on TC1, link training, HDMI/DP output, hotplug, sleep and Metal/video all work.
- Whether a 400-series board is ever usable.

## First 5 tests (on a B560/H510/Z590 + i5/i7-11xxx machine, one at a time)

1. Boot with `-wex-rkl-readout` only. Dump `ioreg -l -w0 | grep -E 'RKL(Identity|GTBoot|GTSmallContract|DisplayBoot)'`.
   Expect PCH class 2 (TGP) and `RKLGTSmallContract` = Yes. Record the 0x45404, 0x42000, 0x164280, 0x9140-derived
   fuses and the active DDI.
2. Boot with `-wex-rkl -wex-noaccel`, with one monitor on the port that VBT maps to DDI A or B. Check
   `ADLSFirmwareRoutes`, `ADLSClockReady`, `ADLSLanePowerReady`, `ADLSDisplayHooksReady` and `ADLSBootConsumers`,
   plus the `WEXComboClockPHY*` records, and look for a picture.
3. Repeat test 2 with the monitor on the TC1 connector (PHY C): check `ADLSComboPort3Ready`, DPLL4 enable in
   `WEXComboClockPHY2Enable`, and PHY C clock-off (bit 12) clear.
4. Drop `-wex-noaccel`: check Metal (any Metal sample), then hardware H.264/HEVC decode, and watch for VCS2 hangs.
5. Test hotplug, display sleep and wake, and two displays (A plus TC1). Then confirm a 400-series board stays closed
   (no `wex-rocket-lake` admission, 0.8.7 behaviour).
