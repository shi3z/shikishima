#!/bin/bash
# usage: ablate.sh <dev> names...   new scheduler: copy-only, dspark-only and hybrid ablations (13-prompt set split over two GPUs)
DEV=$1; shift
B=/data/inkling/target_sched/release
cd /data/inkling
sched/modes.sh $DEV $B sched/new3 3 "copy dspark" "$@"
XI_SCHED_CTX=0 sched/modes.sh $DEV $B sched/abl_noctx 3 "hybrid" "$@"
XI_SCHED_EXPLORE=ts XI_SCHED_GATE=ts sched/modes.sh $DEV $B sched/abl_ts 3 "hybrid" "$@"
XI_SCHED_TRIM=0 sched/modes.sh $DEV $B sched/abl_notrim 3 "hybrid" "$@"
XI_SCHED_MPROBE=0 XI_SCHED_GGAPHI=0 sched/modes.sh $DEV $B sched/abl_nomargin 3 "hybrid" "$@"
echo ABLDONE
