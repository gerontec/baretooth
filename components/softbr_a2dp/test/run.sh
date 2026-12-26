#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Host tests: the switches' header in every file that uses one, the SBC encoder as the firmware builds it
# (SBC_ENC_FIXED=1) and the adaptive hop map (btc_afh.h).
# C11, -Wall -Wextra -Werror, ASan + UBSan.
set -e
T=$(cd "$(dirname "$0")" && pwd)
S=$T/../third_party/softbr/p4_bt_classic/src
B=${TMPDIR:-/tmp}/softbr_a2dp_test
mkdir -p "$B"
python3 "$T/check_features.py"
CFLAGS="-std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
cc $CFLAGS -DSBC_ENC_FIXED=1 -I"$S" -o "$B/test_sbc_transcode" "$T/test_sbc_transcode.c" "$S/sbc_enc.c" -lm
"$B/test_sbc_transcode"
cc $CFLAGS -Wconversion -Wshadow -DSBC_ENC_FIXED=1 -I"$S" -o "$B/test_sbc_enc" "$T/test_sbc_enc.c" -lm
"$B/test_sbc_enc"
cc $CFLAGS -I"$S" -o "$B/afh_test" "$T/afh_test.c"
"$B/afh_test"
