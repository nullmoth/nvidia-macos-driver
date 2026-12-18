# Kernel interface red team (driver next-3.3, NMX rel-29-nmx, Liberator beta8)

Threat model: any user-space process on the Mac, including sandboxed apps and processes inside the window server's
reach. Goal of the attacker: kernel read/write, privilege escalation, panic, information leak (kernel pointers, other
processes' GPU memory) or persistence. The kexts load with SIP lowered and AMFI relaxed, so the kexts' own checks are
the only line. With AMFI relaxed, an entitlement check (`copyClientEntitlement`) is not a boundary: any locally
signed binary can claim any entitlement. Only uid checks and the kernel's own mechanisms count.

Method: static reading of every user-reachable entry point, each claim tied to a file and line of the trees as
branched (`next-3.3` 3f11198, `rel-29-nmx` e134cda, `beta8` 88f908e). Nothing was run on a GPU machine and nothing
was compiled in this pass (see "Not verified offline").

## 1. Entry points

| Entry | Kext | Who can reach it | What it does / gate |
|---|---|---|---|
| `NVRMUserClient` (IOServiceOpen on NVRM, type 0 ctl / 1 device) | NVRM | any user; type > 1 refused (NVRM.cpp:2729) | NVIDIA RM escapes (`sEsc` -> `rm_ioctl`), equivalent of Linux `/dev/nvidiactl` (0666). RM privilege from `os_is_administrator` = euid 0 (os-xnu.cpp:208). Per-pid 4096 and system-reserved slots (NVRM.cpp:2744) |
| `IOAccelNVRMBridge` (IOServiceOpen on NVAccel, type 0x4E56xxxx) | NVAccel -> NVRM | any user; sandbox reachability UNKNOWN (class name starts with IOAccel) | same client as above, attached to a carrier |
| NVRM selectors 0..8 | NVRM | as above | 0 go: root only (NVRM.cpp:3188); 1 esc; 2 get fd; 3 bind fd; 4/5 retired; 6 event wait (256 sleepers cap); 7 caps; 8 forget token |
| `NVRMUserClient::clientMemoryForType` | NVRM | as above | maps RM's pending context: ctl = RM sysmem clamped to RM-validated length; device = BAR ranges, unprivileged callers framebuffer BAR only (os-xnu2.cpp:578), RAM ranges owner-pid checked (os-xnu2.cpp:545) |
| escapes 0xE2/0xE3 (surface VRAM share / dirty) | NVRM -> NVAccel | any RM client | IOSurface lookup by id with the caller's task, share of the surface's VRAM to a caller-named RM client |
| IOAccel family user clients (IOAccelSharedUserClient2, device, context, surfaces) | NVAccel (Apple family code + our overrides) | any Metal app, sandboxed included | VRAM grants for resources (`allocPhysical`), GPU VA maps; sizes come from the family |
| `IOFramebufferSharedUserClient` kIOFBVRAMMemory | NVRMFB (`getVRAMRange`) | any console-user process (IOGraphics checks only kIOClientPrivilegeLocalUser, IOFramebufferUserClient.cpp:605-611 of the IOGraphics source) | **was the whole BAR1** |
| IOFramebuffer server connection (gamma, cursor, modes, attributes, I2C) | NVRMFB | window server only (exclusive server connect) | `nvrmSetGamma` bounds count 2..4096 / width 1..16 |
| AGDC user client, vendor command 0x980 | NVRMAGDC | UNKNOWN who may open AGDC's user client | reply carries `IOService *` pointers (nvrm-agdc.cpp:145,149) |
| `NVRMLegacyClient` (IOServiceOpen on NVRMLegacy, and via NVAccel) | NVRMLegacy | any user | NVIDIA closed RM (web driver) through a whitelist of classes and controls; client handles owned per connection |
| `NMSMNClient` | NMSMN | root + entitlement + process name + boot-arg | SMN register read/write by allow-list, SMU table read |
| `/dev/dri/card*` (0660 root:wheel), `/dev/dri/renderD*` (0666) | NMDRM | any user (render) | identity ioctls only (VERSION, GET_UNIQUE, GET_CAP, GET_PCIINFO) |
| writable sysctls (`debug.nvrm*`, `debug.nvaccel*`, `debug.nvrmfb*`, `debug.nmintelfb*`, `debug.a2x_s3*`, `nmxcpu.*`, NMXAudio `hdaa` tree) | various | root (xnu refuses a write without CTLFLAG_ANYBODY; no oid in any tree sets it: the grep finds only the two header definitions) | tuning |
| readable diagnostic sysctls (`nvrm_physmap`, `nvrm_watchpage`, `nvrm_pv*`, `nvrm_win*`) | NVRM | root only and only with boot-arg nvrmdiag=1 (os-xnu2.cpp:349-355) | physical addresses |
| NMX `/dev/dri/renderD*`, `/dev/accel/accel*` (0666), `/dev/dri/card*` (0600) | NMX (amdgpu, i915, xe, nouveau, NPU) | any user (render/accel) | Linux DRM ioctls through LinuxKPI; DRM_RENDER_ALLOW / DRM_AUTH / ROOT_ONLY enforced by drm_ioctl_permit with `capable()` -> `priv_check` = superuser (nmx_misc.c:474) |
| NMX port ioctls `NMX_DRM_IOCTL_MMAP/MUNMAP/SYSFS_GET/SYSFS_PUT` | NMX | any user with a node open | user mappings of GPU memory; device sysfs attributes (PUT is root + write bit) |
| `NMXGPU::setProperties` (IORegistryEntrySetCFProperties) | NMX | any unsandboxed process | frame-late report (bounded), backlight probe/level (clamped), sensors (administrator) |
| `A2XACPIPCI::setProperties` key `a2x-release` | Liberator A2XACPIPlatform | **any unsandboxed process** | starts drivers on a PCI function held by boot-arg a2x_pcihold |
| `AppleRTC` user client 0x101beef | Liberator NMXRTC | kernel only: the 5-argument newUserClient user space reaches returns unsupported (nmx_rtc.cpp:143) | RTC RAM |
| NMXAudio IOAudioEngine (clip/convert, volume/mute controls) | Liberator NMXAudio | any audio client through IOAudioFamily | sample conversion trusts the family's frame bounds |

## 2. Findings

Ranks: CRITICAL = unprivileged kernel R/W or code execution; HIGH = panic/DoS from any user, cross-process data,
KASLR leak; MEDIUM; LOW.

### CRITICAL (candidate, static trace complete, live proof outstanding)

**C1. NMX i915: user mappings were not pinned and cannot be revoked (physical-page use-after-free).** Fixed: NMX `319879c`.
- `xkpi/override/src/linux_compat.c:480` `zap_vma_ptes` and `xkpi/override/src/linux_page.c:489` `lkpi_unmap_mapping_range`
  are no-ops; their comments rely on "the device-node glue pins it for the life of the mapping". The glue pins only
  through `nmx_vma_set_pin`, which only `drm_gem_ttm_mmap` installs (`xkpi/override/src/nmx_drm_os.c:183`).
- i915's own mmap path does not go through `drm_gem_ttm_mmap`: `vm_fault_cpu` pins pages for the fault and unpins at
  `xkpi/override/i915/i915_gem_mman.c:322` ("PTEs are revoked in obj->ops->put_pages()", :312); `vm_fault_gtt` unpins
  the GGTT vma and the pages at :523/:527.
- Trigger: any process opens `/dev/dri/renderD128` (0666) on an Intel iGPU, creates a GEM object, `I915_GEM_MMAP_OFFSET`
  WB/WC (or GTT), `NMX_DRM_IOCTL_MMAP`, then makes the pages go: `I915_GEM_MADVISE(DONTNEED)` plus allocation pressure
  (`shmem_sg_alloc_table` calls `i915_gem_shrink` on failure), or for GTT simply fill the mappable aperture so the
  vma is evicted and its range rebound. The process keeps a read/write mapping of physical pages (or an aperture
  range) that now belong to another process or the kernel.
- Fix: CPU and i915-TTM mappings install a pin hook holding `i915_gem_object_pin_pages` for the mapping's life
  (put_pages refuses pinned objects); GTT mappings are refused with -ENODEV like the legacy `DRM_I915_GEM_MMAP`.
- Legitimate callers: Mesa iris/ANV map through WB/WC on Gen9+ and keep working; their buffers simply cannot be
  purged while mapped. Main must confirm the Mesa tree in `patches/mesa-macos.patch` never asks for
  `I915_MMAP_OFFSET_GTT` (grep `MMAP_OFFSET_GTT`, `map_gtt` in the patched Mesa).
- amdgpu, xe and nouveau map through `drm_gem_ttm_mmap` in Linux 6.14 (the drm-kmod tree is on the build host, not
  read in this pass): if any of them uses its own mmap, it has the same bug.

**C2. NVRMLegacy: channels may be privileged (UNKNOWN, not fixed).** `kexts/NVRMLegacy/NVRMLegacy.cpp:533` allocates
every object through NVIDIA's in-kernel API. Open RM 620 makes a channel privileged when the caller's level is kernel
(`src/nvidia/src/kernel/gpu/fifo/kernel_channel.c:296-302` of 620.70.06). If the closed legacy RM does the same, every
channel an ordinary user allocates through NVRMLegacy is privileged, and on Kepler-Pascal a privileged channel can
drive copy-engine physical-mode transfers (arbitrary RAM). `internalFlags` is cleared (:528) but the level is not a
field the bridge controls. Needs the live test in section 4.

### HIGH

**H1. NVRMFB handed the whole BAR1 to any console-user process.** Fixed: driver `d6495cc`.
`kexts/NVRMFB/fb/nvrm-fb.cpp:5263-5288` returned the whole BAR containing the scanout from `getVRAMRange()`, and
IOGraphics gives `getVRAMRange()` to `IOFramebufferSharedUserClient` callers with only the console-user check. BAR1
holds every client's CPU-mapped video memory: any app of the logged-in user could map other applications' buffers and
the window server's surfaces, read and write, without screen-recording consent. If the RM maps BAR1 statically over
all of VRAM on a given GPU, the same mapping reaches GPU page tables and is CRITICAL. Trigger: `IOServiceOpen(fb,
kIOFBSharedConnectType)` then `IOConnectMapMemory(kIOFBVRAMMemory)`. Fix: whole BAR only for uid 0 and 88; others get
the scanout aperture (IOFramebuffer's default, the same thing NMGopFB and NMIntelFB return). The window server (uid 88)
and kernel/power-management callers (uid 0) keep the whole BAR.

**H2. NMX mmap ioctl allocated up to 2 GiB of wired kernel memory per call before any check.** Fixed: NMX `4ab496b`.
`xkpi/override/src/nmx_linux_cdev.c:569` allows sizes to 1 TiB and :579 allocates `8 * npages` bytes (M_WAITOK|M_ZERO)
before the driver's mmap handler compares the size with a buffer. Any process with a render node open, a few threads:
most of RAM wired. Fix: unchecked lists share a 512 MiB budget, returned once the driver's mmap returns; ENOMEM over it.

**H3. NVRM: pinned user pages were only logged above the cap.** Fixed (hard ceiling): driver `2670bd6`.
`kexts/NVRM/os-xnu2.cpp:1865` refuses only with boot-arg nvrmpincap=1 (:1835 says so). A pin is a kernel wire through
`IOMemoryDescriptor::prepare`, which no per-user wire limit covers, so any RM client could wire nearly all memory
(system stall). Fix: an unprivileged pin that takes the total past 3/4 of RAM is refused regardless of the boot-arg;
the count is reserved atomically before the wire. Root and the window server are not limited; the soft cap and its
logging are unchanged. Test arm added to `tools/test_caller_policy.py` (not run here).

**H4. NVRMLegacy shared tables could be exhausted by one process.** Fixed: driver `232a8a8`.
`kexts/NVRMLegacy/NVRMLegacy.cpp:179` (64 connections), :586 (512 mappings), :550 (256 imports) were global and first
come, first served: one ordinary process could leave the window server unable to open or map. Fix: uid >= 500 may fill
3/4 of each, one such pid at most 32 connections; system accounts keep the rest (the split NVRM.cpp:2744 already uses).

**H5. AGDC command 0x980 reply contains kernel object pointers (UNKNOWN reach, not fixed).**
`kexts/NVRMAGDC/nvrm-agdc.cpp:145,149` (and the older `kexts/NVRM/agdc/nvrm-agdc.cpp:90`) write `IOService *` values
into the vendor reply. If Apple's AGDC user client copies that reply to user space unmodified and an ordinary process
can open it, this is a KASLR/heap address leak. The structure layout is Apple's, so the window server may depend on
these values: not changed blind. Live test in section 4.

### MEDIUM

**M1. NVRM surface VRAM share trusts the IOSurface lookup and names a caller-chosen target client.**
`kexts/NVRM/accel/nvrm-accel.cpp:2173` resolves the surface with `IOSurfaceRoot::lookupSurface(id, task)`; the share
(`kexts/NVRM/nvrm_surfshare.cpp:35`) grants DUP rights to `p->hClient` without checking that the client belongs to the
caller. Whether `lookupSurface` refuses another process's non-global surface is UNKNOWN offline; if it does not, any RM
client can dup and map any surface's VRAM by guessing ids. Live test in section 4.

**M2. NVRM escape buffer up to 1 MiB per call, allocated before the per-client gate.** `kexts/NVRM/NVRM.cpp:3099-3101`.
Threads blocked on one client's gate each hold their buffer: thousands of threads can pin GiBs of kalloc. No RM escape
structure is near 1 MiB (largest are a few KiB). Not changed: the userland's largest escape size was not checked here;
recommend a 64 KiB cap after grepping the plugin/NVK userland.

**M3. Completion marks trusted the process name "WindowServer".** Fixed: driver `af5b29a`.
`kexts/NVRM/accel/nvrm-accel.cpp:2144`: any user could run a binary named WindowServer and mark surfaces
pending/ready, holding the window server's swaps. Now also requires uid 0 or 88.

**M4. NMX TTM mappings pin buffers for the mapping's life.** By design of the fix for C1 class: an ordinary process can
pin VRAM/GTT buffers it owns until the mapping goes, making them unevictable (VRAM pressure for others). Not changed.

### LOW

**L1. NMX `SYSFS_GET` ignored the attribute's read mode.** Fixed: NMX `c0719fa`. `xkpi/override/src/nmx_drm_os.c:332`
read any device attribute for any render-node opener; now world-read bit or root.

**L2. Liberator `a2x-release` setProperties had no privilege check.** Fixed: Liberator `23af87f`.
`realmac27/kext/A2XACPIPlatform/port/pcibridge.cpp:657`: any process could start drivers on a function held by
boot-arg a2x_pcihold (only active with that boot-arg). Now administrator only.

**L3. NMX munmap after fork.** Mappings belong to the open, not the process: a child sharing the descriptor can unmap
the parent's mapping (and a fixed mapping's range is `vm_deallocate`d in the task that made it). Self-inflicted only.

**L4. NMXGPU brightness** (`xkpi/xnu/nmx_kext.cpp:950-960`) is settable by any unsandboxed process (clamped to the
floor; register access is not serialised against `stop()`).

**L5. NMDRM open count** decrements on last close only, so `gOpenCount` drifts up and unload is refused; no security effect.

Checked and found sound (positive results, with what was checked): NVRM user copies use `copyin/copyout`
(os-xnu.cpp:41-42); RM escapes run with `PARAM_LOCATION_USER` and USER/USER_ROOT privilege (620 escape.c:385-386);
NVRM device mappings of BAR0 refused for unprivileged callers; mapping-context races under `fMapLock` with
generation counter; event waits capped; diagnostics root+boot-arg; NVRMLegacy control/alloc whitelists with handle
ownership on every escape; NMX LinuxKPI ioctl remap bounds (linux_compat.c:611-639); NMX dma-buf and sync_file
create no descriptors (no cross-process import by number); NMSMN root gate; NMXRTC kernel-only client.

## 3. Not reviewed in depth

Apple family code our overrides sit under (IOAccel resource/command buffer parsing in Apple's IOAcceleratorFamily2,
IOAudioFamily frame bounds), the NVIDIA RM core (open RM 620 control handlers and the closed legacy RM), the Linux
drivers' own ioctl handlers (amdgpu, i915, xe, nouveau, amdxdna/ivpu), the user-space Metal plugin (it talks to the
kernel only through the clients above), Lilu plugins in `package/navi2x`, `package/rdna2igpu`, `package/vegaapu`
(patch tables only, no user entry points found), NMKbdBacklight SMC values (written through AppleSMC/VirtualSMC).

