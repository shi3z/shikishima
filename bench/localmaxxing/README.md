# LocalMaxxing submissions (Inkling-2-Mini, one Intel Arc Pro B60)

Model page: https://www.localmaxxing.com/ja/models/thinkingmachines/Inkling-2-Mini

| run id | mode | tok/s out | prefill tok/s | TTFT ms | status | verified |
|---|---|---|---|---|---|---|
| cmx2zrcdi00m3ny01sk1fhl7e | plain greedy | 97.57 | 885.8 | 710 | APPROVED | no |
| cmx2zvdag00m6ny01kfis2lxn | hybrid speculative (copy + DSpark) | 182.66 | 881.1 | 713 | APPROVED | no |

Both: llamaperf-bench 1.1.0, standard-1 workload (450-word prompt ~628 tokens, 256 new tokens, 1 warmup + 5 runs, median),
K3x weights (attention INT4, experts INT3 layers 0-19 / MXFP8, dense FP8), engine commit 46e9a82 + `xi-serve`, hardwareCost
Intel Arc Pro B60 NEW JPY 160,000 (added to the plain run by PATCH). Not verified: no canonical prompt, prompt hash, output
sample or engine timings were sent. Hybrid acceptance per measured run (server log): drafted 258-336, accepted 186-191
(copy 158-169, DSpark 17-29), plain rounds 42-50.

Output identity: on the standard-1 prompt the hybrid text left the plain greedy text at char 837 (`req_fixed-a`) and 1018
(`req_fixed-b`); see `raw/plain_*.txt`, `raw/spec_*.txt`.

## Reproduce

```bash
# server (GPU 0, K3x environment; XI_SPEC=1 for hybrid, XIK_MKQ=1 as in the hybrid benchmarks)
cd /data/inkling && . ./k3env.sh
export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
[XI_SPEC=1 XIK_MKQ=1] ./rundev.sh 0 <libxik dir> <target>/release/xi-serve /data/inkling/model 8080
# client
npx llamaperf-bench@1.1.0 --endpoint http://localhost:8080/v1 --json > out.json
# submission: POST https://www.localmaxxing.com/api/speed-tests (Bearer bhk_ key from the account, never committed)
```

`raw/` holds the llamaperf JSON, submitted payloads and responses (account fields removed).
