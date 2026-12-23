/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/*
 * Not from upstream. Stands in for Bluedroid's common/bt_target.h, which the decoder's files include: they need the
 * switch that compiles them in, TRUE and FALSE, and size_t.
 */
#pragma once

#include <stddef.h>

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

#undef SBC_DEC_INCLUDED
#define SBC_DEC_INCLUDED TRUE
