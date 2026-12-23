#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Regenerates br_crypto_tables.h and br_air_tables.h next to the engine sources (see gen_br_tables.c).
set -e
T=$(cd "$(dirname "$0")" && pwd)
D=$T/../third_party/softbr/br_ll
B=${TMPDIR:-/tmp}/gen_br_tables
mkdir -p "$B"
CFLAGS="-std=c11 -O1 -I$D"
OTHER="$D/br_proto.c $D/br_hop.c"
cc $CFLAGS -DGEN_CRYPTO -o "$B/gen_crypto" "$T/gen_br_tables.c" $OTHER "$D/br_air.c"
cc $CFLAGS -o "$B/gen_air" "$T/gen_br_tables.c" $OTHER "$D/br_crypto.c"
"$B/gen_crypto" > "$D/br_crypto_tables.h"
"$B/gen_air" > "$D/br_air_tables.h"
echo "wrote $D/br_crypto_tables.h and $D/br_air_tables.h"
