#!/bin/bash
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts; B=/data/inkling/target_w/release; L=/data/inkling/build_exp138
export ZE_AFFINITY_MASK=0 XIK_MKQ=1 XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64
for tb in 0 2 4 8; do
  env XIK_ATTN_TB=$tb XI_WIDTH_REPS=7 timeout 900 ./rundev.sh 0 $L $B/xi-run model "$(cat $P/std.txt)" 1 --width-profile 2,4,8,16,32,64,128,256 2> p1/wtb$tb.txt > /dev/null; echo "tb $tb $?"
done
