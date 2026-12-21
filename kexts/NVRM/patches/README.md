# NVIDIA 610 display completion archive

The framebuffer and accelerator allocation interface changes must be built and installed together. Use the NVRMFB framebuffer source and the matching NVRM headers from this revision.

`610-display-completion.patch` implements the mapped flip notifier query and resets the selected slot for each committed surface. NVIDIA modeset treats the BEGUN notifier state as the latched flip; FINISHED is also accepted. Invalid or unavailable notifier state keeps the transaction pending.

`610-setmode-reason.patch` applies after it. A refused mode set logged only "commit rejected" in release builds (the reason lines are debug-only), so a WindowServer that could not set its first mode stopped with no cause on record. The patch logs one warning with the set-mode status, the display status, and each head's status.

`615-viewport-scaling.patch` applies to `kapi/src/nvkms-kapi.c` of NVIDIA 615.78.08 (from PR #273 by Leaf-lsgtky, the finding and implementation by lsCoding666 in #221). Primary-layer scaling (`sizeIn != sizeOut`) is not offered on GPUs that scale at the head, so NVKMS refused every scaled desktop and HiDPI mode. The primary layer stays 1:1 and the desktop size becomes the head's viewport input, so the head's scaler fits it to the display's timings.

`610-backlight-register-log.patch` applies to `src/nvkms-rm.c`. A laptop panel driven by the GPU has no brightness control when NVKMS registers no backlight, and both inputs to that decision (the internal display mask and the brightness query) are answered by the GPU firmware with nothing on record. The patch logs the internal display status and masks, each display's brightness query status and level, and the case where none answered. No behaviour change.

With the original NVIDIA 610.57.04 Darwin modeset archive and compile commands already built, run:

```
python3 kexts/NVRM/build-completion-archive.py --vendor /build/vendor/src/nvidia-modeset --output /build/paired-completion
```

Link NVRM against the resulting `libnvkms.a`, not the original archive. The script preserves the original archive and replaces only the completion object and release build metadata. Build NVAccel with the matching allocation cookie interface, once for macOS 15 and once for macOS 26.

## RM boot-failure cleanup

`610-fsp-timer-double-destroy.patch` applies to the open-gpu-kernel-modules 610.57.04 tree (`git apply` from its root) before the RM objects are built. When the FSP boot commands fail, `kfspCleanupBootState` runs from both the failure path and `kfspStateDestroy`; the second `tmrEventDestroy` faulted on the freed OS timer (page fault at 0x1010 in `nv_destroy_nano_timer`). The patch destroys the poll event once and clears the OS timer handle after cancelling it.

`620-yuv420-hw.patch` applies to `kapi/src/nvkms-kapi.c` of NVIDIA 620.70.06 with the patches above already applied. HDMI 4K60 that RGB 4:4:4 cannot carry (a DisplayPort-to-HDMI adapter, or a TMDS link limited to HDMI 1.4 rates) was refused by NVKMS, so such a display stayed at 4K30. A mode refused as RGB is now listed, validated and set again with the YUV 4:2:0 preference when that retry is valid, decided as hardware 4:2:0, and has the same timing; the head is then set with `yuv420Mode` hardware. Modes RGB already accepts are untouched. Idea and first implementation by backdash756 (pull request 459, limited to one rig's handles); this one is general.

Applying the chain: every patch here applies with `--fuzz=0` to a pristine open-gpu-kernel-modules 620.70.06, in file-name order
(`610-` and `615-` patches keep their names). `610-display-completion.patch` was rewritten for 620 (its flip-pending function is
inserted before `FramebufferConsoleDisabled`, and the function table entry was added; the 620 header already declares
`getFlipPendingStatus`). `610-fsp-timer-double-destroy.patch` keeps only its `timer_ostimer.c` hunk: 620 already guards the
poll event in `kern_fsp.c`. `tools/test_patch_chain.sh` runs the whole chain against a pristine tree.

The check is `tools/test_patch_chain.py` (SKIP without a pristine tree) and an optional step of `build/build_nvrm.sh`:
`NVRM_PRISTINE_OGKM=<pristine 620.70.06 tree> bash build/build_nvrm.sh ...` stops before building if any patch no longer applies.

## R7000 (TU117) 4K 152 Hz DSC and the Turing vblank fallback

`620-dsc-handshake-workaround.patch` applies to `src/common/displayport/src/dp_connectorimpl.cpp` and
`src/common/displayport/src/dp_deviceimpl.cpp` of 620.70.06. It reads the sink's DSC caps on every link
assessment (not only after an HPD long pulse), forces DSC decompression support when the DPCD 0x60 read
fails or returns zero, logs the parsed caps, adds three 150 ms retries at the max link configuration in
`assessLink()`, drops the NLT/FLT pre-try in `train()`, and caps the external (non-eDP) link at HBR2:
HBR3 channel equalization fails on this sink under the macOS port (`err 0x80000620`,
CHANNEL_EQUALIZATION_ERR), and at HBR2 the DSC calculation picks 199 bpp instead of 256 so 3840x2160@152
trains (and holds with `nvmaxbpc=12`).

`620-rm-vblank-fallback.patch` applies to `src/nvidia-modeset/src/nvkms-modeset.c`. Turing's `nvEvoC5` HAL
has `SetupVBlankRgSemaphoreInterrupt == NULL`, so `nvApiHeadRegisterRgInterruptCallback()` returned NULL and
NVRMFB fell back to a free-running software timer as its vblank source. The patch registers an RM-level
vblank callback (`nvApiHeadRegisterVBlankCallback`, list 1) in that case and walks
`rgInterruptCallbackList[apiHead]` from it, with the matching unregister path. On the R7000 both heads
register a real vblank and Chrome's rAF on the external 4K@152 display goes from 76 fps to ~151 fps.

See `docs/R7000-TU117-4K152-DSC-VBLANK.md` for the measurements and for the HiDPI override attempts that
did not work.
