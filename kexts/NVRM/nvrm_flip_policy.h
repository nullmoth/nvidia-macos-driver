/* Opt-in policy for zero-copy scan-out flip on a small unplaced BAR1. */
#ifndef NVRM_FLIP_POLICY_H
#define NVRM_FLIP_POLICY_H

// The default stays the copy path. The -nvrmflip256 boot argument allows
// the existing NVAccel flip path only when BAR1 is still unplaced and
// below 512 MB.
static inline bool nvrmFlipSmallBarAllowed(bool optedIn, bool bar1Placed, unsigned long long bar1MB)
{
    return optedIn && !bar1Placed && bar1MB < 512;
}

#endif
