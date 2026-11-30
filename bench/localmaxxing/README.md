# LocalMaxxing submissions (Inkling-2-Mini, one Intel Arc Pro B60)

Model page: https://www.localmaxxing.com/ja/models/thinkingmachines/Inkling-2-Mini

| run id | mode | tok/s out | prefill tok/s | TTFT ms | status | verified |
|---|---|---|---|---|---|---|
| cmx2zrcdi00m3ny01sk1fhl7e | plain greedy | 97.57 | 885.8 | 710 | APPROVED | no |
| cmx2zvdag00m6ny01kfis2lxn | hybrid speculative (copy + DSpark), adaptive scheduler + exact verify (was 182.66, then 187.71) | 244.56 | 878.1 | 715 | APPROVED | no |
| cmx300yqo00many014rg9g4li | plain greedy, canonical reasoning-v1 (lmx) | 102.2 | 917.8 | 311 | APPROVED | **yes** |
| cmx3328qh001eny011vtqiizt | plain greedy, canonical code-v1 (lmx) | 103.2 | | | APPROVED | **yes** |
| cmx3327uv0017ny011xqedee2 | hybrid, exact verify (output == plain), reasoning-v1 (lmx) | 106.9 | 915.5 | 310 | APPROVED | **yes** |
| cmx33285p001any0105eljb6s | hybrid, exact verify (output == plain), code-v1 (lmx) | 146.0 | | | APPROVED | **yes** |
| cmx3ulot9001tpc011itdr5yp | hybrid, adaptive scheduler (docs section 28), exact verify, reasoning-v1 (lmx) | 110.8 | | | APPROVED | **yes** |
| cmx3ulp2m001wpc01sgrte91m | hybrid, adaptive scheduler (docs section 28), exact verify, code-v1 (lmx) | 162.0 | | | APPROVED | **yes** |

Adaptive scheduler (2026-11-30, `raw/llamaperf_hybrid_sched.json`, `raw/patch_hybrid_sched.json`, `raw/lmx_20261130T2236*`): llamaperf
standard-1 median 244.56 tok/s (runs 243.2-245.5, one 440.9; ~217 drafted, ~203 accepted per run), lmx reasoning-v1 110.8 / code-v1 162.0
(verified). lmx prepends a random nonce to every request, so its outputs differ from the fixed-nonce prompts of `bench/sched`.

Both: llamaperf-bench 1.1.0, standard-1 workload (450-word prompt ~628 tokens, 256 new tokens, 1 warmup + 5 runs, median),
K3x weights (attention INT4, experts INT3 layers 0-19 / MXFP8, dense FP8), engine commit 46e9a82 + `xi-serve`, hardwareCost
Intel Arc Pro B60 NEW JPY 160,000 (added to the plain run by PATCH). Not verified: no canonical prompt, prompt hash, output
sample or engine timings were sent. Hybrid acceptance per measured run (server log): drafted 258-336, accepted 186-191
(copy 158-169, DSpark 17-29), plain rounds 42-50.

Output identity: with the first build the hybrid text left the plain greedy text at char 837 (`req_fixed-a`) and 1018
(`req_fixed-b`); see `raw/plain_*.txt`, `raw/spec_*.txt`. Fixed by the exact verify mode (docs/xmx-backend-study.md section 27):
`raw/canon_*_plain.txt` == `raw/canon_*_spec.txt`. All runs carry hardwareCost Intel Arc Pro B60 NEW JPY 160,000 (the API has no
cost / price-performance field of its own; `totalCost` in an earlier note was a key name invented by our own check script).

Verified runs: lmx (github.com/LottoLottoLotto/localmaxxing-cli, commit 069f848, built with Go 1.24.4)
`lmx speed-test run custom --mode remote --base-url http://127.0.0.1:8080/v1 --hf-id thinkingmachines/Inkling-2-Mini --served-model Inkling-2-Mini --quantization INT3-INT4-MXFP8 --backend xpu --hardware hardware.json --canonical-prompt <reasoning-v1|code-v1> --max-tokens 256`,
then `lmx speed-test runs edit` (hardwareCost, notes), `dry-run`, `submit` with `LMX_API_KEY` in the environment (never stored).
xi-serve returns llama.cpp-style `timings` (prompt_n / prompt_ms / predicted_n / predicted_ms, draft_n / draft_n_accepted) used as engineTimingsRaw.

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
