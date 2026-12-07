# Security

## Reporting a vulnerability

Report it privately through GitHub: [open a security advisory](https://github.com/nullmoth/nvidia-macos-driver/security/advisories/new).
Please do not open a public issue for a vulnerability. Include the driver version, the macOS version, and the steps that
show the problem. We answer in the advisory thread.

## Where the driver comes from

The only official sources are this repository's [releases](https://github.com/nullmoth/nvidia-macos-driver/releases),
the 1401 app (which downloads from those releases), and [nullmothsystems.com](https://nullmothsystems.com). Copies on
other sites or in other repositories are not ours. The 1401 apps check every driver package and app update against a
detached Ed25519 signature made with the NullMoth release key before they install it, and refuse anything unsigned.

## What the driver changes on your Mac

macOS will not load a GPU driver Apple did not sign unless some of its protections are relaxed, so the setup makes two
system-wide changes:

- **Boot arguments** `amfi_get_out_of_my_way=0x1` and `amfi=0x80` turn off macOS's check of app signatures and the
  entitlements they claim. A program running as you can load code into your other apps, including ones with camera,
  microphone, or Full Disk Access, and can give itself entitlements Apple would normally refuse. `ipc_control_port_options=0`
  relaxes a related protection on task ports.
- **System Integrity Protection** is partly off (`csr-active-config` 0x0A43). The driver's files live in
  `/Library/GPUBundles` and the auxiliary kernel collection, which SIP's filesystem protection reserves for Apple, so
  installing, updating and removing the driver all need it off.

### Code signing back on (macOS 26 with OpenCore)

From 3.3 the first of those two changes can be undone. The driver package carries `NMTrust.kext`, which OpenCore loads
after Lilu. It lets macOS load the driver's own libraries and nothing else: a file passes only when the hash of its
code signature is on the list the installer writes for the libraries it installs (`NMTrustList.kext`, rebuilt on every
install and update) and the file is in the driver's own folder (`/Library/GPUBundles`, which takes root to write and
which SIP reserves, or the copy the installer keeps for Safari on the Preboot volume). A copy of a listed file anywhere
else is checked by macOS as usual. For a listed file loaded as code, the kernel's library-validation check is answered
by NMTrust, so the other policies behind that same check (the sandbox, endpoint-security tools) are not asked about
loading that file either.

It goes in in two steps, so that no Mac's first start depends on it:

1. Installing or updating the driver places NMTrust and changes no setting.
2. After a restart, NMTrust reports whether it found the kernel's checks and the installer's list on this Mac and has
   let the driver's files through. Only then does the 1401 Mac app offer **Switch code signing on**, which takes the
   three boot arguments above out again. From the next start macOS checks every other program exactly as Apple ships
   it: apps cannot load unsigned code into hardened apps, and no program can claim an entitlement Apple did not give it.
   AMFIPass, which relaxes the same checks, is switched off with them (it stays on a Mac whose system files were patched
   by OpenCore Legacy Patcher). **Switch off** puts both back.

If a later start finds code signing on and NMTrust not in place (a macOS update whose kernel it could not follow), the
driver's start-up job puts the arguments back and restarts the Mac once.

What does not change: SIP stays at 0x0A43 (see above). macOS 15, a Mac that starts without OpenCore, and a Mac that
also runs an older-card kit, WhateverXe, AMDRadeonRDNA4, the AMD/Intel test driver or a second macOS with the driver
keep the boot arguments: NMTrust was not measured there, and the app does not offer the switch.

### Other graphics drivers the 1401 app can set up

Each of these changes the same protections for the whole Mac while it is on, and the app does not offer code signing on
beside them:

- **Older-card kits** (AMD GCN 1-3, NVIDIA Kepler, Maxwell / Pascal, Intel HD 4000 to Iris Pro 6200): the three boot
  arguments above, AMFIPass, and SIP 0x0A03 (kext signing, filesystem protection and the sealed-system check off).
- **AMDRadeonRDNA4**: SIP kext signing and filesystem protection off (0x0003), as its author's installer needs.
- **WhateverXe** (Intel Xe): its own AMFIPass build and SIP 0x0803.
- **The AMD/Intel test driver**: the NVIDIA driver's settings (boot arguments and SIP 0x0A43).

The bridge kext of the Maxwell / Pascal kit (`NVRMLegacy.kext`) takes connections from root and the window server only:
it passes requests to NVIDIA's own kernel driver with kernel privilege, and the per-request checks an ordinary program
would need are not written yet (nothing in user space uses it in this release).

Removing the driver with the Mac app restores what its setup changed. `uninstall.sh` on its own does not change them. While
these settings are on, only run software you trust, as you would on any Mac with these protections off.
