# usage: elim.sh <dev> "<label>|<env>" ...
DEV=$1; shift
cd /data/inkling && . ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23" XIK_MKQ=1 XIK_TOP2=1 XI_DIV_SECTIONS=2 XI_DIV_KS=2,8 XI_DIV_MSTEP=12
for c in "$@"; do
  L=${c%%|*}; EV=${c#*|}
  echo "== $L ($EV)"; env $EV timeout 1200 ./rundev.sh $DEV /data/inkling/build_exp120 /data/inkling/target_exp27/release/xi-diverge model "What are the main causes of the French Revolution?" 96 2>/dev/null | grep "T= "
done
