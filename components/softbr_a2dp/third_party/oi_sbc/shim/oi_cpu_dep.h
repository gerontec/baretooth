/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Not from upstream. Stands in for oi_cpu_dep.h, whose 32-bit types are "long": right on the chips, 64 bits wide on a
 * 64-bit host, where the tests run.
 */
#pragma once

#include <stdint.h>

#define OI_BIG_ENDIAN_BYTE_ORDER    0
#define OI_LITTLE_ENDIAN_BYTE_ORDER 1
#define OI_CPU_BYTE_ORDER           OI_LITTLE_ENDIAN_BYTE_ORDER

typedef int           OI_BOOL;
typedef int           OI_INT;
typedef unsigned int  OI_UINT;
typedef unsigned char OI_BYTE;

typedef int8_t   OI_INT8;
typedef int16_t  OI_INT16;
typedef int32_t  OI_INT32;
typedef uint8_t  OI_UINT8;
typedef uint16_t OI_UINT16;
typedef uint32_t OI_UINT32;

typedef void *OI_ELEMENT_UNION;
