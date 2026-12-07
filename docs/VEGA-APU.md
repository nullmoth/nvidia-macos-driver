# NMVegaAPU: Vega-based Ryzen APUs on Apple's own Tahoe 26.7.1 Vega stack

Targets: Raven 15DD, Picasso 15D8, Renoir 1636, Lucienne 164C, Cezanne 1638, Barcelo 15E7
(gfx902/gfx909/gfx90c; GC 9.1/9.2.2/9.3; DCN 1.0/2.1; SMU 10/12; PSP 10/12; VCN 1/2).

Sources used: Apple's binaries from the input kernel collection, Linux amdgpu (torvalds/linux master), and
linux-firmware. No NootedRed/NootRX/MetalCyan or other ChefKiss-derived material was opened, searched or used.

Input KC: `SystemKernelExtensions.kc` sha256 `c29d75fc8d22cfa880675fa181917d2159aefda336df665169977a259bea56c8`
(AMDRadeonX5000 CFBundleVersion 7.0.1, OSBundleUUID dcbfbebe4da8397baefd0e11aff1c119). Every address below is a VA
in that KC. The kext refuses to patch unless the 16 prologue bytes in `patches.tsv` match.

Folder map: `kexts/` (extracted, not committed), `nm/` and `dis/` (symbol and disassembly dumps), `tools/`
(`macho.py`, `capstable.py`, `disfn.sh`, `fwfind.py`, `ucdesc.py`, `prologues.py`, `gen_personalities.py`),
`linux/` (fetched sources), `fw/` (linux-firmware blobs), `kext/NMVegaAPU/`, `scripts/fetch_fw.sh`.

---

## 0. The finding that sets the route

Apple's `AMDRadeonX5000HWLibs` (the default plug-in for every non-Apple Vega) already carries AMD's own APU code.
It is not used on any Mac, but it is there and its tables cover all six target ids:

| What | Evidence |
|---|---|
| CAIL caps rows for every target id, family 142 | `capstable_fam142_X5000.txt` (from `_CAILAsicCapsInitTable` @0x60aa640, 849 rows, stride 0x38): 15DD x58 (RAVEN_A0 / RAVEN2_A0), 15D8 x13 (PICASSO_A0 / RAVEN2_A0), 1636 x7, 1638 x1, 164C x1, 15E7 x1 (all RENOIR_A0 or RENOIR_A0_E) |
| CAIL Raven/Renoir init | `_Cail_Raven_InitFunctionPointer`, `_Cail_Renoir_InitFunctionPointer`, `_Cail_Raven_MemoryConfigAndSize` @0x480d209, `_Cail_Raven_GetIntegrateAsicFbMcBaseAddr` @0x480d276 (calls `_gc_9_1_get_mc_vm_fb_location_base`, <<24), `_CAIL_ReConfigUmaSpLayout`, `_CailPrepareUMASPInterleaving` (`nm/AMDRadeonX5000HWLibs.apu.txt`) |
| IP blocks for APUs | prefixes in `nm/AMDRadeonX5000HWLibs.nm`: `gc_9_1_` (18), `gc_9_3_` (4), `sdma_4_1_` (4), `sdma_4_1_2_` (3), `mmhub_9_1_` (3), `nbio_7_0_` (16), `vm_9_1_` (8), `vm_9_3_0_` (7) |
| PowerPlay SMU10/SMU12 | 155 `_PhwRaven*`, 91 `_PhwRenoir*`, `_SmuRaven_Initialize`, `_Raven_SendMsgToSmc`, `_Renoir_SendMsgToSmc`; `_Cail_Raven_CheckSmuVersion` @0x480cda7 sends msg 2 through MP1 C2PMSG_66 (0x3b10a08) and polls C2PMSG_90 (0x3b10a68) |
| PSP 10/12 | `_psp_asic_type_init` @0x45cbd44: MP0 10.0.0 -> type 3, 10.0.1 -> 4, 12.0.1 -> 0x11 (`dis/psp_asic_type_init.s` + jump tables at 0x45cbf2c/0x45cbf40/0x45cbf50) |
| Embedded GFX/SDMA/RLC ucode | descriptors `_Raven_*_UCODE`, `_Raven2_*_UCODE`, `_Renoir_*_UCODE` (48 bytes: size, version string, version, data ptr; `tools/ucdesc.py`). Older than linux-firmware: Raven PFP version 0x28 vs `raven_pfp.bin` 0xc3; Renoir PFP 0x35 vs 0xc5. No Picasso or Green Sardine descriptor exists. |
| DCN1 DMCU image | `raven_dmcu.bin` payload = `_dmcu_eram_dcn10` byte for byte, 22928/22928 (`fwfind_X5000HWLibs.txt`; this is also the positive control for the firmware search) |

