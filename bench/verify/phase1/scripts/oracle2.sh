#!/bin/bash
# usage: oracle2.sh <dev> <names...> : oracle traces with copy proposals up to 255 tokens (XI_MAX_TOKENS=256, prefill chunk 64)
DEV=$1; shift
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts
B=/data/inkling/target_w/release/xi-run; L=/data/inkling/build_exp138
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
for t in "$@"; do
  env XIK_MKQ=1 XIK_TOP2=1 XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64 XI_MAX_COPY=255 XI_DUMP_PLAIN=sched/c2/$t.oplain.ids timeout 900 ./rundev.sh $DEV $L $B model "$(cat $P/$t.txt)" 256 --oracle sched/c2/$t.oracle.json > /dev/null 2> sched/c2/$t.oracle.log
  echo "$t $?"
done
echo ORACLEDONE
