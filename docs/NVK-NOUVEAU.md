# NVK nouveau backend on macOS (nvk/nvk-nouveau-macos.patch)

Status 2026-12-06: built. The full option-on build (x86_64 cross, macOS libdrm b97cbde 2.4.134, its own headers)
links libvulkan_nouveau.dylib in 1,421 of 1,421 steps. Nothing was run on a card; nothing was installed or loaded.

## What it is

NVK can now drive a card through the nouveau kext (NMXNouveau, /dev/dri) as well as through NVIDIA's resource manager.
The NVRM backend stays the default and is always built. The nouveau backend is built only with
`-Dnvk-macos-nouveau=true`; which backend a card gets is decided per device at enumeration (NVRM first, then the
nouveau kext's DRM nodes; a PCI slot NVRM already listed is skipped with a stderr line).

Patch: `nvk/nvk-nouveau-macos.patch`, 15 files, 713 lines, sha256 fe580d18bb4b65a9f0a1ac2a6cf93985c6fc77c8b9846fe138647985e901ab4a.
Applies with no fuzz/offset both at the end of the 3.1 chain (+ nvk-legacy-rm) and directly after nvk-macos.patch on
MESA_BASE 90a959eb. Use: `NVK_EXTRA_PATCHES="nvk-legacy-rm nvk-nouveau-macos"` plus `-Dnvk-macos-nouveau=true` in
build_nvk.sh's meson setup and a pkg-config path to the macOS libdrm.

Release switch (off by default; the default build, chain and output are unchanged): `NVK_NOUVEAU=1 NVK_LIBDRM_SRC=<libdrm source>
NVK_LIBDRM_BUILD=<libdrm x86_64 build dir> build/build_nvk.sh ...` appends the patch, passes `-Dnvk-macos-nouveau=true`, points
pkg-config at that libdrm first, checks the result weakly loads `@rpath/libdrm.2.dylib` with an `@loader_path` rpath, and writes
`libdrm.2.dylib` beside `libvulkan_nouveau.dylib` in the output folder. `package/stage_nouveau_libdrm.sh <pkgroot> <libdrm.2.dylib>`
stages it as `Library/NullMoth/nouveau/libdrm.2.dylib` (with its MIT licence, both listed in SHA256SUMS), and install.sh copies it
into `/Library/GPUBundles/nvmtl/` only when the installed NVK asks for it. Test: `tools/test_nouveau_libdrm.py`.

## What changed

| file | change |
|---|---|
| meson.options | new boolean `nvk-macos-nouveau` (default false) |
| meson.build | with the option on darwin: `dep_libdrm_nouveau` = the macOS libdrm (no wrap fallback) and a configure check that it exports `drmNmxMmap`; `dep_libdrm` stays empty, so HAVE_LIBDRM, the DRM WSI and the runtime's syncobj code stay off for the rest of the build |
| src/nouveau/meson.build | `subdir('drm')`, `subdir('winsys')` again, only with the option |
| src/nouveau/winsys/meson.build | links `dep_libdrm_nouveau` (= dep_libdrm off macOS) |
| src/nouveau/vulkan/meson.build | new static lib `nvk_macos_drm`: nvkmd/nouveau/*.c + vk_drm_syncobj.c + u_sync_provider.c + nvkmd_nouveau_macos.c, built with HAVE_LIBDRM=1 for that lib only; NVK gets `-DNVK_MACOS_NOUVEAU=1` |
| winsys/nouveau_nmx.h (new) | prototypes of libdrm's drmNmxMmap/drmNmxMunmap (not in its public header) and the clone-node rdev fix (card0 -> minor 0, renderD128 -> 128, same rule as the nmx Mesa tree's drm_node_rdev.h) |
| winsys/nouveau_bo.c | BO map/unmap through drmNmxMmap/drmNmxMunmap; dma-buf import/export fail with ENOTSUP |
| nvkmd/nouveau/nvkmd_nouveau_mem.c | map/unmap through drmNmxMmap/drmNmxMunmap; a placed (MAP_FIXED) map and overmap return VK_ERROR_MEMORY_MAP_FAILED with a message (drmNmxMmap cannot place a mapping; overmapping would orphan the kext's map record). The anonymous mmap at old line 272 (overmap) is not a device map and is the one refused |
| nvkmd/nouveau/nvkmd_nouveau_pdev.c | macOS: has_dma_buf/has_map_fixed/has_overmap = false; rdev fixed for both nodes; syncobj import/export opaque-fd and sync_file ops removed; no syncobj ioctls -> device refused with a message; no DRM_CAP_SYNCOBJ_TIMELINE -> timeline semaphores emulated (vk_sync_timeline) with a stderr line |
| nvkmd/nouveau/nvkmd_nouveau.h | timeline type + 3-entry sync_types on macOS; declarations for the provider helper and pdev ops |
| nvkmd/nouveau/nvkmd_nouveau_macos.c (new) | `nvkmd_nouveau_macos_sync_provider()`: the real DRM syncobj provider (NVK core is built without HAVE_LIBDRM, where util_sync_provider_drm() is a NULL stub) |
| nvkmd/nvkmd.c | `nvkmd_enum_pdev`: NVRM enumeration (records PCI slots), then `drmGetDevices2` -> `nvkmd_nouveau_try_create_pdev` (render node, NVIDIA vendor, drmGetVersion name "nouveau", VM_INIT) |
| nvk_device.c | a device with a DRM fd installs the real provider; the NVRM device (fd -1) is unchanged |
| nvk_physical_device.c | for a nouveau pdev on macOS: KHR_external_memory_fd, EXT_external_memory_dma_buf, EXT_image_drm_format_modifier, EXT_map_memory_placed, KHR_external_semaphore_fd, KHR_external_fence_fd off |
| nvk_device_memory.c | `nvmtl_nvk_surface_dirty` (plugin export) refuses a non-NVRM device instead of reading it as an NVRM one |

Checked and left alone: nvk_cmd_pool.c's slab/recycler fences are NVRM-slot lookups keyed by device pointer; for a
nouveau device they snapshot "nothing owed", i.e. upstream behaviour (reuse once the app has freed the command buffer).
`nvmtl_nvk_tsg_reprioritise_v1` and `nvmtl_nvk_sparse_bind_v1` only walk NVRM slots. nvk_image.c's sample-depth path
already checks for the NVRM pdev ops. No eventfd use exists in the nouveau path.

## Build result (x86_64 cross, toolchain of the legacy NVK build)

Pressure before: `vm.swapusage used = 3084.06M of 4096.00M` (75%), memory free 50-51%, load ~6. Over the 70% line, so
only configure + the changed objects, `ninja -j2`.

- Option off: `meson setup` rc 0, 5 WARNING lines (same 5 as the legacy build's setup.log). `ninja` on the 4 changed
  libnvk objects: 169/169 steps, 0 warnings, 0 errors. Option off, nvkmd.o references only `nvkmd_nvrm_enum_pdev`,
  nvk_device.o no provider helper (same as before the patch).
- Option on: `meson setup` rc 0, `libdrm found: YES 2.4.133`, `Checking for function "drmNmxMmap": YES`.
  Negative control: a stub libdrm without drmNmxMmap -> rc 1, "this libdrm has no drmNmxMmap".
  15 objects (4 changed libnvk, 3 winsys, 6 nvkmd/nouveau + macos helper, vk_drm_syncobj, u_sync_provider): 312 + 9
  ninja steps, final run 9/9, 0 warnings, 0 errors (first attempt failed: util/libdrm.h's no-libdrm stubs collide
  with xf86drm.h, which is why the backend is in its own HAVE_LIBDRM library). nouveau_bo.o and nvkmd_nouveau_mem.o
  import `drmNmxMmap`/`drmNmxMunmap` and no `mmap`/`munmap`.
- Warning-grep control: the legacy build.log gives 1,048 `warning:` lines with the same grep.
- The libdrm used to compile: public headers of libdrm 2.4.133 (meson's wrap fallback downloaded the upstream tarball
  once before `allow_fallback : false` was added; only its headers were kept, the source was deleted) + the x86_64
  macOS `libdrm.2.dylib` from the gpu-userland kit backup, which exports `_drmNmxMmap`/`_drmNmxMunmap`. The nmx repo
  builds its libdrm from commit b97cbde; header equality with 2.4.133 is UNVERIFIED.

## Link and load checks (full build)

- Exports: the same 188 non-Rust symbols as the legacy NVK build (`nm -gU`, no difference).
- `build/check_nvk_imports.py`: 0 strong unresolved imports, 2,964 weak ones, the same count as the legacy build.
- libdrm is a weak dependency found beside NVK (`LC_LOAD_WEAK_DYLIB @rpath/libdrm.2.dylib`, the only `LC_RPATH` is
  `@loader_path`; no build-machine path). `drmGetDevices2` is declared `weak_import`, and enumeration skips the nouveau
  backend when it is NULL, so a Mac with only NVRM devices and no libdrm beside NVK is unaffected.
- Loader test (x86_64): the build loads with `dlopen` from a folder holding no libdrm and resolves
  `vk_icdGetInstanceProcAddr`; the earlier build that linked libdrm strongly fails in the same folder with "Library not
  loaded: @rpath/libdrm.2.dylib" (the negative arm).
- RTX regression (macOS 26.7.1, RTX 5060, no libdrm beside the build): vkprobe lists "NVIDIA GeForce RTX 5060 (NVK
  GB206-A)", API 1.4.363, creates the device, waits idle (0) and prints PROBE_OK, the result the shipping NVK gives on
  that machine. So with the option on, the NVRM path is unchanged.
- Shipping it: put the macOS libdrm.2.dylib beside libvulkan_nouveau.dylib on a nouveau install.

## What needs a real card

Everything at run time: that the kext's DRM nodes enumerate as PCI with vendor 10de through the macOS libdrm
(DRM_IOCTL_GET_PCIINFO path), GETPARAM/NVIF/VM_INIT/VM_BIND/EXEC behave, that NMX_DRM_IOCTL_MMAP maps nouveau GEM
offsets (the kext side calls the driver's f_op->mmap; UNVERIFIED for nouveau BOs), which syncobj ioctls exist (VOLTA.md
counts three; timeline support UNKNOWN), and the Metal WSI on a nouveau device (UNKNOWN). Volta (GV100) is the first
target; Kepler-Pascal reach the same path. Expect boot clocks (no reclocking on GM20x/GP10x/GV100).

## First 5 tests (TITAN V as a secondary card, `nmxnvidia=1`, kext loaded)

1. `NVK_DEBUG=` unset, `vulkaninfo --summary` with the option-on build through `VK_ICD_FILENAMES`: one device
   "NVK GV100", driver nouveau, no NVRM device for the same slot; stderr shows whether timelines are emulated.
   Negative arm: same run with the kext unloaded lists no nouveau device and does not fail.
2. Map round trip: allocate HOST_VISIBLE memory, map, write a pattern, unmap, map again, compare (proves drmNmxMmap /
   drmNmxMunmap on GEM offsets); repeat 1,000 times and check the process's mapping count does not grow.
3. Copy-engine job: vkCmdCopyBuffer 1 MiB on the transfer path, fence wait, compare bytes; then a timeline semaphore
   wait/signal pair across two submits.
4. Compute: one dispatch (NAK SM70) writing i*3+1 to 1 Mi uint32, compared against the CPU; then the same with the
   push dump on (`NVK_DEBUG=push_dump`) to see the channel class C3C0/C36F.
5. The Metal oracle on the nouveau device (the plugin's smallest arg-buffer oracle), then the RTX regression arm:
   on an RTX box with the option-on build, vkprobe must still pick the NVRM device and print PROBE_OK.
