# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# A program that refers to every public function that is there with the chosen features: it must link with any
# selection, and its size shows what a feature takes (sizes.py). It is not meant to run.
#   idf.py -DIDF_TARGET=esp32c3 "-DFEATURES=SOFTBR_VOICE=n;SOFTBR_SCAN=n" -DROLES=source build
# ROLES: source, sink, voice (one or more, separated by ;): whose functions it refers to. Default: all that are built.
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../..")
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/../../../../examples/a2dp_wav/sdkconfig.defaults")
if(FEATURES)
    set(text "")
    foreach(f IN LISTS FEATURES)
        string(APPEND text "CONFIG_${f}\n")
    endforeach()
    file(WRITE "${CMAKE_BINARY_DIR}/features.defaults" "${text}")
    list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_BINARY_DIR}/features.defaults")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON) # only the components it needs
project(features)
