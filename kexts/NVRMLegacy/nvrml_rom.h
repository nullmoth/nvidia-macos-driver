// nvrml_rom.h - the card's VBIOS from the laptop's own firmware (ACPI _ROM). Pure: compiled into the kext and into
// tools/test_nvrml_rom.py.
// A laptop card often has no ROM chip; the machine's firmware keeps the image and hands it out through the card's _ROM
// method, up to 4 KB a call. NVIDIA's 387 resource manager for macOS never calls _ROM: it takes an image from the card's
// own ROM or from the PCI device's "NVDA,BMP" property. It does not fall back when that property holds a bad image, so
// nothing is handed over here unless it is whole and names this very card.
#pragma once
#include <stdint.h>
#include <string.h>

static const uint32_t kNvrmlRomChunk = 0x1000, kNvrmlRomMax = 0x80000;

// Copies up to kNvrmlRomChunk bytes at off into dst. Returns the byte count, 0 at the end, below 0 on an error.
typedef int (*nvrml_rom_reader)(void *ctx, uint32_t off, uint8_t *dst);

static inline uint32_t nvrml_rom_u16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }

// The length of the image chain, or 0 with the reason in *why.
static inline uint32_t nvrml_rom_check(const uint8_t *rom, uint32_t size, uint16_t vendor, uint16_t device, const char **why)
{
    uint32_t at = 0;
    for (int image = 0; image < 16; image++) {
        if (size - at < 0x1c) { *why = "the image is cut short"; return 0; }
        const uint8_t *p = rom + at;
        if (p[0] != 0x55 || p[1] != 0xaa) { *why = "no option ROM signature"; return 0; }
        const uint32_t pcir = nvrml_rom_u16(p + 0x18);
        if (pcir < 0x1a || pcir > size - at || size - at - pcir < 0x18) { *why = "the PCI data is outside the image"; return 0; }
        const uint8_t *d = p + pcir;
        if (memcmp(d, "PCIR", 4)) { *why = "no PCI data"; return 0; }
        if (nvrml_rom_u16(d + 4) != vendor || nvrml_rom_u16(d + 6) != device) { *why = "the image is for another card"; return 0; }
        const uint32_t len = nvrml_rom_u16(d + 0x10) * 512;
        if (!len || len > size - at) { *why = "the image is cut short"; return 0; }
        at += len;
        if (d[0x15] & 0x80) return at;
    }
    *why = "too many images"; return 0;
}

// Reads the whole image into buf (kNvrmlRomMax bytes). Returns how many bytes to hand over, or 0 with the reason.
// Everything the firmware gives is kept: NVIDIA stores data of its own behind the last PCI image.
static inline uint32_t nvrml_rom_read(nvrml_rom_reader read, void *ctx, uint8_t *buf, uint16_t vendor, uint16_t device,
                                      const char **why)
{
    uint32_t n = 0;
    while (n < kNvrmlRomMax) {
        const int got = read(ctx, n, buf + n);
        if (got < 0) { *why = "the firmware method failed"; return 0; }
        if (got <= 1) break;                    // past the end, firmware answers with a one-byte buffer
        n += (uint32_t)got;
        if (got < (int)kNvrmlRomChunk) break;
    }
    if (!n) { *why = "the firmware gave no image"; return 0; }
    return nvrml_rom_check(buf, n, vendor, device, why) ? n : 0;
}
