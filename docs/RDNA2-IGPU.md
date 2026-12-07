# RDNA 2 integrated GPUs on Apple's own macOS 26 X6000 stack — design (offline)

Targets: Rembrandt 1681 (GC 10.3.3, gfx1035), Raphael 164E and Granite Ridge 13C0 (GC 10.3.6, gfx1036), Mendocino
1506 (GC 10.3.7, gfx1036 target). Second target assessed: RDNA 3 APUs (Phoenix/Hawk Point 15BF/15C8/1900, GC 11.0.1/
11.0.4; Strix 150E/1114, GC 11.5.x). Everything was measured offline on 2026-12-06; nothing ran on a GPU, nothing was
installed or loaded. Claims carry an address, file:line, or command; UNKNOWN = not measurable offline. No NootedRed,
NootRX, MetalCyan or other ChefKiss-derived material was opened, searched or used.

## 0. Inputs

| input | identity |
|---|---|
| Tahoe KC | `tmp/amdgcn/SystemKernelExtensions.kc`, 369229824 bytes, sha256 `c29d75fc…bea56c8` (stated 26.7.1; no build string inside). |
| kexts, nm, disassembly | re-used read-only from the Navi 22/24 kit: `navi22/kexts/` (HWLibs sha256 `4b36bebe…`, X6000 `aa1950b9…`, FB `fd0e188b…`), `navi22/{hwlibs6000,x6000,fb}.nm`, `navi22/dis/*.s`, `navi22/prelink_raw.xml`, `navi22/devcaptbl_6000.txt`. |
| tools (here) | `tools/mo.py`, `tools/xref.py` (copies), `tools/ipmap.py` (dumps `*_ip_version_mapping`), `tools/fn.py` (one function's disassembly). |
| Linux | torvalds/linux master in `linux/` (this kit) and `navi22/linux/`: discovery.c, nv.c, gfx_v10_0.c, gmc_v10_0.c, sdma_v5_2.c, psp_v13_0.c, amdgpu_ucode.c, amdgpu_smu.c, yellow_carp_ppt.c, smu_v13_0_4/5_ppt.c, dc_resource.c, dcn31/314/315/316 resource, kfd_device.c, gfx_v11_0.c, gmc_v11_0.c, sdma_v6_0.c, asic_reg/mp offsets. libdrm `data/amdgpu.ids` (main). |
| firmware | linux-firmware `f567178d07c4873df35be4c7ae6bf2f3d289e860` (same commit as the Navi/Vega kits): 35 files in `fw/`, each matched to the upstream git blob id of that commit (35/35) and pinned by SHA-256 (`kit/scripts/fw_pins.sha256`, `fw_blobids.txt`). |

## 1. What Apple's X6000 stack already knows (measured)

| piece | Rembrandt (10.3.3) | Raphael/Granite (10.3.6) | Mendocino (10.3.7) | evidence |
|---|---|---|---|---|
| IOKit match | no | no | no | no APU id in any X6000/HWServices/FB personality (`amd_infoplists.json`) |
| `DeviceCapabilityTbl` row | no | no | no | 269 rows, families 0x82/0x8d/0x8e/0x8f only (Raven/Renoir APU rows exist, family 0x8e) |
| `deviceTypeTable` | no | no | no | types 0..8 only, Vega/Navi ids (0xc77cba0, 0x54 rows) |
| GC function list | gate 2 refuses | gate 1 refuses | gate 1 refuses | `gc_init_fcn_ptr_list` 0xc27b119: minor < 6; 0xc27b444/44d: mask 0x35 = {0,2,4,5} → error print + return 2 |
| GC firmware | no | no | no | `gc_set_fw_entry_info`: 0xA0300 / 0xA0304 only (0xc27c341) |
| GC hub / MM hub (VM) | **yes**: row 10.3.3 → `vm_10_3_3_*` | no row | no row | `_vm_ip_version_mapping` 0xd3c6c10; `vm_10_3_3_hw_init` = `vm_10_3_1_hw_init` (`gc_10_3_1_initialize_registers` + `mmhub_2_3_0_initialize_registers`) + utcl2 bypass (0xc2a4f1e) |
| SDMA 5.2.x | **yes**: rev 3 → APU set `sdma_5_2_1_*` + embedded `_sdma_5_2_3_ucode` (ver 0x34, = linux yellow_carp_sdma ver; bytes differ, 14120/33792 equal) | rev 6 → plain 5_2 set + Navi21 ucode | rev 7 → same | jump table 0xc2cc6c4 (bound 4), 0xc2cc4a8 |
| PSP type | **yes**: MP0 13.0.1/13.0.3 → 0x13 | 13.0.5 → fail | 13.0.8 → fail | `psp_asic_type_init` tables 0xc2bbcfc/0xc2bbd10 |
| PSP function table | no (type > 0xf → return 1) | no | no | `psp_init_pfn_ptr` 0xc2bbd67, mask 0xff60 = psp_*_11_0 types only |
| SMU version enum | 13.0.1 → 0xf, 13.0.3 → 0x10 | 13.0.5 → 0x12 | 13.0.8 → 0x14 (unknown) | `smu_get_hw_version` table 0xc2dfd9c |
| SMU function list | **none** (stage 3: NullMoth's, §9) | none (stage 3: §9) | none (stage 3: §9) | `smu_init_function_pointer_list` 0xc2e00ef: enum > 0xa → `smu_assertion` line 0x17f, return 2; caller `smu_sw_init` fails (0xc2dd44b). 0 `_smu_13*` symbols |
| PowerPlay | data only: `_PHM_RembrandtCapsOverride` 0xdb2fa90, `_PHM_RembrandtRegistryKeysDefault` 0xdb2fb50 (no code or data xref); `PHM_IsAsicAPU` mask 0x1aa0401 = families 0x7d/0x87/0x8e/0x90/0x92/0x94/0x95 (not 0x97) | | | 0xc330eb4 |
| DMCUB firmware | **yes**: DCN 3.1.2/3.1.3 → `dmcub_dcn31_get_fw_constrant` | 3.1.5 → none | 3.1.6 → none | `dmcub_set_fw_entry_info` 0xc279c80..9c |
| Display (DAL) | **no DCN 3.1** | no | no | FB `resource_parse_asic_id` 0xc0071d0: families > 0x8f → -1 (0xc0071ec); jump table 0xc0072e0 covers 0x87..0x8f; DAL source paths: dcn10/20/21/30/302 only (`nm/fb_srcpaths.txt`) |
| Accelerator | Navi23 class allocates PM4 + 2×SDMA_GC_10_3_4 + VCN3 | | | `AMDNavi23Hardware::allocateHWEngines` 0xbe595fc..0xbe5967e |
| VBIOS source | `ATY,bin_image` property | | | strings in X6000Framebuffer and AMDSupport |

Linux facts used (all IP pairings from Linux names, not invented): family YC 146 / GC_10_3_6 149 / GC_10_3_7 151
(`dal_asic_id.h:231/240/246`, discovery.c:3736-3746); DCN 3.1 / 3.15 / 3.16 (`dc_resource.c:230-241`); MP0 13.0.1/3 =
yellow_carp, 13.0.5 = psp_13_0_5, 13.0.8 = psp_13_0_8 (`amdgpu_ucode.c:1308-1310`, `psp_v13_0.c:38-43`); APU PSP 13 loads
TOC + TA only, sOS already running (`psp_v13_0.c:105-118`); MP1 13.0.1/3/8 → yellow_carp ppt, 13.0.5 → smu_v13_0_5
(`amdgpu_smu.c:796-806`); SDMA 5.2.3/5.2.6/5.2.7 (`amdgpu_ucode.c:1377`, `sdma_v5_2.c:54-56`); every 10.3.x uses
gfxhub_v2_1, MMHUB 2.3.0/2.4.0/2.4.1 use mmhub_v2_3 (`gmc_v10_0.c:580-605`); APU VRAM = carve-out, aperture = FB offset
(`gmc_v10_0.c:686-704`); ext rev 1681 → 0x20 else rev+1 (`nv.c:823-826, 858, 885`). MP0/MP1 mailbox offsets are equal in
mp_11_0 and mp_13_0_2/13_0_5 (C2PMSG_64/69/70/71/81 = 0x80/0x85/0x86/0x87/0x91; MP1 66/82/90 = 0x282/0x292/0x29a).

## 2. APU lessons applied (from the Vega APU kit)

- **VBIOS**: APUs have no PCI ROM → the kext parses ACPI VFCT (bus/dev/fn + id match, 55AA+ATOM check) and publishes
  `ATY,bin_image` before Apple's personalities can match (Vega design §1.6/§2, linux amdgpu_bios.c:458-526).
- **UMA**: "VRAM" is the BIOS carve-out; HWLibs' own 10.3.3 VM path (mmhub_2_3_0) is the APU one, so the discrete
  "VRAM through BAR0" model is kept and measured (T3), not rewritten.
- **No dedicated-SDMA assumption**: HWLibs swip gets SDMA count 1 (Renoir's swip has 1, Navi23's 2 — dumps), and the
  accelerator releases SDMA1 + VCN3 after `allocateHWEngines`.
- **Display**: none of Apple's DAL covers DCN 3.1.x → display stays on the firmware GOP framebuffer (headless Metal).

## 3. Route chosen

**Sibling identity = Navi23 classes, Apple's own APU fragments inside HWLibs, gates widened, linux firmware injected,
headless (GOP display).** One Lilu plug-in, `com.nullmoth.RDNA2iGPU`, opt-in `-nmrdna2igpu`, staged:

- *stage 1 (default)*: identify, VFCT → `ATY,bin_image`, release Apple's HWServices (its personality waits for
  `NMRDNA2iGPU-Ready`), verify every HWLibs + X6000 site, write nothing, log the MP0/MP1 IP versions HWLibs reads from IP
  discovery (observe routes). Unpatched HWLibs must refuse the APU — the negative control. The accelerator never matches.
- *stage 2* (`nmrdna2igpu-stage=2`): commit the whole HWLibs set only if every site verified (PATCH_TABLE H1-H2, G1-G3,
  F1-F3, V1-V2, R1-R4), then set `NMRDNA2iGPU-HWLibs` to release the Navi23 accelerator personality, whose engine set is
  trimmed (A1). Any mismatch → nothing written, accelerator never released.
- *stage 3* (`nmrdna2igpu-stage=3`): stage 2 plus the SMU 13 APU function list (§9, PATCH_TABLE S1-S19, 21 byte
  checks in the same all-or-nothing set). Stages 1 and 2 never look at the S rows, so their behaviour is unchanged.

Why not the others: (a) a device-id spoof does not reach HWLibs (`populateDeviceInfo` reads config space, Navi kit
§1.2); (b) the X5000 (Vega) stack has no RDNA code; (c) the RX4Darwin path would mean writing GC10.3/SMU13/DCN31 from
scratch, while HWLibs already carries AMD's own Rembrandt VM, SDMA, DMCUB and PSP-type code.

**G1 — the measured stop.** HWLibs has no SMU 13 function list: `smu_init_function_pointer_list` asserts for every APU
enum (0x10/0x12/0x14), and `smu_sw_init` fails. Stage 2 is therefore an instrument that must reach exactly
`smu_assertion` line 0x17f. **Stage 3 closes G1 offline**: a route of `smu_init_function_pointer_list` hands MP1
13.0.1/13.0.3/13.0.5/13.0.8 contexts a NullMoth SMU 13 APU list ported from linux swsmu (§9). Whether PMFW answers it is
measured only on a real APU (T2b/T6).

## 4. Patch table

`PATCH_TABLE.tsv` (bytes, addresses, evidence) — code: `kit/kext/RDNA2iGPU/r2i_sites.hpp`, `r2i.cpp`. Rows re-used are
Vega20/Vega12 rows (X5000-only), not the Vega10 rows the Navi 22/24 kit uses; if another patcher already wrote an APU id,
the kext refuses.

## 5. Files

`kit/scripts/fetch_fw.sh` (pinned commit; blob id + SHA-256; controls: 2 files rc 0; wrong SHA pin → deleted, rc 1;
unknown prefix → rc 1), `fw_pins.sha256`, `fw_blobids.txt`, `fwpack.py` (48 components for 3 GC sets, asserted header
arithmetic → `kit/generated/fw_index.h`, `fw_data.s`), `gen_personalities.py` (→ `kit/generated/Info.plist`,
`plutil -lint` OK), `kit/kext/RDNA2iGPU/{r2i.cpp, r2i_sites.hpp, r2i_smu13.hpp, r2i_smu13.cpp (stage 3, MIT/AMD notice), kern_start.cpp,
kmod_info.c, Info.plist.in}`, `linux/swsmu13/` (fetched linux sources for §9),
`kit/kext/build.sh` (one TU at a time, MacKernelSDK `libkmod.a` only, flags as specified).

**Build status (v0.1 text, superseded): see §9.4 for the stage-3 build on m6.** Original note: This kit was written by a helper agent on the laptop while swap was 76-82 % of the 4 GB swap
file (`sysctl vm.swapusage`: 3372 MB then 3124 MB used); `00-AUTHORITY.md` says helper agents never build on the laptop
and every build there refuses above 70 % swap. Symbol check (nm -u vs tahoe_have.txt + Lilu exports) is therefore
UNKNOWN. Command for main, when pressure allows:
`LILU_SDK=…/src/lilu/Lilu.kext/Contents/Resources KERN_SDK=…/src/mks FW_DIR=<fetch_fw.sh out> PRELINK_XML=…/navi22/prelink_raw.xml kit/kext/build.sh`.

## 6. Unknowns and risks

- R1 SMU 13 (G1): **built offline** (stage 3, §9). Not proven on silicon; the open SMU items are listed in §9.6.
- R10 PowerPlay family switch (measured 2026-12-06): `PHM_Initialize` picks its back end by family − 0x82 (bound 0x13,
  0xc3302fb..0xc330336, table 0xc330e64): families 0x92 and 0x95 → `Phw_SwSmu_BackEnd_Initialize` +
  `PP_Tables_BackEnd_Initialize` + `PhwSoc15_Initialize` (0xc330338), i.e. the swsmu path that ends in this SMU list;
  **family 0x97 (Mendocino) is above the bound → `PHM_Initialize` returns 0xa (0xc3302f5, 0xc330e51)**. Handled at stage 3
  by the PHM route of §10.
- R2 PSP: Apple's psp_*_11_0 ring code on MP0 13.0.x (same mailbox offsets) and whether HWLibs skips the sOS/sysdrv
  bootloader when sOS is already running (`psp_bootloader_is_sos_running_11_0`); 21 other readers of psp+0x7d94 see 0x13.
- R3 Golden registers: none applied (golden pointer 0); linux has golden_settings_gc_10_3_{3,6,7} (gfx_v10_0.c:3484/3618/3643).
- R4 RLC: no RLCP / tap-delay sections in v2.2 files; lx6 dram 66048 bytes vs Apple Navi23 descriptor 0x4200.
- R5 Sibling IPs of 10.3.6/10.3.7 (ATHUB, HDP, NBIO, OSSSYS, MMHUB) come from the chip's IP discovery; HWLibs' maps
  have ATHUB 2.2.0/2.4.0, HDP 5.2.1, no NBIO 7.2/7.7 symbol — UNKNOWN until stage 1 logs the versions.
- R6 SDMA instance count = 1 and VCN 3.1.x released: assumed from the APU lesson, confirmed only by T2.
- R7 Accelerator without Apple's FB controller: the accelerator's `callPlatformFunction` (0xbdc8a60) expects a
  "Controller is enabled" notification from the FB; whether it starts without one is UNKNOWN.
- R8 Metal user-space bundle with an APU id: not available offline. 13C0 id is from the task brief only (absent from
  libdrm amdgpu.ids).
- R9 Mendocino family 0x97 is outside `PHM_IsAsicAPU`'s mask — handled at stage 3 (§10: PowerPlay runs it as 0x92).

## 7. RDNA 3 APUs (assessment, no build)

Apple's stack is no help beyond fragments: X6000HWLibs has `sdma_6_0*` (25 symbols), `mes_*` (233), `hdp_6*` (19),
`athub_3*` (22), and `smu_get_hw_version` maps MP1 13.0.4 → 0x11 and `PHM_IsAsicAPU` includes family 0x94 (GC 11.0.1) —
but 0 `gc_11*`, `vm_11*`, `imu*`, `mmhub_3*`, `smu_13*`, `psp*13*`, `vcn_4*`, `dcn32+` symbols and no GFX11 accelerator
class in AMDRadeonX6000. Route = the RX4Darwin RDNA 3 port (`rdna3/rx4d-rdna3/PORT.md`), whose tables cover only
GC 11.0.0/2/3 (MP0/MP1 13.0.0/7/10, SDMA 6.0.0/2/3, DCN 3.2.x, MMHUB 3.0.x). An APU needs:
- ids 15BF/15C8/1900 (Phoenix/Hawk Point), 150E/1114 (Strix/Krackan per libdrm) in `sku.hpp`, APU flag;
- GC 11.0.1/11.0.4 → gfx1103 (kfd_device.c:422-424), 11.5.0/1/2 → gfx1150/1151/1152 (kfd_device.c:436-444): new
  `fwset.hpp` groups `gc_11_0_1_*`, `gc_11_0_4_*`, `gc_11_5_x_*` (pfp/me/mec/rlc/imu/mes_2/mes1; all present at the pinned
  linux-firmware commit), `codeobj.cpp` e_machine for gfx1103/115x, shader rebuild with MCPU=gfx1103;
- MP0 13.0.4 (psp_v13_0_4 block, discovery.c:2890) and 13.0.11 / 14.0.x as **TOC + TA only** (psp_v13_0.c:105-118), no
  sOS/SMC load; MP1 13.0.4/13.0.11 (smu_v13_0_4_ppt) and 14.0.x (smu_v14_0_0_ppt) message maps instead of 13.0.0/7/10;
- SDMA 6.0.1 / 6.1.x, MMHUB 3.3.x (gmc_v11_0.c:588-590), NBIO 7.7, DCN 3.1.4 (Phoenix, dcn314) / 3.5.x (Strix, dcn35)
  instead of 3.2 for the boot-pipe reader, VCN 4.0.2/4.0.5;
- the APU memory model (carve-out VRAM, FB-offset aperture) and VBIOS from VFCT, exactly as here;
- IMU: gfx_v11_0 loads/starts IMU through `imu.funcs` (gfx_v11_0.c:849-852, 1610-1616) — whether APUs take that path is
  UNKNOWN from these files.

## 8. First five tests on a real APU (one boot each, `keepsyms=1`, log `log show --last boot --predicate 'eventMessage CONTAINS "r2i" OR sender CONTAINS "AMDRadeonX6000"'`)

1. **T1 identify** (`-nmrdna2igpu`): log `detected <chip> … stage 1`, `published ATY,bin_image (<n> bytes)`, `HWLibs
   verification PASSED`, `HWLibs MP0 IP x.y.z` / `MP1 IP x.y.z`; ioreg shows `NMRDNA2iGPU-Ready` and the HWServices
   object; **no** accelerator object; desktop stays on GOP. Negative arm: boot without the boot-arg → one "inactive" line.
2. **T2 stage 2** (`nmrdna2igpu-stage=2`): `HWLibs patched for <chip>`, SDMA/PSP lines, then the expected stop
   `smu_assertion … 0x17f`. Anything failing earlier (GC gate, VM, PSP ring) names the next fix. Record every IP version.
3. **T3 VRAM/PSP read-back** (same boot as T2): ioreg VRAM size = BIOS UMA setting; PSP C2PMSG_81 non-zero (sOS alive).
4. **T4** (after the SMU 13 list is built): GFX ring + SDMA0 ring tests in the kernel log; no SDMA1/VCN access.
5. **T5 Metal compute oracle**: buffer fill+add on the APU's `MTLDevice`, byte diff vs CPU, negative arm must fail.

Stage-3 tests (added with §9; T4/T5 above need stage 3, not stage 2):

2b. **T2b stage 3** (`nmrdna2igpu-stage=3`): `SMU13 13.0.x (enum 0x…): … function list installed (mailbox msg … resp … arg …)`,
   then from `hwInit`: `SMU13 MP1 FIRMWARE_FLAGS 0x… (INTERRUPTS_ENABLED 1 …)`, `SMU13 <interface> MP1 13.0.x: smu fw program …,
   version …`, `SMU13 enabled features 0x…, DPM running`, and **no** `smu_assertion … 0x17f`. A `SMC is not ready` line =
   PMFW did not answer GetSmuVersion (record msg/resp/arg from the event-11 line). Whatever stops next names the next fix.
   Negative arm, same machine: `nmrdna2igpu-stage=2` must still stop exactly at `smu_assertion … 0x17f` (stage 2 unchanged).
6. **T6 indirect register path** (Raphael/Granite Ridge, MP1 13.0.5, and the FIRMWARE_FLAGS read on every chip): the
   13.0.5 mailbox sits above the 512 KiB MMIO window. If HWLibs logs `smu_cgs_read_register`'s assert (line 0xf0/0xe4) or the
   flags read is 0xffffffff, Apple's indirect accessor is not SMN → replace `rd`/`wr` for those offsets with our own
   PCIe index/data (linux `amdgpu_device_indirect_rreg`). A YC chip (1681) answering on C2PMSG_66/82/90 is the positive
   control for the mailbox code itself.
7. **T7 Mendocino PowerPlay** (1506, `nmrdna2igpu-stage=3`): `PHM_Initialize: family 0x97 run as 0x92 (Rembrandt swsmu
   path) -> rc 1` (PP_Initialize_internal tests `rc == 1`, 0xc32f0be), and no PowerPlay failure after it. Negative arm:
   the same boot at stage 2 must log no PHM line (route absent) and PowerPlay must fail with 0xa.

## 9. SMU 13 APU function list (stage 3) — closes G1 offline

### 9.1 How HWLibs dispatches SMU work (measured, HWLibs sha256 `4b36bebe…`)

- `ipi_smu_create_context` (0xc31712c) registers `{smu_sw_init, smu_sw_exit, smu_hw_init, smu_hw_exit}` (0xc31713a..62).
  `ipi_smu_sw_init` (0xc3171d1) fills a 0x2c0-byte input (flags word +0x264 from `ttlDevIsSriovVf/PPOneVf/Pf`,
  `ttlIsApuDevice` bit 6, IP discovery block 8) and calls `smu_sw_init` (0xc2dd1c3), which allocates a 0x7b0-byte context,
  copies the discovery data to ctx+0x20 (register bases land at ctx+0x4c), sets ctx+0x2cc = 0x80000 (MMIO window), maps
  +0x264 into ctx+0x2d8 (bit0 = SR-IOV VF|PF, bit1 = PPOneVF) and calls `smu_init_function_pointer_list(ctx, {maj,min}, rev)`.
- `smu_init_function_pointer_list` (0xc2e00a7): enum = `smu_get_hw_version` → ctx+0x2c8; zero ctx+0x6c0 for 0xf0 bytes;
  `smu_read_config_space`; SR-IOV → no list (only 11.0.7 in PPOneVF); else enum ≤ 0xa → jump table 0xc2e0194
  (0: smu_9_0, 1: smu_9_0_1, 3/5/7: smu_11_0, 4: smu_11_0_2, 6/8/9/0xa: smu_11_0_7; 2 = Raven MP1 10.0.0 asserts too),
  enum > 0xa → assert line 0x17f, return 2; finally ctx+0x338 == 1 → `smu_update_function_pointers` (dummies).
  Enum map (0xc2dfc20, key maj<<16|min<<8|rev): 9.0.0→0, 9.0.1→1, 10.0.0→2, 11.0.0/2/5/7/9/11/12/13→3..0xa, 11.5.0→0xb,
  12.0.0/1→0xc/0xd, 13.0.0/1/3/4/5→0xe/0xf/0x10/0x11/0x12, else 0x14. So Apple ships no APU swsmu list at all.
- **Slot map** (ctx+offset → generic dispatcher that reads it; names from Apple's own `smu_11_0_7_create_function_pointer_list`
  0xc2e9efb and `smu_update_function_pointers` 0xc2e0fa3): 0x6c0 internal_sw_init, 0x6c8 internal_hw_init, 0x6d0 sw_exit,
  0x6d8 hw_exit, 0x6e0 per_engine_reset, 0x6e8 full_asic_reset, 0x6f0 notify_event, 0x700 soft/pp table control,
  0x708 fullscreen_event, 0x710 overdrive, 0x718 thermal, 0x720 fan, 0x728 dpm, 0x730 power, 0x738 ips, 0x740 azalia,
  0x748 ulv, 0x750 gfx_off, 0x758 system_features, 0x760 i2c, 0x768 power_feature_caps, 0x770 pm_log, 0x778 ras_status,
  0x780 notify_number_of_displays, 0x788 load_backdoor_ucode, 0x790 unload, 0x798 dummy_hw_init (no generic reader),
  0x7a0 push_to_stb, 0x7a8 get_ucode_consts (read by `smu_get_fw_constants` 0xc2ddf9f).
- **NULL handling** (what makes a partial list legal): `smu_internal_sw_init/hw_init/sw_exit/hw_exit` return 0 for a NULL
  slot (0xc2e01d5, 0xc2e02ce, 0xc2e027d, 0xc2e0341); every control wrapper returns 4 (0xc2e04b7 etc.); `smu_event_notify`
  returns 0 (0xc2e0a5b). With slot 0x6c0 NULL, `smu_get_fw_constants` is never called and `ipi_smu_sw_init` records SMU
  firmware version 0 (`ttlDevSetSmuFwVersion`, 0xc31752f) — no driver-loaded SMU firmware, as on every linux APU.
- `smu_hw_init` (0xc2dd505) runs slot 0x6c8; on success it publishes the service table (event_notify, resets, pp_table,
  OD, fan, thermal, fullscreen, dpm, power, ips, azalia, ulv, gfx_off, system_features, i2c, caps, pm_log, ras, displays,
  push_to_stb → ipi ctx+0x38..) that PowerPlay's `SW_SMUM_*` / `ipiSmu*` layer calls.
- Apple's mailbox (`_smu_11_0_7_send_message_with_parameter` 0xc2eda14): `smu_cgs_write_register(ctx, 0x29a, 0, 0, 4, 0)`,
  arg → 0x292, msg → 0x282, wait, read 0x29a. `smu_cgs_read/write_register` add ctx+0x4c[idx] and use an indirect accessor
  above ctx+0x2cc.

### 9.2 What the stage-3 list does (files: `kit/kext/RDNA2iGPU/r2i_smu13.{hpp,cpp}`, route in `r2i.cpp`)

`r2iSmuInitList` (route of S1) asks `smu13::claim(ctx, maj, min, rev, enum)`: MP1 13.0.1/13.0.3/13.0.8 → yellow carp
interface, 13.0.5 → smu_v13_0_5 interface (linux amdgpu_smu.c:796-806); SR-IOV contexts and every other version run
Apple's builder unchanged. Claim mirrors Apple's prologue (S2-S4) and fills nine slots; all others stay NULL.

| slot | does (linux source) |
|---|---|
| 0x6c8 hw_init | FIRMWARE_FLAGS logged (smu_v13_0_check_fw_status), **GetSmuVersion = the gate** (no answer → 3, Apple unwinds), GetDriverIfVersion vs 4/5 (warning only, smu_cmn_check_fw_version), DisallowGfxOff, PowerUpVcn, PowerUpJpeg (amdgpu_smu.c smu_hw_init APU branch), GetEnabledSmuFeatures(0/1) → ctx+0x18 + "DPM running" check (yellow_carp_is_dpm_running) |
| 0x6d8 hw_exit | PowerDownVcn, PowerDownJpeg, PrepareMp1ForUnload (smu_hw_fini → smu_disable_dpms → system_features_control(false)) |
| 0x6f0 notify_event | events 0/4/6/10 re-run hw_init (Apple 11.0.7 = power_up); 11 logs the mailbox registers; others 0 |
| 0x730 power_control | cmd 8/9 = gate/ungate: block 0 VCN, 1 JPEG (Power{Down,Up}{Vcn,Jpeg}), 4 (VCN1) no-op; else 4 |
| 0x750 gfx_off | 1 → DisallowGfxOff; 0 → (yellow carp: EnableGfxOff once, yellow_carp_post_smu_init) AllowGfxOff (smu_v13_0_gfx_off_control) |
| 0x758 system_features | enable → refresh mask; disable → PrepareMp1ForUnload, mask 0 |
| 0x768 power_feature_caps | u64 0 (caps bits not decoded; conservative) |
| 0x780 displays | 0 (no display-count message on these PMFW interfaces) |
| 0x790 unload | PrepareMp1ForUnload (once per hw_init) |

Mailbox = linux `smu_msg_v1` (smu_cmn.c): pre-poll response ≠ 0 (skipped for the first message, SMU_FW_INIT), write
resp 0 / arg / msg, poll ≤ 2 s in 1 µs steps (usec_timeout × 20), decode 0x1 ok, 0x0 timeout (→ 3), 0xFE unknown (→ 4),
others → 2, anything outside the six codes marks PMFW hung (SMU_FW_HANG). Serialised by one IOLock. Registers through
Apple's own `smu_cgs_read/write_register` (S16/S17), base index 0: yellow carp C2PMSG_66/90/82 = 0x282/0x29a/0x292
(the same offsets Apple's 11.0.7 code uses), 13.0.5 C2PMSG_2/33/34 = 0xbee142/0xbee261/0xbee262 + 0x2c0000 (linux's own
definition). Message ids: smu_v13_0_1_ppsmc.h vs smu_v13_0_5_ppsmc.h (the two number differently; EnableGfxOff is not
used for 13.0.5, as in linux).

### 9.3 Licence

Ported files: `r2i_smu13.hpp` and `r2i_smu13.cpp` carry AMD's copyright (2020; 2022 for smu_v13_0_5_ppsmc.h) and the
MIT/X11 permission notice verbatim, plus the list of linux files used. Every source file's header was checked before use
(10 fetched from github master — smu13/smu_v13_0.c, smu_cmn.c/.h, inc/smu_v13_0.h, six pmfw_if headers — plus
mp_13_0_2_sh_mask.h, amdgpu.h and amdgpu_device.c from git.kernel.org for single constants, plus 5 already in `linux/`:
amdgpu_smu.c, yellow_carp_ppt.c, smu_v13_0_5_ppt.c, mp_13_0_2/13_0_5_offset.h — every one "Permission is hereby
granted…", 0 SPDX GPL lines); no GPL-only file was used. Fetched copies: `linux/swsmu13/` in this kit.
Apple-side facts are NullMoth measurements (this section, PATCH_TABLE S1-S19), not code.

### 9.4 Build (m6, 2026-12-06)

Tree copied to m6 `/Volumes/Nullmoth/legacy/r2i-smu13`, built with the v0.1 command and SDKs from `…/legacy/r2i/src`
(`LILU_SDK=$R/src/lilu/Lilu.kext/Contents/Resources KERN_SDK=$R/src/mks FW_DIR=$R/fw PRELINK_XML=$R/navi22/prelink_raw.xml
bash kit/kext/build.sh`): rc 0, `RDNA2iGPU` 3886440 bytes, sha256 `e7e274d1…24ae3c` (v0.1: 3875048 bytes). No warning from
`r2i.cpp` or `r2i_smu13.cpp` (13 warnings in the log, all in Lilu headers; v0.1 had 10, the extra TU adds Lilu's 3).
`plutil -lint` Info.plist OK. Symbol check: `nm -u` = 321 imports (v0.1: 316; new: `_IODelay _IOLockAlloc _IOLockLock
_IOLockUnlock _memset`), 0 missing against `tahoe_have.txt` ∪ Lilu `nm -gU` exports; positive control: a planted
`_nm_planted_missing` is reported. Nothing installed or loaded.

### 9.5 Stage gating

`nmrdna2igpu-stage` now accepts 1..3. The 21 S checks run only when stage ≥ 3 and join the stage-2 all-or-nothing set
(one mismatch → nothing written, accelerator not released). The S1 route is added to the same `routeMultiple` call;
at stage 2 the request count excludes it. 13.0.8 → enum 0x10 still comes from R4 (stage ≥ 2).

### 9.6 What still needs a real APU (UNKNOWN offline)

1. Whether PMFW answers on the mailbox at all after Apple's PSP path (T2b) — GetSmuVersion is the first message.
2. Apple's indirect register path for 13.0.5 mailbox offsets and the FIRMWARE_FLAGS read (T6).
3. GFXOFF default after GOP hand-off (we DisallowGfxOff before Apple's GC init; whether that is needed or sufficient).
4. Whether PowerPlay (`Phw_SwSmu` + `PhwSoc15`) accepts 4 = unsupported from dpm/pp_table/thermal/fan/OD/pm_log slots, or
   needs the driver table (SetDriverDramAddr + TransferTableSmu2Dram of DpmClocks_t / SmuMetrics_t with GPU-visible memory
   from `smu_svc_allocate_memory_pool`) — the next SMU piece if T2b stops inside PowerPlay.
5. Mendocino: PHM family switch refuses 0x97 — closed at stage 3 by §10 (not proven on silicon).
6. Granite Ridge 13C0's MP1 version (the code claims only 13.0.1/3/5/8; anything else is logged by R4 and left to Apple).

## 10. Mendocino (1506, family 0x97) — PowerPlay family switch (stage 3)

### 10.1 What rejects 0x97 (measured; every family test in HWLibs, X6000 and the FB was listed)

Scan: every `cmp $0x7d..0x97` and every `family − base` index/mask form (`lea -0x7d`, `add $-0x7d`, `add $0xffffff7e`) in
`navi22/dis/{hwlibs6000,x6000,fb}.s`. Only three places treat 0x97 differently from 0x92/0x95, all in PowerPlay:

| site | test | 0x92 / 0x95 | 0x97 |
|---|---|---|---|
| `PHM_Initialize` 0xc32ff57 (inline) | family−0x7d ≤ 0x18 and bit in 0x1aa0401 → hwmgr+0x328 = APU | APU (bits 21 / 24) | **not APU** (0x1a > 0x18) |
| `PHM_Initialize` 0xc3302fb | index family−0x82, bound 0x13, table 0xc330e64 (20 entries, ends at 0xc330eb4 = `PHM_IsAsicAPU`) | entry 16 / 19 → 0xc330338: `Phw_SwSmu_BackEnd_Initialize` + `PP_Tables_BackEnd_Initialize` + `PhwSoc15_Initialize` | **index 0x15 → return 0xa** |
| `PHM_IsAsicAPU` 0xc330eb4 | same mask | true | **false** (callers: getPowerPlayTable, PhwDummy, PP_IRI_InitializeFunctionPointers ×2; all pass hwmgr+8) |

Not a 0x97-specific rejection (all three APUs behave the same): `AtiApplePowerTuneServices::createPowerTuneServices`
(0xc49c822, family−0x82 bound 0xf → 0x92/0x95/0x97 all take the Tahiti default, 0xc49c87f); `PHM_Initialize`
`family ≥ 0x92` (0xc32ff81) and `≥ 0x8f` tests; `PHM_Validate_ClockRequest` (0x8e..0x90 or == 0x92 special-case: 0x95 and
0x97 both take the general path, and Mendocino gets 0x92's after the alias); X6000 compares are `== 0x8f` / `== 0x8d`
(Navi/Vega only: no APU family matches any of them, an issue shared by all three chips, not fixed here); FB has no
family test beyond `resource_parse_asic_id` (D0, no display personality). Widening M4's bound was rejected: entries
20/21 would be `PHM_IsAsicAPU`'s code bytes.

### 10.2 Hook (PATCH_TABLE M1-M6; r2i.cpp `r2iPhmInit`)

Stage 3 and chip family 0x97 only: 7 byte checks (route prologue, the family copy into hwmgr+8, the inline mask, the switch,
table entries 16-19, `PHM_IsAsicAPU`'s range and mask) join the all-or-nothing set, and `PHM_Initialize` is routed in the
same `routeMultiple` call. The route writes 0x92 into the caller's asicInfo[0] (a stack struct of `PP_Initialize_internal`,
0xc32f0b2; PHM keeps no pointer to it, the only reads are 0x0-0xc at 0xc32fe5a-72 and the family via [rbp-0x58]), calls
Apple's function, then restores 0x97. Result: hwmgr+8 = 0x92 for the life of PowerPlay, so all three tests above take
Rembrandt's path. Why 0x92 and not 0x95: linux drives MP1 13.0.8 with `yellow_carp_ppt` exactly like Rembrandt
(amdgpu_smu.c:796-799), and the §9 list already treats 13.0.8 as yellow carp. Every other chip passes through untouched.

### 10.3 Firmware

Nothing to add. PSP 13.0.8 (`psp_13_0_8_toc/ta/asd.bin`, psp_v13_0.c:42-43) is already fetched and pinned (fw_pins.sha256,
fw_blobids.txt; also present in m6 `$R/fw`). MP1 13.0.8 has no driver-loaded firmware: PMFW is in the system BIOS on every
SMU 13 APU, and linux lists SMU firmware only for aldebaran / 13.0.0 / 13.0.7 / 13.0.10 (smu_v13_0.c:59-63).

### 10.4 Build (m6, 2026-12-06)

Same command and SDKs as §9.4: rc 0, `RDNA2iGPU` 3886832 bytes, sha256 `25b40849…3af3e65c`; no warning from `r2i.cpp` /
`r2i_smu13.cpp` (13 in the log, all Lilu headers). `plutil -lint` OK. `nm -u` = 321 imports, identical to the §9.4 build
(the route adds no import), 0 missing against `tahoe_have.txt` ∪ Lilu exports; planted `_nm_planted_missing` reported.
Nothing installed or loaded.

