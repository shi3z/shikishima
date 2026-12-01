#!/bin/bash
# Single-B60 verification of the llamaperf hybrid result and old / new scheduler A/B (docs/xmx-backend-study.md section 29).
# usage: run_all.sh <out dir> [stages]       stages (default all): serve xirun diag
# Every engine process runs on the B60 at PCI 0000:03:00.0 with the second B60 (0000:08:00.0) hidden from the process at the
# Level Zero driver level (ZE_AFFINITY_MASK=0) and from SYCL (ONEAPI_DEVICE_SELECTOR=level_zero:0). Both GPUs are monitored the
# whole time (gpustat: VRAM, GT busy = 1 - C6 residency, frequency, card power), the engine process by procstat (opened /dev/dri
# nodes, xe fdinfo per client: pdev, engine cycles, VRAM; CPU time). Every GPU wait is bounded (timeouts on every command).
# Environment: /data/inkling with model/, k3env.sh, rundev.sh (bench/localmaxxing/README.md), libxik builds and Rust targets below.
set -u
OUT=$1; STAGES=${2:-"serve xirun diag"}
R=/home/shi3z/shikishima/xeinkling; V=$R/bench/verify; P=$R/bench/sched/prompts
LIB=${LIB:-/data/inkling/build_exp135}          # this commit's kernels (+ diagnostics, off unless enabled)
LIBD=${LIBD:-/data/inkling/build_exp136}        # same kernels, byte-estimate split by attention (used only by the diag stage)
LIB0=${LIB0:-/data/inkling/build_exp133}        # same kernels without the diagnostic code (commit 122b834)
LIBORIG=/data/inkling/build_exp131; SERVEORIG=/data/inkling/target_exp27/release/xi-serve   # binaries of the 187.71 run
BIN=${BIN:-/data/inkling/target_sched/release}
cd /data/inkling; mkdir -p $OUT
. ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
export ZE_AFFINITY_MASK=0 XIK_MKQ=1
echo "gpustat_t0 $(date +%s.%N)" > $OUT/gpustat_t0
ZES_ENABLE_SYSMAN=1 timeout 7200 ./gpustat 250 7200 > $OUT/gpustat_all.txt &
GS=$!
log() { echo "$(date +%T) $*" | tee -a $OUT/progress.log; }

# serve <name> <lib> <xi-serve> [env...]: llamaperf-bench standard-1 (1 warmup + 5 runs) against xi-serve on GPU 0
serve() {
  local n=$1 lib=$2 sv=$3; shift 3
  log "serve $n"
  env XI_SPEC=1 XI_ROUND_LOG=$OUT/$n.rounds "$@" timeout 1200 ./rundev.sh 0 $lib $sv /data/inkling/model 8080 > $OUT/$n.server.log 2>&1 &
  local fl=$! pid=""
  for i in $(seq 1 120); do grep -q listening $OUT/$n.server.log && break; sleep 2; done
  pid=$(pgrep -n -x xi-serve)   # the engine process itself (rundev.sh execs flock, which forks the engine)
  python3 $V/procstat.py $pid 0.5 $OUT/$n.proc.jsonl &
  local ps=$!
  echo "start $(date +%s.%N)" > $OUT/$n.window
  timeout 900 npx --yes llamaperf-bench@1.1.0 --endpoint http://localhost:8080/v1 --json > $OUT/$n.llamaperf.json 2> $OUT/$n.llamaperf.err
  echo "end $(date +%s.%N)" >> $OUT/$n.window
  kill $pid 2>/dev/null; wait $fl 2>/dev/null; wait $ps 2>/dev/null
  while pgrep -x xi-serve > /dev/null; do sleep 1; done
  log "serve $n done: $(python3 -c "import json;print(json.load(open('$OUT/$n.llamaperf.json'))['median']['genTps'])" 2>/dev/null)"
}
# xirun <name> <lib> <reps> [env...]: xi-run std prompt, 256 tokens, hybrid, decode-only median of reps (+1 warmup)
xirun() {
  local n=$1 lib=$2 reps=$3; shift 3
  log "xirun $n"
  env XI_ROUND_LOG=$OUT/$n.rounds XI_DUMP_HYB=$OUT/$n.ids "$@" timeout 900 ./rundev.sh 0 $lib $BIN/xi-run model "$(cat $P/std.txt)" 256 --bench $reps --hybrid > /dev/null 2> $OUT/$n.log &
  local fl=$!; sleep 3; local pid=$(pgrep -n -x xi-run)
  echo "start $(date +%s.%N)" > $OUT/$n.window
  [ -n "$pid" ] && python3 $V/procstat.py $pid 0.5 $OUT/$n.proc.jsonl
  wait $fl; echo "end $(date +%s.%N)" >> $OUT/$n.window; log "xirun $n: $(grep -o 'decode-only median [0-9.]*' $OUT/$n.log)"
}

