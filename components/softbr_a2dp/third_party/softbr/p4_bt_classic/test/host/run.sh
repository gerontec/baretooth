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
DEFS="-DSOFTBR_WITH_ROLE_SWITCH=1"

$CC -std=c11 -O2 -g -Wall -Wextra -Werror $SAN $DEFS \
    -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    -c "$BR/br_proto.c" -o "$BUILD/br_proto.o"

$CC -std=c11 -O2 -g -Wall -Wextra -Werror $SAN $DEFS -DSOFTBR_WITH_SECURE_CONNECTIONS=1 \
    -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    -c "$BR/br_crypto.c" -o "$BUILD/br_crypto.o"

$CC -std=c11 -O2 -g -Wall -Wextra -Werror $SAN $DEFS \
    -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    -c "$BTC/src/sbc_enc.c" -o "$BUILD/sbc_enc.o"

# Local change: btc_avrcp.cpp, the AVRCP of a sink, which btc_l2cap_avdtp.cpp calls. The variants are built and run at
# the same time, each with its output in its own file.
variant() { # name, options
    name="$1"; shift
    $CXX -std=c++17 -O2 -g -Wall -Wextra -Werror $SAN $DEFS "$@" \
        -I"$BR" -I"$BTC/include" -I"$BTC/src" \
        "$BTC/src/btc_lmp.cpp" \
        "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" "$BTC/src/btc_browse.cpp" "$BTC/src/btc_cover.cpp" \
        "$BTC/src/btc_ertm.cpp" \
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
$CXX -std=c++17 -O1 -g -Wall -Wextra -Werror $SAN $DEFS -DSOFTBR_WITH_AAC=1 -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    "$DIR/test_aac.cpp" "$BTC/src/btc_aac.cpp" "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
    "$BUILD/br_proto.o" "$BUILD/br_crypto.o" "$BUILD/sbc_enc.o" -lm -o "$BUILD/test_aac"
# Local change: voice without wideband speech
variant test_bt_classic_no_msbc -DSOFTBR_WITH_MSBC=0 -Wno-unused-function > "$BUILD/test_bt_classic_no_msbc.log" 2>&1 & M=$!
# Local change: with AVRCP browsing and cover art, and L2CAP's retransmission mode for it against a peer written from the specification
variant test_bt_classic_browse -DSOFTBR_WITH_BROWSING=1 -DSOFTBR_WITH_COVER_ART=1 -Wno-missing-field-initializers \
    > "$BUILD/test_bt_classic_browse.log" 2>&1 & W=$!
$CXX -std=c++17 -O2 -g -Wall -Wextra -Werror $SAN -DSOFTBR_WITH_BROWSING=1 -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    "$DIR/test_ertm.cpp" "$BTC/src/btc_ertm.cpp" -o "$BUILD/test_ertm"
"$BUILD/test_ertm" > "$BUILD/test_ertm.log" 2>&1 & E=$!
# Local change: RX byte ring (C11 header check + C++17 host tests)
$CC -std=c11 -O2 -g -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion -I"$BTC/src" \
    -x c -c - -o "$BUILD/rx_ring_c11.o" <<'EOF'
#include "btc_rx_ring.h"
uint16_t rx_ring_c11_check(btc_rx_ring_t *r, uint8_t *buf, uint32_t sz, const uint8_t *in, uint16_t len, uint8_t *out)
{
    btc_rx_ring_init(r, buf, sz);
    (void)btc_rx_ring_put(r, in, len);
    uint16_t n = btc_rx_ring_get(r, out, len);
    btc_rx_ring_clear(r);
    return n;
}
EOF
$CXX -std=c++17 -O2 -g -Wall -Wextra -Werror $SAN -I"$BR" -I"$BTC/include" -I"$BTC/src" \
    "$DIR/test_rx_ring.cpp" -o "$BUILD/test_rx_ring"
"$BUILD/test_rx_ring" > "$BUILD/test_rx_ring.log" 2>&1 & R=$!
# Local change: SBC ahead-of-time encoding in btc_media_queue.h (C11 header check + C++17 host tests)
$CC -std=c11 -O2 -g -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion -I"$BR" -I"$BTC/src" \
    -x c -c - -o "$BUILD/media_queue_c11.o" <<'EOF'
#include "btc_media_queue.h"
uint16_t media_queue_c11_check(btc_media_queue_t *q, const uint8_t *in, uint16_t len)
{
    btc_media_queue_reset(q);
    (void)btc_media_queue_push(q, in, len, 3u);
    if (btc_media_queue_open_begin(q, 2u, 28u)) {
        uint16_t room = 0u;
        uint8_t *buf = btc_media_queue_open_buf(q, &room);
        if (room >= len) {
            memcpy(buf, in, len);
            (void)btc_media_queue_open_add(q, len);
        }
        btc_media_queue_commit_ahead(q);
    }
    (void)btc_media_queue_insert_due(q);
    (void)btc_media_queue_release(q);
    uint8_t df = 0u;
    (void)btc_media_queue_drop_due(q, &df);
    btc_media_queue_drop_ahead(q);
    return btc_media_queue_due(q);
}
EOF
media_ahead() {
    $CXX -std=c++17 -O2 -g -Wall -Wextra -Werror $SAN -DBTC_MEDIA_QUEUE_DEPTH=16 -DBTC_MEDIA_AHEAD_MS=100 \
        -I"$BR" -I"$BTC/include" -I"$BTC/src" "$DIR/test_media_ahead.cpp" -o "$BUILD/test_media_ahead" || return 1
    "$BUILD/test_media_ahead" || return 1
    $CXX -std=c++17 -O2 -g -Wall -Wextra -Werror $SAN -DBTC_MEDIA_QUEUE_DEPTH=8 -DBTC_MEDIA_AHEAD_MS=100 \
        -I"$BR" -I"$BTC/include" -I"$BTC/src" "$DIR/test_media_ahead.cpp" -o "$BUILD/test_media_ahead_short" || return 1
    "$BUILD/test_media_ahead_short" || return 1
}
media_ahead > "$BUILD/test_media_ahead.log" 2>&1 & Q=$!
# Local change: Secure Connections: built in and not used the same tests as ever; its ciphers; and the link manager with it
variant test_bt_classic_sc -DSOFTBR_WITH_SECURE_CONNECTIONS=1 -Wno-missing-field-initializers \
    "$BTC/src/btc_p256.cpp" > "$BUILD/test_bt_classic_sc.log" 2>&1 & S=$!
secure() {
    for f in br_crypto br_aes br_proto; do
        $CC -std=c11 -O2 -g -Wall -Wextra -Werror $SAN $DEFS -DSOFTBR_WITH_SECURE_CONNECTIONS=1 -I"$BR" -c "$BR/$f.c" \
            -o "$BUILD/sc_$f.o" || return 1
    done
    for t in test_secure test_sc_lmp; do
        $CXX -std=c++17 -O2 -g -Wall -Wextra -Werror -Wno-missing-field-initializers $SAN $DEFS \
            -DSOFTBR_WITH_SECURE_CONNECTIONS=1 -I"$BR" -I"$BTC/include" -I"$BTC/src" "$DIR/$t.cpp" "$BTC/src/btc_lmp.cpp" \
            "$BTC/src/btc_p256.cpp" "$BUILD/sc_br_crypto.o" "$BUILD/sc_br_aes.o" "$BUILD/sc_br_proto.o" -o "$BUILD/$t" || return 1
        "$BUILD/$t" || return 1
    done
}
secure > "$BUILD/test_secure.log" 2>&1 & N=$!
# Local change: pairing data passed another way, with one curve and with both; and built in and not used
variant test_bt_classic_oob -DSOFTBR_WITH_OOB=1 -Wno-missing-field-initializers \
    "$BTC/src/btc_oob.cpp" > "$BUILD/test_bt_classic_oob.log" 2>&1 & O=$!
oob() { # 0 or 1: Secure Connections
    d="$DEFS -DSOFTBR_WITH_OOB=1 -DSOFTBR_WITH_SECURE_CONNECTIONS=$1"
    for f in br_crypto br_aes br_proto; do
        $CC -std=c11 -O2 -g -Wall -Wextra -Werror $SAN $d -I"$BR" -c "$BR/$f.c" -o "$BUILD/oob$1_$f.o" || return 1
    done
    $CXX -std=c++17 -O2 -g -Wall -Wextra -Werror -Wno-missing-field-initializers $SAN $d -I"$BR" -I"$BTC/include" \
        -I"$BTC/src" "$DIR/test_oob.cpp" "$BTC/src/btc_oob.cpp" "$BTC/src/btc_lmp.cpp" "$BTC/src/btc_p256.cpp" \
        "$BUILD/oob$1_br_crypto.o" "$BUILD/oob$1_br_aes.o" "$BUILD/oob$1_br_proto.o" -o "$BUILD/test_oob$1" && "$BUILD/test_oob$1"
}
oob 0 > "$BUILD/test_oob0.log" 2>&1 & O0=$!
oob 1 > "$BUILD/test_oob1.log" 2>&1 & O1=$!
FAILED=0
wait $A || FAILED=1
wait $W || FAILED=1
wait $E || FAILED=1
wait $R || FAILED=1
wait $Q || FAILED=1
wait $S || FAILED=1
wait $N || FAILED=1
wait $O || FAILED=1
wait $O0 || FAILED=1
wait $O1 || FAILED=1
wait $M || FAILED=1
wait $B || FAILED=1
wait $C || FAILED=1
cat "$BUILD/test_bt_classic.log" "$BUILD/test_bt_classic_hold.log" "$BUILD/test_bt_classic_aac.log" \
    "$BUILD/test_bt_classic_no_msbc.log" "$BUILD/test_bt_classic_browse.log" "$BUILD/test_ertm.log" \
    "$BUILD/test_rx_ring.log" "$BUILD/test_media_ahead.log" "$BUILD/test_bt_classic_sc.log" "$BUILD/test_secure.log" \
    "$BUILD/test_bt_classic_oob.log" "$BUILD/test_oob0.log" "$BUILD/test_oob1.log"
"$BUILD/test_aac" || FAILED=1
exit $FAILED
