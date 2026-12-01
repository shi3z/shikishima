#!/bin/bash
cd /data/inkling; ALL="code history prose repeat edit_py jsonl std reasoning_v1 code_v1 h_sqlfix h_summary h_csv h_jp"
# A: previous kernels (build_exp135), new scheduler code, copy cap 63 (xi-run default max_tokens 64)
p1/e2e.sh p1/e2e/A_old135 /data/inkling/build_exp135 "plain hybrid" 3 $ALL
# B: new kernels, cap 63
p1/e2e.sh p1/e2e/B_new144 /data/inkling/build_exp144 "plain hybrid" 3 $ALL
# C: new kernels, wide verify allowed: copy cap 255 (max_tokens 256, prefill chunk 64)
XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64 XI_MAX_COPY=255 p1/e2e.sh p1/e2e/C_cap255 /data/inkling/build_exp144 "hybrid" 3 $ALL
# D: new kernels with the two kernel changes switched off (ablation)
XIK_ATTN_TB=0 XIK_DATTN_RB=0 p1/e2e.sh p1/e2e/D_kernoff /data/inkling/build_exp144 "hybrid" 3 $ALL
echo ALLE2E
