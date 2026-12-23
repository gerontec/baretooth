# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
idf_component_register(SRCS "main.c" PRIV_REQUIRES softbr_a2dp esp_timer)
# idf.py ... -DA2DP_SINK_PEER=AA:BB:CC:DD:EE:FF: page that source first (instead of the one used last), and again every
# 15 s while no link is up
if(DEFINED A2DP_SINK_PEER)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_SINK_PEER="${A2DP_SINK_PEER}")
endif()
# idf.py ... -DA2DP_SINK_WAIT=1: do not page the source used last, only wait to be connected (the peripheral role)
if(A2DP_SINK_WAIT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_SINK_WAIT=1)
endif()
# idf.py ... -DA2DP_SINK_USB=1: send the PCM over USB (tools/sink_capture.py) instead of I2S, as the menu option does
if(A2DP_SINK_USB)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_SINK_USB=1)
endif()
# idf.py ... -DA2DP_SINK_DIAG=1: the radio port's counters (and those of the peripheral role) every 5 s
if(A2DP_SINK_DIAG)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_SINK_DIAG=1)
endif()
# idf.py ... -DSOFTBR_C6_OFFSET_PROBE=<seconds> (ESP32-C6, with A2DP_SINK_DIAG): every window for 3-slot packets in four
# at offset 0, 1, ... 20 of the source's sync word, each for that long, then offsets 11 and 12 for all windows
if(SOFTBR_C6_OFFSET_PROBE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SOFTBR_C6_OFFSET_PROBE=${SOFTBR_C6_OFFSET_PROBE})
endif()
