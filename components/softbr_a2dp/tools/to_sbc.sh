#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Any audio file ffmpeg reads (mp3, flac, m4a, wav, ...) to an .sbc file for softbr_a2dp_write_sbc: 44.1 kHz joint
# stereo SBC at bitpool 53, which the device re-encodes to the link's bitpool as it plays, at about a quarter of the
# work of encoding PCM. About 2.5 MB a minute.
# usage: to_sbc.sh <input> [output.sbc]
set -e
[ -n "$1" ] || { echo 'usage: to_sbc.sh <input> [output.sbc]' >&2; exit 2; }
in=$1
out=${2:-${in%.*}.sbc}
T=$(cd "$(dirname "$0")" && pwd)
S=$T/../third_party/softbr/p4_bt_classic/src
B=${TMPDIR:-/tmp}/softbr_sbc_encode
mkdir -p "$B"
if [ ! -x "$B/sbc_encode" ] || [ "$T/sbc_encode.c" -nt "$B/sbc_encode" ] || [ "$S/sbc_enc.c" -nt "$B/sbc_encode" ]; then
  cc -std=c11 -O2 -DSBC_ENC_FIXED=1 -I"$S" -o "$B/sbc_encode" "$T/sbc_encode.c" "$S/sbc_enc.c" -lm
fi
ffmpeg -hide_banner -loglevel error -i "$in" -vn -ac 2 -ar 44100 -f s16le -acodec pcm_s16le - | "$B/sbc_encode" > "$out"
echo "$out"
