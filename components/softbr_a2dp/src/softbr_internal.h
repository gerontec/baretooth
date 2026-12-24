/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Shared by the source (softbr_a2dp.c), the sink (softbr_a2dp_sink.c) and voice (softbr_voice.c): the library is one
 * of them for a boot, or a source or a sink with voice next to it.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SOFTBR_ROLE_NONE = 0,
    SOFTBR_ROLE_SOURCE,
    SOFTBR_ROLE_SINK,
    SOFTBR_ROLE_VOICE, /* softbr_voice.c, alone */
} softbr_role_t;

/* Defined in softbr_a2dp.c. The role is taken by the first init that reaches the host, also when it then fails:
 * the host's role cannot change afterwards. */
extern softbr_role_t softbr_role;
/* softbr_a2dp_sink_init or softbr_voice_init finished: the bonds and the diagnostics of softbr_a2dp.h work in those
 * roles too. */
extern bool softbr_role_up;
/* An init has finished, whichever */
bool softbr_host_up(void);

/* Voice next to a source or a sink (softbr_voice.c): the class of device for both; 0: no voice */
uint32_t softbr_voice_class(void);
/* The sink's output during a call (softbr_a2dp_sink.c): it plays no music while the audio of a call is up.
 * shares_i2s: whether these pins, or none given (below 0), are the sink's I2S output. call: the audio starts, at this
 * rate, or has ended (0); true: the I2S output runs for softbr_sink_call_write (mono). */
bool softbr_sink_shares_i2s(int bclk, int ws, int dout);
bool softbr_sink_call(uint32_t rate, bool i2s);
void softbr_sink_call_write(const int16_t *pcm, size_t samples);

/* What both roles start first, each step once per boot: NVS (for bonds, or for the PHY's calibration data), the radio
 * port and the bond store. *bonds: whether bonds can be kept (false: NVS not usable, or store_bonds false). */
esp_err_t softbr_lower_start(bool store_bonds, bool *bonds);

#ifdef __cplusplus
}
#endif