if [[ " $STAGES " == *" serve "* ]]; then
  serve orig_old   $LIBORIG $SERVEORIG XIK_DEVINFO=1                       # exact binaries of the 187.71 measurement (old scheduler, copy <= 31)
  serve old31      $LIB $BIN/xi-serve XIK_DEVINFO=1 XI_SCHED=old XI_MAX_COPY=31
  serve old63      $LIB $BIN/xi-serve XIK_DEVINFO=1 XI_SCHED=old XI_MAX_COPY=63
  serve new31      $LIB $BIN/xi-serve XIK_DEVINFO=1 XI_MAX_COPY=31
  serve new63      $LIB $BIN/xi-serve XIK_DEVINFO=1                        # = the 244.56 configuration
  serve new63_nodiag $LIB0 $BIN/xi-serve                                  # no diagnostic code in the library, nothing enabled
fi
if [[ " $STAGES " == *" xirun "* ]]; then
  env XI_DUMP_PLAIN=$OUT/plain.ids timeout 900 ./rundev.sh 0 $LIB $BIN/xi-run model "$(cat $P/std.txt)" 256 --bench 5 > /dev/null 2> $OUT/plain.log
  log "plain: $(grep -o 'decode-only median [0-9.]*' $OUT/plain.log)"
  xirun x_old31 $LIB 5 XI_SCHED=old XI_MAX_COPY=31
  xirun x_old63 $LIB 5 XI_SCHED=old XI_MAX_COPY=63
  xirun x_new31 $LIB 5 XI_MAX_COPY=31
  xirun x_new63 $LIB 5
  xirun x_new63_lib0 $LIB0 5
  xirun x_new63_notrim $LIB 5 XI_SCHED_TRIM=0
  xirun x_new63_nomargin $LIB 5 XI_SCHED_MPROBE=0 XI_SCHED_GGAPHI=0
  xirun x_new63_noctx $LIB 5 XI_SCHED_CTX=0
  xirun x_new63_nodspark $LIB 5 XI_NO_DSPARK=1
  xirun x_old31_nodspark $LIB 5 XI_SCHED=old XI_MAX_COPY=31 XI_NO_DSPARK=1
fi
if [[ " $STAGES " == *" diag "* ]]; then
  # XIK_BYTES_EST: host sync per MoE call, timings of these runs are not used
  for c in "old31 XI_SCHED=old XI_MAX_COPY=31" "old63 XI_SCHED=old XI_MAX_COPY=63" "new31 XI_MAX_COPY=31" "new63" "plain"; do
    set -- $c; n=$1; shift
    if [ $n = plain ]; then
      env XIK_BYTES_EST=624 XIK_BYTES_EST_LOG=$OUT/d_plain.bytes timeout 900 ./rundev.sh 0 $LIBD $BIN/xi-run model "$(cat $P/std.txt)" 256 --bench 1 > /dev/null 2> $OUT/d_plain.log
    else
      env XIK_DEVINFO=1 XIK_BYTES_EST=624 XIK_BYTES_EST_LOG=$OUT/d_$n.bytes XI_ROUND_LOG=$OUT/d_$n.rounds XI_DUMP_HYB=$OUT/d_$n.ids "$@" timeout 900 ./rundev.sh 0 $LIBD $BIN/xi-run model "$(cat $P/std.txt)" 256 --bench 1 --hybrid > /dev/null 2> $OUT/d_$n.log
    fi
    log "diag $n done"
  done
fi
kill $GS 2>/dev/null
log ALLDONE
