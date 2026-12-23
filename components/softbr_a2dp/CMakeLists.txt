# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# softbr_a2dp: Classic A2DP source and sink on BLE-only ESP32s. Common part (engine + host + public API) and one
# radio port per chip: port/<port>/port.cmake appends PORT_SRCS, PORT_INC, PORT_REQ, PORT_DEFS and may define
# softbr_port_link().
set(T "${CMAKE_CURRENT_LIST_DIR}/third_party/softbr")
set(BR "${T}/br_ll")
set(BTC "${T}/p4_bt_classic")
set(OI "${CMAKE_CURRENT_LIST_DIR}/third_party/oi_sbc")

# The C6 hook and the C3/S3 ROM and Exchange Memory offsets are checked against ESP-IDF v5.5.5 only.
if(NOT "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}" STREQUAL "5.5.5")
    message(WARNING "softbr_a2dp is tested with ESP-IDF v5.5.5 only; this is "
        "v${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}")
endif()

set(PORT_SRCS "")
set(PORT_DEFS "")
set(PORT_INC "")
set(PORT_REQ "")
if(IDF_TARGET STREQUAL "esp32c6")
    include("${CMAKE_CURRENT_LIST_DIR}/port/esp32c6/port.cmake")
elseif(IDF_TARGET STREQUAL "esp32c3" OR IDF_TARGET STREQUAL "esp32s3")
    include("${CMAKE_CURRENT_LIST_DIR}/port/rwbt/port.cmake")
else()
    message(FATAL_ERROR "softbr_a2dp: no radio port for ${IDF_TARGET} (esp32c6, esp32c3, esp32s3)")
endif()

# The vendored SBC decoder, listed (a glob with CONFIGURE_DEPENDS is refused in ESP-IDF's requirements pass)
set(OI_SRCS
    "${OI}/srce/alloc.c"
    "${OI}/srce/bitalloc-sbc.c"
    "${OI}/srce/bitalloc.c"
    "${OI}/srce/bitstream-decode.c"
    "${OI}/srce/decoder-private.c"
    "${OI}/srce/decoder-sbc.c"
    "${OI}/srce/dequant.c"
    "${OI}/srce/framing.c"
    "${OI}/srce/synthesis-8-generated.c"
    "${OI}/srce/synthesis-dct8.c"
    "${OI}/srce/synthesis-sbc.c")

# The A2DP sink (CONFIG_SOFTBR_A2DP_SINK): its runtime, jitter buffer, PCM over USB, decoder and media path. Without
# it the host and the protocol layer are a source only (BTC_SINK=0 below). Its drivers stay in PRIV_REQUIRES:
# ESP-IDF works out the requirements before the options are known.
set(SINK_SRCS "")
if(CONFIG_SOFTBR_A2DP_SINK)
    set(SINK_SRCS "src/softbr_a2dp_sink.c" "src/sink_jbuf.c" "src/sink_media.c"
        "src/sink_usbpcm.c" "src/sbc_dec.c"
        "${BTC}/src/btc_media_rx.cpp" ${OI_SRCS})
endif()

# Voice (CONFIG_SOFTBR_VOICE): HFP and HSP over RFCOMM, the SCO/eSCO audio path and its codecs (softbr_voice.h). It
# shares the SBC decoder and the PCM over USB with the sink.
set(VOICE_SRCS "")
if(CONFIG_SOFTBR_VOICE)
    set(VOICE_SRCS "src/softbr_voice.c" "src/voice_link.c" "src/hfp.c" "src/rfcomm.c" "src/voice_audio.c"
        "src/voice_codec.c")
    if(NOT CONFIG_SOFTBR_A2DP_SINK)
        list(APPEND VOICE_SRCS "src/sink_usbpcm.c" "src/sbc_dec.c" ${OI_SRCS})
    endif()
endif()

idf_component_register(
    SRCS
        "src/softbr_a2dp.c" "src/sbr_store.c" "src/kv_cache.c"
        "${BR}/br_proto.c" "${BR}/br_hop.c" "${BR}/br_air.c" "${BR}/br_fast.c" "${BR}/br_crypto.c" "${BR}/br_engine.c" "${BR}/br_slave.c" "${BR}/br_sco.c"
        "${BTC}/src/sbc_enc.c" "${BTC}/src/btc_lmp.cpp" "${BTC}/src/btc_l2cap_avdtp.cpp" "${BTC}/src/btc_host.cpp"
        "${BTC}/src/btc_avrcp.cpp" ${SINK_SRCS} ${VOICE_SRCS} ${PORT_SRCS}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src" "port/common" "${BR}" "${BTC}/include" "${BTC}/src" "${OI}/shim" "${OI}/include"
        ${PORT_INC}
    REQUIRES esp_common
    PRIV_REQUIRES bt nvs_flash esp_timer esp_hw_support esp_system esp_app_format log freertos pthread heap mbedtls
        esp_driver_i2s esp_driver_gpio esp_driver_usb_serial_jtag ${PORT_REQ}
)

# BTC_SINGLE_CHIP: host runtime and task stacks in internal RAM, no core pinning. SBC_ENC_FIXED: integer SBC
# encoder (the C3 and C6 have no FPU); must reach every source that includes sbc_enc.h.
target_compile_definitions(${COMPONENT_LIB} PRIVATE BTC_SINGLE_CHIP=1 BTC_EVT_STACK=12288 BTC_SBC_STACK=12288
    SBC_ENC_FIXED=1)
# idf.py ... -DSOFTBR_TEST_LAP=0x123456: the board's LAP replaced, to test with an address that is not one of ours
if(SOFTBR_TEST_LAP)
    list(APPEND PORT_DEFS "BR_TEST_LAP=${SOFTBR_TEST_LAP}")
endif()
# idf.py ... -DSOFTBR_ROLE_SWITCH=0: role switch off where the port has it on (LMP_switch_req refused with 0x21);
# -DSOFTBR_ROLE_SWITCH_ASK=0|1|2: never ask as the peripheral, ask when the radio receives better as the central (the
# default), always ask (docs/peripheral-role.md "Role switch")
if(DEFINED SOFTBR_ROLE_SWITCH)
    list(FILTER PORT_DEFS EXCLUDE REGEX "^BTC_ROLE_SWITCH=")
    list(APPEND PORT_DEFS "BTC_ROLE_SWITCH=${SOFTBR_ROLE_SWITCH}")
endif()
if(DEFINED SOFTBR_ROLE_SWITCH_ASK)
    list(APPEND PORT_DEFS "BTC_ROLE_SWITCH_ASK=${SOFTBR_ROLE_SWITCH_ASK}")
endif()
if(PORT_DEFS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ${PORT_DEFS})
endif()
if(CONFIG_SOFTBR_A2DP_SINK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BTC_SINK=1)
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BTC_SINK=0)
endif()

# The decoder's filters overflow on frames of noise and expect to wrap.
set_source_files_properties(${OI_SRCS} PROPERTIES COMPILE_OPTIONS "-fwrapv")

if(COMMAND softbr_port_link)
    softbr_port_link()
endif()
