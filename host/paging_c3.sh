#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# paging success over 39 speaker clocks (R1 page scan: 11.25 ms every 1.28 s), current default vs the C3 policy
# (spec_adaptive + page lookahead + focus), 1 and 3 Create_Connection attempts, normal and N=1-only speakers
cd "$(dirname "$0")"
echo '| speaker | latency us | attempts | policy | connected | median ms |'
echo '|---|---|---|---|---|---|'
for spk in normal n1; do
  so=; [ $spk = n1 ] && so=--n1
  for lat in 0 250 600; do
    for att in 1 3; do
      for pol in default adaptive; do
        po=--ahead\ 0; [ $pol = adaptive ] && po=--adaptive
        line=$(./page_stats.sh 39 x --r1 $so --lat $lat --attempts $att $po)
        res=$(echo "$line" | awk -F'|' '{print $3 "|" $4}')
        printf '| %s | %s | %s | %s |%s|\n' "$spk" "$lat" "$att" "$pol" "$res"
      done
    done
  done
done
