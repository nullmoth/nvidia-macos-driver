# Maxwell and Pascal cards on macOS 26 (EXPERIMENTAL, not yet run on a card)

GeForce GTX 745 / 750 / 750 Ti, GTX 900 and GTX 10-series cards (Maxwell and Pascal) never had drivers from Apple.
NVIDIA's last Mac web driver (387.10.10.10.40.140, for macOS 10.13) contains its resource manager for them. That part
still loads on macOS 26; its 10.13 acceleration kext does not fit macOS 26 and is not used.

NullMoth runs its own Vulkan/Metal stack on top of NVIDIA's resource manager through a small bridge kext, NVRMLegacy.
NVIDIA's resource manager keeps its own clock and power management, so cards whose clocks need NVIDIA-signed firmware
(GTX 900 / 10-series) run at full speed.

## Pieces
- `kexts/NVRMLegacy` - the bridge: the same connection the NullMoth userland driver uses with NVRM.kext, served by
  NVIDIA's resource-manager exports. Requests are allow-listed; pointer-carrying ones are rebuilt in the kernel.
- `nvk/nvk-legacy-rm.patch` - the userland driver's path for these cards (no doorbell, the channel's own USERD, the
  device's VA space, older GR info). Built with `NVK_EXTRA_PATCHES=nvk-legacy-rm`.
- `package/legacyrm/` - fetches NVIDIA's package (checked against `legacyrm_pins.sh`), takes the resource-manager kexts,
  adds the bridge, installs under /Library/Extensions with NVIDIA's OS lock set to the running build. With
  `--driver <extracted NullMoth package> --nvk <legacy libvulkan_nouveau.dylib>` it also installs NVAccel, the Metal
  plugin and the legacy NVK, so apps get Metal; NVAccel needs `nvaccel=1` in boot-args. Both are checked in a private
  copy first: the package against its own SHA256SUMS, the legacy NVK against the build pinned in the installer. No
  legacy NVK build is pinned yet, so for now the kit refuses `--nvk` and installs the kernel side only. NVIDIA's own framebuffer
  drives the screen; NVAccel runs headless (apps get the Metal device, the desktop stays on that framebuffer).
  The main installer is not used for these cards: it installs the open RM, which cannot drive them.

## Status
Measured on macOS 26.7.1 without a Maxwell or Pascal card: NVDAStartupWeb, NVDAResmanWeb, NVDAGM100HalWeb and
NVDAGP100HalWeb and the bridge import nothing macOS 26's kernel collections lack; the kit builds and its check refuses
a machine without such a card; the legacy-path NVK builds (8 files patched, 0 warnings from them) and on an RTX 5060
behaves exactly like the shipped one (instance, device, queue). Not yet measured: any run on a real card (testers wanted), a full kernel link, the
an accelerated desktop (WindowServer on the NVIDIA Metal device) on these cards.
