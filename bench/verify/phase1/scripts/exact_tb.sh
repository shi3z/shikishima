#!/bin/bash
# usage: exact_tb.sh <TB> <tag>   exactness of verify passes with XIK_ATTN_TB (GPU 1)
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts; B=/data/inkling/target_w/release; L=${LIB:-/data/inkling/build_exp144}
export XIK_MKQ=1 XIK_TOP2=1 XIK_DIAG_ROUTE=1 XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64 XIK_ATTN_TB=${TBV:-4}
for t in std code; do
  env XI_DIV_SECTIONS=12 XI_DIV_KS=2,3,5,8,16,32,64,128,256 XI_DIV_MSTEP=40 timeout 2400 ./rundev.sh 1 $L $B/xi-diverge model "$(cat $P/$t.txt)" 300 > p1/tb$2_s2_$t.txt 2>&1; echo "$t s2 $?"
  env XI_DIV_SECTIONS=3 XI_DIV_BLK=128 XI_DIV_PARTIAL=1 timeout 1800 ./rundev.sh 1 $L $B/xi-diverge model "$(cat $P/$t.txt)" 256 > p1/tb$2_s3_$t.txt 2>&1; echo "$t s3 $?"
  env XI_DIV_SECTIONS=5 XI_MAX_COPY=255 timeout 1800 ./rundev.sh 1 $L $B/xi-diverge model "$(cat $P/$t.txt)" 256 > p1/tb$2_s5_$t.txt 2>&1; echo "$t s5 $?"
done
echo EXACTDONE
