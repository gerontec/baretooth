#!/bin/sh
# SPDX-License-Identifier: MIT
# Soft-BR engine host unit tests: gcc C11, -Wall -Wextra -Werror, ASan + UBSan.
set -e
D=$(cd "$(dirname "$0")/.." && pwd)
B=${TMPDIR:-/tmp}/br_ll_test
mkdir -p "$B"
CFLAGS="-DSOFTBR_WITH_ROLE_SWITCH=1 -DSOFTBR_WITH_SECURE_CONNECTIONS=1 -std=c11 -O1 -g -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I$D"
SRC="$D/br_proto.c $D/br_hop.c $D/br_air.c $D/br_fast.c $D/br_crypto.c $D/br_aes.c $D/br_engine.c $D/br_slave.c $D/br_sco.c"
rc=0
for t in test_bits test_air test_hop test_crypto test_engine test_fast_paths test_sniff test_enc_hold test_late_report test_ccm; do
	[ -f "$D/test/$t.c" ] || continue
	gcc $CFLAGS -o "$B/$t" "$D/test/$t.c" $SRC || { echo "BUILD FAIL $t"; exit 2; }
	if ! "$B/$t"; then rc=1; fi
done
if [ $rc -eq 0 ]; then echo "ALL PASS"; else echo "FAILURES"; fi
exit $rc
