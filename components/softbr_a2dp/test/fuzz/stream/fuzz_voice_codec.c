/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * libFuzzer target for src/voice_codec.c (CVSD codec and mSBC H2 transparent framing reassembler).
 *
 * Caller contract (from voice_audio.c, softbr_voice.c and br_sco.c):
 * - Single-threaded: cvsd_enc_init, cvsd_dec_init, msbc_rx_init initialise caller-owned structs.
 * - The engine delivers SCO/eSCO packets of 1..30 bytes (BR_SCO_PKT_BYTES) with Packet_Status_Flag
 *   0 (good), 1 (EV3 CRC failed), or 2 (nothing received). Larger chunks (up to 128 bytes) are also
 *   exercised as voice_codec.h supports arbitrary chunk boundaries.
 * - cvsd_decode / cvsd_decode_order: bits points to n bytes, pcm has room for n int16_t samples.
 * - cvsd_encode / cvsd_encode_order: pcm points to n int16_t samples, bits has room for n bytes.
 * - msbc_rx_push: data points to len bytes (or NULL for a lost packet of len bytes); frames, seq and
 *   lost have room for max entries.
 * - Each input buffer and output buffer is heap-allocated to its exact size so ASan detects any
 *   one-byte over-read or over-write.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "voice_codec.h"

#define MAX_STEPS     256u
#define MAX_CVSD_LEN  64u
#define MAX_MSBC_LEN  128u
#define MAX_OUT_FRAME 8u

typedef struct {
    const uint8_t *p;
    size_t         n;
    size_t         off;
} reader_t;

static bool rd_u8(reader_t *r, uint8_t *out)
{
    if (r->off >= r->n) {
        return false;
    }
    *out = r->p[r->off++];
    return true;
}

static bool rd_bytes(reader_t *r, uint8_t *dst, size_t len)
{
    if (r->off + len > r->n) {
        return false;
    }
    if (len > 0u) {
        memcpy(dst, &r->p[r->off], len);
        r->off += len;
    }
    return true;
}

static void push_msbc_exact(msbc_rx_t *rx, const uint8_t *data, size_t len, size_t max_frames)
{
    uint8_t *in_heap = NULL;
    if (data != NULL) {
        in_heap = (uint8_t *)malloc(len > 0u ? len : 1u);
        if (!in_heap) {
            return;
        }
        if (len > 0u) {
            memcpy(in_heap, data, len);
        }
    }
    const size_t alloc_max = max_frames > 0u ? max_frames : 1u;
    uint8_t (*frames)[MSBC_FRAME_BYTES] = (uint8_t (*)[MSBC_FRAME_BYTES])malloc(alloc_max * MSBC_FRAME_BYTES);
    uint8_t *seq = (uint8_t *)malloc(alloc_max);
    bool *lost = (bool *)malloc(alloc_max * sizeof(bool));
    if (!frames || !seq || !lost) {
        free(in_heap);
        free(frames);
        free(seq);
        free(lost);
        return;
    }
    const size_t got = msbc_rx_push(rx, in_heap, len, frames, seq, lost, max_frames);
    if (got > max_frames) {
        __builtin_trap();
    }
    for (size_t i = 0u; i < got; i++) {
        if (seq[i] > 3u) {
            __builtin_trap();
        }
        volatile uint8_t touch = frames[i][0] ^ frames[i][MSBC_FRAME_BYTES - 1u];
        (void)touch;
    }
    free(in_heap);
    free(frames);
    free(seq);
    free(lost);
}

static void decode_cvsd_exact(cvsd_dec_t *dec, const uint8_t *bits, size_t n, bool lsb_first)
{
    uint8_t *in_heap = (uint8_t *)malloc(n > 0u ? n : 1u);
    int16_t *pcm = (int16_t *)malloc((n > 0u ? n : 1u) * sizeof(int16_t));
    if (!in_heap || !pcm) {
        free(in_heap);
        free(pcm);
        return;
    }
    if (n > 0u) {
        memcpy(in_heap, bits, n);
    }
    cvsd_decode_order(dec, in_heap, n, pcm, lsb_first);
    if (dec->loop.delta_q16 < CVSD_DELTA_MIN_Q || dec->loop.delta_q16 > CVSD_DELTA_MAX_Q) {
        __builtin_trap();
    }
    if (n > 0u) {
        volatile int16_t touch = (int16_t)(pcm[0] ^ pcm[n - 1u]);
        (void)touch;
    }
    free(in_heap);
    free(pcm);
}

