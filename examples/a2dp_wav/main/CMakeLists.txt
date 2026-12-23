# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
idf_component_register(SRCS "main.c" PRIV_REQUIRES softbr_a2dp esp_driver_usb_serial_jtag vfs)
# idf.py ... -DA2DP_WAV_PEER=AA:BB:CC:DD:EE:FF: page that device first (see connect_any)
if(DEFINED A2DP_WAV_PEER)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_WAV_PEER="${A2DP_WAV_PEER}")
endif()
# -DA2DP_WAV_USB_TEST=1: skip the connection and only measure how fast the board takes data over USB
if(A2DP_WAV_USB_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_WAV_USB_TEST=1)
endif()
