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
set(PORT_LDF "")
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

# The roles (menuconfig "BareTooth" > "Features"). The sink: its runtime, jitter buffer and media path. Voice: HFP
# and HSP over RFCOMM, the SCO/eSCO audio path and its codecs. Both use the SBC decoder and the PCM over USB. The
# features within a role are compiled out with the definitions below. The drivers stay in PRIV_REQUIRES in any case:
# ESP-IDF works out the requirements before the options are known.
set(ROLE_SRCS "")
if(CONFIG_SOFTBR_A2DP_SINK)
    list(APPEND ROLE_SRCS "src/softbr_a2dp_sink.c" "src/sink_jbuf.c" "src/sink_media.c" "${BTC}/src/btc_media_rx.cpp")
endif()
if(CONFIG_SOFTBR_VOICE)
    list(APPEND ROLE_SRCS "src/softbr_voice.c" "src/voice_link.c" "src/hfp.c" "src/rfcomm.c" "src/voice_audio.c"
        "src/voice_codec.c")
endif()
if(CONFIG_SOFTBR_A2DP_SINK OR CONFIG_SOFTBR_VOICE)
    list(APPEND ROLE_SRCS "src/sink_usbpcm.c" "src/sbc_dec.c" ${OI_SRCS})
endif()

if(CONFIG_SOFTBR_PROFILER)
    list(APPEND ROLE_SRCS "src/softbr_prof.c")
endif()

idf_component_register(
    SRCS
        "src/softbr_a2dp.c" "src/sbr_store.c" "src/kv_cache.c"
        "${BR}/br_proto.c" "${BR}/br_hop.c" "${BR}/br_air.c" "${BR}/br_fast.c" "${BR}/br_crypto.c" "${BR}/br_aes.c" "${BR}/br_engine.c" "${BR}/br_slave.c" "${BR}/br_sco.c"
        "${BTC}/src/sbc_enc.c" "${BTC}/src/btc_lmp.cpp" "${BTC}/src/btc_l2cap_avdtp.cpp" "${BTC}/src/btc_host.cpp"
        "${BTC}/src/btc_avrcp.cpp" "${BTC}/src/btc_browse.cpp" "${BTC}/src/btc_cover.cpp" "${BTC}/src/btc_ertm.cpp"
        "${BTC}/src/btc_player.cpp" "${BTC}/src/btc_p256.cpp" "${BTC}/src/btc_oob.cpp"
        "${BTC}/src/btc_aac.cpp" ${ROLE_SRCS} ${PORT_SRCS}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src" "port/common" "${BR}" "${BTC}/include" "${BTC}/src" "${OI}/shim" "${OI}/include"
        ${PORT_INC}
    REQUIRES esp_common
    PRIV_REQUIRES bt nvs_flash esp_timer esp_hw_support esp_system esp_app_format log freertos pthread heap mbedtls
        esp_driver_i2s esp_driver_gpio esp_driver_usb_serial_jtag ${PORT_REQ}
    LDFRAGMENTS ${PORT_LDF}
)

# BTC_SINGLE_CHIP: host runtime and task stacks in internal RAM, no core pinning. SBC_ENC_FIXED: integer SBC
# encoder (the C3 and C6 have no FPU); must reach every source that includes sbc_enc.h.
target_compile_definitions(${COMPONENT_LIB} PRIVATE BTC_SINGLE_CHIP=1 SBC_ENC_FIXED=1)
# idf.py ... -DSOFTBR_TEST_LAP=0x123456: the board's LAP replaced, to test with an address that is not one of ours
if(SOFTBR_TEST_LAP)
    list(APPEND PORT_DEFS "BR_TEST_LAP=${SOFTBR_TEST_LAP}")
endif()
# What is built in (softbr_features.h): each option of the menu as 0 or 1
function(softbr_features)
    foreach(f IN LISTS ARGN)
        string(REPLACE "=" ";" f "${f}")
        list(GET f 0 with)
        list(GET f 1 option)
        if(CONFIG_${option})
            target_compile_definitions(${COMPONENT_LIB} PRIVATE ${with}=1)
        else()
            target_compile_definitions(${COMPONENT_LIB} PRIVATE ${with}=0)
        endif()
    endforeach()
