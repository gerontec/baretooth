#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Host tests of voice (HFP and HSP): the CVSD codec and the mSBC framing (test_voice_codec.c, test_cvsd_ref.c), the audio path with
# its concealment (test_voice_audio.c), RFCOMM and the AT
# state machines (test_rfcomm_hfp.c), and two Classic hosts of ours with SDP, RFCOMM and HFP or HSP between them
# (test_voice_host.cpp). Built with -Wall -Wextra -Werror, ASan and UBSan.
set -eu
T=$(cd "$(dirname "$0")" && pwd)
W=$T/../..
BTC=$W/third_party/softbr/p4_bt_classic
B=${TMPDIR:-/tmp}/softbr_a2dp_voice_test
mkdir -p "$B"

CC="${CC:-cc}"
CXX="${CXX:-c++}"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
CFLAGS="-std=c11 -O1 -g -Wall -Wextra -Werror $SAN"
CXXFLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror $SAN"
INC="-I$W/src -I$BTC/src -I$BTC/include -I$W/third_party/softbr/br_ll"

$CC $CFLAGS $INC "$T/test_voice_codec.c" "$W/src/voice_codec.c" -lm -o "$B/test_voice_codec"
"$B/test_voice_codec"

# The 32-bit CVSD against its first, 64-bit form (the reference): equal bits, PCM within 2.
$CC $CFLAGS $INC "$T/test_cvsd_ref.c" -lm -o "$B/test_cvsd_ref"
"$B/test_cvsd_ref"

# The audio path (voice_audio.c): CVSD and mSBC through 30-byte packets, with the integer SBC encoder as in the
# firmware and the OI decoder (built as test/sink/run.sh builds it), losses and their concealment.
OI=$W/third_party/oi_sbc
AOBJ=""
for f in "$OI"/srce/*.c; do
    o=$B/oi_$(basename "$f" .c).o
    $CC $CFLAGS -fwrapv -fno-sanitize=shift,signed-integer-overflow -I"$OI/shim" -I"$OI/include" -c "$f" -o "$o"
    AOBJ="$AOBJ $o"
done
AINC="$INC -I$OI/shim -I$OI/include"
for f in "$W/src/voice_audio.c" "$W/src/voice_codec.c" "$W/src/sbc_dec.c" "$BTC/src/sbc_enc.c"; do
    o=$B/a_$(basename "$f" .c).o
    $CC $CFLAGS -DSBC_ENC_FIXED=1 $AINC -c "$f" -o "$o"
    AOBJ="$AOBJ $o"
done
$CC $CFLAGS -DSBC_ENC_FIXED=1 $AINC "$T/test_voice_audio.c" $AOBJ -lm -o "$B/test_voice_audio"
"$B/test_voice_audio"

$CC $CFLAGS $INC "$T/test_rfcomm_hfp.c" "$W/src/rfcomm.c" "$W/src/hfp.c" -o "$B/test_rfcomm_hfp"
"$B/test_rfcomm_hfp"

OBJ=""
for f in rfcomm hfp voice_link; do
    $CC $CFLAGS $INC -c "$W/src/$f.c" -o "$B/$f.o"
    OBJ="$OBJ $B/$f.o"
done
$CC $CFLAGS -DSBC_ENC_FIXED=1 $INC -c "$BTC/src/sbc_enc.c" -o "$B/sbc_enc.o"
$CXX $CXXFLAGS $INC "$T/test_voice_host.cpp" "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" $OBJ \
    "$B/sbc_enc.o" -lm -o "$B/test_voice_host"
"$B/test_voice_host"
# The same with the options that share the music's channels and commands: browsing, cover art and AAC.
V="-DSOFTBR_WITH_BROWSING=1 -DSOFTBR_WITH_COVER_ART=1 -DSOFTBR_WITH_AAC=1"
$CXX $CXXFLAGS $V $INC "$T/test_voice_host.cpp" "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
    "$BTC/src/btc_browse.cpp" "$BTC/src/btc_cover.cpp" "$BTC/src/btc_ertm.cpp" "$BTC/src/btc_aac.cpp" $OBJ "$B/sbc_enc.o" -lm \
    -o "$B/test_voice_host_options"
"$B/test_voice_host_options"
