/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* Refers to every public function that is there with the chosen features (see ../CMakeLists.txt). */
#include <stdio.h>

#include "sdkconfig.h"
#include "softbr_a2dp.h"
#include "softbr_a2dp_sink.h"
#include "softbr_voice.h"

typedef void (*fn_t)(void);
#define F(f) (fn_t)(f)

static const fn_t s_used[] = {
    F(softbr_a2dp_backend),
    F(softbr_a2dp_bonds),
    F(softbr_a2dp_forget),
    F(softbr_a2dp_forget_all),
#if CONFIG_SOFTBR_DIAG
    F(softbr_a2dp_diag_text),
#endif
#if CONFIG_SOFTBR_PAIRING_CONFIRM
    F(softbr_a2dp_set_pairing),
    F(softbr_a2dp_answer_pairing),
    F(softbr_a2dp_pairing_key),
#endif
#if CONFIG_SOFTBR_PAIRING_CONFIRM || CONFIG_SOFTBR_OOB
    F(softbr_a2dp_set_security),
#endif
#if CONFIG_SOFTBR_OOB
    F(softbr_a2dp_oob_create),
    F(softbr_a2dp_oob_accept),
#endif
#if APP_SOURCE && CONFIG_SOFTBR_A2DP_SOURCE
    F(softbr_a2dp_init),
    F(softbr_a2dp_set_event_cb),
    F(softbr_a2dp_connect),
    F(softbr_a2dp_connect_addr),
    F(softbr_a2dp_connect_last),
    F(softbr_a2dp_start),
    F(softbr_a2dp_stop),
    F(softbr_a2dp_disconnect),
    F(softbr_a2dp_write),
    F(softbr_a2dp_set_volume),
    F(softbr_a2dp_get_volume),
    F(softbr_a2dp_get_status),
    F(softbr_a2dp_sbc_encoder_new),
    F(softbr_a2dp_sbc_encoder_free),
    F(softbr_a2dp_sbc_encoder_frame_bytes),
    F(softbr_a2dp_sbc_encode),
    F(softbr_a2dp_lowpass_reset),
    F(softbr_a2dp_lowpass),
#if CONFIG_SOFTBR_SCAN
    F(softbr_a2dp_scan),
    F(softbr_a2dp_connect_nearest),
#endif
#if CONFIG_SOFTBR_INCOMING
    F(softbr_a2dp_set_scan),
#endif
#if CONFIG_SOFTBR_SNIFF
    F(softbr_a2dp_set_sniff),
    F(softbr_a2dp_sniff_interval),
#endif
#if CONFIG_SOFTBR_SBC_INPUT
    F(softbr_a2dp_write_sbc),
    F(softbr_a2dp_sbc_frame_info),
#endif
#if CONFIG_SOFTBR_AAC
    F(softbr_a2dp_use_aac),
    F(softbr_a2dp_use_sbc),
    F(softbr_a2dp_write_aac),
    F(softbr_a2dp_aac_flush),
    F(softbr_a2dp_aac_drain),
    F(softbr_a2dp_aac_info),
    F(softbr_a2dp_aac_link_load),
#endif
#if CONFIG_SOFTBR_32K
    F(softbr_a2dp_set_sample_rate),
#endif
#if CONFIG_SOFTBR_TRACK_INFO
    F(softbr_a2dp_set_track),
    F(softbr_a2dp_set_play_status),
    F(softbr_a2dp_set_player_mode),
    F(softbr_a2dp_set_battery),
#endif
#if CONFIG_SOFTBR_COVER_ART
    F(softbr_a2dp_set_cover),
#endif
#if CONFIG_SOFTBR_BROWSING
    F(softbr_a2dp_set_library),
    F(softbr_a2dp_library_changed),
    F(softbr_a2dp_playing_list_changed),
#endif
#endif
#if APP_SINK && CONFIG_SOFTBR_A2DP_SINK
    F(softbr_a2dp_sink_init),
    F(softbr_a2dp_sink_set_event_cb),
    F(softbr_a2dp_sink_set_pcm_cb),
    F(softbr_a2dp_sink_set_sbc_cb),
    F(softbr_a2dp_sink_connect_addr),
    F(softbr_a2dp_sink_connect_last),
    F(softbr_a2dp_sink_disconnect),
    F(softbr_a2dp_sink_set_volume),
    F(softbr_a2dp_sink_get_volume),
    F(softbr_a2dp_sink_set_output_delay),
    F(softbr_a2dp_sink_start),
    F(softbr_a2dp_sink_suspend),
    F(softbr_a2dp_sink_get_status),
#if CONFIG_SOFTBR_INCOMING
    F(softbr_a2dp_sink_set_scan),
#endif
#if CONFIG_SOFTBR_AVRCP
    F(softbr_a2dp_sink_key),
#endif
#if CONFIG_SOFTBR_TRACK_INFO
    F(softbr_a2dp_sink_get_track),
    F(softbr_a2dp_sink_set_player_mode),
    F(softbr_a2dp_sink_set_battery),
#endif
#if CONFIG_SOFTBR_COVER_ART
    F(softbr_a2dp_sink_set_cover_cb),
#endif
#if CONFIG_SOFTBR_BROWSING
    F(softbr_a2dp_sink_set_browse_cb),
    F(softbr_a2dp_sink_browse_open),
    F(softbr_a2dp_sink_browse_list),
    F(softbr_a2dp_sink_browse_enter),
    F(softbr_a2dp_sink_browse_leave),
    F(softbr_a2dp_sink_browse_play),
    F(softbr_a2dp_sink_browse_search),
    F(softbr_a2dp_sink_browse_add),
#if CONFIG_SOFTBR_COVER_ART
    F(softbr_a2dp_sink_browse_picture),
#endif
#endif
#endif
#if APP_VOICE && CONFIG_SOFTBR_VOICE
    F(softbr_voice_init),
    F(softbr_voice_set_event_cb),
    F(softbr_voice_set_mic_cb),
    F(softbr_voice_set_speaker_cb),
    F(softbr_voice_connect_addr),
    F(softbr_voice_connect_last),
    F(softbr_voice_disconnect),
    F(softbr_voice_audio),
    F(softbr_voice_answer),
    F(softbr_voice_hangup),
    F(softbr_voice_set_gains),
    F(softbr_voice_get_status),
#if CONFIG_SOFTBR_INCOMING
    F(softbr_voice_set_scan),
#endif
#if CONFIG_SOFTBR_VOICE_GATEWAY
    F(softbr_voice_ring),
    F(softbr_voice_dial),
#endif
#if CONFIG_SOFTBR_VOICE_HANDS_FREE
    F(softbr_voice_dial_number),
#endif
#if CONFIG_SOFTBR_VOICE_CALL_OPTIONS
    F(softbr_voice_calls),
    F(softbr_voice_tones),
    F(softbr_voice_assistant),
    F(softbr_voice_assistant_state),
    F(softbr_voice_assistant_text),
    F(softbr_voice_set_battery),
    F(softbr_voice_set_safety),
    F(softbr_voice_set_indicator),
#endif
#if CONFIG_SOFTBR_DIAG
    F(softbr_voice_set_test),
#endif
#endif
};

void app_main(void)
{
    for (size_t i = 0; i < sizeof(s_used) / sizeof(s_used[0]); i++) {
        printf("%p\n", (const void *)s_used[i]);
    }
}
