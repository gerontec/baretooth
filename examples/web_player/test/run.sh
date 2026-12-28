#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# The messages between the web page and the board, on this computer.
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$DIR/build"
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror -Wshadow -fsanitize=address,undefined -fno-sanitize-recover=all \
    "$DIR/test_web_proto.c" "$DIR/../main/web_proto.c" -o "$DIR/build/test_web_proto"
"$DIR/build/test_web_proto"
