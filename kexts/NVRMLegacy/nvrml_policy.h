/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
// Who may allocate what through NVRMLegacy, as pure functions so tools/test_nvrml_policy.py runs them on the host.
// The kext supplies the facts (uid, class, the caller's flags, the boot-arg); nothing here touches the kernel.
#pragma once
#include <stdint.h>

// The window server's account on stock macOS. Root and this account are the privileged callers.
enum { kNvrmlWindowServerUid = 88 };
static inline int nvrml_uid_privileged(uint32_t uid) { return uid == 0 || uid == kNvrmlWindowServerUid; }

// GPFIFO channel classes the bridge offers (Kepler A/B, Maxwell, Pascal).
static inline int nvrml_is_channel_class(uint32_t cls)
{
    return cls == 0xa06f || cls == 0xa16f || cls == 0xb06f || cls == 0xc06f;
}

// NV_CHANNEL_ALLOC_PARAMS.flags bits (alloc/alloc_channel.h; NVRMLegacy.cpp asserts they match the SDK):
//   NVOS04_FLAGS_PRIVILEGED_CHANNEL            5:5  asks the RM for an admin channel
//   NVOS04_FLAGS_CHANNEL_DENY_PHYSICAL_MODE_CE 7:7  asks the RM for an unprivileged channel whatever the client is
enum { kNvrmlChanPrivileged = 1u << 5, kNvrmlChanDenyPhysCE = 1u << 7 };

// Who may open a connection at all. Every RM client this bridge creates is a kernel-level client, so the RM applies
// kernel privilege to whatever a caller passes: a mapping request for a device or subdevice object (the register
// aperture), allocation blocks naming another client's handles or keeping the previous owner's memory, controls that
// carry a second client and channel inside. Each of those needs its own filter before an ordinary account can be let
// in, and nothing in user space needs the connection yet (the legacy Vulkan driver is not shipped). Until it is, and
// those filters exist, only root and the window server may connect; boot-arg nvrmlchan (development) opens it as before.
static inline int nvrml_client_admit(uint32_t uid, uint32_t valve)
{
    return nvrml_uid_privileged(uid) || valve == 1 || valve == 2;
}


// Channel admission. Every RM client the bridge makes comes from NvRmAllocRoot, a kernel-API client. Open RM gives a
// channel of a kernel-level client the KERNEL privilege (620 kernel_channel.c:298-302), and a privileged channel may
// use copy-engine physical mode, i.e. read and write any RAM. Whether the closed 387 RM does the same is not known, so:
//   - nobody may ask for a privileged channel (the bit is cleared for every caller);
//   - root and the window server get channels as before;
//   - any other account is refused unless boot-arg nvrmlchan is set: 1 = allowed with DENY_PHYSICAL_MODE_CE set
//     (newer RMs then make the channel unprivileged; that 387 honours the bit is unproven), 2 = allowed with the
//     caller's flags as they are (for an RM that rejects the deny bit; this trusts the RM).
// Returns 1 when the channel may be allocated; *flags is rewritten in place.
static inline int nvrml_channel_admit(uint32_t uid, uint32_t valve, uint32_t *flags)
{
    *flags &= ~(uint32_t)kNvrmlChanPrivileged;
    if (nvrml_uid_privileged(uid)) return 1;
    if (valve == 1) { *flags |= kNvrmlChanDenyPhysCE; return 1; }
    if (valve == 2) return 1;
    return 0;
}
