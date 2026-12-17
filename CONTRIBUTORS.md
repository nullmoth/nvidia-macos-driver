# Contributors

The driver is better because of the people below. Each pull request listed here was used: its change went into a
release, often folded into a release commit, so GitHub shows the request as closed rather than merged. This list
and the matching credit commits put the work back under its author's name.

For contributions from HighDelay's fork (nvidia-macos-driver-nvk), the original commits are in this history with
their authors intact.

## [GeekAudio](https://github.com/GeekAudio)
- [#199](https://github.com/nullmoth/nvidia-macos-driver/pull/199) NVRMFB: report the panel's physical size (imageWidth/imageHeight)
- [#323](https://github.com/nullmoth/nvidia-macos-driver/pull/323) NVAccel: publish the GPU core temperature in PerformanceStatistics
- [#432](https://github.com/nullmoth/nvidia-macos-driver/pull/432) Plugin: depth images record their real bytes per texel (Depth16 2, St…
- [#434](https://github.com/nullmoth/nvidia-macos-driver/pull/434) Translator: handle cube samples through array views
- [#435](https://github.com/nullmoth/nvidia-macos-driver/pull/435) Translator: inline Apple GL helpers
- [#436](https://github.com/nullmoth/nvidia-macos-driver/pull/436) Plugin: return the command buffer from encoders
- [#437](https://github.com/nullmoth/nvidia-macos-driver/pull/437) Plugin: keep array lengths in struct reflection
- [#438](https://github.com/nullmoth/nvidia-macos-driver/pull/438) Plugin: keep captured NV12 frames in order
- [#439](https://github.com/nullmoth/nvidia-macos-driver/pull/439) Plugin: fix descriptor masks for framebuffer fetch
- [#440](https://github.com/nullmoth/nvidia-macos-driver/pull/440) Plugin: support Apple's ARGB8 texture format
- [#441](https://github.com/nullmoth/nvidia-macos-driver/pull/441) Plugin: report depth texture types correctly
- [#442](https://github.com/nullmoth/nvidia-macos-driver/pull/442) Plugin: order uploads after GPU reads
- [#443](https://github.com/nullmoth/nvidia-macos-driver/pull/443) Plugin: avoid trace ID lock conflicts
- [#444](https://github.com/nullmoth/nvidia-macos-driver/pull/444) Plugin: validate block alignment in BC mip copies
- [#445](https://github.com/nullmoth/nvidia-macos-driver/pull/445) Plugin: present drawables on a separate queue
- [#446](https://github.com/nullmoth/nvidia-macos-driver/pull/446) Plugin: recognize reused completion slots
- [#447](https://github.com/nullmoth/nvidia-macos-driver/pull/447) Translator: support depth gather_compare
- [#448](https://github.com/nullmoth/nvidia-macos-driver/pull/448) Translator: fix sampler2D choices across compare chains
- [#457](https://github.com/nullmoth/nvidia-macos-driver/pull/457) translator: handle empty inline assembly in ANGLE shaders
- [#458](https://github.com/nullmoth/nvidia-macos-driver/pull/458) plugin: order managed uploads after initialization clears
- [#461](https://github.com/nullmoth/nvidia-macos-driver/pull/461) plugin: fix black Launchpad icons with unknown IOSurface usage
- [#465](https://github.com/nullmoth/nvidia-macos-driver/pull/465) plugin: add details to failed texture blits
- [#466](https://github.com/nullmoth/nvidia-macos-driver/pull/466) translator: port mickys local pointer-field phi fix
- [#468](https://github.com/nullmoth/nvidia-macos-driver/pull/468) NVRMFB: port mickys smaller modes and EDID overrides
- [#469](https://github.com/nullmoth/nvidia-macos-driver/pull/469) translator: port mickys rate-map coordinate fallback

## [watchthelight](https://github.com/watchthelight)
- [#270](https://github.com/nullmoth/nvidia-macos-driver/pull/270) NVMTLDriver: give fetch-off [[color(n)]] reads a zeroed image
- [#271](https://github.com/nullmoth/nvidia-macos-driver/pull/271) NVMTLDriver: A8Unorm render targets take alpha in the red lane
- [#274](https://github.com/nullmoth/nvidia-macos-driver/pull/274) Dock badges show their numbers again
- [#294](https://github.com/nullmoth/nvidia-macos-driver/pull/294) NVMTLDriver: keep the AIR digest on the text nvmtl_air_to_text made
- [#317](https://github.com/nullmoth/nvidia-macos-driver/pull/317) Fixing Boot Hold Waits
- [#318](https://github.com/nullmoth/nvidia-macos-driver/pull/318) Visible Table Links
- [#420](https://github.com/nullmoth/nvidia-macos-driver/pull/420) NVMTLDriver: keep the swizzle on textures from automatic heaps
- [#421](https://github.com/nullmoth/nvidia-macos-driver/pull/421) NVRMFB: mark scaled modes valid for HiDPI
- [#422](https://github.com/nullmoth/nvidia-macos-driver/pull/422) NVMTLDriver: give back app samplers a shader's own sampler displaced

## [modesttao](https://github.com/modesttao)
- [#112](https://github.com/nullmoth/nvidia-macos-driver/pull/112) Translator: emit a raw-cursor helper after its callers — fixes CoreIma
- [#115](https://github.com/nullmoth/nvidia-macos-driver/pull/115) Plugin: HDR photos — argument encoders follow the AIR layout; kernels
- [#172](https://github.com/nullmoth/nvidia-macos-driver/pull/172) Translator tests: pick the loop header's phi in the loop-carried devic
- [#173](https://github.com/nullmoth/nvidia-macos-driver/pull/173) Plugin: build asynchronous pipelines in parallel
- [#177](https://github.com/nullmoth/nvidia-macos-driver/pull/177) Plugin: one private image per IOSurface for reads and writes
- [#181](https://github.com/nullmoth/nvidia-macos-driver/pull/181) Plugin: hash an AIR module once, not three times per dispatch
- [#188](https://github.com/nullmoth/nvidia-macos-driver/pull/188) Translator: reuse loop and selection results across planner attempts
- [#189](https://github.com/nullmoth/nvidia-macos-driver/pull/189) Tools: metal_selftest.sh builds and runs the Metal checks, prints one

## [danlt150](https://github.com/danlt150)
- [#58](https://github.com/nullmoth/nvidia-macos-driver/pull/58) RTX 5050 (GB207) bring-up fixes
- [#182](https://github.com/nullmoth/nvidia-macos-driver/pull/182) System sleep and wake (S3)

## [Hi-Jiajun](https://github.com/Hi-Jiajun)
- [#263](https://github.com/nullmoth/nvidia-macos-driver/pull/263) plugin: let Chrome use Metal through ANGLE by default
- [#284](https://github.com/nullmoth/nvidia-macos-driver/pull/284) NVRMFB: publish the display-codec association AppleHDA needs

## [HighDelay](https://github.com/HighDelay)
- [#223](https://github.com/nullmoth/nvidia-macos-driver/pull/223) Plugin: avoid repeated buffer scans during submission
- [#245](https://github.com/nullmoth/nvidia-macos-driver/pull/245) NVAccel: restore parked VRAM before marking surfaces dirty

## [is-pan](https://github.com/is-pan)
- [#197](https://github.com/nullmoth/nvidia-macos-driver/pull/197) docs: document tested multi-GPU display selection workaround
- [#247](https://github.com/nullmoth/nvidia-macos-driver/pull/247) NVRM: add opt-in console GPU selection and preserve it on updates

## [lukeitsback](https://github.com/lukeitsback)
- [#348](https://github.com/nullmoth/nvidia-macos-driver/pull/348) plugin: allow ANGLE Metal on NVIDIA for Discord
- [#349](https://github.com/nullmoth/nvidia-macos-driver/pull/349) plugin: delegate video decode to VTDecoderXPCService in sandboxed proc

## [lunar-me](https://github.com/lunar-me)
- [#128](https://github.com/nullmoth/nvidia-macos-driver/pull/128) docs: fix faulty coordination in RELEASE-1.11.0.md
- [#129](https://github.com/nullmoth/nvidia-macos-driver/pull/129) docs: fix wrong subordinator in RELEASE-1.13.0.md

## [razvanccr](https://github.com/razvanccr)
- [#171](https://github.com/nullmoth/nvidia-macos-driver/pull/171) World of Warcraft Classic (Metal): launch, GPU faults and GI speed
- [#304](https://github.com/nullmoth/nvidia-macos-driver/pull/304) World of Warcraft - fix black screen and crash

## [TararaDotJoshua](https://github.com/TararaDotJoshua)
- [#131](https://github.com/nullmoth/nvidia-macos-driver/pull/131) NVRMFBClaim: match NVIDIA display-class devices only (it also took the
- [#132](https://github.com/nullmoth/nvidia-macos-driver/pull/132) Device table: add the NVIDIA T-series (T400/T600/T1000, T500/T550/T600

## [eisda](https://github.com/eisda)
- [#136](https://github.com/nullmoth/nvidia-macos-driver/pull/136) Fix MSAA sample locations when programmable 1x positions are unavailab

## [Ersiter](https://github.com/Ersiter)
- [#313](https://github.com/nullmoth/nvidia-macos-driver/pull/313) NVRMFB: publish configured display audio associations

## [imbrahiam](https://github.com/imbrahiam)
- [#200](https://github.com/nullmoth/nvidia-macos-driver/pull/200) NVAccel: keep a surface's VRAM across page-off

## [imyago9](https://github.com/imyago9)
- [#147](https://github.com/nullmoth/nvidia-macos-driver/pull/147) Plugin: report scheduled after IOSurface writes complete

## [Leaf-tk](https://github.com/Leaf-tk)
- [#273](https://github.com/nullmoth/nvidia-macos-driver/pull/273) NVRM: enable desktop scaling via postcomp head viewport (fix #221)

## [lsCoding666](https://github.com/lsCoding666)
- [#142](https://github.com/nullmoth/nvidia-macos-driver/pull/142) hot-plug: bring a display connected at runtime up without restarting W

## [mickys](https://github.com/mickys)
- [#296](https://github.com/nullmoth/nvidia-macos-driver/pull/296) NVMTLDriver: upload CPU-drawn surfaces from their own pages

## [missikuo](https://github.com/missikuo)
- [#113](https://github.com/nullmoth/nvidia-macos-driver/pull/113) Document and benchmark opt-in event waits on RTX 5060 Laptop

## [OverlordDev](https://github.com/OverlordDev)
- [#64](https://github.com/nullmoth/nvidia-macos-driver/pull/64) NVRMFB: clear granted VRAM with 8-byte stores (vramGrant stalls Window

## [SameerAlSahab](https://github.com/SameerAlSahab)
- [#381](https://github.com/nullmoth/nvidia-macos-driver/pull/381) Plugin: allow ANGLE Metal in Brave (Chromium based)

## [steve12311](https://github.com/steve12311)
- [#530](https://github.com/nullmoth/nvidia-macos-driver/pull/530) Plugin: create static samplers on the shader device
