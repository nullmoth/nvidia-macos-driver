#ifndef NVMTL_HAZARD_POLICY_H
#define NVMTL_HAZARD_POLICY_H
#include <string.h>

static inline int nvmtl_hazard_mode_parse(const char *env, const char *ws_env, const char *proc)
{
    if (!env || !*env)
        return 0;
    if (!strcmp(env, "census"))
        return 2;
    const int is_ws = proc && !strcmp(proc, "WindowServer");
    if (env[0] == 'a' || env[0] == 'A')
        return is_ws ? (ws_env && ws_env[0] == '1' ? 1 : 0) : 1;
    if (!strcmp(env, "1"))
        return 1;
    return 0;
}

static inline int nvmtl_order_barrier_needed(const char *no_order_env, int hz_mode, int hz_tracked)
{
    if (no_order_env && no_order_env[0] == '1')
        return 0;
    if (no_order_env && no_order_env[0] == '0')
        return 1;
    if (hz_mode == 1 && hz_tracked)
        return 0;
    return 1;
}

#endif
