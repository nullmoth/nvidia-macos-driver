// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

// Decide only whether to skip automatic SDR RGB10. An incomplete EDID,
// DisplayID, or evidence of deep color leaves the decision to NVKMS.
static inline bool nvrmSdrRgbLimited(const unsigned char *edid, unsigned size)
{
    if (!edid || size < 128 || size != (1u + edid[126]) * 128 ||
        edid[0] || edid[7] || edid[18] != 1 || edid[19] > 4 || !(edid[20] & 128))
        return false;
    for (unsigned i = 1; i < 7; ++i) if (edid[i] != 255) return false;
    const unsigned depth = edid[19] == 4 ? (edid[20] >> 4) & 7 : 0;
    if (depth >= 3) return false;
    bool limited = edid[19] == 4 && (edid[20] & 15) == 5 && (depth == 1 || depth == 2);
    for (unsigned start = 0; start < size; start += 128) {
        const unsigned char *b = edid + start;
        unsigned sum = 0;
        for (unsigned i = 0; i < 128; ++i) sum += b[i];
        if (sum & 255) return false;
        if (!start) continue;
        if (b[0] != 2 || b[1] != 3 || b[2] < 4 || b[2] > 127) return false;
        for (unsigned i = 4; i < b[2];) {
            unsigned tag = b[i] >> 5, n = b[i++] & 31;
            if (n > b[2] - i) return false;
            if (tag == 3) {
                if (n < 3) return false;
                const unsigned oui = b[i] | ((unsigned)b[i+1] << 8) | ((unsigned)b[i+2] << 16);
                if (oui == 0xc45dd8) return false; // HDMI Forum capabilities
                if (oui == 0x000c03) {
                    if (n < 5 || (n >= 6 && (b[i+5] & 0x70))) return false;
                    limited = true; // legacy HDMI VSDB without RGB deep color
                }
            }
            if (tag == 7 && (!n || b[i] == 6 || b[i] == 7 || b[i] == 0x79))
                return false;
            i += n;
        }
    }
    return limited;
}
