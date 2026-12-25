#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# Build and run the Classic host libFuzzer targets, or replay one finding with standalone_main.c.
# Usage: run.sh [seconds per target, default 60] [target ...]
#        run.sh --replay <target> <file>...
set -u

T=$(cd "$(dirname "$0")" && pwd)
W=$(cd "$T/../../.." && pwd)
BTC="$W/third_party/softbr/p4_bt_classic"
BR="$W/third_party/softbr/br_ll"
OI="$W/third_party/oi_sbc"
B="$T/build"

INC="-I$W/src -I$BTC/src -I$BTC/include -I$BR -I$OI/shim -I$OI/include"
DEFS="-DSBC_ENC_FIXED=1 -DSOFTBR_WITH_ROLE_SWITCH=1"
TARGETS="fuzz_lmp fuzz_lmp_hold fuzz_lmp_sc fuzz_pair_sc fuzz_l2cap fuzz_avrcp fuzz_media fuzz_eir fuzz_pair fuzz_oob"
TARGETS="$TARGETS fuzz_browse fuzz_browse_cover fuzz_cover fuzz_cover_items"

# Build one target. $1 target, $2 output binary, $3 fuzz|replay.
build_target() {
    t=$1
    bin=$2
    mode=$3
    if [ "$mode" = "fuzz" ]; then
        cc="${FUZZ_CC:-clang}"
        cxx="${FUZZ_CXX:-clang++}"
        san="-fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
        od="$B/obj/$t"
    else
        cc="${REPLAY_CC:-${CC:-cc}}"
        cxx="${REPLAY_CXX:-${CXX:-c++}}"
        san="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
        od="$B/replay/$t"
    fi
    mkdir -p "$od" "$(dirname "$bin")"

    cxx_srcs=""
    c_srcs=""
    oi_srcs=""
    extra=""
    case "$t" in
        fuzz_lmp_sc|fuzz_pair_sc)
            cxx_srcs="$T/${t%_sc}.cpp $BTC/src/btc_lmp.cpp $BTC/src/btc_p256.cpp $BTC/src/btc_oob.cpp"
            c_srcs="$BR/br_crypto.c $BR/br_aes.c"
            extra="-DSOFTBR_WITH_SECURE_CONNECTIONS=1 -DSOFTBR_WITH_OOB=1"
            ;;
        fuzz_lmp|fuzz_lmp_hold)
            src="$T/$t.cpp"
            if [ "$t" = "fuzz_lmp_hold" ]; then
                src="$T/fuzz_lmp.cpp"
                extra="-DBTC_RX_HOLDS_NEXT_SLOT=1"
            fi
            cxx_srcs="$src $BTC/src/btc_lmp.cpp"
            c_srcs="$BR/br_crypto.c"
            ;;
        fuzz_pair)
            cxx_srcs="$T/fuzz_pair.cpp $BTC/src/btc_lmp.cpp $BTC/src/btc_oob.cpp"
            c_srcs="$BR/br_crypto.c"
            extra="-DSOFTBR_WITH_OOB=1"
            ;;
        fuzz_oob)
            cxx_srcs="$T/fuzz_oob.cpp $BTC/src/btc_oob.cpp $BTC/src/btc_lmp.cpp"
            c_srcs="$BR/br_crypto.c"
            extra="-DSOFTBR_WITH_OOB=1"
            ;;
        fuzz_l2cap)
            cxx_srcs="$T/fuzz_l2cap.cpp $BTC/src/btc_l2cap_avdtp.cpp $BTC/src/btc_avrcp.cpp"
            ;;
        fuzz_avrcp)
            cxx_srcs="$T/fuzz_avrcp.cpp $BTC/src/btc_avrcp.cpp $BTC/src/btc_l2cap_avdtp.cpp"
            ;;
        fuzz_browse)
            cxx_srcs="$T/fuzz_browse.cpp $BTC/src/btc_browse.cpp $BTC/src/btc_ertm.cpp $BTC/src/btc_avrcp.cpp"
            cxx_srcs="$cxx_srcs $BTC/src/btc_l2cap_avdtp.cpp"
            extra="-DSOFTBR_WITH_BROWSING=1"
            ;;
        fuzz_browse_cover)
            cxx_srcs="$T/fuzz_browse.cpp $BTC/src/btc_browse.cpp $BTC/src/btc_cover.cpp $BTC/src/btc_ertm.cpp"
            cxx_srcs="$cxx_srcs $BTC/src/btc_avrcp.cpp $BTC/src/btc_l2cap_avdtp.cpp"
            extra="-DSOFTBR_WITH_BROWSING=1 -DSOFTBR_WITH_COVER_ART=1"
            ;;
        fuzz_cover_items)
            cxx_srcs="$T/fuzz_cover.cpp $BTC/src/btc_browse.cpp $BTC/src/btc_cover.cpp $BTC/src/btc_ertm.cpp"
            cxx_srcs="$cxx_srcs $BTC/src/btc_avrcp.cpp $BTC/src/btc_l2cap_avdtp.cpp"
            extra="-DSOFTBR_WITH_BROWSING=1 -DSOFTBR_WITH_COVER_ART=1"
            ;;
        fuzz_cover)
            cxx_srcs="$T/fuzz_cover.cpp $BTC/src/btc_cover.cpp $BTC/src/btc_ertm.cpp $BTC/src/btc_avrcp.cpp"
            cxx_srcs="$cxx_srcs $BTC/src/btc_l2cap_avdtp.cpp"
            extra="-DSOFTBR_WITH_COVER_ART=1"
            ;;
        fuzz_eir)
            cxx_srcs="$T/fuzz_eir.cpp"
            ;;
        fuzz_media)
            cxx_srcs="$T/fuzz_media.cpp $BTC/src/btc_media_rx.cpp"
            c_srcs="$W/src/sink_media.c $W/src/sink_jbuf.c $W/src/sbc_dec.c"
            oi_srcs="$OI/srce"
            ;;
        *)
            echo "unknown target: $t" >&2
            return 1
            ;;
    esac

    objs=""
    for f in $cxx_srcs; do
        o="$od/$(basename "$f" .cpp).o"
        $cxx -std=c++17 -g -O1 $san $DEFS $extra $INC -c "$f" -o "$o" || return 1
        objs="$objs $o"
    done
    for f in $c_srcs; do
        o="$od/$(basename "$f" .c).o"
        $cc -std=c11 -g -O1 $san $DEFS $extra $INC -c "$f" -o "$o" || return 1
        objs="$objs $o"
    done
    # The OI decoder overflows its filters on noise and shifts by 32 for a subband without bits
    # (test/sink/run.sh builds it this way); leave those out of UBSan for these files only.
    if [ -n "$oi_srcs" ]; then
        for f in "$oi_srcs"/*.c; do
            o="$od/oi_$(basename "$f" .c).o"
            $cc -std=c11 -g -O1 $san -fwrapv -fno-sanitize=shift,signed-integer-overflow $INC \
                -c "$f" -o "$o" || return 1
            objs="$objs $o"
        done
    fi
    if [ "$mode" = "replay" ]; then
        o="$od/standalone_main.o"
        $cc -std=c11 -g -O1 $san -c "$T/standalone_main.c" -o "$o" || return 1
        objs="$objs $o"
    fi
    $cxx -g -O1 $san $objs -lm -o "$bin" || return 1
}

if [ "${1:-}" = "--replay" ]; then
    shift
    if [ $# -lt 2 ]; then
        echo "usage: $0 --replay <target> <file>..." >&2
        exit 2
    fi
    t=$1
    shift
    case " $TARGETS " in
        *" $t "*) ;;
        *) echo "unknown target: $t" >&2; exit 2 ;;
    esac
    bin="$B/replay/$t/replay"
    build_target "$t" "$bin" replay || { echo "build failed: $t" >&2; exit 1; }
    exec "$bin" "$@"
fi

secs=${1:-60}
if [ $# -ge 1 ]; then
    shift
fi
if [ $# -eq 0 ]; then
    set -- $TARGETS
fi
for t in "$@"; do
    case " $TARGETS " in
        *" $t "*) ;;
        *) echo "unknown target: $t" >&2; exit 2 ;;
    esac
done

python3 "$T/seeds.py" "$B/seeds" || exit 1
for t in "$@"; do
    build_target "$t" "$B/bin/$t" fuzz || { echo "build failed: $t" >&2; exit 1; }
done

rc=0
for t in "$@"; do
    bin="$B/bin/$t"
    corpus="$B/corpus/$t"
    seeds="$B/seeds/$t"
    crashes="$B/crashes/$t"
    logs="$B/logs"
    mkdir -p "$corpus" "$crashes" "$logs"
    cp "$seeds"/* "$corpus"/ 2>/dev/null || true

    case "$t" in
        fuzz_lmp|fuzz_lmp_hold|fuzz_lmp_sc) maxlen=4865 ;;   # 1 + 256 * (op + len + 17)
        fuzz_l2cap)             maxlen=172801 ;; # 1 + 256 * (op + len16 + 672)
        *)                      maxlen=171777 ;; # 1 + 256 * (op + len16 + 668)
    esac

    before="$B/.artifacts-$t.before"
    : > "$before"
    for f in "$crashes"/*; do
        [ -f "$f" ] && basename "$f" >> "$before"
    done

    log="$logs/$t.log"
    "$bin" -max_total_time="$secs" -timeout=10 -max_len="$maxlen" -print_final_stats=1 \
        -artifact_prefix="$crashes/" "$corpus" > "$log" 2>&1
    st=$?

    runs=$(awk '/^stat::number_of_executed_units:/{r=$2} END{print r}' "$log")
    [ -n "$runs" ] || runs=$(sed -n 's/^Done \([0-9][0-9]*\) runs.*/\1/p' "$log" | tail -n 1)
    [ -n "$runs" ] || runs=0
    cov=$(sed -n 's/.*cov: *\([0-9][0-9]*\).*/\1/p' "$log" | tail -n 1)
    [ -n "$cov" ] || cov=0

    if [ "$st" -eq 0 ]; then
        echo "$t: OK (runs $runs, cov $cov)"
    else
        rc=1
        art=""
        for f in "$crashes"/*; do
            [ -f "$f" ] || continue
            b=$(basename "$f")
            if ! grep -qxF "$b" "$before"; then
                art="$f"
                break
            fi
        done
        [ -n "$art" ] || art="(no artifact, see $log)"
        echo "$t: CRASH $art (runs $runs, cov $cov)"
    fi
done
exit $rc
