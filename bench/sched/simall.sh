#!/bin/bash
# usage: simall.sh "<env cfg>..."  : mean of 8 seeds per prompt, all 13 prompts
cd /data/inkling/sched/c; S=/data/inkling/target_sim/release/xi-sim; TR="code history prose repeat edit_py jsonl std reasoning_v1 code_v1 h_sqlfix h_summary h_csv h_jp"; F=$(for t in $TR; do echo $t.oracle.json; done)
for cfg in "$@"; do printf "%-34s" "$cfg"; env XI_SIM_SEEDS=${SEEDS:-8} $cfg $S ../${COST:-cost_real.log} 63 $F | awk '{printf "%s %s | ", substr($1,1,5), $2} END {print ""}'; done
