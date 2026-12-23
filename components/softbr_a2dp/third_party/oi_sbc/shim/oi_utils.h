/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* Not from upstream. Stands in for oi_utils.h, of which bitalloc.c uses only OI_MAX; the original pulls in five more
 * headers of the OI library. */
#pragma once

#ifndef OI_MAX
#define OI_MAX(a, b) (((a) < (b)) ? (b) : (a))
#endif
