#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# connect rate over many speaker clocks: page-only runs of sim_c3 with --seed 1..N
# usage: page_stats.sh N label [sim_c3 options...]
cd "$(dirname "$0")"
n=$1; label=$2; shift 2
ok=0; inq=0; times=()
for s in $(seq 1 "$n"); do
  r=$(./build/sim_c3 --stage3-only --page-only --seed "$s" "$@" 2>&1)
  if echo "$r" | grep -q 'SIM PASS'; then
    ok=$((ok + 1))
    times+=("$(echo "$r" | sed -n 's/.*page->connected \([0-9]*\) ms.*/\1/p')")
  elif echo "$r" | grep -q 'GIAC Inquiry'; then
    inq=$((inq + 1))
  fi
done
med=-
if [ ${#times[@]} -gt 0 ]; then
  med=$(printf '%s\n' "${times[@]}" | sort -n | awk '{a[NR]=$1} END {print a[int((NR + 1) / 2)]}')
fi
tried=$((n - inq))
printf '| %s | %d/%d | %s |\n' "$label" "$ok" "$tried" "$med"
