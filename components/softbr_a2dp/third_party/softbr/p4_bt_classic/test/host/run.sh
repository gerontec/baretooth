#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
BTC="$DIR/../.."
BR="$BTC/../br_ll"
BUILD="$DIR/build"
mkdir -p "$BUILD"

CC="${CC:-gcc}"
CXX="${CXX:-g++}"
SAN="-fsanitize=address,undefined"

$CC -std=c11 -O2 -g -Wall -Wextra -Werror $SAN \
    -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    -c "$BR/br_proto.c" -o "$BUILD/br_proto.o"

$CC -std=c11 -O2 -g -Wall -Wextra -Werror $SAN \
    -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    -c "$BR/br_crypto.c" -o "$BUILD/br_crypto.o"

$CC -std=c11 -O2 -g -Wall -Wextra -Werror $SAN \
    -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    -c "$BTC/src/sbc_enc.c" -o "$BUILD/sbc_enc.o"

# Local change: btc_avrcp.cpp, the AVRCP of a sink, which btc_l2cap_avdtp.cpp calls. The variants are built and run at
# the same time, each with its output in its own file.
variant() { # name, options
    name="$1"; shift
    $CXX -std=c++17 -O2 -g -Wall -Wextra -Werror $SAN "$@" \
        -I"$BR" -I"$BTC/include" -I"$BTC/src" \
        "$BTC/src/btc_lmp.cpp" \
        "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
        "$DIR/test_bt_classic.cpp" \
        "$BUILD/br_proto.o" "$BUILD/br_crypto.o" "$BUILD/sbc_enc.o" \
        -lm -o "$BUILD/$name" && "$BUILD/$name"
}
variant test_bt_classic > "$BUILD/test_bt_classic.log" 2>&1 & A=$!
# Local change, voice: LMP as on a radio that holds the slot after a reception (port/rwbt: no eSCO window)
variant test_bt_classic_hold -DBTC_RX_HOLDS_NEXT_SLOT=1 > "$BUILD/test_bt_classic_hold.log" 2>&1 & B=$!
# Local change: the same tests with AAC built in, and AAC's own
variant test_bt_classic_aac -DSOFTBR_WITH_AAC=1 -Wno-missing-field-initializers \
    "$BTC/src/btc_aac.cpp" > "$BUILD/test_bt_classic_aac.log" 2>&1 & C=$!
$CXX -std=c++17 -O1 -g -Wall -Wextra -Werror $SAN -DSOFTBR_WITH_AAC=1 -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    "$DIR/test_aac.cpp" "$BTC/src/btc_aac.cpp" "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
    "$BUILD/br_proto.o" "$BUILD/br_crypto.o" "$BUILD/sbc_enc.o" -lm -o "$BUILD/test_aac"
FAILED=0
wait $A || FAILED=1
wait $B || FAILED=1
wait $C || FAILED=1
cat "$BUILD/test_bt_classic.log" "$BUILD/test_bt_classic_hold.log" "$BUILD/test_bt_classic_aac.log"
"$BUILD/test_aac" || FAILED=1
exit $FAILED