endfunction()
softbr_features(
    SOFTBR_WITH_SOURCE=SOFTBR_A2DP_SOURCE SOFTBR_WITH_SINK=SOFTBR_A2DP_SINK SOFTBR_WITH_VOICE=SOFTBR_VOICE
    SOFTBR_WITH_HANDS_FREE=SOFTBR_VOICE_HANDS_FREE SOFTBR_WITH_GATEWAY=SOFTBR_VOICE_GATEWAY
    SOFTBR_WITH_MSBC=SOFTBR_VOICE_MSBC SOFTBR_WITH_CALL_OPTIONS=SOFTBR_VOICE_CALL_OPTIONS
    SOFTBR_WITH_INCOMING=SOFTBR_INCOMING SOFTBR_WITH_SCAN=SOFTBR_SCAN
    SOFTBR_WITH_EIR=SOFTBR_EIR SOFTBR_WITH_PAIRING_CONFIRM=SOFTBR_PAIRING_CONFIRM SOFTBR_WITH_SNIFF=SOFTBR_SNIFF
    SOFTBR_WITH_SECURE_CONNECTIONS=SOFTBR_SECURE_CONNECTIONS SOFTBR_WITH_OOB=SOFTBR_OOB
    SOFTBR_WITH_BONDS=SOFTBR_BONDS SOFTBR_WITH_PIN=SOFTBR_PIN SOFTBR_WITH_HOP_MAP=SOFTBR_HOP_MAP
    SOFTBR_WITH_AVRCP=SOFTBR_AVRCP SOFTBR_WITH_TRACK_INFO=SOFTBR_TRACK_INFO SOFTBR_WITH_BROWSING=SOFTBR_BROWSING
    SOFTBR_WITH_COVER_ART=SOFTBR_COVER_ART
    SOFTBR_WITH_SBC_INPUT=SOFTBR_SBC_INPUT SOFTBR_WITH_32K=SOFTBR_32K
    SOFTBR_WITH_AAC=SOFTBR_AAC SOFTBR_WITH_PEER_ENCRYPTION=SOFTBR_PEER_ENCRYPTION
    SOFTBR_WITH_I2S=SOFTBR_I2S SOFTBR_WITH_USB_PCM=SOFTBR_USB_PCM SOFTBR_WITH_DIAG=SOFTBR_DIAG)
# The sizes of buffers and stacks (menu "Memory", softbr_memory.h): the standard ones without a definition
if(CONFIG_SOFTBR_MEMORY_LOW)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SOFTBR_MEMORY_LOW=1)
elseif(CONFIG_SOFTBR_MEMORY_CUSTOM)
    foreach(m BTC_PCM_RING_FRAMES BTC_MEDIA_QUEUE_DEPTH BTC_MEDIA_AHEAD_MS BR_ACL_TX_CREDITS BTC_RX_RING_BYTES BTC_LMP_TRACE BTC_UPPER_TRACE
            BTC_MAX_SCAN_DEVICES SOFTBR_C3_EVT_Q_LEN BTC_EVT_STACK BTC_SBC_STACK SOFTBR_RW_ENG_STACK
            SOFTBR_A2DP_EVT_STACK SBR_STORE_STACK SOFTBR_A2DP_SINK_OUT_STACK SOFTBR_VOICE_STACK)
        if(DEFINED CONFIG_SOFTBR_MEM_${m})
            target_compile_definitions(${COMPONENT_LIB} PRIVATE ${m}=${CONFIG_SOFTBR_MEM_${m}})
        endif()
    endforeach()
    if(CONFIG_SOFTBR_MEM_HOT_IN_IRAM)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE BR_HOT_IN_IRAM=1)
    else()
        target_compile_definitions(${COMPONENT_LIB} PRIVATE BR_HOT_IN_IRAM=0)
    endif()
endif()
# Role switch (CONFIG_SOFTBR_ROLE_SWITCH, or idf.py ... -DSOFTBR_ROLE_SWITCH=0|1 in its place): off, LMP_switch_req is
# refused with 0x21. -DSOFTBR_ROLE_SWITCH_ASK=0|1|2: never ask as the peripheral, ask when the radio receives better as
# the central (the default), always ask (docs/peripheral-role.md "Role switch")
if(NOT DEFINED SOFTBR_ROLE_SWITCH)
    if(CONFIG_SOFTBR_ROLE_SWITCH)
        set(SOFTBR_ROLE_SWITCH 1)
    else()
        set(SOFTBR_ROLE_SWITCH 0)
    endif()
endif()
list(APPEND PORT_DEFS "SOFTBR_WITH_ROLE_SWITCH=${SOFTBR_ROLE_SWITCH}")
if(DEFINED SOFTBR_ROLE_SWITCH_ASK)
    list(APPEND PORT_DEFS "BTC_ROLE_SWITCH_ASK=${SOFTBR_ROLE_SWITCH_ASK}")
endif()
if(PORT_DEFS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ${PORT_DEFS})
endif()

# The decoder's filters overflow on frames of noise and expect to wrap.
set_source_files_properties(${OI_SRCS} PROPERTIES COMPILE_OPTIONS "-fwrapv")

if(COMMAND softbr_port_link)
    softbr_port_link()
endif()

if(CONFIG_SOFTBR_PROFILER)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,-u,softbr_prof_start") # it starts by itself, nothing calls it
endif()
