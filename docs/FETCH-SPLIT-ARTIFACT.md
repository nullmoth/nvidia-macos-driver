# Stale cursor dots during window drag / typing — root cause and fix

Date: 2026-11-29. Status: **source fix written; not rebuilt, not installed, not yet verified live on hardware.**

## Symptom

Small black slashes/dots appear across the desktop, on a diagonal path, and move when the pointer is dragged or text is typed. They are old cursor edges left behind, not a wallpaper pattern.

## Root cause

Framebuffer-fetch draws have no ordering between the primitives **inside one Vulkan draw**. Metal does order `[[color(n)]]` reads between triangles; NVK does not. Core Animation draws a text cell's background, its glyph and the cursor in one draw, so a later triangle can read the pixel before the cursor erase landed and put the old cursor edge back. This was already understood and worked around in commit `6d3bdf5` by splitting small triangle-list fetch draws into one triangle per draw with `nvmtl_fetch_barrier` between them.

Two defects let the workaround turn off for the exact WindowServer use case:

1. **The split cap was global.** `nvmtl_fetch_split()` used a 256-triangle cap for every process. That cap is meant for a game's full-screen blend, where splitting thousands of triangles costs more than the ordering is worth. WindowServer/Core Animation batches text and cursor quads as instances; a single draw can exceed 256 triangles, so it was drawn whole and the ordering fix never ran.
2. **A reset command buffer had `topo = 0`.** Metal's default primitive type is a triangle list, but `memset(&_c, 0, ...)` left it as a point list until an explicit `setPrimitiveType` arrived. A fetch draw that relied on the default therefore failed the `c->topo != 3` check and was drawn whole.

## Fix (source, no installed file touched)

- `plugin/nvmtl_fetch_policy.h` (new): `nvmtl_fetch_split_cap(prog, getenv)`. UI processes (`WindowServer`, `Dock`, `ControlCenter`, `NotificationCenter`, `SystemUIServer`, `loginwindow`, `Finder`) get a default cap of **8192** triangles; everything else keeps **256**. `NVMTL_FETCH_SPLIT_MAX` still overrides everywhere; `NVMTL_FETCH_SPLIT_MAX_WS` overrides only the UI default.
- `plugin/nvmtl_vk.c`: `nvmtl_fetch_split()` now uses that policy instead of a hard-coded 256.
- `plugin/NVMTLEventSync.m`: after resetting a command buffer, set `_c.topo = 3` (Metal's default triangle list).
- `tools/test_fetch_split_policy.c`: host test for the cap policy; passes with `-Wall -Wextra -Werror`.

## What is not changed

No installed kext/GPUBundle, no `nvrm610.conf` value, no boot-arg, no backup loaded. The old escape hatch `NVMTL_FETCH_UNORDERED=1` still draws everything whole for diagnosis.

## Verify before calling it fixed

1. Rebuild and install the plugin using the normal project procedure (user action; needs root).
2. Reproduce the drag/typing path that produced the dots and take a screenshot; confirm no new cursor-edge remnants.
3. If any remain, set `NVMTL_PROCESS_ENV=1` for WindowServer via its environment and inspect `/tmp/nvmtl.log` for
   `framebuffer fetch draw of MTLPrimitiveType ... drawn whole` or `... drawn whole (split limit ...)`.
   - A `PrimitiveType` other than 3 means the path is not a triangle list and needs a different split.
   - A `split limit` line means the cap is still too low; raise `NVMTL_FETCH_SPLIT_MAX_WS`.
4. Run `tools/test_fetch_split_policy.c` in the host test suite.
