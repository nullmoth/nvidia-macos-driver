// nvrml_sleep.h - system sleep for a card on NVIDIA's 387 resource manager.
//
// The web driver saves and restores the card only from the power code of a screen that is lit. A laptop's second GPU has
// none, so the slot lost power with nothing saved and the card was gone after waking. The bridge does it instead, with the
// calls and in the order the web driver uses. Read from NVDAResmanWeb / NVDAGM100HalWeb 387.10.10.10.40.140:
//   NvRmPowerManagement(client, device, screen, action, 0): action 1 = sleep, 5 = wake after the power was off. `screen` is
//   the letter of a "NVDA,Display-X" nub. The RM counts: it saves the card on the LAST screen that goes to sleep and restores
//   it on the FIRST that wakes. The letter Z is taken only on a card with no such nubs; any other letter does nothing there.
//   It uses the card's display object (GPU + 0x2020) without a check (0x5ffaf), whatever the letter. A chip without a display
//   engine, such as the GM108, has no such object: the RM reads address 0x360 and the kernel panics. So it is never called
//   for such a chip.
//   Its status does not say whether the save worked, so a pattern in card memory is what proves it.
//   Card memory is saved per heap block, by the owner tag of the allocation: only the RM's own two tags are kept.
//   kNvrmlOwnerKept is one of them; nvrml_r387.h gives it to every allocation of card memory.
//   A channel that runs cannot be stopped: GPFIFO_SCHEDULE (0xA06F0103, handler 0x12f8d4) answers 0x40 to "off". The RM keeps
//   channels across sleep and needs them idle. NvRmIdleChannels waits for that; the flags are those of the RM's own
//   "idle every channel" (0x13771f), here for one channel at a time.
//
// No IOKit in here: tools/test_nvrml_sleep.py runs it on the host.

#pragma once

enum : unsigned { kNvrmlOwnerKept = 0xDEAF000B, kNvrmlPmSleep = 1, kNvrmlPmWake = 5 };
enum : unsigned { kNvrmlIdleFlags = 0x0FFEFC00 | 1 << 4 /* one channel */, kNvrmlIdleWait = 2000000 /* us */ };
enum NvrmlPm { kPmRunning = 0, kPmAsleep, kPmLost };

// A chip without a display engine: the GM108, or any whose display is fused off (NV_FUSE_STATUS_OPT_DISPLAY, 0x021c04 bit 0).
static inline bool nvrml_no_display(unsigned boot0, unsigned fuse) { return ((boot0 >> 20) & 0x1FF) == 0x118 || (fuse & 1); }

// True when the RM took the action for the whole card.
template <class Ops> static bool nvrml_pm_screens(Ops &o, unsigned action)
{
    if (o.rmPower('Z', action) == 0) return true;
    unsigned taken = 0;
    for (char s = 'A'; s <= 'H'; s++) if (o.rmPower(s, action) == 0) taken++;
    return taken != 0;
}

// Both return null when all went well, else what failed. The caller has already shut every other user of the card out.
template <class Ops> static const char *nvrml_card_sleep(Ops &o)
{
    if (!o.saveBus()) return "the card does not answer before sleep";
    if (!o.canPower()) return "NVIDIA's driver cannot save a card without a display engine";
    if (!o.markMemory()) return "no room for the memory check";
    if (!o.channelsIdle()) return "the card did not finish its work";
    if (!nvrml_pm_screens(o, kNvrmlPmSleep)) return "NVIDIA's RM refused to save the card";
    return nullptr;
}
template <class Ops> static const char *nvrml_card_wake(Ops &o)
{
    if (!o.restoreBus()) return "the card did not come back on the PCI bus";
    if (!o.answers()) return "the card does not answer after waking";      // the RM would spin on registers that read all ones
    if (!nvrml_pm_screens(o, kNvrmlPmWake)) return "NVIDIA's RM refused to restore the card";
    if (!o.answers()) return "the card stopped answering while it was restored";
    if (!o.memoryKept()) return "the card's memory was not kept";
    if (!o.channelsStart()) return "a GPU channel did not start again";
    return nullptr;
}

// What a request for the card does in each state. A request that arrives during sleep waits for the wake.
enum NvrmlGateStep { kGateGo = 0, kGateWait, kGateRefuse };
static inline NvrmlGateStep nvrml_gate(NvrmlPm s, bool timedOut)
{
    return s == kPmRunning ? kGateGo : s == kPmAsleep && !timedOut ? kGateWait : kGateRefuse;
}
