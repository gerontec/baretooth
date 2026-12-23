# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
idf_component_register(SRCS "main.cpp" "aac_demux.cpp" PRIV_REQUIRES softbr_a2dp esp_partition)
# idf.py ... -DA2DP_AAC_FILE=/path/to/track.m4a: `idf.py flash` writes this file to the "track" partition
if(A2DP_AAC_FILE)
    file(SIZE "${A2DP_AAC_FILE}" size)
    partition_table_get_partition_info(room "--partition-name track" "size")
    math(EXPR room "${room}")
    if(size GREATER room)
        message(FATAL_ERROR "a2dp_aac: ${A2DP_AAC_FILE} has ${size} bytes, the track partition ${room}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${A2DP_AAC_FILE}")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_AAC_BYTES=${size})
    esptool_py_flash_to_partition(flash "track" "${A2DP_AAC_FILE}")
endif()
# idf.py ... -DA2DP_AAC_PEER=AA:BB:CC:DD:EE:FF: page that device first
if(DEFINED A2DP_AAC_PEER)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_AAC_PEER="${A2DP_AAC_PEER}")
endif()
# idf.py ... -DA2DP_AAC_DIAG=1: the library's diagnosis text every 5 s
if(A2DP_AAC_DIAG)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE A2DP_AAC_DIAG=1)
endif()
