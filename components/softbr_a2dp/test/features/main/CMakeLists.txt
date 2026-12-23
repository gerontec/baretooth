# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
idf_component_register(SRCS "main.c" PRIV_REQUIRES softbr_a2dp)
if(NOT ROLES)
    set(ROLES source sink voice)
endif()
foreach(r IN LISTS ROLES)
    string(TOUPPER "${r}" r)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE APP_${r}=1)
endforeach()
