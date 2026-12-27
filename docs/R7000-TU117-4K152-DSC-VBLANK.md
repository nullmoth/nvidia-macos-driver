# Lenovo Legion R7000 2020 (TU117): 4K 152 Hz 12 bpc over DSC, and the Turing vblank fallback

Hardware: Lenovo Legion R7000 2020, Ryzen 7 4800H, GTX 1650 (TU117, 10de:1f99), dGPU-only (both displays on
the NVIDIA GPU). macOS 26.7.4. Internal LQ156T1JW05 eDP 2560x1440@165, external HKC G28XR 3840x2160@152
(needs DSC). RM/NVKMS tree: open-gpu-kernel-modules 620.70.06. Two patches in `kexts/NVRM/patches/` came
out of this machine:

* `620-dsc-handshake-workaround.patch` — DP library: DSC caps on every assessment, a forced DSC support when
  the DPCD 0x60 read comes back zero, extra 150 ms retries at the max link configuration, no NLT/FLT first,
  and a HBR2 cap for the external (non-eDP) link.
* `620-rm-vblank-fallback.patch` — NVKMS: drive the RG interrupt callback list from the RM vblank callback
  when the HAL has no `SetupVBlankRgSemaphoreInterrupt` (Turing `nvEvoC5`).

**Other R7000-series models (4600H, R7000P 2020)**: both patches are Turing-generic rather than
TU117-only. The installer's `SUPPORTED_IDS` already lists the R7000P 2020's RTX 2060 (`10de:1f11`,
TU106) and the GTX 1650Ti (`10de:1f95`), and Turing's `nvEvoC5` HAL is the same, so the vblank
fallback applies to them too. The HBR2 cap and the cold-boot retries were measured only on the R7000
2020 with the HKC G28XR, and `nvmaxbpc=12` / the HiDPI override are specific to that panel and
external display; on a R7000P 2020 (stock 1080p panel) leave them out until re-measured. 4600H and
R7000P 2020 are platform-compatible but untested.

## 1. Cold-boot DSC: the caps read is skipped and the read can return zero

Two things kept the 3840x2160@152 mode list at 0 on cold boots:

* `ConnectorImpl::assessLink()` only called `ReadAndParseDSCCaps()` after an HPD long pulse
  (`bLinkStateToggle`). On a cold boot the sink never goes through that, so the DSC caps stayed empty and
  every DSC-only mode failed validation. The patch reads the caps on every assessment.
* `DeviceImpl::getDSCSupport()` reads DPCD 0x60 and treats a zero byte as "no DSC". This sink returns zero
  on a cold boot until the link has been up once (the caps are fine after a re-assess: ver 1.1, slice mask
  0xb, max slices 4, rc size 118). The patch forces `bDSCDecompressionSupported`/`bDSCSupported` when the
  read fails or returns zero, and logs the parsed caps (`DP-DEV> DSC caps parsed=...`).

