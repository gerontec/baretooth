#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# The demuxer's tests on this computer. With AAC_DEMUX_IN=a.m4a:b.aac AAC_DEMUX_OUT=folder each file also goes through
# the packer into folder/<name>.loas, for `ffmpeg -f loas -i`.
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
SBR="$DIR/../../../components/softbr_a2dp/third_party/softbr"
BTC="$SBR/p4_bt_classic"
mkdir -p "$DIR/build"
"${CXX:-g++}" -std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -DSOFTBR_WITH_AAC=1 -I"$DIR/../main" -I"$SBR/br_ll" -I"$BTC/include" -I"$BTC/src" -I"$BTC/test/host" \
    "$DIR/test_aac_demux.cpp" "$DIR/../main/aac_demux.cpp" "$BTC/src/btc_aac.cpp" -o "$DIR/build/test_aac_demux"
"$DIR/build/test_aac_demux"