## 4. Not verified offline: tests for main

No kext was built in this pass: the laptop's swap was 77 % of the live file (over the 70 % limit) and helper agents
do not build on the mini. Main should compile the three branches with the repos' scripts before anything else:
`build/fb_build.sh`, `build/build_nvrm.sh`, `build/accel_build.sh`, `build/build_nvrmlegacy.sh`,
`tools/test_caller_policy.py` (driver); `xkpi/cc-i915.sh override/i915/i915_gem_mman.c`, `xkpi/cc.sh` for
`override/src/nmx_linux_cdev.c` and `override/src/nmx_drm_os.c` (NMX); the A2XACPIPlatform build (Liberator).

Live, on the NVIDIA test machine (one batch, after the gate):
1. H1: as an ordinary user (not 88), `IOServiceOpen(NVRMNVDAFramebuffer, kIOFBSharedConnectType)` +
   `IOConnectMapMemory64(kIOFBVRAMMemory)`; before the fix the length is the whole BAR1, after it the scanout size.
   The desktop must stay normal (window server still maps the whole BAR: one `FBLOG getVRAMRange: uid` line at most,
   none for uid 88).
2. H3: as an ordinary user, import host memory through NVK until refused; expect NV_ERR_INVALID_LIMIT at 3/4 of RAM and a
   `PIN-REFUSED` count in `debug.nvrm_physmap` (nvrmdiag=1); a game run must show no refusal.