`assessLink()` also gets three extra 150 ms retries at the max link configuration before accepting the
fallback (the 900 ms retry idea from #1369), and `train()` no longer tries NO_LINK_TRAINING /
FAST_LINK_TRAINING first.

## 2. HBR3 trains but channel equalization fails; HBR2 + lower DSC bpp works

Once the caps were read, the 152 Hz mode was validated and offered, but every attach failed link training:

```
DP_EVO> Link training failed: status=0xffff err=0x80000620 ltCounter=3 peakRate=810 lanes=1 fecRequested=1
```

`err=0x80000620` decodes with `NV0073_CTRL_DP_ERR_*` as LINK_TRAINING_ERR + CHANNEL_EQUALIZATION_ERR
(CR_DONE_LANE partial, EQ_DONE_LANE 0): the HBR3 (810 x 4) equalization does not pass on this sink under
the macOS port. HBR2 (540 x 4) trains reliably.

So `assessLink()` caps the external (non-eDP) link configuration at HBR2. The DSC calculation then picks
199 bpp (12.44 bpp) instead of 256 (16.06) for 3840x2160@152 and the mode trains and holds:

```
DPCONN> Notify Attach Begin (Head 0, pclk 1331520000 raster 4000 x 2190  199 bpp, DSC 1, FEC 1)
DPCONN> DSC Mode = DUAL
```

With `nvmaxbpc=12` the link runs 12 bpc RGB at 152 Hz (`nvmaxbpc` was previously limited to 10, and 12 bpc
was only reachable after the bpp dropped to 199). Measured: `metalfps2` 149.8-151.3 fps, a full-window
Chrome canvas animation 151.1 fps, `vsynctest` 152.1 Hz, no `Link not alive` / `Link training failed`
after the first attach.

## 3. Turing has no RG-semaphore vblank interrupt: RM vblank fallback

`nvApiHeadRegisterRgInterruptCallback()` returns NULL when `hal->SetupVBlankRgSemaphoreInterrupt == NULL`
(`nvEvoC5` on Turing leaves it NULL; the Turing head class header has no RG semaphore methods). NVRMFB
then falls back to a free-running software timer (`hTotal * vTotal / pclk`) as the vblank source for both
heads, which is not locked to the panel's scan-out.

`620-rm-vblank-fallback.patch` registers an RM-level vblank callback (`nvApiHeadRegisterVBlankCallback`,
`listIndex 1`) when the HAL has no RG semaphore interrupt and walks `rgInterruptCallbackList[apiHead]`
from it; unregister goes through `nvApiHeadUnregisterVBlankCallback`. Result:

```
NVKMS INFO: GPU:0: RG semaphore vblank interrupt not supported on this platform -- using the RM vblank callback
NVRM-fb: hw vblank on head 0: REGISTERED after 0 latched flips, 60 mode ticks (try 1)
NVRM-fb: hw vblank: first VBL from head 0's real vblank (period 16666588 abs)
NVRM-fb: hw vblank on head 1: REGISTERED ...
```

With the fallback, on the external 4K@152 display: Chrome `about:blank` rAF mean interval 6.62 ms (sd 0.53,
~151 fps), canvas animation 151.1 fps; before it, Chrome testufo sat at 76 fps (half of 152) and a
Chrome rAF on the external display had p95 13.2 ms. Safari still showed 76 until its own Feature Flag
"Prefer Page Rendering Updates near 60fps" was turned off (testufo documents this for Safari 17+); after
that Safari testufo reads 152.

## Internal HiDPI: the modes are in WindowServer's table, CG just hides them

The override attempts below were misleading because CGDisplayCopyAllDisplayModes never returns the
HiDPI modes WindowServer has: read the full mode table with the private SkyLight calls
`CGSGetNumberOfDisplayModes` / `CGSGetDisplayModeDescriptionOfLength` (mode number @0, flags @4,
width @8, height @12, refresh @0xBE, density @0xD0 in the 0xDC-byte description) and the density-2
entries are there — flags 0x2000000 | 0x400000 ... (e.g. 1152x648 HiDPI 2304x1296 @165).

With the 12-byte desktop-size override (1280x720, 1152x648, 1024x576, 840x472, 800x450, 640x360) and
`nvfbhidpi=1` macOS builds seven hidden HiDPI modes at 165 Hz on this panel: 1152x648, 1504x846,
1680x945, 1920x1080, 2048x1152, 2304x1296, 2560x1440 ("looks like WxH", 2x backing). Switching to them
with `CGSConfigureDisplayMode` (e.g. the FineDisplay CLI: `finedisplay set 2 1152x648`) works:
CG then reports `1152x648 pix 2304x1296 165` and the desktop renders at 2x.

Measured fps3 on the internal panel (quiet system): 1152x648 HiDPI 152, 1920x1080 HiDPI 146,
2560x1440 HiDPI 135 (native 1x 2560x1440@165: ~174). The low numbers seen while Safari testufo was
running were system load, not HiDPI.

What did not work is only the *listed* HiDPI path: the 16-byte (0x00200000 flag) entries add scaled
1x modes, the 12-byte desktop entries add 1x scaled modes in the CG list, the "2560x1440" entry
makes macOS pick a timing with desktop 0x0 (dt 0x80001001) and blacks the panel, and CG mode flags
never carry the 0x2000000 HiDPI bit for any of them. None of that matters once the hidden table is
used.

The 12-byte desktop-size override (md5 425f9fe2...) + nvfbhidpi=1 is what is installed now; with the
stock 679-byte override WindowServer has only one hidden HiDPI mode (1152x648).

## Boot-time black screen with only the cursor (BAR1 mapping failed inside the budget)

At boot WindowServer rebuilds its display pipes after applying the saved display layout. With both displays up, the
framebuffer's scanout/cursor mappings hold about 192 MB of the 256 MB BAR1, leaving a surface budget of about 59.4 MB.
After the reconfigure releases the old display pipes, a 33.2 MB surface request can fit the budget again, so `vramGrant`
takes the normal `allocateMemory` + `mapMemory(KERNEL)` path. RM's BAR1 mapping database can still return
`NV_ERR_NO_MEMORY` (`dmaAllocMapping_GM107: can't alloc VA space for mapping`,
`reusemappingdbMap(&pBar1VaInfo->reuseDb, ...)`) even while a 193 MB hole exists. `vramGrant` used to try the mode 6
GPU-VA grant only when the byte budget was spent, so an in-budget `mapMemory` failure was refused:
`IOAccelResource2::prepare()` failed, WindowServer logged `Fallback GPU Display Pipe transaction submission failed` on
every frame, and the external display stayed black except for the hardware cursor. A reboot cleared it, which made it
look intermittent.

The fix calls the same mode 6 GPU-VA grant when the normal allocation/mapping path fails (`if (!mem)`) as well as when
the budget is spent. Logged values on the test machine with the 4K 152 Hz external display and 2560x1440 internal
display: `debug.nvrmfb_vram_budget_bytes` 59441152, `debug.nvrmfb_vram_display_bytes` 192217088,
`debug.nvrmfb_vram_sysmem` 6.

## Mode-6 GPU-VA release leak (VRAM accounting, RM allocation failures, NVDEC stalls)

A mode-6 grant allocates real video memory (`fKms->allocateMemory`, `useVideoMemory`) and maps it through the GPU's page
tables (`nvrm_gpuva_alloc` + `nvrm_gpuva_map`, one `NV50_MEMORY_VIRTUAL` object per grant). Its release path in
`NVRMFB::vramRelease` was gated on `!r->kva && r->phys` to recognise a mode-6 grant, but NVAccel's release request
(`NVVidMemory::releaseVram`) carries only handle/kva/size/cookie: `phys` is 0. The mode-6 branch therefore never ran —
the GPU-VA object and its DMA mapping were never unmapped or freed, and `gMode6Bytes` never decremented. After ~1.5 h of
Mirrorcord use the counter read 7.1 GB on the 4 GB card, `NVKMS-rm: ALLOC class 0x40 parent 0x10001 -> status 0x51`
flooded the log, mode-6 grants and NVDEC sessions failed (`nvdecvt: startSession: NVDEC session failed`), and the app
froze. The `NVMTL_NO_NVDEC=1` workaround only delayed it: the leak is in the generic mode-6 release path, not in a
decoder.

The fix finds a mode-6 grant by its allocation cookie (a 1024-entry record table; it was 256 entries and never drained
because releases could not find the record), records the RM memory handle from the map reply so `nvrm_gpuva_free` can
unmap (`NV04_UNMAP_MEMORY_DMA`) before freeing the VA, and decrements `gMode6Bytes` by the recorded size. The
`nvrmfb_vram_mode6_count` / `_fail` sysctls were declared but never registered; they are now, with
`nvrmfb_vram_mode6_va` (live GPU-VA records).

Measured after the fix (same machine, Mirrorcord with `NVMTL_NVENCVT=Mirrorcord`, H.264 1200x1718 @ 60 fps, 12 min
continuous): `nvrmfb_vram_mode6` 606 MB steady (490 grants, 455 releases, `nvrmfb_vram_mode6_va` 69),
`nvaccel_vm_alloc` 540, zero `ALLOC class 0x40` failures, zero decode errors, `video feed: 60.0 fps, frame age median
49 ms, dropped 0`. Before the fix the same run reached 7.1 GB and stalled.

## Related issues

* #1405 / #1667: cold-boot DSC caps never read -> DSC-only modes pruned
* #1369: link retrain / 900 ms retry
* #354: HiDPI modes validate OK but never appear in the mode list (override format)
* #196: WindowServer waits for GPU completion per composite
