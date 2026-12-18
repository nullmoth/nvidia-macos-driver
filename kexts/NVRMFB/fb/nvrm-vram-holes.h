/* Where the surface grants sit in a small BAR1, so a refusal can say whether the window is full or only fragmented.
 *
 * RM chooses the address of every mapping, so the driver cannot place a grant. It can record the ranges it was given
 * (offset from the start of BAR1) and compute the largest free hole from them. A request that fails in mapMemory
 * while the byte budget has room is a fragmentation refusal when the largest hole is smaller than the request; the
 * log line then carries both numbers, which a field upload can be checked against. The ranges RM maps for itself
 * are not recorded here, so the hole size is an upper bound. */
#ifndef NVRM_VRAM_HOLES_H
#define NVRM_VRAM_HOLES_H

#define NVRM_HOLES_MAX 512

struct NvrmHoleTable {
    unsigned long long off[NVRM_HOLES_MAX], len[NVRM_HOLES_MAX];
    int n, dropped;
};

static inline void nvrmHolesAdd(struct NvrmHoleTable *t, unsigned long long off, unsigned long long len)
{
    if (!len) return;
    if (t->n >= NVRM_HOLES_MAX) { t->dropped++; return; }
    t->off[t->n] = off; t->len[t->n] = len; t->n++;
}

static inline void nvrmHolesRemove(struct NvrmHoleTable *t, unsigned long long off, unsigned long long len)
{
    for (int i = 0; i < t->n; i++)
        if (t->off[i] == off && t->len[i] == len) { t->n--; t->off[i] = t->off[t->n]; t->len[i] = t->len[t->n]; return; }
}

/* Largest gap between recorded ranges inside [0, barLen). Ranges are scanned in address order by repeated selection:
 * the table is small and this runs only when a request is refused. */
static inline unsigned long long nvrmHolesLargest(const struct NvrmHoleTable *t, unsigned long long barLen)
{
    unsigned long long best = 0, cur = 0;
    int done[NVRM_HOLES_MAX] = {0};
    for (int k = 0; k < t->n; k++) {
        int pick = -1;
        for (int i = 0; i < t->n; i++)
            if (!done[i] && (pick < 0 || t->off[i] < t->off[pick])) pick = i;
        done[pick] = 1;
        if (t->off[pick] > cur && t->off[pick] - cur > best) best = t->off[pick] - cur;
        if (t->off[pick] + t->len[pick] > cur) cur = t->off[pick] + t->len[pick];
    }
    if (barLen > cur && barLen - cur > best) best = barLen - cur;
    return best;
}

#endif
