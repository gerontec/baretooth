#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Host tests of the ESP32-C6 adapter: the crash guard (main/br_c6_crash.c) and how long the central listens for an
# answer (main/br_c6_timing.h): C11, -Wall -Wextra -Werror, ASan + UBSan.
set -e
T=$(cd "$(dirname "$0")" && pwd)
B=${TMPDIR:-/tmp}/softbr_c6_test
mkdir -p "$B"
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
  -I"$T/../main" -o "$B/test_br_c6_crash" "$T/test_br_c6_crash.c" "$T/../main/br_c6_crash.c"
"$B/test_br_c6_crash"
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
  -o "$B/test_br_c6_timing" "$T/test_br_c6_timing.c"
"$B/test_br_c6_timing"
