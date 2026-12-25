// Takes the web driver's empty screens out of the display power vote.
//
// IOFramebuffer::open() puts a framebuffer in its IOFBController, marks it as "the window server says on", and only then
// enables the hardware. On a card without displays that last step fails: the framebuffer is marked dead and never joins the
// family's list of framebuffers. Its controller stays in the family's list of controllers all the same.
// IOFramebuffer::systemWork() combines the state of every controller and tells the window server "displays are on again" only
// when no framebuffer is still marked on. The dead ones are never told to go off, so that message is never sent: once the
// laptop's own screen has switched off, it stays black for good.
//
// IOFBController::unhookFB() is what IOFramebuffer::stop() uses to undo that part of open(). Calling it for the dead
// framebuffers removes the card's controller from the vote; the drivers, the RM and the card are not touched.
#pragma once

// What was found, so that the decision can be tested without a card (tools/test_nvrml_screens.py).
struct NvrmlScreen {
    bool dead;              // open() failed for good (IOFramebuffer::dead)
    bool opened;            // in use
    const void *controller; // its IOFBController, or null
};

enum NvrmlScreensVerdict {
    kScreensRelease = 0,    // every one is dead and they share one controller: safe to take out
    kScreensNone,           // the card has no framebuffers
    kScreensInUse,          // one of them works
    kScreensNotTried,       // one was not opened yet, so it can still come up
    kScreensOdd,            // no controller, or more than one, or a controller that does not list them
};

// slots: the controller's own list of framebuffers. It has to hold these screens and nothing else, or the layout is not the one
// this was written for (or the controller also drives a screen of another driver).
static inline NvrmlScreensVerdict nvrml_screens_check(const NvrmlScreen *s, const void *const *fbs, unsigned n,
                                                      const void *const *slots, unsigned nslots)
{
    if (!n) return kScreensNone;
    for (unsigned i = 0; i < n; i++) if (s[i].opened) return kScreensInUse;
    for (unsigned i = 0; i < n; i++) if (!s[i].dead) return kScreensNotTried;
    for (unsigned i = 0; i < n; i++) if (!s[i].controller || s[i].controller != s[0].controller) return kScreensOdd;
    unsigned listed = 0;
    for (unsigned k = 0; k < nslots; k++) {
        if (!slots[k]) continue;
        bool ours = false;
        for (unsigned i = 0; i < n; i++) ours |= slots[k] == fbs[i];
        if (!ours) return kScreensOdd;
        listed++;
    }
    return listed == n ? kScreensRelease : kScreensOdd;
}

static inline const char *nvrml_screens_text(NvrmlScreensVerdict v)
{
    switch (v) {
    case kScreensRelease:  return "released";
    case kScreensNone:     return "no screens on the card";
    case kScreensInUse:    return "a screen on the card is in use";
    case kScreensNotTried: return "not every screen has been tried yet";
    default:               return "the screens are not listed as expected";
    }
}
