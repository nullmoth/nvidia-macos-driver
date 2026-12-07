# Red team: user-space code with privilege or across process boundaries

Scope: the Metal plugin (every Metal process, WindowServer included), the AIR-to-SPIR-V translator and its caches, the
driver package's root scripts and daemons, the 1401 and Liberator Mac apps' root paths and their bundled root scripts,
the Liberator kit's boot jobs, and the 1401 USB writer. Already covered elsewhere and not repeated: the app web bridge
(WebLock), update signatures, PowerShell quoting, the site API, the bot, Game Mode policy, root installer temp handling,
/Library/NullMoth permissions.

Branches (one commit per finding): driver `redteam-userspace` (from next-3.3), 1401 `redteam-userspace` (from
next-3.3), Liberator `redteam-userspace` (from beta8).

## Findings

### HIGH 1. Root commands inherit the app's environment (1401 and Liberator Mac apps)
`mac/Sources/Privileged.swift` `run()`: `do shell script ... with administrator privileges` passes the calling
process's whole environment to the root shell (checked here without a password: an exported bash function and BASH_ENV
both reach `/bin/bash` started by `do shell script`). Attacker: any program running as the user (it can `launchctl
setenv` or start the app itself). Gains root the next time the user types the password for any 1401 action:
- `BASH_ENV=<file>` runs that file as root before every bundled script (`bundleScript` runs `/bin/bash "$r"/script`);
- an exported function `cp`, `cd`, `rm` replaces the command as root, including inside the bundle hash check, so the
  copy-and-hash defence against a swapped script is void;
- the scripts' test variables: `NULLMOTH_STATE_DIR` moves `/Library/NullMoth` (the recover LaunchDaemon then runs
  `$ST/nullmoth-recover.sh` from a user folder at every boot), `NULLMOTH_GM_PYTHON`/`NULLMOTH_GM_LAUNCHCTL` name the
  interpreter root runs.
