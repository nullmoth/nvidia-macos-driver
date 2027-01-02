# Turing Resizable BAR (`nvrmturingrebar`) and 4K 60 Hz Tuning

## Credit

All of the Turing `SIZE_OVERRIDE` (PCIe Extended Config register `0x610`) discovery and Resizable BAR unlock work is
**Scorpion's** (`https://github.com/Wallsy19/scorpions-rebar`, building on `geforce-bar1-resize` by `noon-at-cgn`).
This driver feature only wires that opt-in register unlock cleanly into `NVRM::placeLargeBar1()` so macOS can resize
and relocate BAR1 up to NVRM's proven 8 GB ceiling without an external UEFI patch or separate helper kext.

## Opt-in boot argument

Turing GPUs (GTX 16xx / RTX 20xx) ship with a VBIOS Resizable BAR mask (`0xbbc`) capped at 64–256 MB (`0x1c0`).
Passing `nvrmturingrebar=1` (opt-in, off by default) unlocks `0x610` to advertise up to 8 GB (`0x3fc0`) before
`NVRM::placeLargeBar1()` reads `rbSupported` and relocates BAR1/BAR3 inside the host bridge's ACPI `_CRS` 64-bit
window:

- `nvrmturingrebar=1` — unlock up to 8192 MB (power 13, NVRM's proven BAR1 ceiling).
- `nvrmturingrebar=<8..13>` — unlock up to `1 MB << N` (e.g. `12` = 4096 MB, `13` = 8192 MB).
- Omitted or `0` — disabled (stock behaviour).
- `-nvrmsmallbar` still takes precedence and skips the unlock.

Requires **Above 4G Decoding** enabled in BIOS (or a host bridge `_CRS` 64-bit window large enough for BAR1 + BAR3).

## Verified hardware run (RTX 2070 Mobile + 4K HiDPI 60 Hz)

Tested on an **MSI GL75 Leopard 10SFK-229FR** (Intel Core i7-10750H, Intel UHD 630 internal 1080p 144 Hz + **NVIDIA
GeForce RTX 2070 Mobile `10de:1f14`** driving an external **LG HDR 4K `3840×2160` 2× HiDPI @ 60 Hz**) running
**macOS 26.7.5 Tahoe (`25G450`)**:

- `0x610: 0x00000000 -> 0x00000b80`, `0xbbc: 0x00001c00 -> 0x0003fc00`
- `NVRM-xnu: bar1: BAR1 is 64 MB; will resize it to 8192 MB`
- `NVRM-xnu: bar1: PLACED — BAR1 8192 MB live at 0x7c00000000`
- `NVRM-fb: BAR1 metadata: 8192 MB at 0x7c00000000; normal surface budget 4096 MB` (`debug.nvrmfb_vram_refused_budget: 0`)

## Recommended 4K 60 Hz tuning once 8 GB BAR1 is active

On Turing with an external 4K 60 Hz display (where NVKMS uses a software VBL timer because RG semaphore vblank
interrupts are not available on Turing), combining 8 GB BAR1 with the following user-block settings eliminated
blocking flip waits and brought `WindowServer` CPU and Tahoe Liquid Glass animations to smooth 60 FPS:

1. **`/Library/GPUBundles/nvmtl/nvrm610.conf`** (under `# --- my settings, kept on update ---`, **only with 8 GB BAR1**):

```ini
NVMTL_SHARED_VRAM=1
NVMTL_SHARED_VRAM_BUDGET_MB=1024
NVMTL_PRIVATE_POOL=1
NVMTL_IMAGE_POOL=1
NVMTL_SURF_IMPORT_CACHE=1
NVMTL_SURF_IMPORT_CACHE_MAX_MB=512
NVMTL_HOST_PAGES_SHARE=1
NVMTL_HOST_PAGES_MB=512
```

> Do **not** set `NVMTL_SURFIN_UPLOAD=cpu` or `NVMTL_ASYNC_SURFACE_UPLOAD=1` for `WindowServer`: `NVMTL_SURFIN_UPLOAD=cpu`
> disables zero-copy host-page DMA import and regressed `WindowServer` CPU from `24.5%` to `69.0%` (`surface_gpu_timeouts`
> `19 -> 69`). With `NVMTL_HOST_PAGES_SHARE=1` + `NVMTL_IMAGE_POOL=1` (default DMA import), `WindowServer` CPU dropped
> to `17.0%` and `surface_gpu_timeouts` dropped to `7`.

2. **Runtime sysctls** (after `NVAccel` and `NVRMFB` load):

```sh
sudo sysctl -w \
  debug.nvaccel_iop_flip=1 \
  debug.nvaccel_pageoff_unlocked_wait=1 \
  debug.nvrmfb_flip_latch=2 \
  debug.nvrmfb_flip_interval=0
```

Measured impact on LG HDR 4K (60 Hz, `gpuboost=0` silent fans):

- `debug.nvaccel_iop_flip=1`: 100% zero-copy BAR1 scanout (`nvaccel_iop_flip_refused=0`, `nvaccel_iop_flip_novram=0`).
- `debug.nvrmfb_flip_latch=2` + `debug.nvrmfb_flip_interval=0` (tearing stays off): `flip_ms` dropped from `9.5–9.75 ms`
  to `0.04–0.18 ms`, and a 150-frame macOS Tahoe `NSGlassEffectView` animation benchmark ran at **60.0 fps** with **0
  dropped frames** (`max_dt = 20.4 ms`).
