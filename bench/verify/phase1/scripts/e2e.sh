#!/bin/bash
# usage: e2e.sh <out dir> <lib> <modes> <reps> <names...>   (GPU 0 only, second GPU hidden; env of the caller is passed through)
OUT=$1; L=$2; MODES=$3; REPS=$4; shift 4
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts; B=/data/inkling/target_w/release
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23" ZE_AFFINITY_MASK=0
mkdir -p $OUT
for t in "$@"; do
 for m in $MODES; do
  case $m in
   plain) env XI_DUMP_PLAIN=$OUT/$t.plain.ids timeout 900 ./rundev.sh 0 $L $B/xi-run model "$(cat $P/$t.txt)" 256 --bench $REPS > /dev/null 2> $OUT/$t.plain.log ;;
   hybrid) env XIK_MKQ=1 XI_ROUND_LOG=$OUT/$t.hybrid.rounds XI_DUMP_HYB=$OUT/$t.hybrid.ids timeout 900 ./rundev.sh 0 $L $B/xi-run model "$(cat $P/$t.txt)" 256 --bench $REPS --hybrid > /dev/null 2> $OUT/$t.hybrid.log ;;
  esac
  echo "$t $m $?"
 done
done
echo E2EDONE