static void setup_state(cvsd_enc_t *enc, cvsd_dec_t *dec, msbc_rx_t *rx, uint8_t mode)
{
    cvsd_enc_init(enc);
    cvsd_dec_init(dec);
    msbc_rx_init(rx);

    const uint8_t st = (uint8_t)((mode >> 2) & 3u);
    if (st == 0u) {
        return; /* fresh */
    }
    /* Prime CVSD with 30 bytes of idle alternating bits. */
    uint8_t idle[30];
    memset(idle, 0x55u, sizeof(idle));
    decode_cvsd_exact(dec, idle, sizeof(idle), (mode & 2u) == 0u);

    /* Prime mSBC with two valid frames (seq 0, seq 1). */
    uint8_t frame[MSBC_FRAME_BYTES];
    uint8_t air[MSBC_AIR_BYTES];
    memset(frame, 0x20u, sizeof(frame));
    frame[0] = 0xADu;
    for (unsigned s = 0u; s < 2u; s++) {
        msbc_wrap(frame, s, air);
        push_msbc_exact(rx, air, 30u, 4u);
        push_msbc_exact(rx, &air[30], 30u, 4u);
    }
    if (st == 2u) {
        /* Leave first half of seq 2 buffered in rx. */
        msbc_wrap(frame, 2u, air);
        push_msbc_exact(rx, air, 30u, 4u);
    } else if (st == 3u) {
        /* Follow with a lost packet. */
        push_msbc_exact(rx, NULL, 30u, 4u);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!data || size < 1u) {
        return 0;
    }
    reader_t rd = { data, size, 0u };
    uint8_t mode = 0u;
    (void)rd_u8(&rd, &mode);

    cvsd_enc_t enc;
    cvsd_dec_t dec;
    msbc_rx_t rx;
    bool lsb_first = (mode & 2u) == 0u;
    setup_state(&enc, &dec, &rx, mode);

    for (unsigned step = 0u; step < MAX_STEPS && rd.off < rd.n; step++) {
        uint8_t op = 0u;
        if (!rd_u8(&rd, &op)) {
            break;
        }
        switch (op % 5u) {
        case 0u: {
            /* CVSD receive packet: status 0 (good), 1 (bad CRC), 2 (lost), length 0..64 (covers 1..30). */
            uint8_t status = 0u, len = 0u;
            if (!rd_u8(&rd, &status) || !rd_u8(&rd, &len)) {
                return 0;
            }
            status %= 3u;
            len %= (MAX_CVSD_LEN + 1u);
            uint8_t buf[MAX_CVSD_LEN];
            if (status == 2u) {
                memset(buf, 0x55u, len);
            } else {
                if (rd.off + len > rd.n) {
                    len = (uint8_t)(rd.n - rd.off);
                }
                if (!rd_bytes(&rd, buf, len)) {
                    return 0;
                }
            }
            decode_cvsd_exact(&dec, buf, len, lsb_first);
            break;
        }
        case 1u: {
            /* mSBC receive packet: status 0 (bytes), 1 or 2 (lost packet -> NULL data with len). */
            uint8_t status = 0u, len = 0u, maxf = 0u;
            if (!rd_u8(&rd, &status) || !rd_u8(&rd, &len) || !rd_u8(&rd, &maxf)) {
                return 0;
            }
            status %= 3u;
            len %= (MAX_MSBC_LEN + 1u);
            const size_t max_frames = (size_t)(maxf % (MAX_OUT_FRAME + 1u));
            if (status != 0u) {
                push_msbc_exact(&rx, NULL, len, max_frames);
            } else {
                if (rd.off + len > rd.n) {
                    len = (uint8_t)(rd.n - rd.off);
                }
                uint8_t buf[MAX_MSBC_LEN];
                if (!rd_bytes(&rd, buf, len)) {
                    return 0;
                }
                push_msbc_exact(&rx, buf, len, max_frames);
            }
            break;
        }
        case 2u: {
            /* Framed mSBC packet via msbc_wrap, split at arbitrary offset with optional second-half loss. */
            uint8_t seq = 0u, split = 0u, flags = 0u, maxf = 0u;
            if (!rd_u8(&rd, &seq) || !rd_u8(&rd, &split) || !rd_u8(&rd, &flags) || !rd_u8(&rd, &maxf)) {
                return 0;
            }
            uint8_t frame[MSBC_FRAME_BYTES];
            memset(frame, 0, sizeof(frame));
            const size_t take = (rd.n - rd.off < MSBC_FRAME_BYTES) ? (rd.n - rd.off) : MSBC_FRAME_BYTES;
            if (!rd_bytes(&rd, frame, take)) {
                return 0;
            }
            if ((flags & 1u) == 0u) {
                frame[0] = 0xADu; /* valid mSBC syncword */
            }
            uint8_t air[MSBC_AIR_BYTES];
            msbc_wrap(frame, seq, air);
            if ((flags & 2u) != 0u) {
                air[MSBC_AIR_BYTES - 1u] = 0xFFu; /* damaged pad byte */
            }
            const size_t cut = (size_t)(split % (MSBC_AIR_BYTES + 1u));
            const size_t max_frames = (size_t)(maxf % (MAX_OUT_FRAME + 1u));
            if ((flags & 4u) != 0u) {
                push_msbc_exact(&rx, NULL, cut, max_frames);
            } else {
                push_msbc_exact(&rx, air, cut, max_frames);
            }
            if ((flags & 8u) != 0u) {
                push_msbc_exact(&rx, NULL, MSBC_AIR_BYTES - cut, max_frames);
            } else {
                push_msbc_exact(&rx, &air[cut], MSBC_AIR_BYTES - cut, max_frames);
            }
            break;
        }
        case 3u: {
            /* CVSD encode + decode round-trip on fuzzed PCM samples. */
            uint8_t len = 0u;
            if (!rd_u8(&rd, &len)) {
                return 0;
            }
            len %= (MAX_CVSD_LEN + 1u);
            if (rd.off + (size_t)len * 2u > rd.n) {
                len = (uint8_t)((rd.n - rd.off) / 2u);
            }
            uint8_t raw[MAX_CVSD_LEN * 2u];
            if (!rd_bytes(&rd, raw, (size_t)len * 2u)) {
                return 0;
            }
            int16_t *pcm = (int16_t *)malloc((len > 0u ? (size_t)len : 1u) * sizeof(int16_t));
            uint8_t *bits = (uint8_t *)malloc(len > 0u ? (size_t)len : 1u);
            if (pcm && bits) {
                for (size_t i = 0u; i < len; i++) {
                    pcm[i] = (int16_t)((uint16_t)raw[i * 2u] | ((uint16_t)raw[i * 2u + 1u] << 8));
                }
                cvsd_encode_order(&enc, pcm, len, bits, lsb_first);
                if (enc.loop.delta_q16 < CVSD_DELTA_MIN_Q || enc.loop.delta_q16 > CVSD_DELTA_MAX_Q) {
                    __builtin_trap();
                }
                decode_cvsd_exact(&dec, bits, len, lsb_first);
            }
            free(pcm);
            free(bits);
            break;
        }
        case 4u: {
            /* Mid-stream reset or bit-order toggle. */
            uint8_t which = 0u;
            if (!rd_u8(&rd, &which)) {
                return 0;
            }
            if ((which & 1u) != 0u) {
                cvsd_enc_init(&enc);
                cvsd_dec_init(&dec);
            }
            if ((which & 2u) != 0u) {
                msbc_rx_init(&rx);
            }
            if ((which & 4u) != 0u) {
                lsb_first = !lsb_first;
            }
            break;
        }
        default:
            break;
        }
    }
    return 0;
}
