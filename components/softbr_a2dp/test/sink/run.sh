#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Host tests of the A2DP sink: the SBC decoder (test_sbc_dec.c), the jitter buffer with its drift correction
# (test_sink_jbuf.c), the whole path from a source to the output (test_sink_pipeline.cpp), the PCM over USB through
# tools/sink_capture.py (test_sink_usbpcm.c, needs python3), the Classic host's sink role (test_sink_host.cpp) and its
# source role against upstream's frames (test_source_unchanged.cpp), AVRCP (test_avrcp.cpp), its browsing
# (test_browse.cpp) and cover art (test_cover.cpp). Everything of this library is built with -Wall -Wextra -Werror, ASan and UBSan, and with the integer
# encoder, as in the firmware. With ffmpeg installed the decoder and the encoder are also compared with ffmpeg's.
set -eu
T=$(cd "$(dirname "$0")" && pwd)
W=$T/../..
OI=$W/third_party/oi_sbc
BTC=$W/third_party/softbr/p4_bt_classic
B=${TMPDIR:-/tmp}/softbr_a2dp_sink_test
mkdir -p "$B"

CC="${CC:-cc}"
CXX="${CXX:-c++}"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
CFLAGS="-std=c11 -O1 -g -Wall -Wextra -Werror $SAN"
DEFS="-DSBC_ENC_FIXED=1"
INC="-I$W/src -I$BTC/src -I$BTC/include -I$W/third_party/softbr/br_ll -I$OI/shim -I$OI/include"

