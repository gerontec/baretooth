/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The sink's PCM over a serial port (src/sink_usbpcm.c): writes a stream as a board sends it, with what can go wrong
 * on the way, and the PCM tools/sink_capture.py has to make of it (run.sh runs the script and compares).
 *
 *   test_sink_usbpcm STREAM EXPECTED_44K EXPECTED_48K
 *
 * In the stream: log text between blocks (one line cut by the start of a block), a block with a damaged sample (its
 * PCM holds the magic), a block cut short, a block that never arrived, and a change of format, which starts a second
 * file. Every lost block becomes silence of its length.
 */
#include <stdio.h>
#include <string.h>

#include "sink_usbpcm.h"

#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            printf("FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));   \
            return 1;                                                 \
        }                                                             \
    } while (0)

#define FRAMES 256u

static int put(FILE *f, const void *p, size_t n)
{
    return fwrite(p, 1, n, f) == n;
}

int main(int argc, char **argv)
{
    CHECK(sink_usbpcm_crc16(0xFFFFu, "123456789", 9u) == 0x29B1u, "CRC-16/CCITT-FALSE check value");
    CHECK(argc == 4, "usage: STREAM EXPECTED_44K EXPECTED_48K");
    FILE *s = fopen(argv[1], "wb"), *a = fopen(argv[2], "wb"), *b = fopen(argv[3], "wb");
    CHECK(s && a && b, "files");

    static const char log_line[] = "I (1234) a2dp_sink: state streaming\n";
    static int16_t pcm[2u * FRAMES];
    static uint8_t blk[SINK_USBPCM_HEADER + sizeof(pcm)];
    static const uint8_t silence[sizeof(pcm)];
    uint32_t phase = 0u;
    for (uint16_t n = 0; n < 200u; n++) {
        for (uint32_t i = 0; i < FRAMES; i++, phase++) {
            pcm[2u * i]      = (int16_t)(phase * 37u);
            pcm[2u * i + 1u] = (int16_t)(0u - phase * 11u);
        }
        if (n == 80u) {
            memcpy(&pcm[100], "SBRP\xFF\xFF\x02", 7u); /* a magic inside the damaged block, with an impossible header */
        }
        sink_usbpcm_header(blk, pcm, FRAMES, 2u, 44100u, n, n == 0u || n == 90u ? SINK_USBPCM_FLAG_GAP : 0u);
        memcpy(&blk[SINK_USBPCM_HEADER], pcm, sizeof(pcm));
        size_t len = sizeof(blk);
        int    ok  = 1;
        if (n == 50u) {
            ok = put(s, log_line, sizeof(log_line) - 1u);
        } else if (n == 60u) {
            ok = put(s, log_line, 10u); /* a line cut by the block that follows */
        } else if (n == 80u) {
            blk[SINK_USBPCM_HEADER + 300u] ^= 0x01u;
        } else if (n == 120u) {
            len = 600u; /* the rest of it was lost */
        }
        if (n != 150u) {
            ok = ok && put(s, blk, len);
        }
        const int lost = n == 80u || n == 120u || n == 150u;
        ok = ok && put(a, lost ? silence : (const uint8_t *)pcm, sizeof(pcm));
        CHECK(ok, "write");
    }
    /* Another format: mono, 48 kHz, short blocks. */
    for (uint16_t n = 200u; n < 220u; n++) {
        for (uint32_t i = 0; i < 100u; i++) {
            pcm[i] = (int16_t)(n * 100u + i);
        }
        sink_usbpcm_header(blk, pcm, 100u, 1u, 48000u, n, 0u);
        memcpy(&blk[SINK_USBPCM_HEADER], pcm, 200u);
        CHECK(put(s, blk, SINK_USBPCM_HEADER + 200u) && put(b, pcm, 200u), "write");
    }
    CHECK(fclose(s) == 0 && fclose(a) == 0 && fclose(b) == 0, "close");
    return 0;
}
