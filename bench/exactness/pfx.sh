DEV=$1; LIB=$2
cd /data/inkling && . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
B=/data/inkling/target_exp27/release/xi-run; D=${SCRATCH:-/tmp/xik}
NAMES=(code history prose repeat edit_py jsonl std)
PS=("Explain how a binary search tree works and write a Python implementation with insert and search functions." "What are the main causes of the French Revolution?" "Write a short story about a lighthouse keeper who discovers a message in a bottle." "The quick brown fox jumps over the lazy dog. The quick brown fox jumps over the lazy dog. The quick brown" $'Rewrite the following Python function exactly, changing only the name of the variable total to acc.\n\ndef summarize(items):\n    total = 0\n    for item in items:\n        total += item.price * item.qty\n    return total' $'Here is a JSONL file:\n{"id": 1, "name": "alpha", "status": "pending"}\n{"id": 2, "name": "beta", "status": "pending"}\nSet every status to done.' "$(cat $D/prompt_std.txt)")
for i in "${!PS[@]}"; do
  XI_DUMP_PLAIN=$D/pf0_$DEV.ids ./rundev.sh $DEV $LIB $B model "${PS[$i]}" 256 --bench 1 2>/dev/null >/dev/null
  XIK_PREFILL_EXACT=1 XI_DUMP_PLAIN=$D/pf1_$DEV.ids ./rundev.sh $DEV $LIB $B model "${PS[$i]}" 256 --bench 1 2>/dev/null >/dev/null
  echo "${NAMES[$i]} $(python3 -I -c "
a=open('$D/pf0_$DEV.ids').read().split(','); b=open('$D/pf1_$DEV.ids').read().split(',')
k=next((i for i in range(min(len(a),len(b))) if a[i]!=b[i]),None); print('fast prefill == exact prefill (256 tokens)' if k is None else f'first different token {k}')")"
done
