#!/bin/bash
# usage: oracle.sh <dev> <names...>
DEV=$1; shift
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts
B=/data/inkling/target_sched/release/xi-run; L=/data/inkling/build_exp132
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
for t in "$@"; do
  env XIK_MKQ=1 XIK_TOP2=1 XI_DUMP_PLAIN=sched/c/$t.oplain.ids timeout 600 ./rundev.sh $DEV $L $B model "$(cat $P/$t.txt)" 256 --oracle sched/c/$t.oracle.json > /dev/null 2> sched/c/$t.oracle.log
  echo "$t $?"
done
true
echo ORACLEDONE
