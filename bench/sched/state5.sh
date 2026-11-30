#!/bin/bash
# usage: state5.sh <dev> names...  : xi-diverge section 5 (hybrid state vs T=1 steps) with the new scheduler
DEV=$1; shift
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts; L=/data/inkling/build_exp133
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
for t in "$@"; do
  env XIK_MKQ=1 XIK_TOP2=1 XIK_DIAG_ROUTE=1 XI_DIV_SECTIONS=5 timeout 900 ./rundev.sh $DEV $L /data/inkling/target_sim/release/xi-diverge model "$(cat $P/$t.txt)" 256 > sched/state5_$t.txt 2> sched/state5_$t.err
  echo "$t $?"
done
echo STATEDONE
