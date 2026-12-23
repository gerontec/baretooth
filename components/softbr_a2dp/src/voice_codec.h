/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Software CVSD codec and mSBC transparent framing helper for Bluetooth
 * Classic voice (HFP/HSP). Plain C11, no heap, no mutable globals.
 *
 * CVSD loop
 * ---------
 * The encoder produces 8 CVSD bits per 8 kHz PCM sample (64 kbit/s) and
 * the decoder turns each byte back into one 8 kHz sample. For every 64 kHz
 * tick k, x(k) is the interpolated encoder input. The decoder receives the
 * bit instead of comparing x(k) with the prediction. The loop is:
 *
 *   b(k) = +1 if x(k) >= xhat(k-1), else -1 (sent as bit 1 or bit 0)
 *   alpha(k) = 1 when the last J bits are all equal (run detector length K)
 *   delta(k) = min(delta(k-1) + delta_min, delta_max) if alpha(k)
 *              else max(beta * delta(k-1), delta_min)
 *   yhat(k) = xhat(k-1) + b(k) * delta(k)
 *   y(k) = clamp(yhat(k), y_min, y_max)
 *   xhat(k) = h * y(k)
 *
 * Decoder output before decimation is y(k). Inside the loop x(k), y(k) and
 * delta(k) use the same Q16 scale. The loop runs on the PCM's own scale
 * (unity gain through the filters), as in a Bluetooth controller, so a
 * peer's CVSD decoder plays what we send at the level it was sent and its
 * microphone arrives at its own level. The constants are h = 31/32,
 * beta = 1023/1024, J = 4, K = 4, delta_min = 10, delta_max = 1280,
 * y_min = -32767 and y_max = 32767. They are named macros below. With the
 * default J = K = 4 the syllabic condition is simply the last four bits
 * being equal.
 *
 * Fixed point
 * -----------
 * Loop states (xhat, delta, y and the interpolated encoder input) are Q16
 * signed integers: physical value = integer / 65536 in PCM units. delta
 * starts at
 * delta_min. Multiplications by h and beta use 64-bit integer arithmetic
 * and round to nearest before dividing by the exact integer ratio. Any
 * intermediate sum that could leave int32 range uses int64_t, and every
 * clamp is explicit. There is no floating point in the per-sample path.
 *
 * Bit order
 * ---------
 * CVSD_BIT_ORDER_LSB_FIRST is the single packing-order switch. The default
 * is 1: bit stream bit n (n = 0 first in time) goes to byte n / 8 at bit
 * position n % 8, least significant bit first. Setting it to 0 places bit
 * n at bit position 7 - (n % 8), most significant bit first. The public
 * encode and decode functions use this macro; the *_order variants exist
 * so both orders can be tested in one build.
 *
 * Filters
 * -------
 * Encoder interpolation zero-stuffs the 8 kHz PCM by 8 and runs a 289-tap
 * symmetric linear-phase low-pass FIR at 64 kHz. Decoder decimation runs a
 * 289-tap FIR at 64 kHz and keeps every eighth output, at phase 0 (the
 * first bit of each byte). Both tables were generated offline from a
 * double-precision Kaiser-windowed sinc design with fs = 64000 Hz,
 * cutoff = 3700 Hz and Kaiser beta = 4.0. The interpolator table is
 * normalized to DC gain 2 (1/4 per phase after the 8x zero-stuffing) and
 * the decimator table to DC gain 4, then rounded to nearest Q15 int16_t
 * coefficients; the code scales by 8 after the interpolator (Q15 to Q16
 * and the missing 4) and divides by 4 more after the decimator, so both
 * run at unity gain. Loud high tones overload the slope (delta_max is 1280
 * per 64 kHz bit, about 82 million units a second), as CVSD does in any
 * controller. With the quantized coefficients the passband loss is under
 * 0.04 dB to 3.4 kHz and the stopband from 4 kHz to Nyquist is rejected by
 * more than 45 dB. Each filter has group delay (289 - 1) / 2 = 144 samples
 * at 64 kHz (2.25 ms). Encoder plus decoder nominal group delay is
 * therefore 288 samples at 64 kHz, or 36 samples at 8 kHz (4.5 ms). The
 * encoder uses the same 289-tap response in polyphase form: only nonzero
 * polyphase taps are summed. The decoder evaluates its FIR once per output
 * sample.
 *
 * mSBC framing
 * ------------
 * An mSBC frame is 57 bytes. msbc_wrap adds the 2-byte H2 header (0x01
 * followed by 0x08, 0x38, 0xC8 or 0xF8 for sequence 0, 1, 2 or 3) and one
 * trailing pad byte 0x00 to make a 60-byte transparent air frame. The
 * reassembler buffers at most two 60-byte frames of input, scans for
 * 0x01 + valid H2 + 0xAD, discards garbage, reports sequence gaps as lost
 * placeholder frames (57 zero bytes), and returns each frame with its
 * sequence number and lost flag. A NULL data pointer with a nonzero length
 * reports a lost packet at that stream position.
 */

