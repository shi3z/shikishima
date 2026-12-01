#!/bin/bash
# verify-width profile on GPU 0 (second GPU hidden): timings, then the byte estimate per pass
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts; B=/data/inkling/target_w/release; L=/data/inkling/build_exp136
export ZE_AFFINITY_MASK=0 XIK_MKQ=1 XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64
W=2,4,8,16,24,32,48,64,96,128,160,192,224,256
env XI_WIDTH_REPS=7 timeout 900 ./rundev.sh 0 $L $B/xi-run model "$(cat $P/std.txt)" 1 --width-profile $W > /dev/null 2> p1/width_std.txt; echo "time $?"
env XI_WIDTH_REPS=1 XIK_BYTES_EST=624 XIK_BYTES_EST_LOG=p1/width_std.bytes timeout 900 ./rundev.sh 0 $L $B/xi-run model "$(cat $P/std.txt)" 1 --width-profile $W > /dev/null 2> p1/width_std_bytes.txt; echo "bytes $?"
echo WIDTHDONE
