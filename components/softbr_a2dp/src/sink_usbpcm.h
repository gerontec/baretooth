/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * The sink's PCM over a serial port (the board's USB port), for boards without an audio output. tools/sink_capture.py
 * writes it to a WAV file.
 *
 * The stream is a sequence of blocks, each a 16-byte header and its PCM, with other bytes between them allowed (the
 * board's log uses the same port). Little-endian:
 *
 *   0  4  "SBRP"
 *   4  2  frames in the block, 1..SINK_USBPCM_FRAMES_MAX
 *   6  1  channels: 2 (interleaved, left first) or 1
 *   7  1  flags: bit 0 a gap: the stream starts with this block, or the jitter buffer ran dry in it
 *   8  4  sample rate in Hz
 *  12  2  block number: one more than the block before (wraps); a jump means that blocks were lost on the way
 *  14  2  CRC-16/CCITT-FALSE (polynomial 0x1021, start 0xFFFF) of bytes 0..13 and the PCM
 *  16  .. frames x channels 16-bit samples
 *
 * A reader looks for the magic, checks the header and the CRC, and on a mismatch goes on one byte later: so it finds
 * the next whole block after log text, a lost piece or a damaged block.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SINK_USBPCM_HEADER     16u
#define SINK_USBPCM_FRAMES_MAX 512u
#define SINK_USBPCM_FLAG_GAP   0x01u

/* Fills the header for `frames` frames of `channels` channels at `pcm` (which the sender puts right after it). */
void sink_usbpcm_header(uint8_t hdr[SINK_USBPCM_HEADER], const int16_t *pcm, uint16_t frames, uint8_t channels,
                        uint32_t rate, uint16_t number, uint8_t flags);

/* CRC-16/CCITT-FALSE over more bytes: start with 0xFFFF. */
uint16_t sink_usbpcm_crc16(uint16_t crc, const void *data, size_t len);

#ifdef __cplusplus
}
#endif