So the low-risk route is not "write Raven support"; it is "let Apple's shipped HWLibs run its own Raven/Renoir
path, and fix the few places where the kernel accelerator and the matching logic assume a discrete Vega".

## 1. How the Tahoe Vega stack picks a chip (measured)

1. **Gate properties.** `AMDSupport` matches every 0x1002 device (`IOPCIMatch 0x00001002&0x0000FFFF`, score 65050,
   `plist_personalities.txt`). Its `AtiGpuWrangler::vendor_doDeviceAttribute` (@0x13b84370) sets `LoadAMDSupport`,
   `LoadController` (bit 0), and `LoadHWServices` + `LoadAccelerator` (bit 1) on the PCI nub (`dis/AMDSupport.s`
   0x13b845b7..0x13b84639). Apple's HWServices, accelerator and controller personalities all require these.
2. **PCI id lists.** HWServices (`AMDRadeonX5000_AMDRadeonHWServicesVega`), the accelerators (Vega10: 6860-687F,
   Vega12: 69A0-69AF, Vega20: 66A0-66AF) and `AMD10000Controller` match fixed `IOPCIMatch` lists. None has an APU id.
3. **HWLibs plug-in choice.** `HWServicesAbstract::start` -> `readProjectName()` reads `@0,name`, then
   `HWServicesVega::getMatchProperty` (@0x457bbe0) looks it up in `ProjectNameTable` @0x4580730 (7 rows: Araguaia,
   Donguil -> Load5700; Ucayali, Valdivia -> Load5400; Xingu -> Load5200; Envira, Japura -> Load5100) and defaults
   to `Load5000`; the result is published as `LoadPlugIn` and matched by the HWLibs personalities. A non-Apple
   device gets `AMDRadeonX5000HWLibs`.
4. **Chip/revision inside HWLibs.** CAIL picks the caps row by family + device + internal rev + external rev + PCI
   rev (`tools/capstable.py`, row layout `u64 family, device, hwRev, extRev, pciRev, caps*, golden*`).
5. **Accelerator class.** `AMDVega10GraphicsAccelerator::newHWInterface` (@0x4359538) builds a
   `AMDVega10Hardware` (0x20868 bytes). `getDeviceType` (@0x4359460) walks a 10-row table @0x4416860
   (device, rev, subvendor, subsys -> type); unknown ids get type 0. `AMDGFX9Hardware::initializeFamilyType`
   (@0x438144c) hard-codes family 0x8d (141). `AMDVega10Hardware::allocateHWEngines` (@0x438d820) creates GFX
   PM4 (+0x3b8), SDMA0 (+0x3c0), SDMA1 (+0x3c8), UVD7 (+0x3e0), VCE4 (+0x3f0).
   `AMDGFX9Hardware::setupAndInitializeHWCapabilities` reads GB_ADDR_CONFIG 0x63e, GB_BACKEND_MAP 0x63f,
   PA_SC_RASTER_CONFIG(_1) 0xd4/0xd5 live (offsets match `linux/gc_9_0_offset.h`:937,939,3581,3583), so shader
   engine/RB layout is not hard-coded per class.
