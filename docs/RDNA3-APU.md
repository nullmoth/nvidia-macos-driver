# RDNA 3 integrated GPUs (Phoenix / Hawk Point, Strix / Krackan) — status 2026-12-06

RDNA 3 APU port: new file, on top of the RDNA 3 port (PORT.md). BSD-3-Clause, as the repository; `src/rdna3/smu_apu.hpp`
carries AMD's MIT notice (ported message ids). Nothing here has run on an APU. Nothing was read from NootRX, NootedRed,
MetalCyan or any ChefKiss code or document. Sources: Linux `6addb4f38557` (lib/linux), linux-firmware `9ff0f3ab`
(lib/linux-firmware), libdrm `data/amdgpu.ids` (main, 2026-12-06), LLVM 23.1.6 `ELF.h`.

**What it is:** the same `make kext GEN=3` kext claims the RDNA 3 APUs too. An APU is told apart twice, by PCI id
(`Sku::isRdna3Apu`) and by GC version (`FwSet::isApu`, AMD_IS_APU by GC: `amdgpu_discovery.c:3414-3434`); the two must
agree or the compute side does nothing. Every discrete RDNA 3 path is unchanged (`apu.active` false, the old maps).
It stays inert unless booted with `rdna3-bringup=<n>`, as the discrete port.

## 1. What changed

