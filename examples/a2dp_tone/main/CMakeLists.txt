# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
idf_component_register(SRCS "main.c" PRIV_REQUIRES softbr_a2dp esp_timer)
# idf.py ... -DA2DP_TONE_PEER=AA:BB:CC:DD:EE:FF: page that device first (see connect_any)
if(DEFINED A2DP_TONE_PEER)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_TONE_PEER="${A2DP_TONE_PEER}")
endif()
# idf.py ... -DA2DP_TONE_BR_MOD=1 (ESP32-C6): transmit with the Classic modulation index (h about 0.33) instead of
# the BLE one (about 0.5), for comparing the two on air and with headsets (docs/related-work.md)
if(A2DP_TONE_BR_MOD)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_TONE_BR_MOD=1)
endif()
# idf.py ... -DSOFTBR_C6_PROBE=<phases> (ESP32-C6): run the peripheral role's timing probes instead of connecting
# (components/softbr_a2dp/third_party/softbr/c6/main/br_c6_probe.c)
if(SOFTBR_C6_PROBE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SOFTBR_C6_PROBE=${SOFTBR_C6_PROBE})
endif()
# idf.py ... -DSOFTBR_C3_SPROBE=1 (ESP32-C3): run the slave timing probes instead of connecting (port/rwbt/br_c3_radio.c)
if(SOFTBR_C3_SPROBE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SOFTBR_C3_SPROBE=${SOFTBR_C3_SPROBE})
endif()
# idf.py ... -DA2DP_TONE_INQUIRY=1: inquire in a loop and list the answers, no connect (2: with names)
if(A2DP_TONE_INQUIRY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_TONE_INQUIRY=${A2DP_TONE_INQUIRY})
endif()
# idf.py ... -DA2DP_TONE_SCAN=1: discoverable and connectable, wait for another board or a phone to connect
if(A2DP_TONE_SCAN)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_TONE_SCAN=1)
endif()
# idf.py ... -DA2DP_TONE_DIAG=1: the diagnosis text (memory, stacks, link counters) every 5 s
if(A2DP_TONE_DIAG)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_TONE_DIAG=1)
endif()
# idf.py ... -DA2DP_TONE_DENSE=1: frequent POLLs on 20 neighbouring channels, for measuring a link with a sniffer
if(A2DP_TONE_DENSE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_TONE_DENSE=1)
endif()
