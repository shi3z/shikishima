#!/bin/bash
# usage: [EXTRA=1] run_modes.sh <dev> <libdir> <xi-run> <outdir> <tau> [reps]   (EXTRA=1 adds the near-tie fallback and the unfused exact mode)
# 5 modes x 7 prompts (6-task suite + llamaperf standard-1 in the Inkling chat format), 256 new tokens, --bench reps (first run = warm-up),
# decode-only median tok/s, acceptance / fallback counts, and the token ids of the last run (for the identity check against plain).
DEV=$1; LIBD=$2; B=$3; OUT=$4; TAU=$5; REPS=${6:-5}
HERE=$(cd $(dirname $0) && pwd)
cd /data/inkling; . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
mkdir -p $OUT
NAMES=(code history prose repeat edit_py jsonl std)
PS=("Explain how a binary search tree works and write a Python implementation with insert and search functions." "What are the main causes of the French Revolution?" "Write a short story about a lighthouse keeper who discovers a message in a bottle." "The quick brown fox jumps over the lazy dog. The quick brown fox jumps over the lazy dog. The quick brown" $'Rewrite the following Python function exactly, changing only the name of the variable total to acc.\n\ndef summarize(items):\n    total = 0\n    for item in items:\n        total += item.price * item.qty\n    return total' $'Here is a JSONL file:\n{"id": 1, "name": "alpha", "status": "pending"}\n{"id": 2, "name": "beta", "status": "pending"}\nSet every status to done.' "$(cat $HERE/prompt_llamaperf_standard1.txt)")
for i in "${!PS[@]}"; do
  t=${NAMES[$i]}
  env XI_DUMP_PLAIN=$OUT/$t.plain.ids ./rundev.sh $DEV $LIBD $B model "${PS[$i]}" 256 --bench $REPS > /dev/null 2> $OUT/$t.plain.log
  env XIK_MKQ=1 XI_NO_DSPARK=1 XI_DUMP_HYB=$OUT/$t.copy.ids ./rundev.sh $DEV $LIBD $B model "${PS[$i]}" 256 --bench $REPS --hybrid > /dev/null 2> $OUT/$t.copy.log
  env XIK_MKQ=1 XI_MAX_COPY=0 XI_DUMP_HYB=$OUT/$t.dspark.ids ./rundev.sh $DEV $LIBD $B model "${PS[$i]}" 256 --bench $REPS --hybrid > /dev/null 2> $OUT/$t.dspark.log
  env XIK_MKQ=1 XI_DUMP_HYB=$OUT/$t.hybrid.ids ./rundev.sh $DEV $LIBD $B model "${PS[$i]}" 256 --bench $REPS --hybrid > /dev/null 2> $OUT/$t.hybrid.log
  [ -n "$EXTRA" ] && env XIK_MKQ=1 XIK_TOP2=1 XI_NEARTIE=$TAU XI_DUMP_HYB=$OUT/$t.fallback.ids ./rundev.sh $DEV $LIBD $B model "${PS[$i]}" 256 --bench $REPS --hybrid > /dev/null 2> $OUT/$t.fallback.log
  # exact mode: T = 1 uses the controller / router arithmetic of T > 1 (XIK_CTL_FUSED=0 XIK_RFUSE=0), verify passes <= 16 wide (copy <= 15)
  [ -n "$EXTRA" ] && env XIK_CTL_FUSED=0 XIK_RFUSE=0 XI_DUMP_PLAIN=$OUT/$t.xplain.ids ./rundev.sh $DEV $LIBD $B model "${PS[$i]}" 256 --bench $REPS > /dev/null 2> $OUT/$t.xplain.log
  [ -n "$EXTRA" ] && env XIK_CTL_FUSED=0 XIK_RFUSE=0 XIK_MKQ=1 XI_MAX_COPY=15 XI_DUMP_HYB=$OUT/$t.xhybrid.ids ./rundev.sh $DEV $LIBD $B model "${PS[$i]}" 256 --bench $REPS --hybrid > /dev/null 2> $OUT/$t.xhybrid.log
  echo "$t done"
done
echo MODESDONE