| Part | Files | What |
|---|---|---|
| Ids, names | `src/sku.hpp`, `src/rdna3/apu_names.hpp` (generated, `tools/gen/rdna3/apunames.py`) | 15BF 15C8 1900 1901 (Phoenix / Hawk Point), 150E (Strix Point), 1586 (Strix Halo), 1114 1902 (Krackan): generation 3, 178 (device, revision) names from amdgpu.ids, CU count 0 (unknown) |
| Families, stems | `src/fwset.hpp` | Gc1101/Gc1104 -> gfx1103, Gc1150..Gc1153 -> gfx1150..gfx1153 (`kfd_device.c:421-450`); per IP version: MP0 13.0.4/13.0.11/14.0.0/14.0.1/14.0.4/14.0.5 -> `psp_<v>_toc` + `_ta` (APU PSP: TOC + TA only, `psp_v13_0_4.c:44-50`, `psp_v13_0.c:105-118`, `psp_v14_0.c:79-85`), SDMA 6.0.1/6.1.0-3, DCN 3.1.4/3.5.0/3.5.1 (`amdgpu_dm_dmub.c:729-749`), VCN 4.0.2/4.0.5/4.0.6 (`amdgpu_vcn.c:59-63`), MP1 -> smu_v13_0_4 (13.0.4/13.0.11) or smu_v14_0_0 (14.0.0/1/4/5) with driver-if 8 / 7 / 6 |
| Firmware | `tools/build/fetch-firmware.sh`, `tools/build/rdna3-fwconfig.sh`, `src/fwblobs.S`, `src/compute.cpp` `fwBlobR3` | 23 new groups (6 GC sets x 7 blobs, 6 TOC+TA pairs, 5 SDMA, 3 DMCUB, 3 VCN = 72 files, all present at 9ff0f3ab). An absent group's symbols are defined EMPTY, so no `#ifdef` in C++ and a missing group reads as "no firmware". No sOS, no SMU file for an APU (both come with the system BIOS) |
| Register maps | `tools/gen/rdna3/apumap.py` -> `src/rdna3/gfxregs_apu.hpp`, `docs/rdna3/apumap-report.txt` | Every register of `gfxregs_gc11.hpp` (+ SDMA0 instance-0 constants + compute.cpp's RCC_CONFIG_MEMSIZE) re-looked-up BY NAME in the header Linux uses per APU IP version: GC 11.0.1/11.0.4 = gc_11_0_0 + RLC_RLCS_BOOTLOAD_STATUS `{1,0x4e7e}` (`gfx_v11_0.c:62-63,3113-3128`); GC 11.5 = gc_11_5_0 (193 same, 47 moved — the whole GC hub block +4 —, 4 missing); MMHUB 3.3 (12 moved, all to seg 1, +0x100); NBIO 7.7 / 7.11; MP0 13.0.4 (seg 1) / mp_13_0_2 / mp_14_0_2; MP1 13.0.4 seg 1 (`smu_v13_0_4_ppt.c:46-53`), 13.0.11 and 14.0.x seg 0 |
| Register access | `src/compute.cpp` `apuMapInit` / `apuReg` / `rd` / `wr` | On an APU every access goes through the map of its IP versions; a block with no map (DCN, OSSSYS, HDP, UMC, ...) or a register in no row is refused (kNoSeg: read all-ones, write dropped). Any APU IP version with no map (MMHUB not 3.3, NBIO not 7.7/7.11, unknown MP0/MP1) stops the compute side at start |
| SMU | `src/rdna3/smu_apu.hpp` (MIT), `compute.cpp` `smuSend`/`smuSendNative` | APU PMFW ids from `smu_v13_0_4_ppsmc.h` / `smu_v14_0_0_ppsmc.h`. The kext's discrete ids are translated (DisallowGfxOff 0x29 -> 0x1A, AllowGfxOff 0x28 -> 0x19, versions 2/3) and every other one is refused: 0x29 is PowerDownIspByTile on an APU |
| Stage 2 | `compute.cpp` `stagePspApu` | Read-only: sOS alive (C2PMSG_81 != 0, `psp_v13_0_4.c:61-68`), the build's TOC + TA for that MP0 parsed (not sent; `AmdFw::parseTa`), PMFW GetPmfwVersion / GetDriverIfVersion (vs 8/7/6) / GetEnabledSmuFeatures(0,1) (`smu_cmn.c:823-831`). Nothing loaded, no ring, no feature enabled |
| Stage 3+ | `compute.cpp` `stageGfx` | Refused on an APU: the APU RLC autoload goes through the PSP TOC (`amdgpu_psp.c:887-910`) with the IMU in mission mode (`gfx_v11_0.c:7256-7257`); not ported |
| F32 CP images | `src/amdfw.{hpp,cpp}` `cpKind`, `buildGfxImagesF32` (MES/IMU/RLC shared with the RS64 builder through `addMesImuRlc`, moved unchanged) | The APU command processor is F32 (pfp/me/mec gfx header v1.0; RS64 only for a v2.0 pfp, `gfx_v11_0.c:754-757`). Non-RS64 ucode ids CP_PFP, CP_ME, CP_MEC1, CP_MEC1_JT (`gfx_v11_0.c:758-818`); payloads per `amdgpu_ucode.c` (PFP/ME default slice :1107-1110, MEC1 = ucode - jt*4 :906-911, MEC1_JT = jt*4 at ucode + jt_offset*4 :913-918); PSP types CP_PFP 2, CP_ME 1, CP_MEC 4, CP_MEC_ME1 5 (`amdgpu_psp.c:3144-3154`, `psp_gfx_if.h:212-216`); CP_MEC1_JT skipped when the PSP has autoload (`amdgpu_psp.c:3490-3494`), true for every APU MP0 here (:184, not cleared at :239-248/:264-266). On an APU, stage 3 builds and logs this list (`Compute,ApuF32Images`) and then stops: nothing is sent. Registers: the PSP front-door path needs no F32 load register; its completion wait reads CP_STAT and RLC_RLCS_BOOTLOAD_STATUS (`gfx_v11_0.c:3110-3128`, 4961-4967), both already in the APU maps (the latter at `{1,0x4e7e}`). The direct-load F32 path (`gfx_v11_0_cp_gfx_load_pfp_microcode` :3210, `_me_` :3428, `cp_compute_load_microcode` :3935) is not used |
| Memory | `src/device.cpp` `probeMemSize`, `compute.cpp` `logSurvey` | VRAM = UMA carve-out: RCC_CONFIG_MEMSIZE as on discrete (`gmc_v11_0.c:686-690`; NBIO 7.7/7.11 keep it at `{2,0xc3}`), reported as read (no GiB rounding), plausibility 64 MiB..128 GiB; carve-out system address = MMMC_VM_FB_OFFSET << 24 (`mmhub_v3_3.c:704-713`; Linux maps it directly on x86-64, `gmc_v11_0.c:701-704`), published `VRAM,CarveoutPhys`; no BAR resize on an APU (`gmc_v11_0.c:692-696`); one SDMA (`sdmaCount()`) |
| VBIOS | `src/device.cpp` `copyVBIOSFromVFCT` | ATY,bin_image if injected, else ACPI VFCT (platform expert "ACPI Tables"; `amdgpu_bios.c:484-486`, layout `atombios.h:9270-9300`), never the expansion-ROM BAR an APU lacks |
| Display | `src/device.cpp` | No DCN access on an APU: boot-pipe reader and EDID skipped, the desktop stays on the firmware framebuffer. `apumap-report.txt`: DCN 3.1.4 has all 21 compared boot-pipe constants equal to DCN 3.2's; DCN 3.5/3.5.1 move 10 of them (to DCN 4.1's values) |
| Code objects | `src/codeobj.cpp` | GEN 3 also accepts gfx1103 (0x44), gfx1150 (0x43), gfx1151 (0x4a), gfx1152 (0x55), gfx1153 (0x58) |
| Test | `test/rdna3-port-test.cpp`, Makefile deps | APU arms below |

