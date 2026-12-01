#!/bin/bash
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
P=/home/shi3z/shikishima/xeinkling/bench/sched/prompts; B=/data/inkling/target_w/release; L=${LIB:-/data/inkling/build_exp138}
export XIK_ATTN_TB=${TB:-0} ZE_AFFINITY_MASK=0 XIK_MKQ=1 XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64 XIK_PROFILE=1 XI_TL_PREFIX=p1/tl${TB:-0}
timeout 900 ./rundev.sh 0 $L $B/xi-run model "$(cat $P/std.txt)" 1 --verify-timeline ${WIDTHS:-1,8,16,32,64,128,256} > /dev/null 2> p1/tl.txt; echo done $?
