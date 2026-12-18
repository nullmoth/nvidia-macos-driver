# AMD graphics: what works, on which macOS, and how we know

Every cell says where the claim comes from:

- **measured (n/N)**: from first-login reports sent by 1401 users since 1 November 2026: N machines with this card,
  n of them with Metal running on the AMD card. Reports are opt-in and redacted before they leave the machine.
- **real hardware**: run by us on a real card of that generation.
- **offline-checked**: the driver files were checked against that macOS without the card (symbols, class layouts,
  imports, link test). Likely to work, not yet seen working.
- **community**: a driver from another project; 1401 points to it and does not bundle it.
- **none**: no driver; macOS runs on the firmware framebuffer (desktop and apps work, no acceleration).

| Generation (cards) | macOS 15 | macOS 26 | macOS 27 (Liberator: Apple's drivers taken from the machine's macOS 26) |
|---|---|---|---|
| GCN 1-3 (HD 7000, R7 / R9 200 and 300, FirePro of those chips) | Apple's macOS 12 driver rebuilt by `package/amdgcn`: offline-checked; also community OCLP root patches, measured on real Macs: R9 M390 6/7 | Apple's macOS 12 driver rebuilt by `package/amdgcn` (docs/AMD-GCN.md): offline-checked | real Macs: Liberator carries over the macOS 12 GCN driver the Mac's macOS 26 runs: real hardware (GCN 1). PCs: Liberator carries the macOS 26 GCN set (kexts and /Library/GPUBundles): offline-checked |
| GCN 4 Polaris (RX 400 / 500, WX 4100-7100) | Apple, native: measured 80/81 (15 and 26 together) | Apple, native: measured (see 15) | Liberator kit (Apple's macOS 26 driver): not yet measured |
| GCN 4 Lexa (RX 540 / 550 640SP, WX 2100 / 3100) | Apple via device-id spoof (1401 applies it) | Apple via the same spoof: offline-checked (macOS 26 keeps every Lexa path: caps rows, Polaris 12 SMC/MC firmware) | none proven |
| GCN 5 Vega 10 / 20 (Vega 56 / 64, Radeon VII) | Apple, native: measured 1/1 | Apple, native | Liberator kit: not yet measured |
| RDNA 1 Navi 10 / 12 / 14 (RX 5500-5700, W5700X) | Apple, native: measured 9/9 (15 and 26 together) | Apple, native: measured (see 15) | Liberator kit: not yet measured |
| RDNA 2 Navi 21 / 23 (RX 6600-6950) | Apple, native (+ same-die spoofs): measured 71/71 (15 and 26 together) | Apple, native: measured (see 15) | Liberator kit: measured (RX 6800/6900 class, Metal 3) |
| RDNA 2 Navi 22 / 24 (RX 6700, 6400 / 6500) | none | NullMoth's Navi2xEnabler (Lilu plug-in on Apple's own RDNA 2 driver, Linux firmware fetched at build, docs/NAVI22-24.md): built and offline-checked, not run on a card | Navi2xEnabler links against macOS 27.2's kernel collections (311/311 symbols); it hooks the RDNA 2 driver Liberator carries from macOS 26: offline-checked |
| RDNA 3 (RX 7000) | RX4Darwin's driver ported to RDNA 3 (package/rdna3, docs/RDNA3.md): built and offline-checked, read-only until started with rdna3-bringup; not run on a card | same | the RDNA 3 port links against macOS 27.2 (516/516 symbols): offline-checked |
| RDNA 4 Navi 48 / 44 (RX 9070, RX 9060) | community: RX4Darwin 0.5.0 (1401 integrates it; RX 9060 experimental), not tested by us | same | not yet measured |
| Vega iGPU (Ryzen 2000-5000 APUs) | community: NootedRed (install it yourself; its licence stops us bundling it) | NullMoth's NMVegaAPU (Lilu plug-in on Apple's own Vega driver, which already holds AMD's Raven/Renoir code; headless Metal first, display stays on the firmware framebuffer; docs/VEGA-APU.md): built and offline-checked, off unless started with -nmvegaapu; NootedRed remains the user's own option | NMVegaAPU links against macOS 27.2 (317/317 symbols), hooking the Vega driver Liberator carries: offline-checked |
| RDNA 2 / 3 iGPU (Ryzen 6000-9000 APUs) | none | RDNA 2 iGPUs (Rembrandt, Raphael, Granite Ridge): NullMoth's RDNA2iGPU (Lilu plug-in on Apple's RDNA 2 driver, docs/RDNA2-IGPU.md) built and offline-checked; Apple's driver has no SMU 13 power code, so the kit carries its own (ported from AMD's MIT-licensed amdgpu, stage 3); Mendocino goes down the Rembrandt power path, as in Linux. RDNA 3 iGPUs (Phoenix, Hawk Point, Strix, Krackan: 780M / 880M / 890M class): the RDNA 3 port now knows them (docs/RDNA3-APU.md); it builds, links with 0 of 517 imports missing on macOS 26 and passes its own 116 checks, including building the PSP image list for these chips' older F32 command-processor firmware; stage 3 (handing that list to the PSP) needs a real APU, so on an APU the port stops after its read-only stage 2 | RDNA2iGPU links against macOS 27.2 (321/321 symbols), hooking the carried RDNA 2 driver: offline-checked |

A machine with both a GCN 1-3 card and a Polaris card cannot use the macOS 26 GCN set: macOS 26's Polaris driver and
the rebuilt GCN driver use the same class names.

## Cards with no Apple driver: the route, and what it needs

A GPU driver cannot be finished without the card in the loop: these rows move only with a tester (or a card) per step.

| Generation | Route | Needs |
|---|---|---|
| RDNA 2 Navi 22 / 24 | Apple's own RDNA 2 driver (AMDRadeonX6000) already runs the same graphics core on Navi 21 / 23. A NullMoth plug-in of our own adapts it: device ids, the chip's firmware set (from linux-firmware, fetched at install), and its power and display blocks. | a Navi 22 (RX 6700 / 6750) and a Navi 24 (RX 6400 / 6500) tester for each bring-up step |
| RDNA 3 (RX 7000) | Own accelerator, as RX4Darwin does for RDNA 4: GPU bring-up and display from Linux amdgpu, Apple's accelerator classes derived from the KDK at run time, Metal over Mesa RADV. NullMoth's opt-in test driver (amdgpu port) is the kernel half. | a card on the bench for bring-up, then testers |
| RDNA 4 Navi 44 (RX 9060) | RX4Darwin 0.5.0 already claims it and carries its firmware; 1401 adds it as experimental with its own notice | reports from RX 9060 users (one known stop at the window server) |
| Vega iGPU | NootedRed, installed by the user (licence: not bundled, not modified by us) | nothing from us |
| RDNA 2 / 3 iGPU | Same as RDNA 3, on the APU's shared memory | an APU machine on the bench |

## How to move a cell

- If your card is in an **offline-checked** or **not yet measured** cell, a first-login report from it is the most
  useful thing you can send: install with 1401, start once, send the report. It moves the cell to measured either way.
- Testing tiers, from safe to risky: (1) a report from a normal install; (2) trying the experimental kit for your
  generation on a spare install and sending the report; (3) the opt-in NullMoth test driver, on a machine you can
  restore.
- A report that shows no Metal on a **measured** cell is a bug: send it.