## 2. Proven offline (m6, 2026-12-06)

Built on m6 (macOS 27.2, CommandLineTools SDK with Kernel.framework, Apple clang 21.0.0), deps from `fetch-linux.sh`,
`fetch-firmware.sh` (126 firmware files), submodules Lilu 0515f40 / MacKernelSDK 05094e5:
- `make kext GEN=3`: rc 0, `AMDRadeonRDNA4` 24,944,448 bytes, sha256 `6f40237a...acd2dd93`; 35 firmware groups embedded
  (12 discrete + 23 APU), 172 APU firmware symbols; embedded sizes equal the files (psp_13_0_4_toc 2560, _ta 254976,
  gc_11_0_1_rlc 157040, gc_11_5_0_rlc 166528, sdma_6_0_1 34560). `make kext` (GEN 4, RDNA 4 regression): rc 0.
- Symbol check: `nm -u` 517 imports, 0 missing against `tahoe_have.txt` + Lilu `nm -gU`; 0 `___chkstk_darwin`;
  controls: a planted `_nm_planted_missing` is reported missing, `_IOLog` and Lilu `solveSymbol` found. 0 home paths.
- `make test-rdna3`: rc 0, 116 ok, 0 FAIL, "rdna3-port-test: all checks passed". Discrete RS64 lists unchanged:
  gc_11_0_0/2/3 26 images each, gc_12_0_1 19.
- **F32 image list built for every APU set** (gc_11_0_1, 11_0_4, 11_5_0-11_5_3): 18 images, SDMA_UCODE_TH0 SDMA_UCODE_TH1
  CP_PFP CP_ME CP_MEC1 CP_MEC1_JT CP_MES CP_MES_DATA CP_MES1 CP_MES1_DATA IMU_I IMU_D RLC_RESTORE_LIST_GPM
  RLC_RESTORE_LIST_SRM RLC_IRAM RLC_DRAM RLC_P RLC_G (gc_11_0_1), every payload inside its blob; 17 without CP_MEC1_JT (the
  APU PSP's autoload case, what the kext builds). Checked against the headers: CP_PFP 263168 B at 256; CP_MEC1 267008 B =
  ucode 267904 - jt 224*4; CP_MEC1_JT 896 B at ucode + 66752*4: the jump table is the MEC ucode's last 224 dwords.
  Negative: an F32 set with its MEC jump table outside the ucode, with a 1 KiB MEC, or without mes1, and a mixed RS64/F32
  set get no F32 list; the F32 builder refuses a discrete RS64 set.
- **The APU command processor is F32, not RS64.** `gc_11_0_1/11_0_4/11_5_0-3_pfp|me|mec.bin` carry gfx header v1.0
  (44-byte header, jump table at dword 65536 + 128 for pfp/me, 66752 + 224 for mec, inside the ucode); the discrete
  `gc_11_0_0_pfp.bin` is v2.0 (RS64). amdgpu enables RS64 only for a v2.0 pfp (`gfx_v11_0.c:754-757`).
  `AmdFw::cpKind` recognises F32 sets; `buildGfxImagesF32` builds their PSP image list (below); `buildGfxImages` (RS64)
  still gives them none, and stage 3+
  stays refused on an APU. The rest of each APU set parses: RLC v2.3, MES v1.0 (both pipes), IMU v1.0, SDMA v2.0.
- Negative arms that fire: a truncated, half-cut or jump-table-out-of-range v1.0 pfp is rejected; F32 pfp beside an RS64
  me is rejected; a discrete GC 11.0.0 set handed an F32 pfp gets no image list; a TOC read as a TA, a truncated TA; PSP
  files chosen by MP0 version only (an APU MP0 never names a discrete sOS, nor the reverse; a TA and an sOS package share
  the v2.0 format, so the format alone cannot tell them apart).
- `tools/gen/rdna3/apumap.py`: the counts in section 1; `docs/rdna3/apumap-report.txt`.

## 3. Needs a real APU (UNKNOWN until measured)

- Whether the Lilu framebuffer hooks attach to an APU's GOP framebuffer at all (the discrete path is the only one seen).
- BAR5 size and whether every mapped register lies inside it: an APU's register BAR is small (512 KiB on the RDNA 2 APUs,
  `rdna2igpu-smu13/DESIGN.md` T6). A register past it reads all-ones here (refused, logged as a failed read); Linux reaches
  those through the NBIO PCIE index/data pair. Not ported: test 1 says whether it is needed (MP0/MP1 mailbox above it).
