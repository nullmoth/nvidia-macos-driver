/* Host test for the framebuffer-fetch split threshold policy.
 * clang -Wall -Wextra -Werror -o /tmp/test_fetch_split_policy tools/test_fetch_split_policy.c && /tmp/test_fetch_split_policy
 */
#include "../plugin/nvmtl_fetch_policy.h"
#include <stdio.h>
#include <string.h>

static const char *g_global, *g_ui;
static char *fake_getenv(const char *name)
{
    if (!strcmp(name, "NVMTL_FETCH_SPLIT_MAX")) return (char *)g_global;
    if (!strcmp(name, "NVMTL_FETCH_SPLIT_MAX_WS")) return (char *)g_ui;
    return NULL;
}

static int fails;
#define CHECK(cond, what) do { if (!(cond)) { fprintf(stderr, "FAIL %s\n", what); fails++; } } while (0)

int main(void)
{
    g_global = NULL; g_ui = NULL;
    CHECK(nvmtl_fetch_split_cap("WindowServer", fake_getenv) == 8192, "WindowServer default cap");
    CHECK(nvmtl_fetch_split_cap("Dock", fake_getenv) == 8192, "Dock default cap");
    CHECK(nvmtl_fetch_split_cap("glxinfo", fake_getenv) == 256, "game default cap");
    CHECK(nvmtl_fetch_split_cap(NULL, fake_getenv) == 256, "unknown process default cap");

    g_ui = "4096";
    CHECK(nvmtl_fetch_split_cap("WindowServer", fake_getenv) == 4096, "WindowServer override");
    CHECK(nvmtl_fetch_split_cap("glxinfo", fake_getenv) == 256, "UI override ignored for games");

    g_global = "12";
    CHECK(nvmtl_fetch_split_cap("WindowServer", fake_getenv) == 12, "global override wins for UI");
    CHECK(nvmtl_fetch_split_cap("glxinfo", fake_getenv) == 12, "global override wins for games");

    g_global = "-1"; g_ui = NULL;
    CHECK(nvmtl_fetch_split_cap("WindowServer", fake_getenv) == 0, "negative clamped to zero");

    if (!fails) puts("fetch split policy: OK");
    return fails ? 1 : 0;
}
