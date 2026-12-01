#!/bin/bash
# exactness of wide verify passes (GPU 1 only, independent experiment)
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts; B=/data/inkling/target_w/release; L=/data/inkling/build_exp137
export XIK_MKQ=1 XIK_TOP2=1 XIK_DIAG_ROUTE=1 XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64
for t in std code; do
  env XI_DIV_SECTIONS=12 XI_DIV_KS=64,128,256 XI_DIV_MSTEP=40 timeout 1800 ./rundev.sh 1 $L $B/xi-diverge model "$(cat $P/$t.txt)" 300 > p1/exact2_$t.txt 2>&1; echo "$t s2 $?"
  env XI_DIV_SECTIONS=3 XI_DIV_BLK=128 XI_DIV_PARTIAL=1 timeout 1800 ./rundev.sh 1 $L $B/xi-diverge model "$(cat $P/$t.txt)" 256 > p1/exact3_$t.txt 2>&1; echo "$t s3 $?"
  env XI_DIV_SECTIONS=5 XI_MAX_COPY=255 timeout 1800 ./rundev.sh 1 $L $B/xi-diverge model "$(cat $P/$t.txt)" 256 > p1/exact5_$t.txt 2>&1; echo "$t s5 $?"
done
echo EXACTDONE
