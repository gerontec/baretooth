# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Runs before any component is processed. The C6 port links a copy of libble_app.a with one symbol weakened
# (r_ble_lll_sched_pop_executed_sch), which has to be set up at project level.
if(IDF_TARGET STREQUAL "esp32c6")
    include("${CMAKE_CURRENT_LIST_DIR}/port/esp32c6/project_include.cmake")
endif()
