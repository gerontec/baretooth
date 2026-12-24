# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# ESP32-C6 radio port for softbr_a2dp (Classic only, libble_app.a hook).
set(_C6_PORT "${CMAKE_CURRENT_LIST_DIR}")
set(_C6_ADAPTER "${_C6_PORT}/../../third_party/softbr/c6/main")

list(APPEND PORT_SRCS
    "${_C6_PORT}/softbr_port_c6.c"
    "${_C6_PORT}/shim/cis_c6_shim.c"
    "${_C6_ADAPTER}/br_c6_core.c"
    "${_C6_ADAPTER}/br_c6_radio.c"
    "${_C6_ADAPTER}/br_c6_crash.c"
)

list(APPEND PORT_INC
    "${_C6_PORT}/shim"
    "${_C6_ADAPTER}"
)

# The receiver runs to the end of a length byte of the central's sync word: 3-slot packets from a central that has a long
# enough one at some offset (br_pick_offsets: 95 % of LAPs, our own addresses always; docs/peripheral-role.md)
list(APPEND PORT_DEFS "BTC_PERIPHERAL_RX_BY_LAP=1")
# The same as the central, with our own sync word, whose length byte is always long enough: the peripheral may send
# 3-slot packets, whatever it is (br_c6_radio.c, insert_rx_item)
list(APPEND PORT_DEFS "BTC_CENTRAL_RX_BY_LAP=1")
# Role switch (docs/peripheral-role.md "Role switch"): built in, off by default (feature bit clear, LMP_switch_req
# refused with 0x21 as before). No switch has completed against a radio of another make yet, and a headset that asks to
# become the central would move a link the C6 runs well as the central to its peripheral side. -DSOFTBR_ROLE_SWITCH=1
# turns it on; the C6 then asks for it only where a central's address keeps it to 1-slot packets
# (-DSOFTBR_ROLE_SWITCH_ASK=2 always asks, 0 never)

list(APPEND PORT_REQ
    bt
    nvs_flash
    esp_timer
    esp_driver_gptimer
    esp_hw_support
    esp_system
    esp_app_format
)

# idf.py ... -DSOFTBR_C6_PROBE=<phases>: the bench probes of the peripheral role's timing (br_c6_probe.c)
if(SOFTBR_C6_PROBE)
    list(APPEND PORT_SRCS "${_C6_ADAPTER}/br_c6_probe.c")
endif()

function(softbr_port_link)
    # br_c6_core.c records where a panic happened before the stock handler restarts the chip.
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
    # -DSOFTBR_C6_QCHECK=1: checks the controller's scheduler queue after every insert (debug)
    if(SOFTBR_C6_QCHECK)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE SOFTBR_C6_QCHECK=1)
    endif()
    if(SOFTBR_C6_PROBE)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE SOFTBR_C6_PROBE=${SOFTBR_C6_PROBE})
    endif()
    # -DSOFTBR_C6_OFFSET_PROBE=1: windows for 3-slot packets at a forced offset (g_br_force_k), counted per offset
    if(SOFTBR_C6_OFFSET_PROBE)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE SOFTBR_C6_OFFSET_PROBE=1)
    endif()
endfunction()
