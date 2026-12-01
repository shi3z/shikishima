#!/bin/bash
# usage: orc.sh <dev> <out> <extra env...> : oracle trace of the code prompt (drafts + confidences) for bit-comparison of the drafter
DEV=$1; OUT=$2; shift 2
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts
env XIK_MKQ=1 XIK_TOP2=1 XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64 XI_MAX_COPY=63 "$@" timeout 900 ./rundev.sh $DEV /data/inkling/build_exp144 /data/inkling/target_w/release/xi-run model "$(cat $P/code.txt)" 256 --oracle $OUT > /dev/null 2> $OUT.log; echo "$OUT $?"
