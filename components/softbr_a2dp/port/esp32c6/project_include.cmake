# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Link a copy of libble_app.a with the Soft-BR hook, without changing ESP-IDF.
# Must be included from a component's project_include.cmake: see cmake/ble_hooks.cmake.
include("${CMAKE_CURRENT_LIST_DIR}/cmake/ble_hooks.cmake")
