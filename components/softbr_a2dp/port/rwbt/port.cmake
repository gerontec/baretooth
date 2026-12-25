# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# ESP32-C3 / ESP32-S3: RivieraWaves BLE controller, items through its arbiter (br_c3_radio.c).
set(RW "${CMAKE_CURRENT_LIST_DIR}")
list(APPEND PORT_SRCS "${RW}/softbr_port_rw.c" "${RW}/br_c3_radio.c")
list(APPEND PORT_INC "${RW}")
list(APPEND PORT_REQ esp_rom esp_driver_gptimer)
set(PORT_LDF "${RW}/linker.lf")
# As the central the receiver takes 3-slot packets through a window one byte on, when our own LAP has a long enough
# length byte at some offset of its sync word (br_pick_offsets; the access code of a link is the central's, so any
# peripheral will do)
list(APPEND PORT_DEFS "BTC_CENTRAL_RX_BY_LAP=1")
# As the peripheral (schedule_rx_reply, br_c3_radio.c) the same choice for the central's 3-slot packets: allowed when
# the central's sync word has a long enough length byte at some offset (br_pick_offsets)
list(APPEND PORT_DEFS "BTC_PERIPHERAL_RX_BY_LAP=1")
list(APPEND PORT_DEFS "BTC_PERIPHERAL_SECURE_DIRECT=1")
# voice: nothing can start in the slot after a reception (br_radio_caps_t rx_holds_next_slot): no eSCO
# retransmission window, the peer held to 1-slot packets while a synchronous link is up (btc_lmp.cpp)
list(APPEND PORT_DEFS "BTC_RX_HOLDS_NEXT_SLOT=1")
# No role switch by default (BTC_ROLE_SWITCH stays 0: LMP_switch_req refused with 0x21, the feature bit clear): the
# peripheral role (schedule_rx_reply) is new on this port (docs/peripheral-role.md "Role switch")
# idf.py ... -DSOFTBR_C3_PROBE=1: the bench probes of the receiver (br_c3_radio.c, docs/re/c3-slave-timing.md 10)
if(SOFTBR_C3_PROBE)
    list(APPEND PORT_DEFS "SOFTBR_C3_PROBE=${SOFTBR_C3_PROBE}")
endif()
# idf.py ... -DSOFTBR_TEST_STALL_US=200: interrupts kept off for up to so long at random moments (softbr_port_rw.c)
if(SOFTBR_TEST_STALL_US)
    list(APPEND PORT_DEFS "SOFTBR_TEST_STALL_US=${SOFTBR_TEST_STALL_US}")
endif()
# idf.py ... -DSOFTBR_C3_SPROBE=1 (a2dp_tone): the slave timing probes instead of connecting (br_c3_radio.c,
# docs/re/c3-slave-timing.md 11)
if(SOFTBR_C3_SPROBE)
    list(APPEND PORT_DEFS "SOFTBR_C3_SPROBE=${SOFTBR_C3_SPROBE}")
endif()
# idf.py ... -DSOFTBR_C3_IN_PAYLOAD=1: the peripheral's answers always with the sync word in the payload, as for a
# central whose sync word has no length byte of 40 to 66 at offset 0 (most phones), to run that framing with our own
# central (br_c3_radio.c, docs/peripheral-role.md)
if(SOFTBR_C3_IN_PAYLOAD)
    list(APPEND PORT_DEFS "SOFTBR_C3_IN_PAYLOAD=1")
endif()
