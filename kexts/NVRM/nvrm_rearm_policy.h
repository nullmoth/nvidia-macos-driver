/* When the display stack is armed again after boot. Pure functions, no kernel calls, so tools/test_rearm_policy.py can
 * compile and exercise them on a host.
 *
 * The boot arming (debug.nvaccelfb 1 then 4, the display controller and its link, the accelerator's iop) runs once. On a
 * laptop whose NVIDIA connectors are empty at boot it finds no head, nvaccelfb never takes, and nothing ran it again when a
 * monitor was plugged in later, so the monitor stayed on "no signal" (#288, #138). The same writes made by hand after the
 * hot-plug light it. */
#ifndef NVRM_REARM_POLICY_H
#define NVRM_REARM_POLICY_H

enum NvrmRearm { kRearmWait = 0, kRearmNow = 1, kRearmDone = 2 };

// armedAtBoot: the boot arming took (nvaccelfb read 1). headsMask: debug.nvaccel_heads_published now.
// pollsLeft: how many more polls the watcher may make. Returns what the watcher does next.
static inline NvrmRearm nvrmRearmNext(bool armedAtBoot, int headsMask, int pollsLeft)
{
    if (armedAtBoot) return kRearmDone;            // nothing to repeat: the first arming already covers every head
    if (headsMask > 0) return kRearmNow;           // a head published after the arming failed for want of one
    return pollsLeft > 0 ? kRearmWait : kRearmDone;
}

// The late arm runs with WindowServer up (the boot hold is released by then, which is why the boot path's compare-and-swap
// cannot guard it). It is allowed only on a stack the boot arming left UNTOUCHED: the boot arming returned "level 1 never
// took", so nothing past nvaccelfb 1 was written, and #288's reporters made the same four writes by hand with the desktop
// up and lit the monitor. It is refused when the stack already shows armed (accelerator level 4, or the display controller's
// agdc on): something else armed it (the user by hand, or a second kext pass), and writing again under a live compositor is
// what the boot guard exists to stop. Levels read back as negative mean "could not read": not armed, so allowed.
// stopping: NVRM::stop has run; never arm a stopped adapter.
static inline bool nvrmLateArmAllowed(bool stopping, int accelLevel, int agdc)
{
    if (stopping) return false;
    if (accelLevel >= 4 || agdc == 1) return false;
    return true;
}
#endif
