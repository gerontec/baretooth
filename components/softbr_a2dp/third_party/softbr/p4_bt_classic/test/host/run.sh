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

# Local change: btc_avrcp.cpp, the AVRCP of a sink, which btc_l2cap_avdtp.cpp calls.
$CXX -std=c++17 -O2 -g -Wall -Wextra -Werror $SAN \
    -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    "$BTC/src/btc_lmp.cpp" \
    "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
    "$DIR/test_bt_classic.cpp" \
    "$BUILD/br_proto.o" "$BUILD/br_crypto.o" "$BUILD/sbc_enc.o" \
    -lm -o "$BUILD/test_bt_classic"

"$BUILD/test_bt_classic"

# Local change, voice: LMP as on a radio that holds the slot after a reception (port/rwbt: no eSCO window)
$CXX -std=c++17 -O2 -g -Wall -Wextra -Werror $SAN -DBTC_RX_HOLDS_NEXT_SLOT=1 \
    -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    "$BTC/src/btc_lmp.cpp" \
    "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
    "$DIR/test_bt_classic.cpp" \
    "$BUILD/br_proto.o" "$BUILD/br_crypto.o" "$BUILD/sbc_enc.o" \
    -lm -o "$BUILD/test_bt_classic_hold"

"$BUILD/test_bt_classic_hold"