- Whether the discovery binary sits at carve-out top - 64 KiB (`amdgpu_discovery.c:311-323`, what `loadOnDieDiscovery`
  reads); the DRIVER_SCRATCH and ACPI fallbacks (`:347-366`) are not ported.
- Which MP0/MP1/SDMA/NBIO/MMHUB/DCN versions sit beside each GC; the SDMA/GC pairing used in the tests is a guess (any
  SDMA 6 blob parses).
- GFXOFF at hand-over: APUs commonly power GFX down; the survey's GC reads are guarded only after a DisallowGfxOff that the
  APU PMFW may or may not need here.
- Stage 3+: PSP ring + TOC load, TMR, IMU mission mode, MES 11 on an APU, SDMA 6.x packets; DCN 3.1.4/3.5 display;
  VCN 4.0.x; NBIO 7.11 HDP flush names (the map takes `BIF_BX0_*`, `nbio_v7_11.c` uses `BIF_BX1_*` for PCIE index/data).
- Noticed, not changed: `choosePool` reads DCN 4.1 DMCUB/HUBP offsets on discrete RDNA 3 too (refused on an APU).

## 4. First five tests on a real APU (one boot each; keep a known-good EFI on USB)

1. **Inert + match.** Boot once without `rdna3-bringup`: one "inert" line. Then `rdna3-bringup=1`: log shows
   `VBIOS: <n> bytes from ACPI VFCT`, `discovery: on-die binary valid`, `apu: 1002:<id>, GC ... map 1|2, MMHUB 3.3.x map 1,
   NBIO ... map 1|2, MP0 ... MP1 ...`, the survey with GC/MMHUB readable, `apu: UMA carve-out <n> MiB at system physical
   0x...` equal to the BIOS UMA setting, `Compute,APU` and `VRAM,CarveoutPhys` in ioreg, desktop on the GOP. Record every IP
   version and BAR5's size here. Negative arm: no `rdna4-compute`/stage-2 line.
2. **Stage 2, read-only** (`rdna4-compute=2`): `psp: apu: sOS running (C2PMSG_81 ...)`, `<stem>_toc parses ... _ta parses`,
   `PMFW smu_v13_0_4|smu_v14_0_0, program ... driver interface 8|7|6 (resp 0x01 ...)`, features mask. A `0xffffffff` on
   C2PMSG_81 or no PMFW answer = a register outside BAR5 (port the NBIO index/data path) or a wrong segment: stop there.
3. **GFXOFF round trip** (same boot-args + `rdna4-gfxoff=0`): `gfxoff: DisallowGfxOff -> 0x01` through the APU id 0x1A, and
   the log line for any discrete id that was refused (must name it, never send it).
4. **Boot pipe on Phoenix (DCN 3.1.4)**: only after checking DCN 3.1.4 instance strides and the DIG route against
   dcn_3_1_4 (the constants already agree): enable `discoverPipe` for DCN 3.1.4 and read the lit OTG/DIG. Reads only.
5. **Stage 3 design check, offline first**: the F32 image list is built (section 2); port psp ring create +
   LOAD_TOC for MP0 13.0.4 and the IMU mission-mode start, run `make test-rdna3`, then one boot with `rdna4-compute=3`: RLC bootload status at
   `{1,0x4e7e}` with BOOTLOAD_COMPLETE.
