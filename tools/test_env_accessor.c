/* test_env_accessor.c - nvmtl_env_bool.h's helpers against the inline idioms they replace, for every kind of value.
   Build and run anywhere:  cc -I plugin tools/test_env_accessor.c -o /tmp/test_env_accessor && /tmp/test_env_accessor
   A deliberately wrong accessor must disagree with the old idiom first, so an agreeing result is not a vacuous one. */
#include <stdio.h>
#include <stdlib.h>
#include "nvmtl_env_bool.h"

static int fails;
static void arm(const char *what, int ok) { printf("%s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) fails++; }

static int old_bool(const char *n) { const char *e = getenv(n); return e && *e && *e != '0'; }
static int old_one(const char *n) { const char *e = getenv(n); return e && e[0] == '1'; }
static int old_default_on(const char *n) { const char *e = getenv(n); return !(e && e[0] == '1'); }
/* the wrong accessor: treats "0" as on (a plain non-empty test) */
static int torn_bool(const char *n) { const char *e = getenv(n); return e && *e; }

int main(void)
{
    const char *vals[] = { NULL, "", "0", "1", "2", "yes", "10", "0x1" };
    int agree_bool = 1, agree_one = 1, agree_on = 1, torn_differs = 0;
    for (unsigned i = 0; i < sizeof vals / sizeof *vals; i++) {
        if (vals[i]) setenv("NVMTL_TEST_KNOB", vals[i], 1); else unsetenv("NVMTL_TEST_KNOB");
        agree_bool &= nvmtl_env_bool("NVMTL_TEST_KNOB") == old_bool("NVMTL_TEST_KNOB");
        agree_one &= nvmtl_env_is_one("NVMTL_TEST_KNOB") == old_one("NVMTL_TEST_KNOB");
        agree_on &= nvmtl_env_bool_default_on("NVMTL_TEST_KNOB") == old_default_on("NVMTL_TEST_KNOB");
        if (torn_bool("NVMTL_TEST_KNOB") != old_bool("NVMTL_TEST_KNOB")) torn_differs = 1;
    }
    arm("control: a wrong accessor (a bare non-empty test) disagrees with the idiom on some value", torn_differs);
    arm("nvmtl_env_bool equals `e && *e && *e != '0'` for unset, empty, 0, 1, 2, yes, 10, 0x1", agree_bool);
    arm("nvmtl_env_is_one equals `e && e[0] == '1'` for every value", agree_one);
    arm("nvmtl_env_bool_default_on equals `!(e && e[0] == '1')` for every value", agree_on);
    unsetenv("NVMTL_TEST_KNOB");
    arm("unset: bool off, is_one off, default_on on", !nvmtl_env_bool("NVMTL_TEST_KNOB") && !nvmtl_env_is_one("NVMTL_TEST_KNOB")
        && nvmtl_env_bool_default_on("NVMTL_TEST_KNOB"));
    setenv("NVMTL_TEST_KNOB", "0", 1);
    arm("\"0\": bool off, is_one off, default_on on", !nvmtl_env_bool("NVMTL_TEST_KNOB") && !nvmtl_env_is_one("NVMTL_TEST_KNOB")
        && nvmtl_env_bool_default_on("NVMTL_TEST_KNOB"));
    setenv("NVMTL_TEST_KNOB", "1", 1);
    arm("\"1\": bool on, is_one on, default_on off", nvmtl_env_bool("NVMTL_TEST_KNOB") && nvmtl_env_is_one("NVMTL_TEST_KNOB")
        && !nvmtl_env_bool_default_on("NVMTL_TEST_KNOB"));
    printf("%d failed\n", fails);
    return fails ? 1 : 0;
}
