# NVIDIA graphics: what works, on which macOS, and how we know

Same evidence labels as docs/AMD-SUPPORT.md: **measured (n/N)** = first-login reports from 1401 users since 1 November
2026, N reports with this card, n of them with Metal on the NVIDIA card; **offline-checked** = driver files checked
against that macOS without the card; **none** = firmware framebuffer only.

On a machine with two GPUs (an Intel or AMD iGPU beside the NVIDIA card) "Metal on NVIDIA" only says which GPU macOS
picked as the default device, so a measured figure below 100% is a floor, not a failure rate.

| Generation (cards) | macOS 15 | macOS 26 | macOS 27 (Liberator) |
|---|---|---|---|
| Blackwell (RTX 50) | NullMoth driver: measured 1548/1666 | NullMoth driver: measured 7475/7724 | NullMoth driver for 27: measured 0/1 (too few reports) |
| Ada (RTX 40) | NullMoth driver: measured 2133/2383 | NullMoth driver: measured 8061/8880 | NullMoth driver for 27: no reports yet |
| Ampere (RTX 30) | NullMoth driver: measured 2697/3314 | NullMoth driver: measured 9564/11362 | NullMoth driver for 27: measured 0/3 (too few reports) |
| Turing RTX 20 | NullMoth driver: measured 841/995 | NullMoth driver: measured 2001/2755 | no reports yet |
| Turing GTX 16 (TU116: 1660 / 1660 Ti / 1660 Super) | NullMoth driver: measured 566/680 | NullMoth driver: measured 980/1138 | no reports yet |
| Turing GTX 16 (TU117: 1650) | NullMoth driver: measured 251/608 | NullMoth driver: measured 807/1663 | no reports yet |
| Volta (Titan V) | none | NullMoth nouveau route (the NVIDIA web driver has no Volta code: its HAL holds GM10x and GP10x symbols, no GV10x): the kernel driver lists the 21 GV100 ids and resolves all 546 of its imports on macOS 26; the NVK nouveau backend (docs/NVK-NOUVEAU.md) builds and loads, and leaves NVRM-only Macs unchanged: offline-checked, not yet on a card | none |
| Pascal (GTX 10) | none: measured 0/2 | NVIDIA web driver kernel side + NullMoth NVRMLegacy bridge + legacy NVK (docs/MAXWELL-PASCAL.md): offline-checked | kernel side and the NVRMLegacy bridge link against macOS 27.2's collections (bridge: 353 of 364 imports from 27.2, the other 11 from the web driver's resman, 0 missing): offline-checked; no 27 installer yet (its bridge is a NullMoth driver, which Liberator ships from its own kit) |
| Maxwell (GTX 750 / 900) | none | same as Pascal | same as Pascal |
| Kepler (GTX 600 / 700, GT 710 / 730) | none (OCLP's community patches exist) | Apple's macOS 11 drivers rebuilt by `package/kepler` (docs/KEPLER.md): offline-checked | kexts link against macOS 27.2 once the kit's 4 rebinds apply (the same 4 as on 26): offline-checked; Liberator carries the set over |

The TU117 (GTX 1650) figures are the lowest of the supported cards; they are not yet split into single-GPU and
two-GPU machines, so how much of the gap is the default-device effect above is not known.

## How to move a cell

A first-login report from a card in an offline-checked or no-reports cell is the most useful thing to send: install
with 1401 (or Liberator for macOS 27), start once, send the report.