6. **VBIOS.** `AMDHardware::setupCAIL` (@0x4392162) reads `cail_properties` and `ATY,bin_image` from the PCI nub and
   hands them to CAIL. On discrete cards `AMDSupport`'s `AtomBiosProxy` provides the image.
7. **VRAM.** `AMDHWMemory::initVRAMInfo` (@0x4371332) asks the HW interface (vfunc 0x2c0, then 0x18) for a 0x48-byte
   record and keeps +0x40/+0x48/+0x50/+0x58 (and +0x50 - +0x58 at +0x60). There is no UMA/APU string in
   `AMDRadeonX5000` at all (`strings | grep -i "uma|apu|stolen|carve"` found nothing APU-related); the size comes
   from CAIL, which has the Raven UMA path (section 0).
8. **Display.** `AMD10000Controller` is DCE 12.0/12.1 only: `_DCE_12_0_*`, `_DCE_12_1_*`, `Vega10Dce12BandwidthManager`,
   `Vega10Dce121BandwidthManager`; no HUBP/OPTC/DPP/DCN symbol (`grep -c` = 0). The X5000 family has **no DCN code**.
   HWLibs only carries DMCU firmware data (`_dcn1_fw*`, `_dcn21_fw*`) and DMCU loaders, not display programming.
   `AMDRadeonX6000Framebuffer` (Navi) does contain AMD DC with `dcn10_create_resource_pool` and
   `dcn21_create_resource_pool` (`x6000fb.strings`: 16840-16846, 17451-17454).

## 2. What an APU needs that a discrete Vega does not, and where it collides

| Need | Linux evidence | Apple X5000 stack | Collision / action |
|---|---|---|---|
| Match at all | `amdgpu_drv.c`:2134-2135, 2157-2160 (six ids, `AMD_IS_APU`) | no APU id in any IOPCIMatch | inject copies of Apple's own HWServices and Vega10 accelerator personalities with the APU ids (`kext/NMVegaAPU/Info.plist`, from `tools/gen_personalities.py`) |
| VBIOS from ACPI VFCT | `amdgpu_bios.c`:458-512, `amdgpu_get_bios_apu` :522-526 | setupCAIL reads `ATY,bin_image`; normally from AMDSupport/controller | NMVegaAPU parses VFCT (`include_atombios.h`:9272-9296) and publishes `ATY,bin_image` |
| UMA carve-out instead of VRAM | `gmc_v9_0.c`:1700-1701 (RCC_CONFIG_MEMSIZE), :1731-1738 (APU aperture = FB offset, size = real VRAM), `nbio_v7_0.c`:62-65 | CAIL has `Cail_Raven_MemoryConfigAndSize`, `GetIntegrateAsicFbMcBaseAddr`; X5000 has no UMA code | observe first (hooks on initVRAMInfo and Cail_Raven_MemoryConfigAndSize); the BAR0 aperture on an APU maps the carve-out, so the discrete "VRAM through BAR" model may hold - UNKNOWN until test 3 |
| SMU10/SMU12, firmware in system BIOS | `smu10_hwmgr.c`, `renoir_ppt.c` | PhwRaven/PhwRenoir present; no SMC firmware for APUs in `populateFirmwareDirectory` (it registers Vega10/12/20 UVD/VCE/SMC only, `hwlibs5000_fwdir.txt`) | none expected; SMU firmware is not loaded by the driver on APUs |
| PSP 10/12 (SOS already running) | `psp_v10_0.c`:40-60 (ASD+TA), `psp_v12_0.c`:37-58 | `psp_asic_type_init` knows 10.0.0/10.0.1/12.0.1; generic `psp_asd_bin` present, no APU ASD/TA | UNKNOWN whether Apple's PSP path needs an APU ASD; linux-firmware ASD/TA are pinned for Phase 2 |
| One SDMA | `amdgpu_discovery.c`:3521 (`num_instances = 1`) | Vega10 allocates 2 SDMA | Route allocateHWEngines: GFX + SDMA0 only |
| VCN, not UVD/VCE | `amdgpu_discovery.c`:3540/3557 (UVD_HWIP = 1.0.x, i.e. VCN), `vcn_v1_0.c`, `vcn_v2_0.c` | X5000 builds UVD7 + VCE4; no VCN engine class in X5000; no VCN firmware in X5000HWLibs | do not create UVD/VCE; hardware video is out of scope (no Apple code path) |
| DCN display | `amdgpu_dm.c`:2670-2694 (DCN 1.0.0/1.0.1/2.1.0) | none in X5000 family; DC with dcn10/dcn21 exists only in X6000Framebuffer | Phase 1 headless; Phase 3 option only |
| Family 142 | AMDGPU_FAMILY_RV | hard-coded 141 at +0x308 | parked hook, enable only if a reader matters |
| Raven2/Picasso/Green Sardine split | `amdgpu_device.c`:1538-1551, `soc15.c`:1026-1027 (rev >= 8 -> Raven2) | caps rows exist; 1638/15E7 mapped to RENOIR caps and Renoir ucode, while Linux uses `green_sardine_*` | Green Sardine on Renoir ucode is a risk: Phase 2 repoints ucode if test 2 fails |
| Board GPIO throttling | n/a (discrete-board signal) | `readThrottlingGPIO` reads a pad via the HW interface | Route: return false |
| Power/clock gating | `soc15.c` APU cg/pg flags | `Cail_Raven_EnablePowerGating`, `Cail_Raven_PowerGatingControl`, `PhwRaven_DisableGFXOFF` present | none at first; GFXOFF is a known APU hazard - keep Apple's defaults, log |

