# RDNA 3 port (RX 7000) — status 2026-12-06

RDNA 3 port: new file. The repository stays BSD-3-Clause, copyright Sunneva N. Mariu (`LICENSE`, unchanged); every changed
file carries a short "RDNA 3 port" note. Nothing here has run on an RDNA 3 card. Nothing was read from NootRX, NootedRed,
MetalCyan or any ChefKiss code or document.

**What it is:** a compile-time generation switch, not a fork. `make` builds the RDNA 4 kext exactly as before; `make GEN=3`
builds an RDNA 3 kext from the same sources (products in `Build/...-<CONFIG>-RDNA3`). A kext claims only its own
generation's PCI ids, and the RDNA 3 kext is **inert unless booted with `rdna3-bringup=<n>`**, and then runs only the
pieces checked against RDNA 3's Linux headers (below). Sources: Linux `6addb4f38557` (the commit `lib/linux` pins),
linux-firmware `9ff0f3ab` (the commit `lib/linux-firmware` pins), Mesa `f5cb8ee0`, libdrm `data/amdgpu.ids` (main, 2026-12-06).

## 1. Where RX4Darwin is chip-specific

| Part | Where | RDNA 4 specifics |
|---|---|---|
| Device ids, names, CU counts | `src/sku.hpp`, `src/plugin.cpp` `isOurDevice` | 7550/7551/7590 |
| Firmware set | `src/fwset.hpp`, `src/fwblobs.S`, Makefile `FW_*`, `tools/build/fetch-firmware.sh` | one set per GC version (psp/smu 14.0.x, sdma 7, gc_12_0_x incl. uni_mes, dcn_4_0_1, vcn_5_0_0) |
| Firmware containers -> PSP image list | `src/amdfw.cpp` `buildGfxImages` | SDMA hdr v3, RS64 stacks P0 (+MEC P1), uni_mes for both MES pipes, RLC v2.2 |
| GC/SDMA/GC-hub/MM-hub/NBIF/MP register map | `src/gfxregs.hpp` (≈280 `Reg`s + bit fields) | gc_12_0_0, mmhub_4_1_0, nbif_6_3_1, mp_14_0_2 |
| Bring-up stages 1-7 (survey, PSP+SMU, RLC autoload, GC hub+SDMA, MEC queue, kernels) | `src/compute.cpp`, `src/runtime.cpp`, `src/psp.cpp`, `src/sdma.*`, `src/mes.cpp`, `src/ih.cpp` | gfx_v12_0 / sdma_v7_0 / mes_v12_0 (v12_structs.h, mes_v12_api_def.h) / OSSSYS 7 |
| SMU | `src/gfxregs.hpp` (msgs, feature bits), `src/clk.cpp`, `src/smu_metrics.h`, `src/smu_overdrive.h` | smu_v14_0_2 messages, smu14 driver-if 0x2E tables |
| Display (DCN 4.0.1) | `src/pipe.*`, `modeset.cpp`, `pipe2.cpp` + `pipe2_linux_*.inc`, `dcn_init_linux.inc`, `dmubload.cpp`, `cursor.cpp`, `dpphy.cpp`, `dptrain.cpp`, `dsc.cpp`, `hdr.hpp`, `audio.cpp`, `device.cpp` | DCN 4.1 offsets duplicated per file; register sequences generated from Linux's dcn401 code |
| GPU code | `src/shaders/*.s` (hand-written gfx12 ISA), `*.cl`, generated `src/*_kernel.h`/`*_codeobj.h`, `src/gfx12_draw*.h`, `src/codeobj.cpp` (gfx1200/1201 e_machine) | gfx1201 |
| Metal | `tools/metal/m3/air2amdgpu.cpp` (AIR -> AMDGPU via LLVM, `createTargetMachine(..., "gfx1201")`, gfx12 S#/T# descriptors, gfx12 shader ABI), `tools/metal/native/RDNA4MTLDevice.mm` (gfx12 draw streams) | LLVM AMDGPU backend, target gfx1201; not Mesa/ACO |
| Vulkan | `userspace/vulkan/mesa-patches/0001..` RADV Darwin backend with Mesa's canned `gfx1201` device table | gfx1201 |
| Video | `src/vcn.cpp`, `src/jpeg.cpp` (vcn_5_0_0 regs/firmware) via RADV Vulkan Video | VCN 5.0 |

## 2. What was ported (all build-time `AMDRadeonRDNA4_GEN == 3` unless "both")

- **Ids and gate (both):** `src/sku.hpp` — 14 RX 7000 / Pro W7000 / V710 ids, names per (device, revision) from libdrm
  `amdgpu.ids`, `generation()`. CU counts for RDNA 3 = 0 (unknown; not invented). `src/plugin.cpp` `isOurDevice` matches
  `generation(device) == build generation`; `pluginStart` of an RDNA 3 build returns at once without `rdna3-bringup`.
- **Firmware (both):** `src/fwset.hpp` — GC 11.0.0/11.0.2/11.0.3 families (gfx1100/gfx1102/gfx1101: `kfd_device.c:417-432`),
  per-IP stems (MP0->psp_13_0_{0,7,10}, MP1->smu_13_0_{0,7,10}, SDMA0->sdma_6_0_{0,2,3}, DCN 3.2.{0,1}->dmcub
  (`amdgpu_dm_dmub.c:738-742`)), refusal of 744B rev 00 (kicker set) and 744C rev CE (`gc_11_0_0_rlc_1.bin`,
  `gfx_v11_0.c:780-784`). `src/fwblobs.S` + `tools/build/rdna3-fwconfig.sh` + Makefile: one embedded group per IP version;
  the DCN 4 / VCN 5 loaders find an empty blob in an RDNA 3 build and refuse. `src/compute.cpp` `fwBlobR3` picks each blob
  by the card's own discovery versions; survey now records MP0/MP1/SDMA0/MMHUB/DCN versions (ioreg `Compute,Survey`).
- **PSP image list (both, keyed on the pfp blob's own ip_version_major):** `src/amdfw.cpp` — SDMA 6 TH0+TH1, RS64 PFP/ME
  P0+P1 stacks and MEC P0..P3, MES sched (`_mes_2`) + KIQ (`_mes1`), RLC v2.3 RLC_P/RLC_V (types from `psp_gfx_if.h`,
  order from `amdgpu_ucode.h`). `kMaxGfxImages` 20 -> 32.
- **Register map:** `tools/gen/rdna3/regmap.py` generates `src/rdna3/gfxregs_gc11.hpp` from `src/gfxregs.hpp` **by Linux
  register name**: reverse-lookup each RDNA 4 value, look the name up in gc_11_0_0 / mmhub_3_0_0 / nbio_4_3_0 / mp_13_0_0,
  compare GC field layouts in the sh_mask headers. Result (`docs/rdna3/regmap-report.txt`): **186 same, 83 moved,
  9 missing, 6 renamed (each cited), 58 with different fields**, SDMA instance formula verified for all 22 SDMA registers.
  Missing ones become `{kNoSeg, 0}` (refused by `regByteOffset`: reads all-ones, writes dropped). 7 bit-field fixups
  (BOOTLOAD_STATUS bits, SDMA F32_CNTL.TH1_RESET, no SDMA UCODE_INIT_DONE, GCVM_CONTEXT*_CNTL shift, SMU 13 feature bits,
  driver-if 0x3D/0x35). MMHUB 3.0.1 (seg 1) and 3.0.2 (other offsets) are mapped at run time by the card's MMHUB version
  (`mmhubReg`, `compute.cpp` `rd/wr`). SMU message ids are identical in smu_v13_0_0/13_0_7/14_0_2 ppsmc.h; PSP mailbox
  offsets identical in mp_13_0_0/mp_14_0_2. `sdmaReady()`: SDMA 6 has no init-done bit, amdgpu does not wait (`sdma_v6_0.c:826-832`).
- **Boot pipe (DCN 3.2):** `src/pipe.hpp` DCN 3.2 offsets (3.2.0 == 3.2.1 for all, 4 instances checked; the same lookup
  reproduces every DCN 4.1 constant), `src/pipe.cpp` DCN 3.2 route (no FE enable / stream mapper on DCN 3.2: decided from
  the enabled back-end's DIG_FE_SOURCE_SELECT and DIG_MODE).
- **Safe defaults:** `src/trial.cpp` (compute stage 1 = survey, reads only; accel/MES/VCN/GFXOFF/HDR/VRR/audio/hotplug off),
  `device.cpp` (modeset off, EDID off, attach probes limited to pipe + VRAM size), `plugin.cpp` (no extra heads),
  `runtime.cpp` (defensive quiesce not run: OSSSYS 6 not ported), `gfxring.cpp` (clearstate_gfx11.h).
- **Compiler target:** `codeobj.cpp` accepts only gfx1100/1101/1102 objects in an RDNA 3 build (e_machine 0x41/0x46/0x47,
  LLVM `ELF.h`); `tools/gen/build-shaders.sh MCPU=gfx1100 OUT=src/rdna3` (OpenCL kernels; the `.s` ones are gfx12 ISA,
  skipped); `tools/metal/m3/build.sh MCPU=...` and `air2amdgpu` (`AIR2AMDGPU_MCPU`, default gfx1201).
- **Fetch scripts:** `fetch-linux.sh` / `fetch-firmware.sh` also take the RDNA 3 headers and blobs.

Files: changed `Makefile`, `src/{amdfw.cpp,amdfw.hpp,codeobj.cpp,compute.cpp,compute.hpp,device.cpp,fwblobs.S,fwset.hpp,
gfxregs.hpp,gfxring.cpp,pipe.cpp,pipe.hpp,plugin.cpp,runtime.cpp,sku.hpp,trial.cpp}`, `tools/build/{fetch-firmware.sh,
fetch-linux.sh}`, `tools/gen/build-shaders.sh`, `tools/metal/m3/{air2amdgpu.cpp,build.sh}`; new `src/rdna3/gfxregs_gc11.hpp`
(generated), `tools/gen/rdna3/{regmap.py,fwheaders.py}`, `tools/build/rdna3-fwconfig.sh`, `test/rdna3-port-test.cpp`,
`docs/rdna3/{regmap-report.txt,fw-headers.txt}`, this file.

## 3. Build result and what is proven offline

- `make` / `make GEN=3`: **stop at check-config** — `lib/linux is not set up ... run tools/build/fetch-linux.sh` (rc 2).
  `lib/Lilu`, `lib/MacKernelSDK`, `lib/linux`, `lib/linux-firmware` are empty submodules in this checkout; not fetched.
  `make GEN=5` refuses ("GEN is 3 (RDNA 3) or 4 (RDNA 4)").
- `make test` (RDNA 4 host suite, includes the edited `sku.hpp`/`pipe.*`): **rc 0, all passed** (ROM checks skipped, no ROM).
  `check-isa` with Homebrew llvm-mc: ok.
- `make test-rdna3 FW=<linux-firmware amdgpu dir>`: **rc 0, 23 checks passed** — all three GC 11 sets give amdgpu's 26
  images in order with every payload inside its blob; refusals fire (no mes1; SDMA 7 beside GC 11); the GC 12.0.1 set
  still gives its 19 images (RDNA 4 path unchanged); DCN 3.2 pipe discovery on a synthetic image (and its negative);
  generated map spot values, MMHUB 3.0.0/1/2 map, fixups.
- Kext sources syntax/semantic-checked with `clang++ -fsyntax-only -mkernel -fapple-kext` against the Xcode-beta SDK's
  Kernel.framework (no MacKernelSDK/Lilu here), both generations: `compute.cpp codeobj.cpp gfxring.cpp trial.cpp pipe.cpp
  amdfw.cpp vcn.cpp` 0 errors; `runtime.cpp device.cpp` 11 errors each, all inside the SDK's `RootDomain.h`, identical on
  the untouched source tree; `plugin.cpp` needs Lilu headers (not checked). `src/fwblobs.S` assembled for GEN 3 with the
  real blobs: 35 symbols, sizes equal the files, `rdna4_fw_dmcub` empty. Not linked; no kext produced.
- Firmware containers (`docs/rdna3/fw-headers.txt`): SDMA 6 hdr v2.0, RLC v2.3 (204-byte header, RLCV ends at EOF), RS64
  pfp/me/mec v2.0, MES v1.0, IMU v1.0, PSP 13.0.0 package = SYS_DRV SOS TOC KDB SPL RL (no SOC/INTF/DBG: `psp.cpp:127`
  skips absent parts), 13.0.10 has SOC/INTF/DBG.

## 4. Not ported / only a real RX 7000 can answer (UNKNOWN until measured)

- Which MP0/MP1/SDMA/MMHUB/DCN versions sit beside each GC version (bring-up test 1 publishes them).
- Display beyond reading the lit pipe: mode sets, extra heads (`pipe2_linux_*.inc`, `dcn_init_linux.inc` must be regenerated
  from dcn32/dcn321 code), DMUB load/commands, cursor, AUX/DDC EDID (HPD_Y 0x28f7 etc. are DCN 4.1), DP training, DSC,
  HDR, DP audio, the audio function's PCI ids (`Info.plist` IOPCIMatch AB40/AB28 are RDNA 4's).
- MES 11 (`mes.cpp` speaks mes_v12_api_def.h; needs mes_v11_api_def.h frames, `CP_UNMAPPED_DOORBELL` has no GC 11 register),
  MQDs (`v12_compute_mqd` / `v12_gfx_mqd` -> v11_structs.h), SDMA 6 packet formats vs SDMA 7 (not compared), IH (OSSSYS 6),
  HDP 6, GFXOFF, clock gating, gfx11 golden registers (the two GC 12 ones are dropped as kNoSeg).
- SMU 13 tables: metrics, overdrive/fan, PPTable layouts (`smu_metrics.h`, `smu_overdrive.h` are SMU 14.0.2's).
- GPU code: every `src/shaders/*.s` and `gfx12_draw*.h` stream is gfx12 ISA/state; gfx11 code objects not generated;
  `codeobj.cpp` does not yet match the object's target to the card's (gfx1100 vs 1101 vs 1102).
- Metal/OpenGL: air2amdgpu's ISA follows `MCPU`, but its gfx12 S#/T# descriptors, shader ABI and the native driver's draw
  streams (`RDNA4MTLDevice.mm`) are GFX 12's. Ray tracing (gfx12 BVH ops) not looked at.
- Vulkan: Mesa has canned `navi31` (744c, 96 CU) and `navi33` (7480, 32 CU) tables but no `navi32`; the RADV Darwin
  patch hard-codes `find_canned("gfx1201")` and its ABI headers (`navi48_native_abi.h`).
- Video: VCN 4.0 / JPEG 4 (`vcn_4_0.c`), off in RDNA 3 builds (empty VCN 5 blob).
- Kicker-firmware and rlc_1 cards are refused; the emulator (`emu/`) models only RDNA 4.

## 5. First five bring-up tests, in order (one change per boot; keep a known-good EFI on USB; cold power cycle between failures)

1. **Match + read-only survey.** `make GEN=3`, boot-args `rdna3-bringup=1` (defaults: compute stage 1, modeset/EDID/heads off).
   Pass: kernel log shows the plugin version and "attach probes limited ..."; `ioreg` has `Compute,Survey` with GCVersion
   0x0b0000/0b0002/0b0003, MP0/MP1/SDMA0/MMHUB/DCN versions, GRBM_STATUS not all-ones, sane MMMC_FB_BASE/TOP, `VRAM,TotalMB`,
   and `Pipe,*` naming the GOP's OTG/DIG/link/signal; desktop on the GOP mode. Record the versions here (fills §4's first row).
   Also boot once without `rdna3-bringup`: the log must say the build is inert.
2. **PSP sOS + SMU firmware (stage 2).** add `rdna4-compute=2`. Pass: "psp: RDNA 3 set by IP version ...", sOS sign of life
   (C2PMSG_81 non-zero), SMU GetSmuVersion OK and GetDriverIfVersion 0x3D (13.0.0) or 0x35 (13.0.7). Stop on a PSP timeout.
3. **RLC autoload of the GC 11 set (stage 3).** `rdna4-compute=3`. Pass: the 26 images of `make test-rdna3` loaded, then
   RLC_RLCS_BOOTLOAD_STATUS with GFX_INIT_DONE (bit 0) and BOOTLOAD_COMPLETE (bit 31), CP RS64 program counters moving.
   Before it: check what stage 3 sends the SMU beyond feature enables (tables are SMU 14's, §4).
4. **GC hub + SDMA test write (stage 4).** Needs first: SDMA 6 packet formats checked against sdma_v6_0 (sdma.hpp),
   and the GCVM context fields re-read from the report. Pass: SDMA0 ring rptr advances and the test write lands in VRAM.
5. **EDID / boot-display read path on DCN 3.2.** Needs first: AUX/DDC/HPD offsets `device.cpp` `probeEDID` and the AUX code use, regenerated with the
   regmap method against dcn_3_2_0. Then `rdna4-noedid=0`: the monitor's EDID read and named in System Settings, nothing else
   written. (Compute queue and kernels, stages 5-7, come after MQD/MES 11 and gfx11 code objects.)
