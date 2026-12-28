#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Build and run the stream fuzz targets with libFuzzer, ASan and UBSan.
#   run.sh [seconds per target, default 60] [target ...]
#   run.sh --replay <target> <file>...
# Targets: rfcomm hfp voice_link voice_codec air, and engine when fuzz_engine.c is present.
# Outputs: build/bin, build/seeds, build/corpus, build/crashes, build/logs next to this script.
set -u

T=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
W=$(CDPATH= cd -- "$T/../../.." && pwd)
BTC=$W/third_party/softbr/p4_bt_classic
BR=$W/third_party/softbr/br_ll
D=$T/build

normalize() {
    n=$1
    case "$n" in
    *.c) n=${n##*/}; n=${n%.c} ;;
    esac
    case "$n" in
    fuzz_*) n=${n#fuzz_} ;;
    esac
    printf '%s\n' "$n"
}

target_setup() {
    name=$1
    src=$T/fuzz_$name.c
    if [ ! -f "$src" ]; then
        echo "unknown target: $name (no $src)" >&2
        exit 2
    fi
    defs=
    inc=
    libsrc=
    wrap=
    case "$name" in
    rfcomm)
        defs="-DSBC_ENC_FIXED=1"
        inc="-I$W/src -I$BTC/src -I$BTC/include -I$BR"
        libsrc="$W/src/rfcomm.c"
        ;;
    hfp)
        defs="-DSBC_ENC_FIXED=1"
        inc="-I$W/src -I$BTC/src -I$BTC/include -I$BR"
        libsrc="$W/src/hfp.c"
        ;;
    voice_link)
        defs="-DSBC_ENC_FIXED=1"
        inc="-I$W/src -I$BTC/src -I$BTC/include -I$BR"
        libsrc="$W/src/voice_link.c $W/src/rfcomm.c $W/src/hfp.c"
        ;;
    voice_codec)
        defs="-DSBC_ENC_FIXED=1"
        inc="-I$W/src -I$BTC/src -I$BTC/include -I$BR"
        libsrc="$W/src/voice_codec.c"
        ;;
    air)
        defs="-DSOFTBR_WITH_SECURE_CONNECTIONS=1"
        inc="-I$BR"
        libsrc="$BR/br_air.c $BR/br_fast.c $BR/br_proto.c"
        ;;
    engine)
        defs="-DSOFTBR_WITH_ROLE_SWITCH=1 -DSOFTBR_WITH_SECURE_CONNECTIONS=1"
        inc="-I$BR"
        libsrc="$BR/br_proto.c $BR/br_hop.c $BR/br_air.c $BR/br_fast.c $BR/br_crypto.c $BR/br_aes.c \
                $BR/br_engine.c $BR/br_slave.c $BR/br_sco.c"
        wrap="-Wl,--wrap=br_air_build_packet_tx -Wl,--wrap=br_air_build_sync_tx"
        wrap="$wrap -Wl,--wrap=br_fast_tx_set_header -Wl,--wrap=br_air_tx_to_bitstream"
        ;;
    *)
        echo "unknown target: $name" >&2
        exit 2
        ;;
    esac
}

replay_target() {
    name=$1
    shift
    if [ $# -lt 1 ]; then
        echo "usage: $0 --replay <target> <file>..." >&2
        exit 2
    fi
    target_setup "$name"
    mkdir -p "$D/bin"
    bin=$D/bin/replay_$name
    if ! gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
        $defs $inc "$T/standalone_main.c" "$src" $libsrc $wrap -lm -o "$bin"; then
        echo "replay build failed: $name" >&2
        exit 1
    fi
    "$bin" "$@"
    exit $?
}

if [ "${1:-}" = "--replay" ]; then
    shift
    if [ $# -lt 1 ]; then
        echo "usage: $0 --replay <target> <file>..." >&2
        exit 2
    fi
    name=$(normalize "$1")
    shift
    replay_target "$name" "$@"
fi

SECS=${1:-60}
case "$SECS" in
*[!0-9]*|'')
    echo "seconds per target must be a non-negative integer" >&2
    exit 2
    ;;
esac
if [ $# -gt 0 ]; then
    shift
fi

names=
if [ $# -gt 0 ]; then
    for arg in "$@"; do
        name=$(normalize "$arg")
        case " $names " in
        *" $name "*) ;;
        *) names="$names $name" ;;
        esac
    done
else
    for name in rfcomm hfp voice_link voice_codec air engine; do
        if [ -f "$T/fuzz_$name.c" ]; then
            names="$names $name"
        fi
    done
fi
if [ -z "$names" ]; then
    echo "no targets found" >&2
    exit 2
fi

mkdir -p "$D/bin" "$D/logs"

for name in $names; do
    target_setup "$name"
    bin=$D/bin/fuzz_$name
    case "$src" in
    *.cpp|*.cc|*.cxx)
        if ! clang++ -std=c++17 -g -O1 -fsanitize=fuzzer,address,undefined \
            -fno-sanitize-recover=all $defs $inc "$src" $libsrc $wrap -lm -o "$bin"; then
            echo "build failed: $name" >&2
            exit 1
        fi
        ;;
    *)
        if ! clang -std=c11 -g -O1 -fsanitize=fuzzer,address,undefined \
            -fno-sanitize-recover=all $defs $inc "$src" $libsrc $wrap -lm -o "$bin"; then
            echo "build failed: $name" >&2
            exit 1
        fi
        ;;
    esac
