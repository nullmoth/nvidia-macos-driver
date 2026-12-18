/* Kernel log rate cap. Pure functions, no kernel calls (tools/test_lograte.py builds them on a host).
 *
 * An accelerator that logs from a per-frame path (a refused allocation, a retried wait) wrote thousands of lines a minute and
 * filled the system log (#382, #387, #242). The per-site fixes silence the known sites; this caps whatever site is next:
 * at most perSec lines in each one-second window, and the first line after a window that dropped any says how many it dropped,
 * so a flood is visible as one line instead of hiding. -nvaccelverbose switches the cap off. */
#ifndef NVRM_LOGRATE_H
#define NVRM_LOGRATE_H
#include <stdint.h>

struct NvLogRate { uint64_t winStartMs; uint32_t inWin; uint32_t dropped; };

/* nowMs: a monotonic clock in milliseconds. *report is set to the number of lines the previous window dropped (0 when none), to be
 * logged before this line. Returns 1 when this line may be logged. Races between threads can let a few extra lines through or
 * lose a count; the cap is a bound on volume, not an exact meter. */
static inline int nvLogRateAllow(struct NvLogRate *s, uint64_t nowMs, uint32_t perSec, uint32_t *report)
{
    *report = 0;
    if (nowMs - s->winStartMs >= 1000 || nowMs < s->winStartMs) {
        *report = s->dropped; s->dropped = 0; s->inWin = 0; s->winStartMs = nowMs;
    }
    if (s->inWin < perSec) { s->inWin++; return 1; }
    s->dropped++;
    return 0;
}
#endif
