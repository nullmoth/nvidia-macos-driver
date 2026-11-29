#ifndef NVMTL_FETCH_POLICY_H
#define NVMTL_FETCH_POLICY_H

/* Split threshold for framebuffer-fetch draws.
 *
 * The 256-triangle default is right for a game's full-screen blend, where splitting draws would cost far
 * more than the ordering is worth. It is wrong for WindowServer/Core Animation: a single text-and-cursor
 * draw can batch hundreds of glyph instances, and when it crosses 256 triangles the per-triangle barrier
 * fix is skipped, so a later primitive reads the pixel before the cursor erase landed and puts the old
 * cursor edge back on screen. UI processes therefore get a much larger default, tunable on its own.
 *
 * An explicit NVMTL_FETCH_SPLIT_MAX always wins, so the old escape hatch still works everywhere.
 */
#include <stdlib.h>
#include <string.h>

static inline int nvmtl_is_ui_process(const char *prog)
{
    if (!prog) return 0;
    return !strcmp(prog, "WindowServer") || !strcmp(prog, "Dock") ||
           !strcmp(prog, "ControlCenter") || !strcmp(prog, "NotificationCenter") ||
           !strcmp(prog, "SystemUIServer") || !strcmp(prog, "loginwindow") ||
           !strcmp(prog, "Finder");
}

/* Returns the per-draw triangle cap. Never negative. */
static inline int nvmtl_fetch_split_cap(const char *prog, char *(*getenv_fn)(const char *))
{
    const char *global = getenv_fn ? getenv_fn("NVMTL_FETCH_SPLIT_MAX") : NULL;
    const char *ui     = getenv_fn ? getenv_fn("NVMTL_FETCH_SPLIT_MAX_WS") : NULL;
    int def = 256;
    if (nvmtl_is_ui_process(prog)) def = ui ? atoi(ui) : 8192;
    if (ui && !nvmtl_is_ui_process(prog)) (void)ui; /* documented: UI override only applies to UI processes */
    int cap = global ? atoi(global) : def;
    return cap < 0 ? 0 : cap;
}

#endif /* NVMTL_FETCH_POLICY_H */