done

if ! python3 "$T/seeds.py" "$D" >/dev/null; then
    echo "seeds.py failed" >&2
    exit 1
fi

any_crash=0
for name in $names; do
    bin=$D/bin/fuzz_$name
    corpus=$D/corpus/$name
    seeds=$D/seeds/$name
    crashes=$D/crashes/$name
    log=$D/logs/$name.log
    mkdir -p "$corpus" "$crashes"
    if [ -d "$seeds" ]; then
        for s in "$seeds"/*; do
            [ -f "$s" ] || continue
            b=${s##*/}
            cp "$s" "$corpus/$b"
        done
    fi
    case "$name" in
    rfcomm) max_len=4096 ;;
    hfp) max_len=2048 ;;
    voice_link) max_len=4096 ;;
    voice_codec) max_len=2048 ;;
    air) max_len=2048 ;;
    engine) max_len=4096 ;;
    *) max_len=2048 ;;
    esac
    oldlist="|"
    for f in "$crashes"/*; do
        [ -f "$f" ] || continue
        oldlist="$oldlist${f##*/}|"
    done
    # the engine's simulator talks on stdout
    "$bin" -max_total_time="$SECS" -timeout=10 -max_len="$max_len" -print_final_stats=1 -close_fd_mask=1 \
        -artifact_prefix="$crashes/" "$corpus" >"$log" 2>&1
    rc=$?
    artifact=
    if [ "$rc" -ne 0 ]; then
        for f in "$crashes"/*; do
            [ -f "$f" ] || continue
            b=${f##*/}
            case "$oldlist" in
            *"|$b|"*) ;;
            *) artifact=$f; break ;;
            esac
        done
        if [ -z "$artifact" ]; then
            newest=$(ls -t "$crashes" 2>/dev/null | head -n 1)
            if [ -n "$newest" ]; then
                artifact=$crashes/$newest
            else
                artifact=$log
            fi
        fi
    fi
    runs=$(sed -n 's/^stat::number_of_executed_units: *//p' "$log" | tail -n 1)
    if [ -z "$runs" ]; then
        runs=$(sed -n 's/^Done \([0-9][0-9]*\) runs.*/\1/p' "$log" | tail -n 1)
    fi
    if [ -z "$runs" ]; then
        runs=$(sed -n 's/^#\([0-9][0-9]*\).*/\1/p' "$log" | tail -n 1)
    fi
    cov=$(sed -n 's/.*cov: *\([0-9][0-9]*\).*/\1/p' "$log" | tail -n 1)
    ft=$(sed -n 's/.*ft: *\([0-9][0-9]*\).*/\1/p' "$log" | tail -n 1)
    [ -n "$runs" ] || runs=0
    [ -n "$cov" ] || cov=0
    [ -n "$ft" ] || ft=0
    if [ "$rc" -eq 0 ]; then
        printf '%s: OK runs=%s cov=%s ft=%s\n' "$name" "$runs" "$cov" "$ft"
    else
        printf '%s: CRASH %s runs=%s cov=%s ft=%s\n' "$name" "$artifact" "$runs" "$cov" "$ft"
        any_crash=1
    fi
done

exit "$any_crash"
