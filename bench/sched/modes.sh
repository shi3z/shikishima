#!/bin/bash
# usage: modes.sh <dev> <bin dir> <outdir> <reps> "<modes>" names...   modes: plain copy dspark hybrid (policy from XI_SCHED in the environment)
DEV=$1; BD=$2; OUT=$3; REPS=$4; MODES=$5; shift 5
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts; L=/data/inkling/build_exp133
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
mkdir -p $OUT
for t in "$@"; do
 for m in $MODES; do
  case $m in
   plain) env XI_DUMP_PLAIN=$OUT/$t.plain.ids timeout 900 ./rundev.sh $DEV $L $BD/xi-run model "$(cat $P/$t.txt)" 256 --bench $REPS > /dev/null 2> $OUT/$t.plain.log ;;
   copy) env XIK_MKQ=1 XI_NO_DSPARK=1 XI_ROUND_LOG=$OUT/$t.copy.rounds XI_DUMP_HYB=$OUT/$t.copy.ids timeout 900 ./rundev.sh $DEV $L $BD/xi-run model "$(cat $P/$t.txt)" 256 --bench $REPS --hybrid > /dev/null 2> $OUT/$t.copy.log ;;
   dspark) env XIK_MKQ=1 XI_MAX_COPY=0 XI_ROUND_LOG=$OUT/$t.dspark.rounds XI_DUMP_HYB=$OUT/$t.dspark.ids timeout 900 ./rundev.sh $DEV $L $BD/xi-run model "$(cat $P/$t.txt)" 256 --bench $REPS --hybrid > /dev/null 2> $OUT/$t.dspark.log ;;
   hybrid) env XIK_MKQ=1 XI_ROUND_LOG=$OUT/$t.hybrid.rounds XI_DUMP_HYB=$OUT/$t.hybrid.ids timeout 900 ./rundev.sh $DEV $L $BD/xi-run model "$(cat $P/$t.txt)" 256 --bench $REPS --hybrid > /dev/null 2> $OUT/$t.hybrid.log ;;
  esac
  echo "$t $m $?"
 done
done
echo MODESDONE
