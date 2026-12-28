# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
cmake_minimum_required(VERSION 3.19)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")
# The version the page shows: the library's and the commit, or idf.py -DPROJECT_VER=...
if(NOT DEFINED PROJECT_VER)
    file(READ "${CMAKE_CURRENT_LIST_DIR}/../../library.json" library)
    string(JSON PROJECT_VER GET "${library}" version)
    execute_process(COMMAND git -C "${CMAKE_CURRENT_LIST_DIR}" rev-parse --short=8 HEAD
                    OUTPUT_VARIABLE commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(commit)
        set(PROJECT_VER "${PROJECT_VER}+${commit}")
    endif()
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(web_player)
