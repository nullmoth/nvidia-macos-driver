#ifndef NVRM_DDC_BRIGHTNESS_CHECK_H
#define NVRM_DDC_BRIGHTNESS_CHECK_H

#include <stdint.h>

constexpr unsigned kNvrmBrightnessBurstMs = 8;
constexpr unsigned kNvrmBrightnessCheckMs = 350;

struct NVRMBrightnessCheck {
    enum Result { complete, readAgain, resend, mismatch, unavailable };
    uint64_t serial = 0;
    uint64_t request = 0;
    uint64_t link = 0;
    uint64_t deadline = 0;
    unsigned failedReads = 0;
    bool resent = false;

    void begin(uint64_t newRequest, uint64_t newLink)
    {
        ++serial;
        request = newRequest;
        link = newLink;
        deadline = 0;
        failedReads = 0;
        resent = false;
    }

    bool current(uint64_t expectedSerial, uint64_t currentLink, uint32_t sink) const
    {
        return request && serial == expectedSerial && link == currentLink && (request >> 32) == sink;
    }

    Result observe(bool valid, uint32_t actual, uint32_t maximum)
    {
        if (!valid) return ++failedReads < 3 ? readAgain : unavailable;
        const uint32_t wanted = static_cast<uint32_t>(request) - 1;
        if (actual == wanted) return complete;
        if (resent || wanted > maximum) return mismatch;
        resent = true;
        failedReads = 0;
        return resend;
    }
};

inline bool nvrmDdcSetsBrightness(const uint8_t *bytes, unsigned length)
{
    if (length != 7 || bytes[0] != 0x51 || bytes[1] != 0x84 || bytes[2] != 0x03 || bytes[3] != 0x10) return false;
    uint8_t checksum = 0x6e;
    for (unsigned i = 0; i < length; ++i) checksum ^= bytes[i];
    return checksum == 0;
}

#endif
