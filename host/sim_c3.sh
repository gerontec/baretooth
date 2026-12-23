#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
# runs sim_c3 over the upstream scenarios with the given model options; prints one line per scenario
# usage: sim_c3.sh [model options...]
cd "$(dirname "$0")"
fails=0
for a in "" no-3-slot no-3-slot-poll-ack outage busy-radio slices 3-slot-fade no-3-slot-long; do
  r=$(./build/sim_c3 $a "$@" 2>&1)
  line=$(echo "$r" | grep -E 'SIM (PASS|FAIL)' | head -1 | cut -c1-140)
  echo "[${a:-base}] $line"
  echo "$r" | grep -q 'SIM PASS' || { fails=$((fails + 1)); echo "$r" | grep '^model' | sed 's/^/    /'; }
done
echo "failed: $fails"
exit $fails
