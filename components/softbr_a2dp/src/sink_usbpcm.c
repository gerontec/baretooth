/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Framing of the sink's PCM for a serial port (see sink_usbpcm.h).
 */
#include "sink_usbpcm.h"

#include <string.h>

/* CRC-16/CCITT (0x1021), four bits at a time: 32 bytes of table, about 10 cycles a byte. */
static const uint16_t k_crc4[16] = {
    0x0000, 0x1021, 0x2042, 0x3063, 0x4084, 0x50A5, 0x60C6, 0x70E7,
    0x8108, 0x9129, 0xA14A, 0xB16B, 0xC18C, 0xD1AD, 0xE1CE, 0xF1EF,
};

uint16_t sink_usbpcm_crc16(uint16_t crc, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        crc = (uint16_t)((crc << 4) ^ k_crc4[((crc >> 12) ^ (p[i] >> 4)) & 0x0Fu]);
        crc = (uint16_t)((crc << 4) ^ k_crc4[((crc >> 12) ^ (p[i] & 0x0Fu)) & 0x0Fu]);
    }
    return crc;
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

void sink_usbpcm_header(uint8_t hdr[SINK_USBPCM_HEADER], const int16_t *pcm, uint16_t frames, uint8_t channels,
                        uint32_t rate, uint16_t number, uint8_t flags)
{
    memcpy(hdr, "SBRP", 4u);
    put16(&hdr[4], frames);
    hdr[6] = channels;
    hdr[7] = flags;
    put16(&hdr[8], (uint16_t)(rate & 0xFFFFu));
    put16(&hdr[10], (uint16_t)(rate >> 16));
    put16(&hdr[12], number);
    /* The chips and the hosts this runs on are little-endian, so the samples go out as they are in memory. */
    uint16_t crc = sink_usbpcm_crc16(0xFFFFu, hdr, 14u);
    crc = sink_usbpcm_crc16(crc, pcm, (size_t)frames * channels * sizeof(int16_t));
    put16(&hdr[14], crc);
}
