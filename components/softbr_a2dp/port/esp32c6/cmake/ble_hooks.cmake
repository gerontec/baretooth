# SPDX-License-Identifier: AGPL-3.0-or-later AND MIT AND Apache-2.0
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Adapted from esp32-p4-c6-le-audio v0.2.1 c6_firmware/cmake (MIT, see third_party/softbr/LICENSE).
# Link a copy of libble_app.a with the Soft-BR hook, without changing ESP-IDF.
#
# bt/controller/CMakeLists.txt calls add_prebuilt_library(libble_app <IDF path> REQUIRES esp_phy bt). The IMPORTED
# target is visible only in the bt directory, so the project cannot change its path. CMake functions are global:
# the definition below replaces add_prebuilt_library from tools/cmake/utilities.cmake and substitutes, for
# libble_app, the copy built by patch_ble_lib.cmake. Included from a component's project_include.cmake: earlier
# (before project()) it does not work, because toolchain.cmake includes utilities.cmake again and restores the
# original. The body apart from the substitution is a copy of the ESP-IDF 5.5.5 function (utilities.cmake:300).

set_property(GLOBAL PROPERTY SOFTBR_BLE_HOOKS_DIR "${CMAKE_CURRENT_LIST_DIR}")

function(add_prebuilt_library target_name lib_path)
    cmake_parse_arguments(_ "" "" "REQUIRES;PRIV_REQUIRES" ${ARGN})

    get_filename_component(lib_path "${lib_path}"
        ABSOLUTE BASE_DIR "${CMAKE_CURRENT_LIST_DIR}")

    set(imported "${lib_path}")
    if(target_name STREQUAL "libble_app")
        get_filename_component(lib_name "${lib_path}" NAME)
        if(NOT lib_name STREQUAL "libble_app.a" OR NOT CONFIG_IDF_TARGET_ESP32C6)
            message(FATAL_ERROR "softbr hooks: expected esp32c6 libble_app.a, got ${lib_path}")
        endif()
        get_property(hooks_dir GLOBAL PROPERTY SOFTBR_BLE_HOOKS_DIR)
        idf_build_get_property(build_dir BUILD_DIR)
        set(imported "${build_dir}/ble_hooked/libble_app.a")
        add_custom_command(OUTPUT "${imported}"
            COMMAND ${CMAKE_COMMAND}
                -DAR=${CMAKE_AR} -DOBJCOPY=${CMAKE_OBJCOPY} -DOBJDUMP=${CMAKE_OBJDUMP} -DNM=${CMAKE_NM}
                -DSRC=${lib_path} -DDST=${imported} -DHOOKS=${hooks_dir}/ble_hooks.txt
                -P ${hooks_dir}/patch_ble_lib.cmake
            DEPENDS "${lib_path}" "${hooks_dir}/ble_hooks.txt" "${hooks_dir}/patch_ble_lib.cmake"
            COMMENT "softbr hooks: copy of libble_app.a with weakened symbols"
            VERBATIM)
        add_custom_target(softbr_ble_hooked_lib DEPENDS "${imported}")
        message(STATUS "softbr hooks: libble_app -> ${imported}")
    endif()

    add_library(${target_name} STATIC IMPORTED)
    set_property(TARGET ${target_name} PROPERTY IMPORTED_LOCATION ${imported})
    if(TARGET softbr_ble_hooked_lib AND target_name STREQUAL "libble_app")
        add_dependencies(${target_name} softbr_ble_hooked_lib)
    endif()

    foreach(req ${__REQUIRES})
        idf_component_get_property(req_lib "${req}" COMPONENT_LIB)
        set_property(TARGET ${target_name} APPEND PROPERTY LINK_LIBRARIES "${req_lib}")
        set_property(TARGET ${target_name} APPEND PROPERTY INTERFACE_LINK_LIBRARIES "${req_lib}")
    endforeach()

    foreach(req ${__PRIV_REQUIRES})
        idf_component_get_property(req_lib "${req}" COMPONENT_LIB)
        set_property(TARGET ${target_name} APPEND PROPERTY LINK_LIBRARIES "${req_lib}")
        set_property(TARGET ${target_name} APPEND PROPERTY INTERFACE_LINK_LIBRARIES "$<LINK_ONLY:${req_lib}>")
    endforeach()
endfunction()
