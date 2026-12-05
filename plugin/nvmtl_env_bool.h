/* nvmtl_env_bool.h - the two ways the plugin reads an on/off environment knob, one definition each.
   The call sites repeat these idioms inline; each helper is the idiom written once, with the same result for every value
   (unset, empty, "0", "1", anything else), so a call site can be converted without changing what it does. The two are
   not unified on purpose: one answers "is it set to something other than 0", the other "is it exactly '1'-led". */
#ifndef NVMTL_ENV_BOOL_H
#define NVMTL_ENV_BOOL_H
#include <stdlib.h>

/* on when the variable is set, non-empty and not "0": the idiom `e && *e && *e != '0'` */
static inline int nvmtl_env_bool(const char *name)
{
    const char *e = getenv(name);
    return e && *e && *e != '0';
}

/* on only when the variable starts with '1': the idiom `e && e[0] == '1'` */
static inline int nvmtl_env_is_one(const char *name)
{
    const char *e = getenv(name);
    return e && e[0] == '1';
}

/* a feature that stays on unless the variable starts with '1' (a disable switch): the idiom `!(e && e[0] == '1')` */
static inline int nvmtl_env_bool_default_on(const char *name)
{
    return !nvmtl_env_is_one(name);
}
#endif