3. M1: process A creates a non-global IOSurface used by Metal; process B (other uid and same uid) sends escape 0xE2
   with that id: status must be NVRM_SS_NO_SURFACE.
4. H5: as an ordinary user, open the AGDC user client and issue vendor command 0x980; check whether the output holds
   values of the form 0xffffff80`xxxxxxxx.
5. M3: a copied binary named WindowServer run as uid 501 sends a GPU mark: expect NVRM_SS_OFF.
Sandbox reach: from an App Sandbox app, try IOServiceOpen on NVAccel with type 0x4E560000 and on
NVRMNVDAFramebuffer shared type; record which open.

On a legacy (Kepler-Pascal, NVIDIA closed RM) machine: C2: allocate a GPFIFO channel through NVRMLegacy as uid 501
and read its privilege (or attempt a copy-engine physical-mode read of a page whose contents a root helper planted);
success means CRITICAL and NVRMLegacy must refuse channel allocation for unprivileged callers.

On an Intel iGPU NMX machine: C1: map a WB buffer, `I915_GEM_MADVISE(DONTNEED)`, allocate until shrink; with the fix
the mapped object's pages stay (madvise reports retained), before it the mapping reads foreign data. Check GTT maps
return ENODEV and that Mesa (vkcube, a GL app) runs.
NMX H2: one `NMX_DRM_IOCTL_MMAP` of 1 TiB on a bogus offset returns ENOMEM (budget) or EINVAL quickly with no large
allocation (watch `vm_stat` wired).

## 5. Residual risk by design

- The RM escape interface is open to every user, as Linux's /dev/nvidiactl is; RM's own checks (privilege levels,
  handle ownership) are the boundary for everything behind sEsc.
- Render and accel nodes are 0666 as on Linux; every amdgpu/i915/xe/nouveau ioctl marked DRM_RENDER_ALLOW is reachable
  by any process, so a bug in those drivers is reachable here, without Linux's IOMMU, SMAP-style user-copy hardening or
  the distribution's lockdown.
- Entitlements are forgeable with AMFI relaxed; no kext should rely on one as its only gate (NMSMN also requires root).
- Process names are not identities (M3); uid is.
- Writable debug sysctls are root-only, but root can already load kexts with SIP lowered, so they add no new boundary.
- `nvrmbarmap=0`, `nvrmmapowner=0`, and the NVK/IOAccel bridges are field valves that turn refusals into logging: a
  machine booted with them has the corresponding protections off.

## Pass 2 (12-07): the open findings fixed, and the kexts pass 1 did not cover

Same method and threat model. Nothing was built or run in this pass (helpers do not build on the laptop, the mini or
the Mac Pro); every change below compiles by reading only, and every harness is written but not run. Trees: driver
`redteam-kernel` (after 003b4ae), NMX `redteam-kernel` (after c0719fa), Liberator `redteam-kernel` (after 23af87f).
Code outside the three repos that was reviewed: HybridSched (`hybrid-sched-1029/src`) and NMBTTahoe
(`b8/bt-tahoe/nmbt`), in the workspace, not in any repo (no commit possible).

### P2-1. New findings, by rank

**CRITICAL (candidate, static chain complete; live proof owed). Stock macOS 27: a set-id arm64 program runs the
interpreter with its owner's rights and the caller's environment. NOT FIXED (product decision, see below).**
- The exec hook claims every arm64 MH_EXECUTE (stock27/hook/a2x_hook_logic.c:281-418) and sets `IMGPF_INTERPRET`
  itself, with `ip_interp_sugid_fd = -1` (:387). xnu clears VSUID/VSGID for interpreted images only inside
  `exec_shell_imgact` (the `kern.sugid_scripts` check), which this path never enters; `ip_origvattr` keeps the first
  pass's attributes, so `exec_handle_sugid` gives the launcher the set-id owner's euid (xnu kern_exec.c, read from
  memory of the source - UNKNOWN until the live test).
- What the root process then trusts from the caller: `A2X_CACHESET` (source/interp/host.c:3165), whose directory
  overrides every absolute library path and is loaded as guest code (host.c:3281 `load_guest(ov_)`); the guest path
  itself, re-opened by name by a2xdispatch and the host (a symlink swapped after the kernel's open wins, because the
  `/dev/fd/N` hand-off is switched off at :387); and, on the Catalyst route that skips the dispatcher (:372-375),
  `A2X_GUEST` (host.c:5504). No `issetugid()` check exists in the hook, a2xdispatch.c or host.c (grep).
- Reach: every macOS 27 install (p1401/v3_macos27.py:54 puts `a2xbootarm=1` in the required boot-args); 27's
  set-id programs (sudo, su, login, security_authtrampoline) are arm64-only. Trigger: `A2X_CACHESET=/tmp/x
  /usr/bin/sudo -h` with an arm64 dylib planted at `/tmp/x/usr/lib/<a library sudo links>`.
- Fix design (not written: stripping set-id would break sudo and every administrator prompt on 27): (1) a2xdispatch
  and the host, when `issetugid()`, drop every `A2X*` variable before reading any (the dispatcher then sets
  A2X_GUEST itself, as it does at a2xdispatch.c:130); (2) the hook never sends a set-id image to the Catalyst host
  directly; (3) the host, when `issetugid()`, opens the guest once and asks the kernel to confirm that descriptor's
  vnode is the one the hook noted for its pid (`a2x_bind_match`, a2x_adopt.c, via `vnode_getfromfd`), closing the race.

**CRITICAL (candidate) -> fixed. NMX user page wiring turned a write request into a read-only wiring.** NMX
`a8dfaab`. `xkpi/xnu/nmx_mm.cpp:150-168` (before) retried a failed write wiring for reading and reported success;
get_user_pages callers (i915 and xe userptr, `override/xe/nmx_xe_hmm.c:98`, ivpu/amdxdna userptr) then map the pages
GPU-writable. Any render/accel-node user could put a userptr buffer over a read-only mapping of a root-owned file
(or a private mapping's shared original) and have the GPU rewrite its cached contents. The fallback now needs the
pages' owner to be uid 0 or 88 (uid recorded with the mm on the process's own thread, nmx_mm.cpp:156); others get
EFAULT as Linux does. Legitimate caller kept: the window server's read-only view of another process's surface.

**MEDIUM -> fixed. NVRMAGDC slot table had no lock.** driver `7ec5af1`. Any 0x980 caller rescans
(nvrm-agdc.cpp:154), the sysctl worker drops (:206), K5 answers read through the same retained pointers (:185):
release under a reader, or n=0 mid-rebuild. One IOLock now; never held across AGDC start/terminate.

**LOW -> fixed. Stock-27 16K-signature validator wrapped in 32 bits.** Liberator `b0b8f6b`. a2x_split.c:187 compared
the slot count with `(codeLimit + 16383) >> 14` in 32 bits: a codeLimit within 16 KiB of 4 GiB gave 0 slots, the
page-check loop ran zero times and a derived directory was linked. No new boundary while AMFI is off (27's boot-args),
but it is exactly the check that must hold if AMFI is ever on.

**LOW (not fixed).** rdna3-port.patch:1853 publishes the UMA carve-out's physical address (`VRAM,CarveoutPhys`) to any
registry reader (PCI BAR addresses are already public, so little is added). NMIntelFB's root-only DMC sysctl accepts
a program start up to 0x9FFFF plus up to max_words*4 bytes (nm_hybrid_dmc.h:128-129, :143): register writes past the
DMC window inside the GPU's own BAR, root only. NMBTTahoe.cpp:84 keeps a 1 KiB path on the kernel stack inside the
page-validation hook. NMKbdBacklight: any HID client may set the keyboard light (output report 0xB0, clamped,
NMKbdBacklightHID.cpp:42-52).

### P2-2. Pass-1 findings: what this pass did

| id | commit | change | legitimate callers that still pass |
|---|---|---|---|
| C2 | driver `84221fa` | NVRMLegacy: privileged-channel bit cleared for all; GPFIFO channels for uid 0/88 only unless boot-arg `nvrmlchan` (1 = with DENY_PHYSICAL_MODE_CE, 2 = as asked) (NVRMLegacy.cpp:540-548, :570; nvrml_policy.h). Open RM 620 kernel_channel.c:298-302 makes a kernel-level client's channel KERNEL-privileged; the legacy RM's rule is UNKNOWN | root, the window server. **Ordinary Metal apps on Kepler-Pascal lose channels by default**: the owner must choose between nvrmlchan=1 (if the 387 RM accepts the deny bit) and leaving legacy Metal off until the live test |
| H5 | driver `b0800e1` | 0x980 pointer fields zeroed unless uid 0/88 (nvrm-agdc.cpp:177). Consumer: IOPresentment in the kernel (0x3167 NULL-checks pciDevice; empty slots published all-zero - memory project_metal_on_nvidia.md:683-711); zero, not an id, because a kernel consumer would dereference an id | kernel threads (AGDC start's own 0x980), WindowServer |
| M1 | driver `566e8c1` | 0xE2 target must be a root client this connection allocated (NVRM.cpp:3185, recorded at :3204; nvrm_root_owner.h). lookupSurface's own access rule stays UNKNOWN (live test 3 of pass 1) | NVK: allocates its client and sends the share on the same control fd (nvk-macos.patch:12203, :11524) |
| M2 | driver `3cd2754` | escape size capped at NV_ABSOLUTE_MAX_IOCTL_SIZE, 16 KiB (NVRM.cpp:3118; NVIDIA nv.h:76) | NVK's largest escape, the 32-entry card-info array |
| M4 | NMX `b59aa4d` | pinned mapping bytes charged per process: half of RAM each (>= 1 GiB), 3/4 of RAM for all ordinary processes (nmx_linux_cdev.c:703, nmx_pin_policy.h). A process can still pin all of a card's VRAM when VRAM < RAM/2: a VRAM-relative cap needs the TTM manager size, whose unit differs by driver (UNKNOWN offline) | root, the window server; games far below the cap |
| L3 | NMX `b9abd2f` | munmap only by the task that made the mapping (nmx_linux_cdev.c:740; task referenced per mapping) | close still releases every mapping |
| L4 | NMX `ee3aa90` | brightness level: kernel task, uid 88, administrator, or console user (nmx_kext.cpp:991); probe and write under devLock_, refused after stop() began or while asleep (:932, :994) | IODisplay's handler (nmx_fb.cpp:100), the app, the brightness keys |
| L5 | driver `36f7a26` | NMDRM open flag per minor (nmdrm.cpp:95, :105); specfs calls d_close once per device without D_TRACKCLOSE | - |

### P2-3. Kexts reviewed in this pass: entry points and verdict

| kext | user entry points | verdict |
|---|---|---|
| NVRMAGDC | AGDC vendor hook: cmd 1, 0x980, K5 0x921/0x711 (exact sizes, nvrm-agdc-k5.h:120-121); sysctls (writes root) | H5 and the lock fixed; who may open AGDC's user client is Apple's (UNKNOWN) |
| NMGopFB | IOFramebuffer clients: VRAM range = scanout only (gopfb.cpp:160, :260-264); attributes, modes | sound |
| NMIntelFB | same; VRAM = scanout (intelfb.cpp:386, :634-638); sysctls `nmintelfb_dmc` (WR, root), `nmintelfb_attach` (root) | sound; DMC range note (LOW) |
| NMHDA | read-only sysctl (nmhda.cpp:84); IOAudio volume/mute controls (values clamped, nmhda_volume.cpp:41-58); clip hook trusts the family's frame bounds | sound |
| NMKbdBacklight | HID output 0xB0 (len clamped to 16, parsed), feature 0xBF; VirtualSMC key (write privilege is VirtualSMC's) | sound; LOW note |
| NVPrimarySelector, compat | none (kernel-only selection; a header) | no user surface |
| navi2x, rdna2igpu, vegaapu (Lilu) | none of their own; patch tables touch firmware, device tables, HW bring-up, AGDC vendor attr routing (vegaapu patches.tsv:18), never a user-client method | no user surface found |
| rdna3 (rdna3-port.patch over RX4Darwin), rocketlake (rkl-port.patch over WhateverXe) | the patches add no user client, setProperties or sysctl (grep of every added line); the upstream kexts' own user clients were not available offline (UNKNOWN) | LOW note (physical address) |
| NMX amdgpu / xe / nouveau / i915 bridges, NPU | render/accel nodes; mmap via drm_gem_ttm_mmap (pin hook) or the port's shmem path; userptr via nmx_user_pages_pin; KFD not built (srcs.txt has amdgpu_amdkfd.c only, no kfd_chardev) | userptr fallback fixed (CRITICAL above). UNKNOWN offline: nouveau's NVIF/usif object interface (Linux 6.14 nouveau_usif.c is on the build host only) and the upstream ioctl handlers themselves |
| NMXAccel | the NVIDIA accelerator source built with -DNMX_ACCEL (accel/nmxaccel_build.sh:22): same IOAccel family surface as NVAccel | as pass 1 for NVAccel |
| A2XACPIPlatform | `a2x-release` setProperties (fixed pass 1); s3 sysctls (root); callPlatformFunction and ACPI evaluateObject (kernel only); the IOCPU re-declaration (cpuint.h:51) is Apple's class | sound |
| A2XCPUPM | `nmxcpu.*` sysctls, root only (a2x_cpupm.cpp:70-86) | sound (root sets MSR ratios) |
| NMXAudio | IOAudioEngine through the family; hdaa sysctls root | as pass 1 |
| stock27 exec hook + adopt + split + ident | exec of any arm64 file (the hook parses its header, bounds held, a2x_hook_logic.c:153-193); `a2xa.adopt` (ANYBODY write, a2x_adopt.c:619: bound to the file the hook started for that pid, adopt_bind=1 default); `a2x.*`/`a2xa.*` other writes root; split MAC hook parses a caller-supplied signature (bounds hold; wrap fixed) | CRITICAL (set-id) above; adoption gives an interpreted app its own signature - no new boundary while AMFI is off (27 boot-args), a TCC identity bypass if AMFI were ever on |
| HybridSched | `kern.hybridsched.enable` (root), `masks` (read) (hs_kext.c:159-163) | sound |
| NMBTTahoe | setProperties (any caller; republishes counters only, NMBTTahoe.cpp:146); cs_validate_page route patching /usr/sbin/bluetoothd pages by path | no user input consumed; LOW stack note |

### P2-4. Harnesses (written, not run)

`tools/test_nvrml_policy.py` (C2), `tools/test_agdc_pointers.py` (H5), `tools/test_nvrm_root_owner.py` (M1),
`tools/test_esc_buffer.py` (M2 arms added) in the driver repo; `xkpi/test_nmx_pin_policy.py` (M4) in NMX. Each has a
mutant that must fail. L3, L4, L5, the AGDC lock and the userptr fallback are kernel glue with no pure part: live tests.

### P2-5. Live tests owed (one batch per machine, after the builds)

1. NVIDIA test PC: H5 - as uid 501 open AppleGraphicsDeviceControl's user client and issue 0x980; pointer fields must
   read 0, and the desktop on every head must be unchanged after a WindowServer restart (it still gets pointers).
2. M1 - an NVK app's surface share still imports (Metal app with IOSurface sharing); a share naming another
   process's client returns NVRM_SS_OFF with one `surface share refused` kprintf line.
3. M2 - an escape of 16385 bytes returns kIOReturnBadArgument; a game runs.
4. Legacy (Kepler-Pascal) machine: a Metal app as uid 501 gets `channel refused ... nvrmlchan not set` in the log;
   with nvrmlchan=1 the channel allocates (if the RM rejects the deny bit, try 2) - then pass 1's C2 privilege test.
5. NMX Intel machine: as uid 501, `mmap -r` a root-owned 0644 file, create an i915 userptr object over it without the
   read-only flag: must fail (EFAULT) - before the fix it succeeded. Mesa (vkcube, a GL app) still runs.
6. NMX: a forked child's munmap of the parent's mapping returns EINVAL; a mapping loop stops with ENOMEM at half of RAM
   with the `pinned user mapping ... refused` line; brightness slider and keys still work; `ioreg`-driven
   setProperties of `nullmoth-backlight-level` from an ssh session of another user returns not-privileged.
7. Stock-27 VM (disposable, never the owner's machine): `id -u` from an arm64 test program under `sudo` shows the
   expected 0, then the A2X_CACHESET chain above with a harmless library (writes a marker file): if the marker is
   owned by root, the CRITICAL finding is confirmed.
