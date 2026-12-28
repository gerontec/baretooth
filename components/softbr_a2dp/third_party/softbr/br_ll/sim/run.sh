#!/bin/sh
# SPDX-License-Identifier: MIT
# Discrete-event Bluetooth Classic over-the-air simulator (Inquiry -> Page -> ACL -> E0 -> AFH -> DH3 Audio).
set -e
SIM_DIR=$(cd "$(dirname "$0")" && pwd)
BR_DIR=$(cd "$SIM_DIR/.." && pwd)
OUT=${TMPDIR:-/tmp}/br_ll_sim
mkdir -p "$OUT"
CFLAGS="-DSOFTBR_WITH_ROLE_SWITCH=1 -std=c11 -O1 -g -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I$BR_DIR"
SRC="$BR_DIR/br_proto.c $BR_DIR/br_hop.c $BR_DIR/br_air.c $BR_DIR/br_fast.c $BR_DIR/br_crypto.c $BR_DIR/br_aes.c $BR_DIR/br_engine.c $BR_DIR/br_slave.c $BR_DIR/br_sco.c $SIM_DIR/sim_br.c"
gcc $CFLAGS -o "$OUT/sim_br" $SRC
"$OUT/sim_br"
"$OUT/sim_br" no-3-slot
"$OUT/sim_br" no-3-slot-poll-ack
"$OUT/sim_br" outage
"$OUT/sim_br" busy-radio
"$OUT/sim_br" slices
"$OUT/sim_br" 3-slot-fade
"$OUT/sim_br" no-3-slot-long
# Local change: the same stream with parts left out (softbr_features.h), each at the full rate
for f in SOFTBR_WITH_VOICE SOFTBR_WITH_INCOMING SOFTBR_WITH_HOP_MAP SOFTBR_WITH_DIAG SOFTBR_WITH_SNIFF; do
    gcc $CFLAGS -USOFTBR_WITH_ROLE_SWITCH "-D$f=0" -o "$OUT/sim_br_$f" $SRC
    echo "$f=0:"
    "$OUT/sim_br_$f"
    "$OUT/sim_br_$f" 3-slot-fade
done
gcc $CFLAGS -DSOFTBR_WITH_SECURE_CONNECTIONS=1 -o "$OUT/sim_duplex" $BR_DIR/br_proto.c $BR_DIR/br_hop.c $BR_DIR/br_air.c $BR_DIR/br_fast.c $BR_DIR/br_crypto.c $BR_DIR/br_aes.c $BR_DIR/br_engine.c $BR_DIR/br_slave.c $BR_DIR/br_sco.c $SIM_DIR/sim_duplex.c
"$OUT/sim_duplex" --quiet
"$OUT/sim_duplex" --quiet --loss 5 --drift 40 --seed 7
# Local change: Sniff mode, either side as the central: 500 ms as phones have it, one packet a meeting, 250 ppm both ways,
# lost packets, the C3 and the clock's wrap
"$OUT/sim_duplex" --quiet --sniff 800 4 1
"$OUT/sim_duplex" --quiet --sniff 800 1 4 --loss 0
"$OUT/sim_duplex" --quiet --sniff 800 4 1 --loss 5 --drift 250 --seed 2
"$OUT/sim_duplex" --quiet --sniff 1344 1 0 --loss 5 --drift -250 --seed 3
"$OUT/sim_duplex" --quiet --sniff 24 1 0 --c3 --clock-start 0xFF000000
"$OUT/sim_duplex" --quiet --sniff 200 100 40 --c3-periph --clock-start 0x7FFF0000
"$OUT/sim_duplex" --quiet --sniff 600 4 8 --clk 0x07FF0000
"$OUT/sim_duplex" --quiet --sniff 600 4 8 --clk 0x0FFF0000 --loss 10 --seed 4
