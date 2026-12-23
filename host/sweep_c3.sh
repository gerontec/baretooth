#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# stage-3 sweep: one C3 radio assumption at a time (inquiry on the C6-like radio, the assumption from paging on),
# against a normal speaker and an N=1-only one. Prints a markdown table.
# The stream needs ~240 kbps for SBC 44.1 kHz bitpool 35 (the bench setting); the simulator asks 260.
cd "$(dirname "$0")"
run() {
  local label=$1; shift
  for spk in "" "--n1"; do
    r=$(./build/sim_c3 --stage3-only "$@" $spk 2>&1)
    m=$(echo "$r" | grep '^model')
    page=$(echo "$m" | sed -n 's/.*page->connected \([0-9]*\) ms.*/\1/p')
    late=$(echo "$m" | sed -n 's/.*refused late \([0-9]*\) .*/\1/p')
    full=$(echo "$m" | sed -n 's/.*full \([0-9]*\) .*/\1/p')
    kbps=$(echo "$r" | sed -n 's/^throughput \([0-9.]*\) kbps/\1/p')
    if echo "$r" | grep -q 'SIM PASS'; then
      res=pass
    else
      res="FAIL: $(echo "$r" | sed -n 's/.*SIM FAIL \[[^]]*\]: //p' | cut -c1-40)"
    fi
    printf '| %s | %s | %s | %s | %s | %s/%s |\n' "$label" "${spk:-normal}" "$res" "${page:--}" "${kbps:--}" "${late:-0}" "${full:-0}"
  done
}
echo '| C3 radio (from paging on) | speaker | result | page->conn ms | kbps | refused late/full |'
echo '|---|---|---|---|---|---|'
run 'C6-like: lead 192, 2 pairs, lat 0'
for lat in 100 200 250 300 400 600 1000; do run "completion latency $lat us" --lat $lat; done
for lat in 200 300; do run "latency $lat us, 1 pair" --lat $lat --pipe 1; done
for lead in 300 400 450 500 625 1000; do run "lead $lead us" --lead $lead; done
for g in 5 20 50 100; do run "grid $g us (peer tolerates 10)" --grid $g; done
run 'even MHz only' --even-only
echo
echo '| streaming only (after encryption) | result | kbps |'
echo '|---|---|---|'
for o in "--lat 0" "--lat 300" "--lat 600" "--lat 1000" "--lat 1500" "--lead 500" "--lead 1000"; do
  r=$(./build/sim_c3 --stream-only $o 2>&1)
  printf '| %s | %s | %s |\n' "$o" "$(echo "$r" | grep -oE 'PASS|FAIL' | head -1)" "$(echo "$r" | sed -n 's/^throughput \([0-9.]*\) kbps/\1/p')"
done
echo
echo '| paging at completion latency 400 us | result | page->conn ms |'
echo '|---|---|---|'
for sw in 18 36 64 128; do
  r=$(./build/sim_c3 --stage3-only --lat 400 --scan-win $sw 2>&1)
  printf '| speaker page scan window %s slots | %s | %s |\n' "$sw" "$(echo "$r" | grep -oE 'PASS|FAIL' | head -1)" "$(echo "$r" | sed -n 's/.*page->connected \([0-9]*\) ms.*/\1/p')"
done
echo
echo '| speaker that answers an FHS as if it were an ID (--alias) | result | page->conn ms |'
echo '|---|---|---|'
for o in "--alias" "--alias --n1" "--alias --n1 --spec 0"; do
  r=$(./build/sim_c3 --stage3-only $o 2>&1)
  printf '| %s | %s | %s |\n' "$o" "$(echo "$r" | grep -oE 'PASS|FAIL' | head -1)" "$(echo "$r" | sed -n 's/.*page->connected \([0-9]*\) ms.*/\1/p')"
done
