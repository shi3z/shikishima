# Phase 1-4 data (docs/xmx-backend-study.md section 30)

- `width_table.md`, `e2e_table.md`: generated tables (`../width_report.py`, `../e2e_table.py`).
- `data/width/`: verify-width profiles (`wtb0..8` = attention block size, `width_std.*` = k_attn_p + byte log), MoE class sweep (`cls*.txt`).
- `data/timeline/`: per-kernel GPU timelines (`tl.T<w>.tl` default build; `tl4.*` with the shared-load attention; `agg.py` aggregates them).
- `data/exact/`: xi-diverge outputs (T = 2..256 single-pass exactness, rollback state, hybrid state with copy cap 255).
- `data/e2e/`: speed sweeps, 13 prompts x {A previous kernels, B new kernels, C copy cap 255, D new kernels switched off}; `.ids` are the generated tokens.
- `data/isa_verify.log`: ISA audit (`scripts/isa_verify.sh`); `data/cost2.log`: measured cost table extended to T = 256 (simulator input).
- `scripts/`: the runners used (`e2e_all.sh`, `exact_tb.sh`, `width.sh`, `tl.sh`, `oracle2.sh`, ...). Paths assume /data/inkling as in `../README.md`.

Reproduce one point: `XI_MAX_TOKENS=256 XI_PREFILL_CHUNK=64 ZE_AFFINITY_MASK=0 ./rundev.sh 0 <lib> xi-run model "<prompt>" 1 --width-profile 2,8,64,256`.
