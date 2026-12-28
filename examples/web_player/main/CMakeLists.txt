# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
idf_component_register(SRCS "main.c" "web_proto.c" PRIV_REQUIRES softbr_a2dp esp_driver_usb_serial_jtag esp_app_format)