Fix: every administrator run starts `/usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin HOME=/var/root ... /bin/sh -c`
(new `Privileged.rootShell`); values a script needs already travel inside the command (`bundleScript`'s `env:`).
Non-administrator runs are unchanged. Callers kept: setup/remove, Send logs, EFI read/write, Game Mode, ARM install and
removal, Homebrew folders, driver settings. Tests: `mac/tests/privileged` (negative arm proves all three reach the old
line), `mac/tools/test_root_writes_into_user_folders.py` updated for the new template.

### HIGH 2. Liberator root jobs run code from /usr/local (Liberator kit)
`kit/system/daemons/com.nullmoth.a2xarm.plist`, `a2xuserapps.plist` ran `/usr/local/libexec/*.sh` as root;
`com.nullmoth.netup.plist` ran `/usr/local/libexec/nullmoth/netup.sh` as root; the `audsel` agent ran from there in
every session; `a2x-keepalive.sh` checked `/usr/local/lib/nullmoth/charging-init.dylib` by path and then injected it into
ospredictiond (root) with `launchctl debug --environment DYLD_INSERT_LIBRARIES`. Intel Homebrew, and the apps' own "Set
up Homebrew" (`brewPrefixDirs` hands `/usr/local/lib` to the user), make those parents user-owned: the user renames the
folder, puts their own file at the path, root runs it. Fixed: scripts in `/Library/NullMoth/libexec`, the library in
`/Library/NullMoth/lib` (each folder from /Library down checked root-owned, not group/other writable), old copies
removed, the payload layout unchanged. Test: `tests/test_root_paths_not_usr_local.py`.
**Still open (needs rebuilt binaries and a Mac Pro run, not done here):** `install-apple.sh` adds
`LC_LOAD_DYLIB /usr/local/lib/nullmoth/amd_onequeue.dylib` to AMDMTLBronzeDriver (loaded by WindowServer and every
Metal process) and `amdil_rtfix.dylib` to libAMDIL902; `amd_onequeue.m:308` and `source/interp/vararg.c:816` dlopen
`/usr/local/lib/nullmoth/rbdest.dylib`; `source/interp/host.c:3707` maps `/usr/local/lib/arm2x86/libc++.1.0.dylib`
into every translated process. Move all four to `/Library/NullMoth/lib` (shorter path, so an in-place load-command
rewrite also works), rebuild amd_onequeue and the interpreter, and re-patch a driver that already names the old path
from the kept original (`$KEPT`) instead of "leaving it as it is".

### MEDIUM 3. Send logs copies planted links to root-only files (1401 and Liberator `nullmoth-setup.sh`)
The collector runs as root and `cp`'d WindowServer/Firefox/Blender crash reports from `/Library/Logs/DiagnosticReports`
(root:_analyticsusers 0770, group-writable by every local account) and NPU reports from every
`/Users/*/Library/Logs/DiagnosticReports`. A link `WindowServer-x.ips -> /etc/master.passwd` (or a hard link) was copied
by root, made world-readable (`chmod -R a+rX`), saved in the user's Reports and uploaded. Fix: `copy_plain` opens the
file once and copies only if the opened file is the plain, single-link file at that path (inode/size/mtime of the
descriptor match the path's lstat). Test: `mac/tools/test_collect_plain_files.py` (negative arm: cp copies the target).

### MEDIUM 4. USB writer erases an unverified disk number after renumbering (1401 and Liberator `p1401/usbwriter.py`)
`current_number()` (used by the raw-wipe renumber retry and both diskpart fallbacks) searched every disk by serial and,
with no unique match, returned the picked number unchecked; raw MBR writes / `diskpart clean` then ran on it with no
other check. A disk that took the old number (another stick or drive attached meanwhile) was erased. Fix: candidates
are USB, not boot, not system, of the picked size; no unique match raises UsbError. Tests:
`tests/test_usb_disk_renumbered.py` (two new arms fail on the old code). The primary path (check and Clear-Disk in one
PowerShell) was already sound.

### MEDIUM 5. vulkan-for-apps.sh writes through links in /usr/local (driver `package/`)
Root wrote the loader to `$PREFIX/lib/.libvulkan.new` and the manifest to a mktemp name in
`/usr/local/share/vulkan/icd.d`, then chmod'd them; with Homebrew those folders are the user's, so a planted link sent
root's write and chmod anywhere. Fix: stage in `/private/var/root`, rename into place. Test:
`tools/test_vulkan_for_apps.sh` (two new arms fail on the old script).

### LOW 6. Release log writes follow hard links (plugin `nvmtl_rel_fopen`)
O_NOFOLLOW does not stop a hard link at `/tmp/nvmtl.log`, and a log file another account pre-created there was appended
to (only for a process that opted in with NVMTL_PROCESS_ENV=1, or every process if the root-owned conf sets it). Fix:
fstat the opened file: regular, one link, owned by this user; truncate only after the check. Test:
`tools/test_release_writes_nofollow.py`.

### LOW 7. Guessable IOSurface cookies (plugin, off by default)
The surface import cache, host-page lease and plane-seed record keyed reuse on `pid<<32|counter`, stored in a surface
property any holder can set; a process could forge it on a new surface that reused a freed surface's id and be served
the old import. Only with `NVMTL_SURF_IMPORT_CACHE=1`, `NVMTL_HOST_PAGES_SHARE=1` or `NVMTL_PLANE_SEED=1`. Fix:
64-bit arc4random cookies.

## Not fixed, recorded
- LOW: root scripts honour test overrides from the environment when run as root: `NULLMOTH_BOOST_ROOT/_OWNER_UID`
  (boost_daemon.sh), `NULLMOTH_SAFARI_COPY_ROOT` (safari_gpu_copy.sh), `NULLMOTH_VK_PREFIX`, `NULLMOTH_STATE_DIR`,
  `NULLMOTH_GM_*`. sudo strips them and finding 1 closes the app path; adopt the ryzen-power rule (honoured only beside a
  `.nullmoth-test-harness` file the package never ships) when those scripts are next touched.
  `nullmoth-mac-parity.sh` also appends the caller's PATH ("the caller's tools win") and is root-capable.
- LOW: root Metal processes (pre-login loginwindow, sudo'd tools) read the shared `aircache`/`spvcache` that only
  WindowServer writes; a compromised WindowServer could feed them SPIR-V. Requiring the cache folder to be owned by the
  reading euid in `nvmtl_dir_writable` would close it.
- Kernel lane (out of scope here): `nvSurfGpuEscape` (kexts/NVRM/accel/nvrm-accel.cpp) trusts `proc_selfname() ==
  "WindowServer"`; any user can run a binary with that name and mark arbitrary surface ids (no lookupSurface check).
  `nvAccelSurfVram` itself is sound: it resolves the id with `IOSurfaceRoot::lookupSurface(id, task)`.

## Checked, no finding
- Plugin release flavour: `fopen` is wrapped in the one TU (nvmtl_vk.c is included, nvmtl_dlss.c opens with
  O_NOFOLLOW); dev request paths compile to "" (`NVMTL_DEVTMP`); trace writer returns early; frame dumps need an
  opted-in env path. Inherited NVMTL_/NVK_/MESA_/ELFHOST_ knobs are dropped unless the process opts in, never for setuid
  or root; library paths from knobs or the conf must be root-owned in root-owned folders (`nvmtl_code_path_allowed`).
  nvrm610.conf, nvmtl-allow.txt, nvmtl-gpu-policy.txt are root-owned (install.sh chmod go-w). The air-dis helper runs
  with an empty environment.
- Caches: shared `/Library/GPUBundles/nvmtl/{aircache,spvcache}` are `_windowserver:wheel 0755` and reused across
  updates only if nothing else could write them; ordinary users never pick them (first writable folder wins) and fall
  back to private `~/Library/Caches/nvmtl`, `$DARWIN_USER_CACHE_DIR/nvmtl`, `$TMPDIR/nvmtl`; Mesa's disk cache goes to
  `$HOME/.cache` or `$DARWIN_USER_CACHE_DIR/nvmtl-mesa` (0700); entries are named by SHA-256 of the input plus the
  translator tag.
- Does WindowServer translate another process's shaders? No path found: WindowServer compiles the compositor's own
  (Apple framework) shaders; clients choose pipeline variants, not shader code. Safari's GPU process does translate
  web-derived AIR in-process (sandboxed, user level); the translator's exports run under `catch_unwind`, so a panic is
  an error, but a stack overflow from deep recursion would still end that process (not verified, availability only).
- Driver package: boost_daemon.sh (safe_chain), safari_gpu_copy.sh, nm-dmc-load.sh (pinned SHA, test pins refused as
  root), ai_install.sh (runs the bundle as the console user), uninstall.sh, install.sh's fallback/boot-guard jobs (fixed
  paths under /Library). ryzen-power and operation-capture in the app (root-checked chains, marker-gated test mode).
- Windows engine parsers: Python (memory-safe); zip extraction uses zipfile's sanitised extractall; ACPI names come
  from directory listings. Not re-read in depth: Windows App C# beyond what the quoting review covered.

## What must be built and tested live (not run here)
1. 1401 and Liberator Mac apps: `mac/build.sh` (runs tests/privileged incl. the new arms). Live: on a Mac with the app,
   `launchctl setenv BASH_ENV /tmp/x.sh` (x.sh: `touch /tmp/pwned`) then any password action (Send logs): `/tmp/pwned`
   must not appear and the action must succeed; `launchctl unsetenv BASH_ENV` after. Then Setup, Remove, Game Mode on/off,
   ARM install, driver settings apply each once.
2. Send logs on a Mac with a planted `ln -s /etc/master.passwd ~/Library/Logs/DiagnosticReports/x.ips` and a real
   WindowServer crash report: the report has the real one, not the link, and a "not collected" note.
3. Liberator kit: install-system and install-apple on the Mac Pro (27): `launchctl print system/com.nullmoth.a2xarm`
   and `com.nullmoth.netup` run from `/Library/NullMoth/libexec`; ospredictiond gets charging-init from
   `/Library/NullMoth/lib`; nothing left in `/usr/local/libexec`. Then the AMD/libc++ relocation above (build + run).
4. Driver: release plugin build (`build/build_plugin_release.sh`), WindowServer gate after install (HEALTHY, steady pid,
   no new WindowServer .ips); with NVMTL_PROCESS_ENV=1 an app still logs to `/tmp/nvmtl.log` (or `$TMPDIR` when another
   account owns it).
5. Windows 1401: a write that hits the diskpart fallback on a stick whose number changes must find it again; with the
   stick unplugged at that point it must stop with "could not find the USB stick again".