## 3. Route (least risk first)

**Phase 1 - headless Metal accelerator behind the firmware framebuffer (this tree).**
- The display stays on the UEFI GOP framebuffer (no AMD display driver attaches; `AMD10000Controller` cannot match).
- `NMVegaAPU` (our IOService on the APU's PCI nub) classifies the chip, logs the UMA size, publishes
  `ATY,bin_image` from VFCT, verifies every hook site, and only then sets `NMVegaAPU-Ready` and re-registers the
  nub. The injected Apple personalities match on `NMVegaAPU-Ready`, so Apple's code never starts half-prepared.
- Apple's `AMDRadeonX5000HWServices` -> `AMDRadeonX5000HWLibs` (default `Load5000`) runs its own Raven/Renoir CAIL,
  PowerPlay and PSP paths. Apple's `AMDVega10GraphicsAccelerator` runs with the engine list fixed.
- Opt-in only: boot-arg `-nmvegaapu`. Without it the kext identifies and stops.
- What this gives, if it works: a Metal device for compute and offscreen rendering. WindowServer will not composite
  on it (it is not attached to a display), so the desktop stays unaccelerated. That is the honest ceiling of Phase 1.

**Phase 2 - firmware.** Only if Phase 1 shows the embedded (older) ucode is refused or wrong: repoint the
`_<Chip>_*_UCODE` descriptors (data pointer + size) to verified linux-firmware payloads (`scripts/fetch_fw.sh`).
Needed most likely for Picasso (no descriptor of its own) and Green Sardine (Apple uses Renoir ucode).

**Phase 3 - display (high risk, not designed in detail).** There is no Apple DCN path in the Vega stack. The only
Apple DCN code is AMD DC inside `AMDRadeonX6000Framebuffer`, which has `dcn10_create_resource_pool` and
`dcn21_create_resource_pool`. Driving an X5000 accelerator with an X6000 framebuffer is a cross-family
pairing Apple never ships (although `AMDRadeonX5000_AMDRadeonHWServicesMIXED` exists in X5000HWServices, with
`createCailInterface`/`createTtlInterface`, purpose UNKNOWN). Until that is mapped, display = GOP framebuffer.

## 4. Patch / hook table

Full table with prologue bytes: `patches.tsv` (generated by `tools/prologues.py` from the extracted kexts).
In code: `kext/NMVegaAPU/src/HookTable.cpp` (all-or-nothing: resolve + byte-verify every site, then route).

| Kind | Site (KC VA) | Action |
|---|---|---|
| Route | `AMDVega10Hardware::allocateHWEngines` 0x438d820 | GFX + SDMA0 only |
| Route | `AMDVega10Hardware::readThrottlingGPIO` 0x438d9bc | return false |
| Observe | `AMDHWMemory::initVRAMInfo` 0x4371332 | log the VRAM record |
| Verify | `_Cail_Raven_MemoryConfigAndSize` 0x480d209 | not routed: `jne rel8` at bytes 13-14 would be copied into Lilu's 14-byte trampoline |
| Failsafe | `AMDGraphicsAccelerator::start` 0x431edc2 | routed only if the X5000 set fails verification: refuse on the APU, pass through for others |
| Observe | `AMDVega10Hardware::readChipRevFromRegister` 0x438d740 | meaning UNKNOWN, log |
| Parked | `AMDGFX9Hardware::initializeFamilyType` 0x438144c | 141 -> 142 if needed |
| Phase 2 | `_Raven_PFP_UCODE` 0x640eba0, `_Raven2_PFP_UCODE` 0x6473748, `_Renoir_PFP_UCODE` 0x64cdbb0 (+ siblings) | repoint ucode |
| None (checked) | setupCAIL 0x4392162, getDeviceType 0x4359460, getMatchProperty 0x457bbe0, `_CAILAsicCapsInitTable` 0x60aa640, `_psp_asic_type_init` 0x45cbd44, `_Cail_Raven_CheckSmuVersion` 0x480cda7, `vendor_doDeviceAttribute` 0x13b84370 | no change |

No byte patch of Apple's tables is needed for matching: the caps table already has the ids, and the plug-in
default is already X5000HWLibs. Plist personality injection replaces IOPCIMatch edits.

**Router = Lilu** (acidanthera, BSD-3-Clause, SDK 1.7.2; dependency `as.vit9696.Lilu` 1.6.0), `src/LiluHooks.cpp`:
`onKextLoadForce` on AMDRadeonX5000 / HWServices / HWLibs; at each load, `solveSymbol` + 16-byte compare for
every row of that kext. X5000: all verified, engine constructors resolved, an APU present and no discrete
X5000-family Vega in the box -> `routeMultiple` of 2 Route + 2 Observe sites; anything else -> only the Failsafe.
HWServices/HWLibs: verify and log only. `NMVegaAPU` sets `NMVegaAPU-Ready` only when `nmvegaRouterArmed()`
(plugin started with `-nmvegaapu`, PCI rescanned, APU present, not mixed, X5000 not yet seen).
Limits: Lilu routes request by request, so a failure part-way can leave earlier routes in place; the code then
routes the Failsafe. The Route bodies affect every Vega10 accelerator instance, which is why a box with a
discrete X5000-family Vega next to the APU is refused outright.

## 5. Firmware

`scripts/fetch_fw.sh` + `scripts/fw_pins.txt`: 62 files (raven, raven2, picasso, renoir, green_sardine: asd, ta,
ce, pfp, me, mec, mec2, rlc, sdma, vcn, dmcu/dmcub, gpu_info, ip_discovery, rlc_am4, kicker_rlc) from
linux-firmware commit `f567178d07c4873df35be4c7ae6bf2f3d289e860` (same commit as the sibling Navi work), fetched
from git.kernel.org, each checked against BOTH its SHA-256 and its git blob id from the upstream tree listing.
Phase 1 uses none of them. Controls run: 12/12 renoir files pass (rc 0); one flipped byte -> MISMATCH, file
deleted, rc 1; unknown prefix -> rc 1; all 62 -> rc 0.

## 6. Kext skeleton

`kext/NMVegaAPU/` - `src/NMVegaAPU.cpp` (service), `src/ChipTable.hpp` (Linux classification rules + UMA register
offset: BAR5 byte 0x378C = (NBIO seg2 0x0D20 + RCC_CONFIG_MEMSIZE 0x00C3) * 4, from `vega10_ip_offset.h`:245,
`nbio_7_0_offset.h`:4250-4251, `soc15.c`:697-699), `src/HookTable.*`, `src/Replacements.*`, `src/kmod_info.c`,
`Info.plist` (generated), `build.sh`.

Build: `LILU_SDK=<Lilu.kext/Contents/Resources> KERN_SDK=<MacKernelSDK> kext/NMVegaAPU/build.sh` compiles 7
TUs one at a time (5 ours + Lilu `plugin_start.cpp` + `kmod_info.c`; `_realmain` = `NMVegaAPUPlugin_kern_start`)
against MacKernelSDK headers and links only MacKernelSDK `libkmod.a`. Result: links, 53,928 bytes, sha256
`d76f7949...a3dc`; no build-machine path in the binary; `plutil -lint` OK.
Symbol check: `nm -u` = 317 symbols (`kext/NMVegaAPU/symbols_needed.txt`), all covered by the union of the
26.7.1 KC export list and Lilu's x86_64 exports; missing 0 (`symbols_missing.txt`). Controls: `_IOLog` and
`KernelPatcher::solveSymbol` found; a planted fake symbol reported missing. Unsigned; not loaded anywhere.

## 7. Proven offline / needs a real APU / first 5 tests

Proven offline (measured this run): everything in sections 0, 1 and the Apple column of section 2; the hook-site
bytes; the firmware pins and fetch controls; the kext compiles and links.

Needs a real APU: whether CAIL's Raven/Renoir path actually initialises on 26.7.1 with this glue; the meaning of
the initVRAMInfo record and whether BAR0-as-VRAM holds on UMA; whether Apple's embedded (older) ucode is accepted
by the PSP on current AGESA; whether null SDMA1/UVD/VCE slots are tolerated everywhere; whether personalities in a
third-party kext can name a system-KC bundle and rematch after `registerService()` on 26.7.1; whether the
`AMDRadeonX5000MTLDriver` userspace bundle accepts an unknown device id (that bundle was not available on this
host - UNKNOWN); GFXOFF/power gating behaviour.

First 5 tests, in order (each one run, one log, stop on first failure):
1. **Identify only** (no boot-arg): kext loads, logs chip/GC/MP0/caps row; `ioreg` shows `nm-chip`. Negative arm: on
   a discrete card it must refuse.
2. **Opt-in, router absent** (`-nmvegaapu`, VERIFY build): UMA MB logged and equal to the BIOS UMA setting;
   `ATY,bin_image` published and passes the ATOM check; hook verify logs "verify OK" for all sites. Apple stack
   must NOT attach (no `AMDRadeonX5000_*` objects in ioreg) - that is the negative control.
3. **Router present, observe-only** (Route hooks disabled, Observe on): HWServices + HWLibs attach; log CAIL UMA
   size and the initVRAMInfo record; accelerator must not submit work (stop before `createAccelChannels`).
4. **Full Phase 1**: Route hooks on; accelerator starts; GFX ring + SDMA0 ring tests pass in the kernel log; no
   SDMA1/UVD/VCE access. Decide on the parked family hook from what reads +0x308.
5. **Metal compute oracle**: a tiny compute kernel (buffer fill + add) on the APU's `MTLDevice`, pixel/byte diff
   against a CPU result, with a negative arm that must fail on wrong output.

## 8. Open risks

- Green Sardine (1638/15E7) runs on Renoir ucode in Apple's table; Linux uses separate files.
- Picasso has caps but no ucode descriptor of its own; which UcodeInfo it uses is UNKNOWN.
- `AMDSupport` still attaches to the APU (it matches all 0x1002 devices); what it does there is UNKNOWN.
- `readChipRevFromRegister` semantics UNKNOWN.
- No display at all in Phase 1 beyond the GOP framebuffer; brightness, sleep/wake and hot-plug are not handled.
