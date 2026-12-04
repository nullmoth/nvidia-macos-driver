// What NVRM::placeLargeBar1 does around the config writes that move BAR1/BAR3 and the root port's prefetchable window.
// Pure helpers, so tools/test_bar1_move_quiesce.py runs them on the host.
//
// The GPU's slot carries more than function 0: its HD Audio function (10de:22eb, function 1) is enumerated and matched by
// IOPCIFamily on another thread while NVRM starts on function 0. During the move memory decode of the GPU is off and the
// root port's window is disabled for a moment; the firmware console, when it lives in the old BAR1, is drawn through an
// address nothing decodes, and every kernel log line from ANY thread draws on it. One boot of a card with 256 MB firmware
// BAR1 stopped there, on the log line of function 1's enumeration. So, in this order:
//   1. the console is silenced (when it sits in the old BAR1) BEFORE any decode or window write,
//   2. the other functions of the slot are let finish matching (bounded) and have memory decode switched off,
//   3. the GPU's BARs and the window are moved,
//   4. memory decode of the other functions comes back, and the console too unless the move left it dead.
#pragma once

// Longest wait for a sibling function to finish matching before the move goes ahead anyway (nanoseconds).
#define NVRM_MOVE_SIBLING_WAIT_NS 2000000000ULL
#define NVRM_MOVE_MAX_SIBLINGS 8

static inline bool nvrmIsSiblingFunction(unsigned selfBus, unsigned selfDev, unsigned selfFn,
                                         unsigned bus, unsigned dev, unsigned fn)
{
    return bus == selfBus && dev == selfDev && fn != selfFn;
}

// Command register of a sibling with memory decode (bit 1) off; I/O and bus master are left as they are.
static inline unsigned short nvrmSiblingCmdQuiet(unsigned short cmd) { return (unsigned short)(cmd & ~0x2u); }

// Restore: only the bit this move cleared goes back, on top of whatever the sibling's own driver wrote in between.
static inline unsigned short nvrmSiblingCmdRestore(unsigned short now, unsigned short saved)
{
    return (unsigned short)(now | (saved & 0x2u));
}

// The console must be silenced for the move when the verbose console is inside the old BAR1 (it is undecoded in the middle
// of the move whatever BAR1's new place is).
static inline bool nvrmConsoleInOldBar1(unsigned long long con, unsigned long long oldBase, unsigned long long oldSize, bool verbose)
{
    return verbose && con && oldSize && con >= oldBase && con - oldBase < oldSize;
}
