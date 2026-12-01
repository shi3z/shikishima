#!/bin/bash
# MoE tile class sweep on GPU 1 (independent experiment)
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts; B=/data/inkling/target_w/release; L=/data/inkling/build_exp144
export XIK_MKQ=1 XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64
for cls in -1 0 1 2 3 4; do
  env XIK_P3CLS=$cls XI_WIDTH_REPS=5 timeout 900 ./rundev.sh 1 $L $B/xi-run model "$(cat $P/std.txt)" 1 --width-profile 16,24,32,48,64,128,256 2> p1/cls$cls.txt > /dev/null
  echo "cls $cls: $(grep WIDTH p1/cls$cls.txt | awk '{printf "%s:%.1f ",$2,$3}')"
done
