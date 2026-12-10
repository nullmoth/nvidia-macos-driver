/* cc -I plugin tools/test_hazard_policy.c -o /tmp/test_hazard_policy && /tmp/test_hazard_policy */
#include "nvmtl_hazard_policy.h"
#include <stdio.h>

static int fails;
#define ARM(name, cond) do { const int ok = !!(cond); printf("%s  %s\n", ok ? "ok  " : "FAIL", name); if (!ok) fails++; } while (0)

int main(void)
{
    ARM("unset or empty disables hazard", nvmtl_hazard_mode_parse(NULL, NULL, "App") == 0 && nvmtl_hazard_mode_parse("", NULL, "App") == 0);
    ARM("0 disables hazard", nvmtl_hazard_mode_parse("0", "1", "App") == 0);
    ARM("1 enables hazard everywhere", nvmtl_hazard_mode_parse("1", NULL, "App") == 1 && nvmtl_hazard_mode_parse("1", NULL, "WindowServer") == 1);
    ARM("census returns mode 2", nvmtl_hazard_mode_parse("census", NULL, "App") == 2 && nvmtl_hazard_mode_parse("census", NULL, "WindowServer") == 2);
    ARM("apps enables normal processes", nvmtl_hazard_mode_parse("apps", NULL, "Blender") == 1 && nvmtl_hazard_mode_parse("Apps", NULL, "Safari") == 1);
    ARM("apps skips WindowServer by default", nvmtl_hazard_mode_parse("apps", NULL, "WindowServer") == 0 && nvmtl_hazard_mode_parse("apps", "0", "WindowServer") == 0);
    ARM("apps allows WindowServer when ws_env is 1", nvmtl_hazard_mode_parse("apps", "1", "WindowServer") == 1);

    ARM("order barrier on when hazard off", nvmtl_order_barrier_needed(NULL, 0, 0) == 1 && nvmtl_order_barrier_needed(NULL, 0, 1) == 1);
    ARM("order barrier on in census mode", nvmtl_order_barrier_needed(NULL, 2, 1) == 1);
    ARM("order barrier skipped on tracked path when hazard active", nvmtl_order_barrier_needed(NULL, 1, 1) == 0);
    ARM("order barrier kept on untracked path when hazard active", nvmtl_order_barrier_needed(NULL, 1, 0) == 1);
    ARM("explicit NO_ORDER_BARRIER=1 disables everywhere", nvmtl_order_barrier_needed("1", 0, 0) == 0 && nvmtl_order_barrier_needed("1", 1, 0) == 0);
    ARM("explicit NO_ORDER_BARRIER=0 forces on even when hazard active", nvmtl_order_barrier_needed("0", 1, 1) == 1);

    printf("%s\n", fails ? "FAILED" : "all arms passed");
    return fails != 0;
}