#ifndef VOICE_CODEC_H
#define VOICE_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* CVSD loop constants, easy to change. */
#define CVSD_J 4
#define CVSD_K 4
#define CVSD_H_NUM 31
#define CVSD_H_DEN 32
#define CVSD_BETA_NUM 1023
#define CVSD_BETA_DEN 1024
#define CVSD_DELTA_MIN 10
#define CVSD_DELTA_MAX 1280
#define CVSD_Y_MIN (-32767)
#define CVSD_Y_MAX 32767

/* Internal fixed-point format and derived limits. */
#define CVSD_FRAC_BITS 16
#define CVSD_Q_ONE ((int32_t)1 << CVSD_FRAC_BITS)
#define CVSD_DELTA_MIN_Q (CVSD_DELTA_MIN * CVSD_Q_ONE)
#define CVSD_DELTA_MAX_Q (CVSD_DELTA_MAX * CVSD_Q_ONE)
#define CVSD_Y_MIN_Q (CVSD_Y_MIN * CVSD_Q_ONE)
#define CVSD_Y_MAX_Q (CVSD_Y_MAX * CVSD_Q_ONE)

/* Filter sizing. */
#define CVSD_FILTER_TAPS 289
#define CVSD_INTERP_HIST ((CVSD_FILTER_TAPS + 7) / 8)

/* Default packing: 1 is LSB first (Bluetooth air order), 0 is MSB first. */
#ifndef CVSD_BIT_ORDER_LSB_FIRST
#define CVSD_BIT_ORDER_LSB_FIRST 1
#endif

/* mSBC sizes. */
#define MSBC_FRAME_BYTES 57
#define MSBC_AIR_BYTES 60

/* Shared CVSD loop state, all scaled integers except the bit history. */
typedef struct {
    int32_t xhat_q16;   /* previous prediction xhat(k-1), Q16 */
    int32_t delta_q16;  /* current step size delta(k), Q16 */
    uint16_t bit_hist;  /* the last bits, newest in bit 0 */
    uint8_t bit_count;  /* bits seen so far, saturates at max(CVSD_J, CVSD_K) */
} cvsd_loop_t;

/* Encoder: 8 kHz interpolator history and CVSD loop state. */
typedef struct {
    cvsd_loop_t loop;
    int16_t interp_hist[CVSD_INTERP_HIST]; /* newest sample at index 0 */
} cvsd_enc_t;

/* Decoder: CVSD loop state and 64 kHz decimator history. */
typedef struct {
    cvsd_loop_t loop;
    int16_t decim_hist[2 * CVSD_FILTER_TAPS]; /* y(k) / 8, circular, each twice (at i and i + 289) */
    size_t decim_pos;                         /* index of the newest entry's first copy */
} cvsd_dec_t;

void cvsd_enc_init(cvsd_enc_t *e);
void cvsd_dec_init(cvsd_dec_t *d);

/* n PCM samples at 8 kHz in, n bytes (8 CVSD bits each) out. */
void cvsd_encode(cvsd_enc_t *e, const int16_t *pcm, size_t n, uint8_t *bits);

/* n bytes (8 CVSD bits each) in, n PCM samples at 8 kHz out. */
void cvsd_decode(cvsd_dec_t *d, const uint8_t *bits, size_t n, int16_t *pcm);

/* Same codec with an explicit bit order, used to test both byte orders. */
void cvsd_encode_order(cvsd_enc_t *e, const int16_t *pcm, size_t n, uint8_t *bits, bool lsb_first);
void cvsd_decode_order(cvsd_dec_t *d, const uint8_t *bits, size_t n, int16_t *pcm, bool lsb_first);

/* Wrap one 57-byte frame into out[60] with sequence number seq & 3. */
void msbc_wrap(const uint8_t frame[MSBC_FRAME_BYTES], unsigned seq, uint8_t out[MSBC_AIR_BYTES]);

/* Reassembler: input buffer of at most two air frames, stream and sequence state. */
typedef struct {
    uint8_t buf[2 * MSBC_AIR_BYTES]; /* unconsumed stream bytes, up to two frames */
    size_t len;                      /* valid bytes in buf */
    bool have_last;                  /* expected sequence is known (true after init) */
    uint8_t last_seq;                /* last reported sequence number, 0..3; init 3 */
} msbc_rx_t;

void msbc_rx_init(msbc_rx_t *r);

/* Returns the number of frames written to frames[][57] (at most max), with seq[] and lost[] per frame.
 * max should cover all frames generated by the call: up to 4 for a sequence gap, and a few more for a long
 * chunk containing several frames. Placeholder lost frames have zeroed payload bytes. */
size_t msbc_rx_push(msbc_rx_t *r, const uint8_t *data, size_t len, uint8_t frames[][MSBC_FRAME_BYTES],
                    uint8_t *seq, bool *lost, size_t max);

#endif /* VOICE_CODEC_H */
