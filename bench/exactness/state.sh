DEV=$1; shift
cd /data/inkling && . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23" XIK_MKQ=1 XIK_TOP2=1 XIK_DIAG_ROUTE=1 XI_DIAG_PASS=1 XI_DIV_SECTIONS=34
for c in "$@"; do
  echo "== $c"; env $c timeout 2400 ./rundev.sh $DEV /data/inkling/build_exp128 /data/inkling/target_exp27/release/xi-diverge model "What are the main causes of the French Revolution?" 160 2>&1 | grep -E "verify blocks|worst slot|routing|next T=1|slot  0|slot 47|hybrid:|identical to plain|first different"
done