OBJ=""
build() { # compiler flags, file
    o=$B/$(basename "$2" .c).o
    $CC $CFLAGS $1 $DEFS $INC -c "$2" -o "$o"
    OBJ="$OBJ $o"
}
# The OI decoder shifts negative numbers to the left and, for a subband without bits, a value it then ignores by 32;
# frames of noise (test_noise) overflow its filters. None of it decides where it reads or writes.
for f in "$OI"/srce/*.c; do build "-fwrapv -fno-sanitize=shift,signed-integer-overflow" "$f"; done
for f in "$W/src/sbc_dec.c" "$BTC/src/sbc_enc.c"; do build "" "$f"; done

$CC $CFLAGS $DEFS $INC "$T/test_sbc_dec.c" $OBJ -lm -o "$B/test_sbc_dec"
"$B/test_sbc_dec"

# The sink's jitter buffer and drift correction: two simulated hours, so built with -O2.
$CC $CFLAGS -O2 $INC "$T/test_sink_jbuf.c" "$W/src/sink_jbuf.c" -lm -o "$B/test_sink_jbuf"
"$B/test_sink_jbuf"

# The sink end to end: a source and a sink of ours, sink_media.c and the jitter buffer, with packets late and lost.
CXXFLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror $SAN"
$CC $CFLAGS $INC -c "$W/src/sink_media.c" -o "$B/sink_media.o"
$CC $CFLAGS $INC -c "$W/src/sink_jbuf.c" -o "$B/sink_jbuf.o"
$CXX $CXXFLAGS $DEFS $INC "$T/test_sink_pipeline.cpp" "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
    "$BTC/src/btc_media_rx.cpp" "$B/sink_media.o" "$B/sink_jbuf.o" $OBJ -lm -o "$B/test_sink_pipeline"
"$B/test_sink_pipeline"

# The PCM over USB: a stream with log text, damaged, cut and missing blocks, read by tools/sink_capture.py.
$CC $CFLAGS $INC "$T/test_sink_usbpcm.c" "$W/src/sink_usbpcm.c" -o "$B/test_sink_usbpcm"
rm -f "$B"/cap*.wav
"$B/test_sink_usbpcm" "$B/usb.bin" "$B/want1.raw" "$B/want2.raw"
python3 "$T/../../../../tools/sink_capture.py" --in "$B/usb.bin" --log "$B/cap.wav" 2> "$B/cap.log"
python3 - "$B" <<'PY'
import sys, wave
b = sys.argv[1]
ok = True
for name, want, fmt in (('cap.wav', 'want1.raw', (2, 44100)), ('cap-2.wav', 'want2.raw', (1, 48000))):
    w = wave.open(f'{b}/{name}')
    if (w.getnchannels(), w.getframerate(), w.getsampwidth()) != (*fmt, 2) or \
            w.readframes(w.getnframes()) != open(f'{b}/{want}', 'rb').read():
        ok = False
        print(f'FAIL: {name} differs from {want}')
log = open(f'{b}/cap.log').read()
for text in ('board: I (1234) a2dp_sink: state streaming', '217 blocks, ', '3 blocks lost, 2 damaged, 1 gaps', ' 0 restarts'):
    if text not in log:
        ok = False
        print(f'FAIL: "{text}" not in the output:\n{log}')
print('=== PCM over USB ===\n  200 blocks with log text, 1 damaged, 1 cut, 1 missing, then another format: '
      'both files as expected' if ok else '')
sys.exit(0 if ok else 1)
PY

# The Classic host of the sink role, two of ours back to back and against scripted peers.
$CXX $CXXFLAGS $DEFS $INC "$T/test_sink_host.cpp" "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
    "$BTC/src/btc_media_rx.cpp" $OBJ -lm -o "$B/test_sink_host"
"$B/test_sink_host"

# AVRCP of both roles: the source's player, the sink's controller, in parts and with bad frames.
$CXX $CXXFLAGS $DEFS $INC "$T/test_avrcp.cpp" "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
    "$BTC/src/btc_player.cpp" "$BTC/src/btc_media_rx.cpp" $OBJ -lm -o "$B/test_avrcp"
"$B/test_avrcp"

# AVRCP browsing, and the tests above with it built in.
BROWSE="-DSOFTBR_WITH_BROWSING=1 -Wno-missing-field-initializers"
for t in test_browse test_avrcp test_sink_host; do
    player="$BTC/src/btc_player.cpp"
    [ $t = test_sink_host ] && player=
    $CXX $CXXFLAGS $DEFS $BROWSE $INC "$T/$t.cpp" "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
        "$BTC/src/btc_browse.cpp" "$BTC/src/btc_ertm.cpp" $player "$BTC/src/btc_media_rx.cpp" $OBJ -lm -o "$B/$t.browse"
    "$B/$t.browse"
done

# Cover art the same way, and all of it with browsing too.
for t in test_cover test_avrcp test_sink_host test_browse; do
    player="$BTC/src/btc_player.cpp"
    [ $t = test_sink_host ] && player=
    for with in "" -DSOFTBR_WITH_BROWSING=1; do
        [ "$t$with" = test_browse ] && continue
        $CXX $CXXFLAGS $DEFS -DSOFTBR_WITH_COVER_ART=1 $with -Wno-missing-field-initializers $INC "$T/$t.cpp" \
            "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" "$BTC/src/btc_browse.cpp" "$BTC/src/btc_cover.cpp" \
            "$BTC/src/btc_ertm.cpp" $player "$BTC/src/btc_media_rx.cpp" $OBJ -lm -o "$B/$t.cover"
        "$B/$t.cover"
    done
done

# Browsing and cover art in builds for one role only.
for f in btc_l2cap_avdtp btc_avrcp btc_browse btc_cover btc_ertm; do
    for with in "-DSOFTBR_WITH_BROWSING=1" "-DSOFTBR_WITH_COVER_ART=1" "-DSOFTBR_WITH_BROWSING=1 -DSOFTBR_WITH_COVER_ART=1"; do
        for role in SOURCE SINK; do
            $CXX $CXXFLAGS $DEFS $with -Wno-missing-field-initializers -DSOFTBR_WITH_$role=0 $INC -c "$BTC/src/$f.cpp" \
                -o "$B/$f.onerole.o"
        done
    done
done

# And in one for calls only, where nothing of either is used.
$CXX $CXXFLAGS $DEFS -DSOFTBR_WITH_BROWSING=1 -DSOFTBR_WITH_COVER_ART=1 -Wno-missing-field-initializers -DSOFTBR_WITH_SOURCE=0 \
    -DSOFTBR_WITH_SINK=0 $INC -c "$BTC/src/btc_l2cap_avdtp.cpp" -o "$B/norole.o"

# The source sends what upstream's sent, frame for frame.
$CXX $CXXFLAGS $INC "$T/test_source_unchanged.cpp" "$BTC/src/btc_l2cap_avdtp.cpp" "$BTC/src/btc_avrcp.cpp" \
    -o "$B/test_source_unchanged"
"$B/test_source_unchanged" > "$B/source_frames.txt"
if diff -u "$T/source_upstream_frames.txt" "$B/source_frames.txt"; then
    echo "source: every frame as upstream's ($(grep -c ' S ' "$T/source_upstream_frames.txt") frames)"
else
    echo "FAIL: the source's frames differ from upstream's"
    exit 1
fi

if command -v ffmpeg > /dev/null 2>&1; then
    echo "=== SBC decoder and encoder against ffmpeg ==="
    FF="ffmpeg -hide_banner -loglevel error -nostdin -y"
    TONES="aevalsrc=0.3*sin(2*PI*997*t)+0.1*cos(2*PI*3120*t)|0.25*sin(2*PI*1480*t)"
    compare() { # name, options of our decoder, ffmpeg's input options
        "$B/test_sbc_dec" $2 decode "$B/$1.sbc" "$B/$1.ours.pcm"
        $FF $3 -i "$B/$1.sbc" -f s16le "$B/$1.ffmpeg.pcm"
        printf '  %s: ' "$1"
        "$B/test_sbc_dec" compare "$B/$1.ours.pcm" "$B/$1.ffmpeg.pcm"
    }
    # Name, rate, channels, bit rate, and the delay allowed: with a short one ffmpeg's encoder takes 4 subbands.
    for s in "ff_229k 44100 2 229k 0.013" "ff_300k 44100 2 300k 0.013" "ff_4sb 48000 2 200k 0.002" \
             "ff_mono 16000 1 64k 0.013" "ff_32k 32000 2 180k 0.005"; do
        set -- $s
        $FF -f lavfi -i "$TONES:s=$2:d=2" -ac "$3" -c:a sbc -b:a "$4" -sbc_delay "$5" -f sbc "$B/$1.sbc"
        compare "$1" "" "-f sbc"
    done
    $FF -f lavfi -i "$TONES:s=16000:d=2" -ac 1 -c:a sbc -msbc 1 -f sbc "$B/ff_msbc.sbc"
    compare ff_msbc "-msbc" "-f sbc"
    "$B/test_sbc_dec" encode "$B/ours.sbc"
    compare ours "" "-f sbc"
fi
