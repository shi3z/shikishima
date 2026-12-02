# XMX (DPAS) study on Xe2 / Arc Pro B60: peak, operand paths, roofline bound, native int4 x int8 backend experiment

All numbers measured on the B60 with the stand-alone programs in `tools/xmx/` (`xmxbench.cpp`, `w4a8_check.cpp`, `w4gemm.cpp`; build with `tools/xmx/build.sh`, run under the GPU lock). Nothing here touches the engine library or XeFlash.

## 1. DPAS micro-benchmark (`xmxbench`, 1280 hardware threads = 8 per EU, ESIMD `xmx::dpas`, B operand 512 B, effective TOPS = 2 x MAC / time)

Register-resident operands (no memory traffic):

| type (B x A) | repeat count RC (tokens) | independent accumulators | TOPS |
|---|---|---|---|
| fp16 | 1 | 1 / 2 / 4 / 8 | 7.7 / 24.1 / 24.2 / 24.3 |
| fp16 | 2 | 1 / 2 / 4 / 8 | 28.7 / 48.4 / 48.6 / 48.7 |
| fp16 | 4 | 1 / 2 / 4 / 8 | 56.2 / 96.7 / 97.1 / 97.3 |
| fp16 | 8 | 1 / 2 / 4 / 8 | 74.9 / 90.0 / **97.6** / 71.0 (8 accumulators spill: 8 x 8 + 8 x 8 GRF > 128) |
| bf16 | 8 | 1 / 4 / 8 | 74.9 / 97.6 / 71.1 |
| s8 x s8 (K = 32) | 8 | 1 / 4 / 8 | 149.9 / **195.2** / 142.1 |
| s4 x s4 (K = 64) | 8 | 1 / 4 / 8 | 299.4 / **390.7** / 284.4 |
| s4 (B) x s8 (A), K = 32, B only 256 B | 8 / 4 | 8 | 158.8 / 166.1 (mixed rate is below s8 x s8) |
| hf8 x hf8, bf8 x bf8 (native FP8 DPAS, K = 32) | 8 | 8 | 142.1 / 142.3 |
| tf32 | 8 | 8 | 35.5 |
| s2 | - | - | not accepted by the compiler (operand-size static assertion) |

Findings:
* **Issue interval**: fp16 DPAS peak (97.6 TOPS) is reached with RC >= 4; RC = 1, 2 give 1/4, 1/2 of it. A DPAS instruction occupies the XMX pipe for the same time for RC <= 4, i.e. **up to 4 tokens (query rows) cost no extra XMX time**; only RC = 8 doubles the time.
* **Dependent chain**: one accumulator reaches 77 % (RC = 8) / 31 % (RC = 1) of peak; two to four independent accumulators per thread reach peak when 8 threads per EU are resident; 8 accumulators spill the 128-GRF file (no large-GRF mode is used).
* int8 doubles and int4 quadruples the fp16 peak; FP8 DPAS is accepted and runs (142 TOPS) on this device.

B operand fed from different levels (RC = 8, 4 accumulators, TOPS / B-operand bandwidth):

| source of B (512 B per DPAS) | fp16 | s8 | s4 | limit |
|---|---|---|---|---|
| registers | 97.6 | 195 | 391 | XMX |
| SLM (`slm_block_load`) | 97.4 (12.2 TB/s) | 194.7 | 389.7 | XMX (SLM not limiting at RC = 8; with RC = 1..4 SLM supplies 14-24 TB/s) |
| 4 MB region shared by all threads (L1/L2 resident) | 30.9 (3.9 TB/s) | 60.8 | 123.7 | load path |
| 2 GB random data (DRAM, thread-contiguous stream like the tile-major weight layout) | 3.62 (452 GB/s) | 7.2 | 14.5 | DRAM |

The DRAM-fed rows reach 452 GB/s (99 % of the 456 GB/s peak) with a plain contiguous stream: the tile-major layout behaviour measured in the engine. (A first run with constant data gave 1.2 TB/s: constant data is compressed by the memory system; all numbers above use incompressible data.)

## 2. Roofline bound on XMX Active for weight-streaming kernels

Every weight is used for 2 x T operations (T tokens sharing the weight). With 4-bit weights at the 456 GB/s DRAM peak, 0.9 x 10^12 weights/s: effective ops = 1.8 TOPS x T. XMX Active of the fp16 pipe is therefore bounded by:

| T | 1 | 2 | 4 | 8 | 16 | 32 |
|---|---|---|---|---|---|---|
| bound (fp16 DPAS, peak 97.6 TOPS) | 1.9 % | 3.7 % | 7.4 % | 14.8 % | 29.6 % | 59 % |
| bound (s4 x s8 DPAS, peak ~160) | 1.1 % | 2.3 % | 4.5 % | 9 % | 18 % | 36 % |

Measured (VTune, whole forward, `docs/hw-counters.md`): 0.4-0.5 % at T = 1, 2.2-3.4 % at T = 8 / 16. The T = 1 value is within 4x of its bound, and about half of the step time is not weight streaming at all (small latency-bound kernels). At T = 8 / 16 the MoE kernels see only about 1.3-2 tokens per expert (64-128 (token, expert) pairs spread over ~50-80 distinct experts), so the weight-sharing factor is far below T and the bound for MoE kernels is correspondingly lower (about 2-4 % at T = 8); dense kernels (attention, LM head) share the weights across all T tokens and can reach the bound above. **XMX Active >= 30 % at T = 16 is only possible for kernels whose weights are shared by all 16 tokens (LM head: bound 29.6 %), not for the MoE experts.**

## 3. Native int4 x int8 DPAS: operand layout (verified) and streaming GEMM experiment

`w4a8_check`: mixed-precision `dpas<8, RC, int32, int32, int32, int32, s4, s8>` (K = 32): B operand = 64 dwords, dword `(k / 8) * 16 + n` holds nibbles `K = 8 (k/8) .. +7` of output column n (two's complement), A operand dword `d` of row m holds bytes `K = 4d .. 4d + 3`: 0 of 64 results differ from the integer reference.

`w4gemm` (MoE-like streaming GEMM: 1152 threads, each one 16-row block, K = 2304, 22.6 MB of 4-bit weights + fp16 group scales per call, rotating through 8 copies so every call streams from DRAM; all T tokens share the weights; roofline 49.5 us):

| T | native s4 x s8 (offline DPAS layout, int8 activations, int32 accumulate, scale per 64-K group) | expansion to fp16 (the engine's approach: shift / and / or / subtract, fp16 DPAS) |
|---|---|---|
| 1 | 51.6 us, 437 GB/s | 50.5 us, 447 GB/s |
| 2 | 50.3 us, 449 GB/s | 50.6 us, 446 GB/s |
| 4 | 50.3 us, 449 GB/s | 52.5 us, 430 GB/s |
| 8 | 50.8 us, 444 GB/s, 13.4 TOPS | 53.9 us, 419 GB/s, 12.6 TOPS |
| 16 | 52.1 us, 433 GB/s, 26.1 TOPS (16 % of the s4 x s8 peak) | 57.5 us, 393 GB/s, 23.7 TOPS (**24 % of the fp16 peak**) |

Conclusion of the experiment: with the weights streamed in a DPAS-friendly layout, **the ALU expansion is not what limits the engine's int4 kernels**: expansion reaches the DRAM roofline at T <= 8 and is only 10 % slower than the native int4 DPAS at T = 16. Native s4 x s8 would cost activation precision (int8 per 64-K group) and give at most about 10 % on the weight-GEMM part of a T = 16 pass and nothing at T = 1 .. 8; no native-format backend was merged. The engine's remaining gap to this harness (production MoE T = 8 runs at 37 % of the DRAM peak on average) comes from the routing structure (few tokens per expert, many distinct experts), launch / latency structure and the INT3 expansion, not from the DPAS operand format.

## 4. What this means for the engine

* T = 1: bound 1.9 %, measured 0.5 %: the step is limited by DRAM bytes (floor 4.8 ms of the 10.1 ms step) and by ~900 dependent small kernels; XMX throughput is irrelevant.
* T = 8 / 16: dense matrices (attention, head) share weights across the pass and run through DPAS at RC = 8 (two DPAS per B load for T = 16); the MoE expert kernels are limited by the number of distinct experts per pass.
* Free token axis: RC <= 4 costs the same XMX time as RC = 1; attention / controller streams that are processed with R = 1 today could be batched up to 4 rows at no XMX cost if the model had independent rows (the 3 GQA query heads per KV head are such rows; the 3 controller streams of the loop controller share the structure).

## 5. Native int4 x int8 DPAS integrated in the real model (attention, `XIK_W4N=1`, experimental, off by default)

`k_aq` quantises each projection input to int8 per token and 64-K group (scale amax / 127, plus the sum of the quantised values for the zero point); `w4n_r<R>` streams the asymmetric int4 weights as unsigned nibbles in the DPAS B layout (offline packed with `k_w4zpack`, `XIK_W4N` at load) and runs `dpas<u4, s8>` (`u4 x s8` layout verified against an integer reference: 0 / 64 mismatches); out = scale_w x scale_a x (acc - zero x sum_a). The same path is used for every T, so plain and verify passes stay numerically consistent.

| | K3x (fp16 expansion) | K3x + `XIK_W4N=1` |
|---|---|---|
| KL vs BF16-dense reference, 6 tasks mean (nats/token) | 0.0272 | 0.0268 |
| mean top-1 agreement | 0.958 | 0.957 |
| pass time T = 1 / 2 / 4 / 8 / 16 / 32 (ms) | 10.1 / 15.0 / 18.6 / 24.6 / 40.3 / 68.7 | 10.4 / 15.2 / 18.9 / 24.8 / 40.2 / 68.7 (T = 32 uses the FP8 path in both) |
| plain decode, 96 tokens | 96.7 tok/s | 93.8 tok/s |

Activation int8 quantisation does not change the quality (KL 0.0268 vs 0.0272) and the native instruction removes the weight-expansion ALU, but there is no end-to-end gain: T = 1 loses the extra quantisation launches (+0.3 ms), T = 8 / 16 are unchanged, as the streaming-GEMM experiment predicted (the attention GEMV is at 80 % of the DRAM roofline already). Larger T would profit (section 3, T = 64: native 127 us vs expansion 409 us), but those passes use the FP8 weights today.

## 6. Production MoE versus the streaming harness (distinct experts per pass)

`XIK_ROUTE_STATS=1` (host sync per call, diagnostic) on the `--bench-prefill` token ids (not natural text): T = 8: 26.0 distinct experts per MoE call, 2.47 tokens per used expert; T = 16: 34.7 distinct experts, 3.69 tokens per used expert (histogram of tokens per expert in the log of the run: 1: 4906, 2: 1968, 3: 1134, 4: 773, ... 8: 363 of 400 calls at T = 8). The production W3 MoE moves 26 x 3.24 MB = 84 MB per visit at T = 8 and 112 MB at T = 16 and takes about 260 us / 430 us per visit (w13 + w2): 326 GB/s (71 % of the DRAM peak) and 260 GB/s (57 %), against 360 GB/s (79 %) at T = 1. (An earlier statement of "37 %" in this file was derived from VTune's average read bandwidth, which under-counts; the bytes / time figure above is the one to use.)
The T > 1 W3 kernel split into one launch per tokens-per-expert class (`XIK_W3SPLIT=1`, with the activation prefetch enabled for R = 4) is slower (T = 8: 24.5 -> 30.0 ms, T = 16: 40.1 -> 51.2 ms), so neither the register spill nor the per-group activation loads of the R = 4 / 8 bodies are the limiting factor; the remaining distance to the roofline at T = 16 is ALU (ALU1 active 36 % on K3x, XVE stalled 34 %, SBID 30 %) and the number of distinct experts.

## 7. Concurrent kernel execution (`tools/xmx/concurrency.cpp`)

Two in-order queues of the B60 run kernels concurrently only when several compute command streamers are exposed (`ZEX_NUMBER_OF_CCS=4`): streaming kernel A 4.1 ms, latency-bound kernel B 1.0 ms, A then B in one queue 5.0 ms, A and B in two queues 3.5 ms (without the variable: 5.05 ms, serialised). The engine's L2-prefetch of the next visit's attention weights on a side queue (`XIK_AWPF=2`) is still slower with concurrency enabled (K3x plain 87.3 vs 98.9 tok/s), so it stays off.

## 8. Status of the requested work items (end of this session)

Done and measured: micro-benchmarks (DPAS peak per type / repeat count / accumulators, register / SLM / L2 / DRAM operand sources, mixed int4 x int8), roofline bound, T = 1..64 reuse-versus-effective-TOPS sweep (`w4gemm`), native u4 x s8 DPAS in the real model (`XIK_W4N`), routing statistics and MoE bandwidth decomposition (`XIK_ROUTE_STATS`), K3x hardware counters.
Not done: ISA-level hand-written software pipeline (the DPAS micro-benchmarks use the ESIMD intrinsics, not hand-written ISA), GQA query-head batching of attention, controller stream batching (the three streams use different weights per stream), expert-centric MoE rescheduling.

## 9. Batched native u4 x s8 kernel and the DSpark controller (end of the two-card session)

**Native kernel redesign** (`w4n_r<RC, NP>`): one launch handles up to 64 tokens; for each 32-K chunk the B tile (weights, 256 B) is loaded once and used by NP passes of RC = 8 tokens (K outermost, tokens innermost, NP independent accumulator sets, scale and zero-point correction per 64-K group). The activation quantiser permutes the int8 bytes inside every 8 values so that the existing pair-order int4 layout of the fp16-expansion kernel can be consumed unchanged (one weight copy serves both kernels). `XIK_W4N=1` (default): native kernel for T = 17..64 (prefill-sized passes); decode / verify (T <= 16) keep the fp16-expansion kernel and are unchanged. Pass times, K3x on one B60 (FP8 path before -> native after): T = 16 39.2 -> 37.9 ms, T = 32 68.8 -> 59.5 ms (-13.5 %), T = 64 122.0 -> 117.2 ms (-4 %); T = 1 / 8 unchanged. Output of a 62-token prefill + 24 tokens is bit-identical to the FP8 prefill path; GSM8K 0.900 / 0.900, MMLU 0.825 / 0.833, code 0.9375 / 1.000 (FP8 prefill / native prefill, 60 / 120 / 16 problems).
Not done: ISA-level scheduling of this kernel, the Grouped-GEMM MoE (the engine's pass width is 64 tokens, so MoE experts see 4 tokens each at T = 64), T = 128 (limited by `max_tokens` = 64).

**DSpark controller** (`src/spec.rs`, `XIK_CTL_OLD=1` restores the old model): the acceptance estimate is a decayed Beta posterior with an optimistic prior plus a vanishing exploration bonus (instead of an EMA from a pessimistic prior and a fixed 0.85 discount), the verification cost is a measured table over the widths 1..64 (ratio to a plain step, updated from every verification), the first plain steps move `t_plain` quickly (the first step includes warm-up: 19 ms instead of 10 ms), predicted DSpark / copy speeds are multiplied by a calibration factor (EMA of realised / predicted speed of that kind of round), copy proposals are explored every 5 rounds when long, and the cooldown after two lost DSpark rounds backs off 6 / 12 / 24 rounds instead of a fixed 24.
Hybrid decode-only tok/s (K3x, one card each, 5 repeats, mean of two runs for the new controller): code 115.1 -> 137.0 (+19 %), history 100.3 -> 100.5, prose 91.7 -> 91.4, repeat 115.8 -> 115.9, edit_py 298.7 -> 306.9, jsonl 189.6 -> 191.5; geometric mean 138.1 -> 143.1 (+3.6 %). Plain decode is unaffected.

## 10. Grouped-GEMM MoE, wider passes, counters (K3x, one B60; this is the state at the end of the session)

* `XI_MAX_TOKENS` (default 64, up to 1024) sets the widest forward pass; `--bench-prefill` measures T = 128 / 256.
* **Grouped-GEMM W3 MoE** (`moe_w3g_grp<2>`, `XIK_W3GRP=2`, used when a pass is >= 40 tokens wide, `XIK_W3GMIN`): for experts with more than 8 tokens the INT3 expansion of every weight tile is done once and applied to 16 tokens (two independent DPAS accumulator sets of 8 tokens). Bit-identical to the 8-token-chunk kernel (md5 of a generation after a 100+ token prefill equal). NP = 3 / 4 are slower (register pressure), and below T = 40 the extra launch costs more than it saves (T = 16: +14 %).
* Router GEMV `gemv_bf16_rs` now for every pass width (the old kernel was used above T = 64: 15 % of a T = 256 pass).
* Prefill pass times (ms, per pass; tok/s): T = 64 117.7 -> 108.7 (544 -> 589), T = 128 255.4 -> 195.0 (501 -> 656), T = 256 513.5 -> 378.7 (499 -> 676).
* Hardware counters (VTune, T = 256, K3x): `moe_w3g_grp<2>`: **XMX Active 12.8 %**, ALU0 12 % / ALU1 32 %, XVE Active 46 % / Stalled 35 %, SBID 35 %, 128 GRF, spill 0, ALU : DPAS = 7 : 1, SEND : DPAS = 0.6, DRAM read 203 GB/s (21 % of the pass). LM head `w4_gemv_r<12,8>`: XMX Active 12.3 %, DRAM 401 GB/s. Native attention `w4n_r<8,8>` (qkv): XMX 3.5 %, SBID 54 %, ALU : DPAS = 13 : 1 (latency-bound: only 3-4 groups of 64 K per thread). Before the grouped kernel the 8-token-chunk kernel had XMX Active 3.7-5.6 % and ALU : DPAS = 10-18 : 1.
* T = 1 side: `qr_clip` fused into the kv launch (+0.8 tok/s), router launch also converts the MLP input and builds the expert groups (+0.4 tok/s), and **kernel-argument size**: the native path's int8 activation pointers (24 B x 8 segments) were part of the arguments of the decode attention kernels; moving them into a separate struct took the plain decode from 98.4 to 99.3-100.3 tok/s on the same prompt (the same change in the opposite direction, adding 40 B of conv pointers to the argument struct, cost 1 % and was reverted together with the wo + conv epilogue it served, which also did not pay off: 97.4 vs 98.4 tok/s).

Targets not reached in this session: XMX Active >= 30 % (best 12.8 % in a real-model kernel; the roofline bound for weight-streaming kernels is derived in section 2), 200 tok/s code generation / 150 tok/s prose (plain 99-100, Hybrid 137 on code and 91 on prose), ISA-level hand scheduling (the kernels above are ESIMD intrinsics; ISA was inspected through the counters and the JIT dump, not hand-written).

## 11. Why the grouped MoE kernel reaches 198 GB/s: ablation (T = 256 pass, K3x, one B60)

`XIK_W3GABL` (timing only, wrong numbers): 1 = no INT3 expansion (the loaded dwords feed the DPAS directly), 2 = no DPAS.

| variant | pass time | grouped kernel per call | bytes / time (all 128 experts, 208 MB per call on average) |
|---|---|---|---|
| full | 378.5 ms (354.0 ms after the register restructuring below) | 1048 us | 198 GB/s |
| no expansion | 295.3 ms | 506 us | **411 GB/s = 90 % of the 456 GB/s peak** (the ceiling of exactly this access pattern) |
| no DPAS | 371.0 ms | - | - |

The DRAM access pattern (tile-major, contiguous per expert, 5k-18k threads) can run at 411 GB/s; the kernel reaches half of it because **the INT3 expansion ALU work is the limit** (about 192 ALU instructions per 16 x 128 weight tile, ALU1 32 % busy, ALU : DPAS = 7 : 1), not DRAM and not the DPAS (removing the DPAS saves 2 %). VTune's "DRAM read" column of the no-expansion run (163 GB/s) disagrees with bytes / time and should not be used for this kernel.
Changes made from this: the activations of one 32-K group are loaded one pass (8 tokens) at a time instead of all NP passes at once (live registers -8 x (NP - 1) GRF): T = 256 pass 378.7 -> 354.0 ms (723 tok/s), T = 64 108.7 -> 105.1 ms. NP = 3 / 4 stay slower in the exact kernel (spills); with the group scale folded into the fp16 operand (`XIK_W3GSF=1`, approximate, 5e-4 relative rounding of code x scale; no `ag` accumulator set) NP = 3 / 4 no longer spill but are only marginally faster (T = 256: 349 / 352 ms vs 356 ms for NP = 2), because the average expert holds about 16 tokens at T = 256 (NP = 2 already covers it). The remaining lever is the expansion cost per weight (about 0.1 ALU instruction per weight with the fp16 magic-number scheme), i.e. a cheaper 3-bit container or expansion shared across threads through SLM, not the DPAS / memory pipeline.

## 12. Kernel arguments (plain decode)

Sizes (`XIK_ARGSZ=1`): W4Args 456 B, DArgs 464 B, GArgs 464 B, CtlFArgs 392 B, MixArgs 120 B, NormArgs / ConvArgs / PairArgs 80 B, BlendArgs 152 B. Launch cost depends on the argument size: W4Args at 648 B (native-path activations in the segments) was 15 % slower than 456 B when the wo conv fields were added on top, DSeg shrunk from 592 to 464 B gave K1 +0.8 %. A compile-time segment count (one segment for wo: 64 B arguments) was slower (99.5 vs 100.3 tok/s), so it was reverted: the cost is not simply linear in the bytes.
6 tasks x 5 repeats (plain decode-only median, current build): K3x 100.25 / 100.38 / 100.21 / 100.08 / 99.51 / 99.44 (code / history / prose / repeat / edit_py / jsonl, geo-mean 100.0), K1 88.03 / 87.73 / 88.00 / 88.31 / 87.99 / 87.52 (geo-mean 87.9).

## 13. Planar INT3 experts on native u2 x s8 DPAS (`XIK_W3P`, default on): no weight expansion

Design (physical layout only; the quantised codes and the fp16 group scales are exactly those of the pre-permuted W3 format): per 32-K chunk and row three dwords: two dwords with bits 0-1 of the 32 codes (the u2 B operand, field j of dword kd = K 16 kd + j), and one dword with bit 2 of K 0..15 at the even and of K 16..31 at the odd bit positions; plane 3 operand = { Z & 0x55555555, (Z >> 1) & 0x55555555 } (3 ALU instructions per chunk instead of about 48 of the shift / bfn / subtract expansion); code = plane12 + 4 plane3, out = scale_w x scale_a x (sum a x code - 4 sum a), two u2 x s8 DPAS (K = 32) per chunk. Operand layout of u2 x s8 verified against an integer reference (0 of 64 mismatches, `tools/xmx/u2check.cpp`). Activations are int8 per token and 32-K chunk (records of 8 dwords + scale + sum, one 128 B load per group and row), produced by the router launch (T = 1) / by `k_aq` (T > 1) for the w13 input and by `k_act_q` (activation + quantisation in one launch) for the w2 input: the launch count at T = 1 is unchanged.

* Streaming harness (`tools/xmx/w4gemm.cpp`, 17 MB of 3.25 bit/weight data, T tokens share the weights): T = 1..16 at 39-46 us = 400-440 GB/s (DRAM roofline), while int4 expansion needs 52-68 us for 30 % more bytes; T = 16: 31.5 TOPS.
* Real model, pass time (ms, K3x, one B60; pre-permuted -> planar): T = 1 9.7 -> 9.7, T = 4 18.1 -> 18.1, T = 8 23.9 -> 23.3, T = 16 38.9 -> 37.3, T = 32 59.9 -> 53.5 (-10.7 %), T = 64 106.3 -> 99.4 (-6.5 %), T = 128 186.3 -> 180.5, T = 256 355.9 -> 354.4. Tile shape by pass width (`XIK_P3CLS`): 1 x 1 at T = 1, 2 x 4 up to 8 tokens, 4 x 4 above.
* Counters (T = 16, one MoE kernel call): ALU instructions 38.1 M -> 31.6 M, SEND 3.17 M -> 1.87 M, XMX instructions 1.75 M -> 2.02 M, XMX Active 4.0 -> 5.5 %, time 214 -> 197 us; T = 1: ALU 2.40 M -> 1.70 M, time 36.1 -> 35.1 us (latency-bound, SBID 27 %).
* Quality (6 tasks, KL vs BF16-dense reference): 0.0271 (pre-permuted) vs 0.0275 (planar, 64-K activation scale), GSM8K 0.900 -> 0.883, MMLU 0.825 -> 0.833, code 0.9375 -> 1.000 with the 32-K activation scale. With the 64-K activation scale GSM8K fell to 0.817 although KL was unchanged, hence the finer scale.
* Plain decode 6 tasks x 5 repeats: K3x 100.07 / 99.96 / 100.11 / 99.99 / 99.41 / 99.39 (geo-mean 99.8), K1 87.94 / 87.95 / 87.99 / 87.69 / 87.09 / 87.42. Hybrid (new controller, K3x): code 144.9, history 101.9, prose 95.9, repeat 118.2, edit_py 347.8, jsonl 198.0 (geo-mean 150.3; 143.1 before this change).

## 14. Hand-written ISA toolchain and the software-pipelined native attention GEMM (`XIK_W4NP`, default on)

**ISA toolchain (works, `tools/isa/`).** `ocloc asm` is silent and writes nothing on this driver (26.40), so the assembler is called directly: `isa_patch` links `libiga64` (platform `IGA_XE2`), assembles the text of a kernel (explicit SWSB `{$n}` / `{I@n}` / `{A@n}` annotations as printed by the disassembler) and splices the binary into the `.text.<kernel>` section of a zebin (`isa_patch -d` disassembles); `l0run` loads the patched zebin with Level Zero (`ZE_MODULE_FORMAT_NATIVE`) and launches it. Verified end to end on a kernel whose `add 1` was edited to `add 5` (output 5 6 7 8...). Offline ISA of an engine kernel: `scripts/isa.sh <name>`; add `-options '-vc-codegen -doubleGRF'` to the final `ocloc compile` to get the 256-GRF code the runtime JIT produces for `grf_size<256>` (the default offline script produces the 128-GRF code with spills, which is not what runs).

**What the ISA showed in `w4n_r` (native u4 x s8 attention GEMM, T > 16).** Per 64-K group and pass each thread issued 16 block loads of 32 B + 16 scalar loads (activation records, scale, sum) and then waited for them: SBID 54 %. With T = 64 that is ~256 SENDs per group. The loop could not be unrolled across groups (runtime `per`), so there was no register ring to prefetch into.

**Rewrite (`w4np_r`, micro-benchmark `tools/xmx/w4n_bench.cpp`, 3072 x 2304, cold weights, ms-level correct vs baseline, max |diff| / max = 2e-7):**
* activations pre-tiled per (64-K group, 8-token tile) = `[a0: 8x8 dwords][a1: 8x8 dwords][scale, sum: 8x2]`: three contiguous block loads per pass (`k_aqt`),
* `PER` (groups per thread) is a template constant, group x pass loop fully unrolled; static register rings: weights WD groups ahead, activations AD passes ahead; the wait is placed by the compiler directly in front of the first use,
* zero-point folded once per group: `acc += fa * (ws * as) - (zp * ws) * (as * sum)`,
* `grf_size<256>`,
* segment selection by constant indices (a dynamic `a.s[si]` index moved the 456 B argument struct to scratch: 324 flat loads in the ISA),
* the reduction over the KSD threads and the output stores are spread over the work-group (pass p belongs to thread p % KSD) instead of one thread doing all passes.

Micro-benchmark, us per call (baseline KSD = 12, 128 GRF): T = 16 17.2 -> 11.7-12.0, T = 32 23.0 -> 12.2, T = 64 66.9 -> 16.6 (K = 3072: 74.3 -> 18.4). Depth sweep (T = 64, KSD = 6): WD/AD = 1/2 16.6, 2/2 17.2, 2/3 16.9, 3/4 18.3, 4/6 19.9 us, deeper rings only add registers. GRF: at T = 64 the 128-GRF build spills for most configurations (21.9 us best, 144-404 us for KSD <= 4 or deep rings), 256-GRF 16.6 us; at T <= 32 128 GRF is as good (12.4 vs 12.2) because fewer registers are live and 4 more threads/EU fit. KSD = 6 gives 36/6 = 6 (K = 2304) or 8 (K = 3072) groups per thread; fewer threads than 12 per row block are better because per-thread streams become longer.

Real model (K3x, planar INT3, one B60; ms per pass, tok/s): T = 17 41.3 -> 38.4, T = 32 53.5 -> 49.4, T = 48 72.8 -> 62.0, T = 64 99.7 -> 75.2 (-25 %), T = 128 180.8 -> 130.6 (-28 %, 708 -> 980 tok/s), T = 256 354.5 -> 253.2 (-29 %, 722 -> 1011 tok/s). Quality: teacher-forced KL against the previous kernel 0.0003 nats/token, top-1 agreement 1.000 (bf16 rounding boundaries flip with the changed operation order); GSM8K 0.883, MMLU 0.842, code 15/16 (planar: 0.883 / 0.833 / 16/16).
Hybrid (6 tasks, geo-mean, 3 repeats): 150.5 -> 170.3 tok/s, but the per-task numbers move with the generated text, which changes with the last-bit differences (repeat 118 -> 304, jsonl 200 -> 154, code 144.8 -> 139, edit_py 346 -> 373): this is a different trajectory, not a kernel effect, and the geo-mean should not be read as a controlled speed-up.

**T=1 planar MoE with unrolled tile loop and deeper prefetch (`XIK_P3PD`, default off, negative result).** `moe_p3_t1<NT, PD, GRF>`: tile loop fully unrolled, weight tiles and activation records PD tiles ahead in static register rings. Plain decode (K3x, history / code, tok/s): current kernel 100.03 / 100.06; PD = 1 98.75 / 99.14, PD = 2 99.34 / 99.18, PD = 3 99.38 / 99.33, PD = 4 99.09 / 98.42, PD = 6 96.89 / 97.16; with 256 GRF PD = 2 90.23 / 90.15, PD = 4 89.57 / 89.29 (half the threads per EU). The T=1 expert stream (~370 GB/s, 81 % of DRAM peak) is not limited by prefetch depth; next candidates are K-split across threads and the attention int4 GEMV `w4z_r` (~2.1 ms/step, ~80 % of peak).

## 15. Split-K for the T=1 expert kernel, hand-written ISA on a real engine kernel, launch census

**Was ISA written by hand? Only in this section, and only as a patch of compiler output.** Everything in sections 13-14 (unrolled loops, register rings, `grf_size<256>`, record layouts) is ESIMD source restructuring, not hand-written ISA. Hand-written ISA exists in two forms: (1) `add 1 -> add 5` on a toy kernel (section 14), (2) an ISA-level rewrite of the engine kernel `w4np_r<2304, 8, 6, 1, 2>` (256 GRF): disassemble -> `swsb_strip.py` -> `epi_rewrite.py` (text transformation of 148 token blocks) -> `isa_patch -a` (IGA assembles and regenerates SWSB) -> zebin `.text` splice -> `l0w4np` (Level Zero harness, event timestamps, same arguments as the engine launch). The patched ISA is **not** loaded by the engine (no L0 / SYCL interop path was built); it exists as an experiment on the standalone harness.
* Rewrite: per (token, 64-K group) the compiler emitted `A: Y = as*ws, B: X = zw*(as*sm), C: S = as*sm (1 lane), D: X = f*Y - X, E: acc += X` (4 vector + 1 scalar instruction); rewritten to `X = zw*sm, X = f*ws - X, acc = acc + X*as` (3 vector instructions). 148 of 384 blocks rewritten (the others need register renaming because the scale registers are reloaded in between; the dependency analysis includes `send` destinations of `rd:N` registers - a first version without it produced a wrong token).
* Result (T = 64, 3072 x 2304, cold weights, L0 event time): 25.8 us -> 25.4 us (-1.5 %) for -296 instructions of 6319 (-4.7 %); output differs from the original by 1.6e-7 (max / max), no NaN. IGA auto-dependency regeneration alone (no edit) reproduces the original bit for bit at 26.3 vs 25.8 us. The kernel has ~6300 instructions per thread of which 96 are DPAS (ALU : DPAS = 65 : 1): the ALU issue rate is the limit, so an instruction-count reduction pays about one third of its share; larger gains need fewer lane operations per (token, group), not a better schedule.

**Split-K for the T=1 planar expert kernel (`XIK_P3KS`, default off, negative).** `moe_p3_t1s<KS>`: one work-group of KS threads per (expert slot, 16-row block), tiles [k NT / KS, (k+1) NT / KS) per thread, partial sums reduced in SLM, no extra launch. Plain decode (K3x, history / code, tok/s, GPU 0): KS = 1 99.74 / 99.52, 2 95.52 / 95.52, 3 91.86 / 91.65, 4 89.50 / 89.29, 6 82.28 / 82.29, 8 79.79 / 79.68, 16 63.65 / 63.62 (standard kernel: 100.0). More threads per row block only add barriers and shorten the per-thread stream; the 1152-thread grid already issues enough requests (the expert stream is ~370 GB/s).

**Launch census of one decode step (VTune, K3x, T = 1, 63 steps):** 746 launches/step. moe_p3 88 (35.1 us each, 3.09 ms), w4z_r 96 in three variants (30.6 us x 40, 13.4 x 48, 31 x 8; 2.1 ms), k_ctl_fused 48 (21.0 / 18.4 us, 0.95 ms), router_fused 48 (8.4 us), k_attn_p 48 (7.4), k_kv 48 (5.0), k_wnorm 45 (4.4), k_act_q 44 (4.0), k_conv 48 (3.1), k_combine_conv 48 (3.0), k_mix_t ~112 (2.3-5.3). Launches below ~8 us each add up to ~2.3 ms/step including their inter-kernel gaps; a persistent kernel would have to replace the grid-wide barriers that `k_ctl_fused` already uses (54 work-groups) and is the open item.

## 16. Persistent-kernel feasibility: grid-barrier and launch costs (one B60, GPU 0)

**Safety.** The first grid-barrier micro-benchmark used an unbounded spin and froze the host twice (physical reboot needed). `tools/xmx/gridbar.cpp` is now terminating by construction: each work-group leader has a total poll budget of 500 000 for the whole kernel (< 1 s, below the 5 s xe job timeout); after it is spent the leader records an error and stops waiting in all later barriers; the host refuses grids above half of the resident thread capacity (640 threads). All runs below finished with zero exhausted budgets. Any persistent kernel in the engine must follow the same rules (bounded total wait, co-residency by construction).

Grid barrier (one counter, leader polls with an atomic; per barrier, 200 barriers per launch): 2-40 work-groups x 1 thread 0.69-0.81 us, 80 x 1 1.03 us, 40 x 8 1.05 us, 80 x 4 1.50 us, 160 x 1 and 80 x 8 1.64 us, 320 x 1 4.43 us (counter contention).
Empty kernel (`tools/xmx/emptyk.cpp`): GPU duration 0.5-1.5 us, back-to-back dependent launches 2.4-2.6 us each on the in-order queue.
Engine (K3x, T = 1, `--step-timeline` under profiling): 710 kernels per step, sum of kernel durations 9.59 ms against a 10.0 ms step without profiling, i.e. about 0.4 ms of inter-kernel idle per step (the profiling run itself shows 18.7 ms wall, its idle figure is not usable).

Consequence: replacing a launch boundary by a grid barrier saves at most ~1.5 us when the phase runs on <= 80 work-groups, nothing at 160 work-groups and loses at 320. The kernels that carry the time (planar MoE 1152 threads, attention projections 6456 threads) need more threads than a co-resident persistent grid may safely use, and the small kernels sit between them in runs of 2-3 (`k_kv -> k_attn_p`, `k_combine_conv -> mix + norm`, `k_act_q` between the two expert GEMMs). Upper bound for a whole-step persistent kernel: the ~0.4 ms idle plus part of the ~1 us start-up inside ~460 small-kernel durations, about 0.5-0.8 ms of 10.0 ms (5-8 %, i.e. ~105-108 tok/s) before barrier costs and before any loss from running the large kernels at reduced occupancy. Not enough alone for 120 tok/s (8.33 ms/step).

## 17. Small-kernel fusion without grid barriers, routing correlation, real-routing prefill (one B60; GPU 0: T = 1, GPU 1: T > 1)

**`k_kv` + q / r clipping fused into the key-split attention (`k_attn_kv<4>`, `XIK_FUSE_KVA`, default off).** No inter-work-group waiting: each of the 24 head work-groups computes the new k / v of its kv head itself (the 3 heads of a kv group compute it redundantly, head hh % 3 == 0 writes the cache), clips its own q / r, uses the new k / v from SLM for the current position; extra work-groups of the same launch write the conv state. Removes one launch per visit (48 per step).
Plain decode (K3x, history / code, tok/s, GPU 0): first version 95.7 / 95.3 (4 group-wide reductions over 512 threads, and a per-key select that broke the 8-wide V prefetch), second (one barrier for the 4 sums) 95.9 / 95.8, third (new key handled outside the cache loops) 100.82 / 100.58 and 100.48 / 100.36 against 100.19 / 100.20 and 100.56 / 100.37 unfused: within noise. Greedy output identical on `code`, diverges on `history` at the ~10th token (sums over 512 instead of 128 threads change the last bit). Removing the launch does not shorten the dependent chain (conv -> norm -> attention), as already seen with the controller fusion; kept off.

**Routing correlation (6 tasks x 256 tokens, 1365 decode steps x 48 visits, recorded with `XIK_ROUTE_REC`, `tools/route_corr.py`).** Consecutive tokens share 41 % of their 8 experts at the same visit (random 6 %); the re-visits of the looped layers 6-17 share 59 % (pass 0 -> 1), 56 % (1 -> 2), 46 % (0 -> 2) within one token. The hottest 4 / 8 / 16 experts of a layer take 13.7 / 22.8 / 36.7 % of its uses (uniform 3.1 / 6.2 / 12.5 %). Reuse distances: a re-visit is 12 visits later (~300 MB of other weights streamed), the next token one full step (~1.2 GB); L2 holds ~5 experts (3.24 MB each, planar INT3 w13 + w2). Pinning the most used (layer, expert) pairs in 13 MB of L2 covers 1.65 % of the expert bytes per step. The correlation is real but the reuse distance is two orders of magnitude above the cache; it is usable only where tokens are processed together (verification passes), not for T = 1.

**Real-text prefill (409 tokens of GSM8K text in 256 + 153 chunks, real routing, GPU 1).** Pipelined native attention off / on: 592 / 446 ms (-25 %, 917 tok/s). Planar expert tile class at T > 1 (`XIK_P3CLS`): default (4 x 4 for wide passes) 446 ms = 4 x 4 forced 446 = 8 x 2 446, 4 x 2 494, 2 x 4 509, 4 x 1 603 ms: the default is the best of the measured classes on real routing.

## 18. Toward 120 tok/s without any quality change (K3x reference; one B60 per run; all waits bounded)

Every change below keeps the arithmetic of the reference: greedy output was compared token for token with the previous kernel (`cmp` of the generated text, 2-3 prompts x 200 tokens) and was identical in every row marked "identical". Plain decode in tok/s on the `history` / `code` prompts (decode-only median of 3 runs x 256 tokens; two rounds; GPU 0 or GPU 1, never both for one inference).

| change | kernel effect | E2E (history / code) | step time saved | output |
|---|---|---|---|---|
| reference (before this round) | | 100.2-100.6 / 100.2-100.4 | | |
| `k_ctl_fused`: gain / forget fp8 tiles, row scales and dest / msg rows loaded early (`XIK_CTL_PRE`, default on), issued right after grid barrier 1 (before it, the barrier's fence waited for them) | per call 17.6 -> 12.0 us (1 stream), 19.9 -> 17.0 us (3 streams); gain/forget units 3.85 / 3.45 -> 0.57 / 0.59 us | 102.2-102.6 / 102.2-102.5 (PRE=0 in the same build: 100.6-100.8) | ~0.17-0.2 ms | identical |
| same with 256 GRF and loads at kernel start | units 0.6 us, but 256 GRF made the whole kernel slower | 100.8-101.0 (PRE=0 with 256 GRF: 98.5-98.8) | | identical; not kept |
| `k_ctl_fused` phase 0: the 8 threads of a work-group share the norm of their segment (thread i computes partial i of the 8-partial tree, SLM exchange) | 1 stream 12.0 -> 11.3 us, 3 streams 17.0 -> 16.4 us | 102.6-102.85 vs 102.5-102.6 (noise) | ~0.02 ms | identical |
| phase 0: all 18 down-projection tiles issued before the norm (`XIK_CTL_P0ALL`, default off) | 11.3 / 17.0 us | 102.5-102.8 | 0 | identical; not kept |
| attention int4 GEMV (`w4z_r`) and fp8 `dgemm_t`: segment chosen by constant indices instead of a dependent search loop through the argument struct in scratch | removes the per-work-group chain of dependent scratch loads and the struct copy at start | 102.7-102.8 vs 102.0-102.2 | ~0.07 ms | identical |
| wo projection threads per row block (`XIK_W4WO_KSD` 6 / 8 / 12 / 16 / 24 / 48) | | 100.1 / 100.4 / 101.7 / 100.5 / 99.4 / 96.8 | 12 (current) is best | |
| router: L2 prefetch of the first 1 / 2 / 4 w13 tiles of the 8 chosen experts from the router's last work-group (`XIK_RPF`, default off) | the last work-group issues 108-430 prefetches per thread and ends later | 98.8 / 96.6 / 92.1 (vs 102.2) | negative | identical |
| GQA attention: one work-group per kv head, every K row / V element loaded once for its 3 query heads (`XIK_ATTN_GQA`, default off) | 24 -> 8 work-groups | 101.5 vs 102.9 | negative (less parallelism at T = 1) | identical |
| hand-edited Xe2 ISA of `w4z_r<1, 12>` loaded by the engine (`XIK_ISA_W4Z1=<zebin>`) | see below | see below | 0 | identical |

Accumulated: about 0.24 ms per step (100.4 -> ~102.9 tok/s, 9.96 -> 9.72 ms). Budget left for 120 tok/s (8.33 ms): about 1.39 ms.

**Hand-written / hand-edited ISA inside the engine.** `XIK_ISA_W4Z1=<zebin>` loads a zebin into the queue's Level Zero context (`zeModuleCreate` native, `zeKernelSetIndirectAccess`, `make_kernel_bundle` / `make_kernel`) and launches it instead of the JIT `w4z_r<1, 12>` (every T = 1 attention projection: 96 launches per step) with the same arguments (W4Args by value, bool tm, int t0, int nt). Variants, all with identical greedy output:
* offline compile of the same source, unmodified: 103.1 / 102.3, 102.9 / 102.6 (JIT 103.2 / 103.0, 102.7 / 102.8): the path itself costs nothing;
* SWSB regenerated by IGA (`isa_patch -a`) without edits: 101.9 / 101.8, 102.1 / 101.9: IGA's automatic dependency placement is ~1 % slower than the compiler's;
* edit (SBID-preserving, `w4z2/edit2.asm`): the fourth activation load of each 64-K group was issued after the first DPAS because its destination register r26 was still being written by the fp16 expansion; it was renamed to the free register r110 and moved up behind the third load (its SBID $0 is not used in between, the consumer `mov` reads r110): 102.9 / 102.9, 103.0 / 103.1 vs JIT 103.2 / 103.0, 102.7 / 102.9 - no measurable change. The same edit with IGA-generated SWSB: +0.4 % over the IGA round trip.
The kernel is not limited by that load's position: its remaining time is the DRAM stream (80 % of the peak for the 6-matrix launch) and the fixed start-up of each work-group.

**Counters.** VTune per-kernel counters for T = 1 decode (`tools/hwkern.py`, `hwt1.sh`) give the same XMX active (0.7-0.8 %), SBID stall (~33 %) and occupancy (~40 %) for every kernel: kernels of a few microseconds are shorter than the sampling interval and receive the interval average. Per-call times from the instrumentation are valid (moe_p3 35.1 us, attention projections 30.7 us, wo 13.4 us, ctl 18.2 / 13.3 us under VTune, router 8.4 us, attention 7.2 us, k_kv 5.2 us); per-kernel counters at T = 1 need a different method (repeating one kernel in a loop).

**T = 1 attention GEMV with all loads issued up front (`w4z_r1p<PER>`, `XIK_W4Z1P`, default on).** Each thread requests its whole stream (PER = 3 or 4 groups of 512 B weights, scales and activations) before the first expansion; arithmetic and order as `w4z_r<1, 12>`. A first version wrote the per-group update as `acc += ag * sf`; for PER = 3 the compiler emitted an accumulator-register `mul` / `mac` chain that produced wrong results (generated text degenerated; `XIK_W4Z1P=2` runs both kernels and compares: 8596 of 8600 outputs differed) while PER = 4 was exact. With an explicit fused multiply-add (`experimental::esimd::fma`, the operation the compiled `w4z_r` uses), 0 of 8600 / 0 of 2304 outputs differ and greedy text is identical. E2E: 103.65 / 103.65, 103.42 / 103.29 vs 102.98 / 102.88, 103.03 / 102.99 (+0.5 %, ~0.05 ms). Accumulated this round: ~0.29 ms (100.4 -> ~103.5 tok/s); left for 120 tok/s: ~1.33 ms.

`k_act_q` was not fused into the w13 epilogue: the activation uses `sycl::tanh` / `sycl::exp`, which are not available inside ESIMD kernels; the ESIMD versions differ in the last bits, so the result would not be identical.

**Planar MoE at T = 1 in isolation (`--bench-moe`, `XIK_BENCH_KINDS=2,3`, cold weights, GPU timestamps).** w13: 43.5 us for 17.3 MB = 397 GB/s (87 % of 456 GB/s, floor 37.9 us); w2: 23.8 us for 8.6 MB = 362 GB/s (79 %, floor 18.9 us). Both sit ~5 us above the DRAM floor; with 44 planar visits per step that is ~0.46 ms per step. Deeper prefetch (section 15), Split-K (15) and early L2 prefetch from the router (18) did not reduce it; the remaining part is the ramp-up and drain of a 1152-thread grid in which every thread streams the same amount and all finish together.
Two 16-row blocks per thread (`moe_p3_t1rb2`, `XIK_P3RB2`, default off; 576 threads, two streams each, identical output): w13 43.9 us, w2 24.2-24.4 us against 43.5-45.9 / 23.8-25.2 us for the standard kernel in the same session (run-to-run spread ~5 %): no gain, the stream length per thread is not the limit either.

## 19. Persistent per-slot MoE chain at T = 1 (`moe_chain`, `XIK_MOECHAIN`, default off; timing prototype, negative)

One launch replaces w13 -> `k_act_q` -> w2 for the planar layers. 576 threads (half the resident capacity), thread = (expert slot, pair of 16-row blocks); per slot: w13 rows -> store, fence, atomic count; the slot's activation records after its 72 w13 threads; w2 rows after its 36 records. Only per-slot waiting, never global. Safety: every wait has a hard per-thread poll budget with an error counter (then the thread continues: wrong numbers, guaranteed termination); co-residency by construction; data written by other cores read with L1-uncached loads. The activation in the prototype uses ESIMD exp (not identical to `k_act_q`); it was only built to measure the upside before reproducing `sycl::tanh` / `sycl::exp` bit-exactly in ESIMD (IGC's implementations were read from the ISA: range-reduced polynomial + `math.exp` + IEEE division with `math.inv` refinement).

* v1: the polling `block_load` was hoisted out of the loop by the compiler (it spun on a register; every wait ran out of budget; the run still terminated): fixed with an atomic load.
* v1 with atomic-load polling: 77.4 tok/s (all 108 threads of a slot polling one address).
* v2: work-groups of 8 aligned to slots, one poller per work-group, the others wait at the work-group barrier: 101.90 / 101.77, 101.72 / 101.79 against 103.48 / 103.52, 103.50 / 103.04 without the chain (same GPU, interleaved): -1.6 %. Zero exhausted waits.
* v3: w2 tile 0 requested before the wait: 100.1 / 100.0 (the fence after the wait also waits for those loads).

The separate launches have only ~0.15 us of GPU idle between them (`--bench-moe` PROF); the per-slot synchronisation and the 36-thread activation step cost more than the launch boundaries and the ramp they remove, even with the cheaper activation. The exact-activation version was therefore not built.

## 20. Step-level DRAM use and cross-kernel L2 prefetch (T = 1, K3x, one B60)

**Timeline of one decode step** (`XIK_PROFILE=1 XIK_TL_DUMP=<file> xi-run ... --step-timeline`: every kernel's start / end with the launching function's name; the idle between kernels is inflated by profiling and is not used): 710 kernels, 9.36 ms of kernel time against a 9.66 ms step (103.5 tok/s). Weight-streaming kernels (planar experts 88 x 35.1 us = 3.09 ms, attention int4 GEMV 96 x 20.9 us = 2.01 ms, MXFP8 experts 0.75 ms, LM head 0.56 ms): 6.40 ms for 2.35 GB = 367 GB/s (80 % of the peak while they run). All other kernels: 2.96 ms with DRAM idle (controller 0.74, mix 0.44, router 0.41, attention 0.40, k_kv 0.26, norm 0.22, act_q 0.17, combine 0.15, conv 0.14 ms). Step average 2.35 GB / 9.66 ms = 243 GB/s (53 %). 120 tok/s needs 282 GB/s (62 %).

**Cross-kernel L2 prefetch (`XIK_PFX`, default off).** The int4 attention weights of each layer are relocated into one contiguous block in use order (15.15 MB per layer: projections, then wo); kernels that do not use DRAM issue L2 prefetches (`sycl::ext::oneapi::experimental::prefetch`, fire-and-forget) of a slice of the weights the next big kernel will read: the current layer's wo from `k_kv` / `k_attn_p`, the next visit's projections from `router_fused`, `k_act_q`, `k_combine_conv` (the expert streams use L2-uncached loads, so the prefetched lines survive the MoE). Output identical.
* The prefetched data is used: next-visit projections 29.3 -> 21.0 us with 5.5 MB prefetched (VTune per-kernel time); wo 12.6 -> 5.8 us when its 4 MB were prefetched by the attention kernel.
* But a kernel does not finish before its prefetches have arrived: attention 7.4 -> 16.4 us (+4 MB), router 8.8 -> 15.8 / 14.4 us (+3 MB, prefetches issued at the start / at the end of each work-item), act_q 4.0 -> 7.5 us (+1.5 MB), combine 3.1 -> 5.2-5.7 us (+1 MB). The added time equals the transfer at ~470 GB/s, wherever the prefetches are issued: on one in-order queue the prefetch moves the transfer time from the consumer to the issuer and adds the issuer's extension.
* E2E (history / code): no prefetch 103.25 / 103.11, 103.58 / 103.47; wo only 102.3-102.9; next-visit projections 2 / 4.5 / 7.5 MB 102.0 / 101.2 / 100.4; both 100.6. Every configuration is slower.
Using the 2.96 ms of idle DRAM therefore needs the weight transfer to run concurrently with the small kernels (a second queue), not inside them.

**Concurrent prefetch on a second queue (`XIK_AWPF=2` with `ZEX_NUMBER_OF_CCS=4`).** The multi-CCS mode alone costs nothing (103.54 / 103.12, 103.29 / 103.16 vs 103.22 / 103.33, 103.40 / 103.44). Prefetching the whole next-visit attention block (15 MB) from a side queue after the MoE: 94.9 tok/s (-8 %: the transfer runs into the next projections and competes with them). Limited to the first 2 / 4 / 7 MB of the block with 256 issuing threads (`XIK_AWPF_KB`, `XIK_AWPF_THR`): 103.2 / 103.0 / 102.3 against 103.3: no gain.

## 21. T = 1 expert kernel with one struct argument (`moe_p3_isa`, `XIK_P3ISA`, default 1) and the hand-written ISA path

Built as the carrier for a hand-written ISA replacement (stable argument layout: one struct), the kernel has the arithmetic of `moe_p3_t<1, 1>` for one token per slot without the generic token loop (`for g0 < cnt`, `elist` loads, chunk arrays). Kernel time (`--bench-moe`, cold weights, GPU timestamps): w13 43.5 -> 39.3 us (397 -> 440 GB/s, 96 % of the DRAM peak), w2 23.7 -> 19.6 us (362 -> 439 GB/s, 96 %). Greedy output identical (2 prompts x 150 tokens). Plain decode (GPU 1, history / code): 107.31 / 107.31, 106.95 / 107.30 against 103.02 / 103.06, 103.01 / 103.06: +4.2 % (~0.39 ms per step). Made the default.
The same single-struct T = 1 form for the MXFP8 experts (`moe_fp8_t1`, `XIK_F8T1`, default off): identical output, 107.0-107.25 vs 107.2-107.4: no gain.

**Hand-written ISA inside the engine (`XIK_P3ISA=2 XIK_ISA_P3=<zebin>`).** The offline ISA of `moe_p3_isa` is edited and loaded instead of the JIT kernel for every T = 1 planar expert GEMM (88 launches per step): `tools/isa/moe_p3/p3_edit.py` loads each tile's two 128-B activation records one tile ahead into a second register set (r60-r63 / r64-r67, tile 0 before the loop, address = record base + t * 256), so the first DPAS of a tile no longer waits for a load issued at the start of that tile; the records buffer got 4 KB of slack for the reads past the last tile. Output identical to the JIT kernel in the full model. Kernel time: w13 / w2 = 39.3 / 19.6 us (ESIMD), 40.0 / 20.0 us (ISA round trip with IGA-generated SWSB), 40.0 / 19.9 us (hand edit, IGA SWSB). The edit is neutral against its own round trip; the IGA dependency placement costs ~0.6 us per call against the compiler's, so the ESIMD carrier stays the default. The record loads hit L1 / L2 and are hidden by the other threads of the EU.
Compact 268-B argument struct for the T = 1 attention GEMV (`w4z_r1c`, `XIK_W4C`, default off; W4Args is 456 B): identical output, 105.1 / 105.7, 105.9 / 105.6 vs 107.6 / 107.4, 107.2 / 107.3: slower (the segment fields are then selected from per-field arrays).

**Official numbers after this round (6 tasks x 5, decode-only, one B60, GPU 0, `build_exp100`):** K3x 107.49 / 107.22 / 107.31 / 107.43 / 106.96 / 106.73, geo-mean **107.19 tok/s** (9.33 ms per step; was 99.8 at the start of the T = 1 work); K1 93.27 / 93.42 / 93.22 / 93.02 / 92.82 / 92.69, geo-mean 93.07. Hybrid (K3x, GPU 1): code 145.2, history 109.4, prose 99.3, repeat 306.1, edit_py 356.6, jsonl 161.4, geo-mean 174.0 (per-task values move with the generated text; see section 14). All changes of this round are output-identical to the reference kernels. Left for 120 tok/s: 9.33 -> 8.33 ms = 1.00 ms.

## 22. Two B60 for one decode stream (no peer-to-peer DMA): cross-GPU signalling, a crash, and the CPU relay

The two cards cannot DMA to each other (`xe ... cannot be used for peer-to-peer DMA as the client and provider do not share an upstream bridge`); every exchange goes through host memory. Measurements (`tools/mgpu/`, all waits bounded):
* visibility: a GPU store reaches the CPU while the kernel runs (plain release store, ~110 us after submit); the CPU's store is seen by a GPU kernel only with an RMW (`fetch_add(0)` / ESIMD `atomic_update<add>(0)`), a plain atomic load spins on a cached value; with one context over both devices, SYCL stores / RMWs of device 0 to host USM did not become visible before the kernel ended, ESIMD L1/L2-uncached block stores did.
* GPU <-> GPU through shared host USM without CPU (`relay3`, 36 threads, uncached stores, RMW polling): round trip 10.3 us (576 floats), 16.3 us (2304 floats), correct values over 3000 rounds.
* CPU relay, ping-pong one direction at a time (`relay2`, separate contexts): 9.1 us round trip (64 floats), 79 us (2304 floats from one thread).
* CPU relay, both GPUs exchanging 1-4 rows (9-36 KB) at the same time (`relay4`, GPUs poll only their own CPU-written in-box): correct, no timeouts, but **~4.8 ms per exchange** independent of the size.

**Crash.** The engine got a two-GPU mode (`XIK_MGPU=1`: both devices in one SYCL context, the second driven by a worker thread with thread-local buffers, every state-changing C API call mirrored; plain decode with full duplication runs at 105.0 tok/s). The first full-model run with the planar MoE split (4 expert slots per device, w2 rows exchanged through shared host USM with GPU polling, budget 400 000 polls) took the host down within ~45 s (no kernel log, reboot by the hardware watchdog). The path is now behind `XIK_MGPU_SPLIT_UNSAFE` and must not be used.

**Conclusion.** The MoE split pays only if an exchange costs well below the ~26 us it saves per visit (44 exchanges per token). Direct GPU-GPU signalling through host memory reached 16 us but is the configuration that crashed the host; the safe CPU relay costs ~4.8 ms per exchange when both GPUs wait at the same time. Splitting one plain decode stream over the two cards is therefore not pursued. A second card fits workloads that synchronise rarely (e.g. the drafter of the speculative decoder on its own device, one exchange per draft round).

## 23. Faster verification passes (one B60): single-struct planar expert kernel for T > 1 (`moe_p3_isaT<RC, NP>`, `XIK_P3T`, default 2)

Hybrid budget (code task, 256 tokens): 1.91 s = DSpark rounds 1.01 s (verification of T = 8: ~25 ms each) + plain 0.68 s + drafting 0.15 s (8 %); prose: plain 2.13 s of 2.67 s (drafts rarely accepted). Moving the drafter to the second card could save at most the 8 % drafting time, so the verification pass was optimised first.
T = 8 pass (22.7 ms of kernels): planar experts 10.7 ms (88 calls, 121.6 us), MXFP8 experts 3.1 ms, attention GEMV 2.8 ms, LM head 0.6 ms. Real Hybrid verification routing: 29.4 distinct experts per call, 2.2 tokens per used expert (`XIK_ROUTE_STATS`).
The T = 1 lesson (section 21) applied to T > 1: one struct argument, up to RC tokens of a slot in one DPAS row block, NP blocks sharing each weight tile (tokens 9..16 from `elist`), same per-token arithmetic as `moe_p3_t`. Pass times (ms, K3x): T = 4 17.9 -> 17.1, T = 8 23.0 -> 21.6, T = 12 31.6 -> 28.4, T = 16 36.7 -> 32.0. Hybrid output identical (code, repeat). Hybrid 6 tasks (P3T on GPU 0 vs off on GPU 1, same build): code 143.9 -> 148.4, history 108.8 -> 109.6, prose 98.7 -> 103.6, repeat 302.1 -> 320.8, edit_py 358.3 -> 376.5, jsonl 162.2 -> 169.5.
Not kept (identical output, no gain): MXFP8 experts with a single-struct kernel per token-count class (`XIK_F8TN`): T = 4 / 8 / 16 passes 17.1 / 21.7 / 32.0 ms unchanged; attention int4 GEMV for T = 2..8 with all weight loads issued up front (`w4z_rRp`, `XIK_W4Z8P`): 13.7 / 17.2 / 21.9 / 32.3 vs 13.5 / 17.1 / 21.6 / 32.1 ms (T = 2 / 4 / 8 / 16).
Hybrid 6 tasks with the current defaults (`build_exp110`, two independent runs, GPU 0 / GPU 1): code 148.7 / 147.5, history 111.1 / 109.4, prose 104.4 / 103.6, repeat 320.9 / 321.7, edit_py 377.6 / 375.9, jsonl 164.6 / 163.7 (geo-mean ~181; was 174.0 in section 21).

## 24. MXFP8 experts: fewer expansion instructions, no K split

**Expansion.** e4m3 -> fp16 bits (value * 2^-8) per dword of four fp8 weights: previously byte split (and, shift + and), then per half `((m & 0x007F007F) << 7) | ((m & 0x00800080) << 8)` (13 instructions per dword); now `v0 = (x << 7) & 0x7F807F80`, `v1 = (x >> 1) & 0x7F807F80` (all 8 bits of bytes 0 / 2 resp. 1 / 3 in bits 7..14 of each half) and `v + (v & 0x40004000)` (the sign, now in bit 14, is carried into the empty bit 15): 8 instructions per dword, bit-identical (plain and Hybrid output identical). Pass times unchanged (T = 1 / 8 / 16: 9.0 / 21.6 / 32.1 ms): the MXFP8 expert kernel is not limited by the expansion ALU.
**Configuration sweep at T = 8 / 16 (ms):** current 21.7 / 32.1; `XIK_FP8_CFG` 2 / 3 / 4 / 5: 22.4 / 33.7, 22.1 / 33.2, 21.7 / 32.3, 22.2 / 33.1; prefetch `XIK_FP8_PF` 1 / 2: 21.6 / 32.2, 21.7 / 32.3; work-group 8: 21.6 / 32.1; K split `XIK_FP8_KS` 4: 22.5 / 33.9, **1: 21.2 / 31.3**. Without the K split (each thread streams the whole K of its row block, no partial outputs): plain and Hybrid output identical, plain decode 108.62 / 108.28, 108.27 / 108.41 vs 107.40 / 107.06, 107.41 / 107.40 (+1 %). `XIK_FP8_KS` default 1.

**Official numbers at commit 7ba66dc (6 tasks x 5, decode-only, one B60 per run):** K3x plain 108.35 / 108.36 / 108.34 / 108.19 / 107.56 / 107.54, geo-mean **108.06 tok/s**; K1 94.14 / 94.17 / 94.11 / 93.67 / 93.35 / 93.36, geo-mean 93.80; Hybrid (K3x, `--bench 5`) code 150.5, history 111.0, prose 105.5, repeat 327.9, edit_py 378.1, jsonl 165.2, geo-mean 181.8.

## 25. MXFP8 experts: where the time goes (correction of the "66 %" estimate)

The 66 % figure of section 23 was an estimate: it applied the distinct-expert count measured on the planar layers of a Hybrid run (29 per call) to the MXFP8 layers of a `--loop-pass` run, whose routing differs. Measured directly (`--bench-moe` with `XIK_BENCH_LAYER=20`, cold weights rotated over the four MXFP8 layers, GPU timestamps, logical bytes = weights + E8M0 scales of the distinct experts; one B60):

| stage (`XIK_F8ABL`) | T=1 w13 | T=1 w2 | T=8 w13 | T=8 w2 |
|---|---|---|---|---|
| full kernel (0) | 110.0 us, 398 GB/s | 58.5 us, 374 GB/s | 759 us, 440 GB/s | 401 us, 417 GB/s |
| load only (1) | 106.8, 410 | 58.7, 373 | 762, 438 | 401, 416 |
| load + scale (2) | 106.6, 411 | 58.8, 372 | 762, 439 | 402, 416 |
| load + expand (3) | 107.4, 408 | 59.2, 370 | 767, 435 | 407, 410 |
| load + expand + DPAS, no scale (4) | 105.5, 415 | 58.1, 377 | 750, 445 | 394, 424 |
| GRF-resident expand + DPAS, no weight loads (5) | 27.8 | 26.5 | 93.6 | 91.6 |

(T = 1: 8 distinct experts, 43.8 / 21.9 MB; T = 8 synthetic routing: 333.9 / 167.0 MB.) Every stage that streams the weights takes the time of the load-only kernel; compute without weight traffic (stage 5) is 25 % (T = 1) to 12 % (T = 8 w13) of it. The MXFP8 expert kernel is DRAM-bound at 87-96 % of the 456 GB/s peak (82 % for the short T = 1 w2 stream), like the planar kernel; expansion, scale and DPAS are fully hidden, which is why the 13 -> 8 instruction expansion and the configuration sweep changed nothing. Its time in a pass is set by the bytes of the distinct experts it has to stream (8 bits per weight in layers 20-23), not by its efficiency. Ablation variants are timing-only (wrong numbers), selected by `XIK_F8ABL`; the dead-code check was done by folding every loaded / computed word into the output.

## 26. Phase 1 / Phase 4 analysis (commit 51fb2a8 basis)

**Expert statistics** (`tools/route_stats2.py`, recorded T = 1 routing of the 6 tasks, 1365 steps x 48 visits): unique experts per visit for windows of T consecutive tokens 8.0 / 12.7 / 19.7 / 29.5 / 41.3 / 54.7 for T = 1 / 2 / 4 / 8 / 16 / 32 (max 8 / 16 / 32 / 52 / 74 / 94), tokens per used expert 1.00 / 1.29 / 1.69 / 2.29 / 3.28 / 4.95, expert bytes relative to T independent tokens 1.00 / 0.80 / 0.62 / 0.46 / 0.32 / 0.21. Expert bytes per decode step 1403 MB (planar 1140, MXFP8 263); per physical layer 26 MB (78 MB for the looped layers 6-17, 66 MB for MXFP8 layers 20-23). Re-visit reuse (same token, pass p -> p+1): 356 MB per step (25.4 % of the expert bytes) would be cacheable, but 452 MB of other weights are streamed in between (L2 ~18 MB) and pass p+1 depends on pass p, so the reuse cannot be exploited at T = 1. Consecutive-token reuse 41 % (distance one step, ~2.1 GB). Hottest 16 of 128 experts per layer: 36.7 % of the uses.
**Kernel time by category** (VTune, `build_exp113`): T = 1 decode 9.08 ms: planar MoE 2.90 (32 %), attention int4 GEMV 2.02 (22 %), controller 0.75, MXFP8 MoE 0.67, mix / norm 0.65, attention 0.64, LM head 0.57, conv / combine / act 0.48, router 0.40. T = 8 pass 20.80 ms: planar MoE 9.30 (45 %), attention GEMV 4.20 (20 %), MXFP8 MoE 2.65, conv / combine / act 1.05, attention 0.86, controller 0.83, mix / norm 0.66, LM head 0.64, router 0.60.
**Attention GEMV at T = 8 is twice its T = 1 time for the same weights (40 vs 29 us per projection launch).** Not explained by the per-token activation loads (activations pre-converted and tiled per 64-K group and 8 tokens, `XIK_W4X16`: T = 2 / 4 / 8 / 16 13.6 / 17.1 / 21.2 / 30.8 vs 13.5 / 16.9 / 21.2 / 31.2 ms) nor by the serial epilogue (`XIK_W4PE`, token r reduced by thread r: 13.4 / 16.9 / 21.2 / 31.1 ms); both identical output, both off. Stage ablations inside the full model are invalid (an ablated stage changes the routing and thus the MoE time; the runtime branch alone slowed the default path by 1.5 ms and was removed); `--bench-dense` does not reach this kernel. An isolated harness for `w4z_r<8, 12>` is the next step.

**Correction of the T = 8 breakdown.** The "attention GEMV" category of section 26 matched `dgemm_t` too: at T > 1 the loop controller leaves the fused T = 1 path and runs as dense GEMVs (`dgemm_t`, 4 shapes x 24 calls, 1.38 ms per T = 8 pass). The int4 attention projections alone: T = 1 2.02 ms, T = 8 2.82 ms (projection launch 29.4 -> 40.0 us, wo 12.6 -> 18.5 us): a factor 1.4, not 2.

**Replay harness** (`XIK_BENCH_W4Z=1 xi-run ... --bench-dense`, `XIK_BENCH_WHICH=7` projections, `5` wo; the engine's own `gemv_multi` / `gemv_bf16` -> `w4z_run` on the real layer weights and buffers, rotating over the 24 layers; ablations compiled as separate template instances, `XIK_BENCH_W4Z_ABL`: 1 loads only (weights and activations, no expansion / DPAS), 2 weights loaded once and kept in GRF (expansion + DPAS + activation loads)). us per launch:

| T | projections full | loads only | GRF-resident | wo full | wo loads only | wo GRF-resident |
|---|---|---|---|---|---|---|
| 1 | 27.9 (399 GB/s) | 27.7 | 15.1 | 12.0 | 11.6 | 6.4 |
| 2 | 30.8 | 29.7 | 17.5 | 14.0 | 13.2 | 8.1 |
| 4 | 32.1 | 31.5 | 19.5 | 14.6 | 14.1 | 9.0 |
| 8 | 36.4 | 36.2 | 25.7 | 17.3 | 17.4 | 11.7 |
| 16 | 63.5 | 62.7 | 48.6 | 29.6 | 29.9 | 21.7 |

Full == loads only at every T: expansion and DPAS are hidden; the growth with T is in the loads, and the GRF-resident variant shows it is the activation side: each of the ~540 row-block work-groups re-reads the T tokens' activations of its K range (fp32, T x 4 x 64 B per group and thread), at T = 8 ~39 MB of L1 / L2 traffic per projection launch against 11 MB of weights. A thread covering several row blocks with the same K range would read the activations once per several weight tiles (not done yet).

## 27. Exact speculative verification (T > 1 bit-identical to T = 1), fused T > 1 controller / router

**Cause of the plain / hybrid divergence (measured, `src/bin/xi-diverge.rs`, logs in `bench/exactness/`).** Both paths are deterministic (two runs bit-identical). One verify pass of width k from the identical state reached by T = 1 steps gave |delta top-1 logit| up to 0.16 on row 0 and up to 4 on later rows; 128 tokens fed as T = 8 blocks left slot 0 bit-identical but K / V / conv state of deeper slots off by up to 0.3 relative, and 600-1807 of 6144 router visits chose a different expert set (discrete amplification). The plain margin at the first differing token was 0.04 (std prompt) / 0.08 (history). Elimination: with `XIK_CTL_FUSED=0 XIK_RFUSE=0` (T = 1 uses the T > 1 controller and router arithmetic) every row of T = 2..16 verify passes is bit-identical to T = 1, so for T <= 16 the only differing kernels were the T = 1 fused controller (approximate tanh / exp, other K-split order) and the fused router (other K-chunk order). T = 17+ differed again: the int4 attention projections switched to native u4 x s8 DPAS, i.e. **int8 activation quantisation** (a precision change, not only an order change).

**Fix (no change to the T = 1 kernels).** Execution modes in `do_forward`: Decode (T = 1, reference), Verify (`xik_verify`, any T, exact), Prefill (fast by default; `XIK_PREFILL_EXACT=1` = exact). In exact modes: `k_ctl_fusedT<TV, TT, MR>` (controller with the T = 1 fused arithmetic per token; same n x 9 work-groups and two bounded grid barriers; weights loaded and expanded once per launch; multi-row DPAS, repeat count up to 8, two 8-row DPAS for TT = 16; TT 16 with 256 GRF), `router_logits_T` (router_fused decomposition per token), fp16-expansion int4 projections at every T (`w4z_r<16>` chunks of 16, 128 GRF; activation quantisation never used), `XIK_VERIFY_W4N=1` measurement-only override. Defaults: `XIK_CTL_T=2`, `XIK_RTR_T=1`, `XIK_W4Z16=3`.

**Exactness checks** (all bit-identical): final top-1 / top-2 logits and argmax of every row for T = 2, 4, 8, 9, 12, 15, 16, 17, 24, 31, 32, 33, 64 (std and history prompts); K / V cache and conv state of all 48 slots and expert ids of 6144 (layer, pass, position) visits after 128 tokens fed as verify blocks of 2 / 8 / 16 / 17 / 32 / 33 / 64, also with random partial commits (rejection + rollback in 22 of 27 / 14 of 17 / 5 of 6 passes); end to end plain == hybrid == copy-only == DSpark-only token sequences on the 6 tasks + llamaperf standard prompt (256 tokens, temperature 0) and on the LocalMaxxing canonical prompts through xi-serve. Plain decoding output is unchanged from before (prefill keeps its kernels). Not covered by a direct dump: per-slot attention output (covered through the K / V of the following slots and the logits).

**ISA** (offline, `scripts/isa.sh` + `isa_patch -d`): k_ctl_fusedT per-token DPAS TT 8: 160 dpas, 2880 B spill; multi-row TT 4: 34 dpas, no spill; TT 8: 34 dpas (repeat 8), no spill; TT 16: 68 dpas (2 x 8 rows), 4352 B spill at 128 GRF (offline flow does not apply the 256-GRF property; runtime with 256 GRF: T = 16 31.0 -> 30.8 ms, T = 32 53.5 -> 52.9).

**Pass times, ms** (verify mode, `XIK_BENCH_VERIFY=1 --bench-prefill`):

| configuration | T=1 | 2 | 4 | 8 | 16 | 24 | 32 | 64 |
|---|---|---|---|---|---|---|---|---|
| before (old verify kernels, not exact) | 9.0 | 13.3 | 16.5 | 21.0 | 30.8 | 42.1 | 48.2 | 74.1 |
| fused ctl + router, native int8 T > 16 (not exact) | 9.0 | 12.0 | 15.4 | 20.2 | 30.4 | 41.7 | 47.9 | 74.6 |
| exact, controller per-token DPAS | 9.0 | 12.4 | 16.0 | 21.2 | 32.0 | 47.2 | 56.2 | 93.3 |
| exact, multi-row DPAS | 9.0 | 12.0 | 15.4 | 20.2 | 30.3 | 44.7 | 52.7 | 86.2 |
| exact, multi-row + w4z_r<16> chunks (default) | 9.0 | | | 20.2 | 29.5 | 43.9 | 51.2 | 83.5 |

Controller / router fusion: -10 % at T = 2, -4 % at T = 8. Cost of exactness (no int8 activations at T > 16): +2.2 ms at T = 24, +3.3 ms at T = 32, +9 ms at T = 64. Negative: `w4z_r<32>` with 256 GRF (XIK_W4Z16=1): T = 32 58.4 ms (occupancy and SLM 24 KB per work-group).

**Prefill modes** (T = 256 chunks): fast 253.7 ms (1009 tok/s), exact 300.3 ms (852 tok/s); T = 64: 74.3 vs 83.7 ms. The two prefills give different generations on 5 of 7 prompts (first differing token 26-199): fast prefill is not equivalent; which is more accurate is not measured yet.

**Decode, 6 tasks x (1 warm-up + 5), decode-only tok/s** (`bench/spec_modes`, r3 = exact verify, plain output identical to r1):

| | plain | copy only | DSpark only | hybrid | std prompt hybrid |
|---|---|---|---|---|---|
| r1 old kernels (hybrid != plain on 4 of 7) | 108.1 | 170.6 | 156.8 | 181.5 | 178.7 |
| r1 near-tie fallback tau 0.5 (still != on 3 of 7) | | | | 170.6 | 183.2 |
| r1 unfused exact mode (plain 93.7) | 93.7 | | | 128.8 | 169.9 |
| r3 exact verify (identical on 7 of 7, every mode) | 108.0 | 170.9 | 157.6 | 179.2 | 195.1 |

The hybrid controller does not always pick the best source (std: copy only 212.9 > hybrid 195.1; code: DSpark only 158.0 > hybrid 144.7): next target.

## 28. Adaptive speculative scheduler (Plain / Copy / DSpark per round)

Code: `src/sched.rs` (policy), `src/spec.rs` (`generate_hybrid_pol`: one executor for every policy, `RoundRec` per-round log via
`XI_ROUND_LOG`, `oracle_trace`, `cost_profile`), `src/bin/xi-sim.rs` (offline replay of the same policy code on oracle traces),
`kernels/xik.cpp` (`xik_draft_conf`: drafter top-1 probability per proposal from the existing two-stage argmax, tokens unchanged;
`xik_set_top2`: the target's top-1 / top-2 logits per row). Data and scripts: `bench/sched/` (README there). Prompt set: the 6 tasks,
llamaperf standard-1 (std), LocalMaxxing canonical reasoning-v1 / code-v1 (fixed nonce) = tuning set; h_sqlfix, h_summary, h_csv, h_jp =
held out (written after the tuning set was fixed, never used to tune). No prompt is identified by the scheduler.

**Phase 1: where the old controller lost (measured round logs, `bench/sched/runs/old/*.rounds`, `rounds.py`).** A round is "losing" when
its committed tokens per second are below the plain step's. std: 10 DSpark rounds at 90 tok/s (7 losing, -71 ms) between copy runs, and
copy windows trimmed to K = 7 / 12 / 15 after one failed short-match copy had lowered the single global copy acceptance rate (copy-only,
without DSpark, never lowered it: 212.9 vs 195.1). history: 11 DSpark rounds at 46 tok/s (-159 ms). reasoning-v1: 18 of 35 DSpark rounds
losing (-260 ms). code: DSpark rounds 185 tok/s in hybrid vs 202 in DSpark-only, short-match copies at 88 tok/s. The decision overhead
(copy search + policy) is 0.1-1.8 ms per 256 tokens: not a factor. Verify(T) + commit of real proposals, in plain steps: T = 2 1.34,
4 1.81, 8 2.55, 16 3.73, 32 6.76; draft + ingest 0.52 (medians over all logged rounds; the cost profile with arbitrary tokens is 5-20 %
higher: more distinct experts).

**Predictors available before a candidate is generated (oracle traces, `xi-run --oracle`: at every position of the plain output the 7
DSpark proposals with probabilities, the copy proposal and its suffix-match length, the target margin).**
- Copy acceptance vs suffix-match length (tuning set): match 3: P(acc >= 1) 0.61, mean 3.3; match >= 12: 0.98, mean 28. It also varies
  by prompt for short matches (match 3: history 0.89, prose 0.38, code_v1 0.25), so it is learned online per bucket.
- DSpark acceptance is bursty: after a round with acc <= 1 the next averages 1.1, after acc >= 3 about 5 (of 7); the low state persists
  (mean 2.1 even 32 tokens later).
- Drafter top-1 probability: P(proposal accepted | previous accepted) 0.11-0.23 below 0.4, 0.37-0.53 at 0.4-0.8, 0.70 at 0.8-0.9, 0.97
  above 0.9 (the drafter is over-confident in the middle range).
- Target top-1 / top-2 logit margin (mean of the last 4 rows): < 4: DSpark accepts ~1 of 7, >= 7: ~5. Mean margin per prompt: prose 3.5,
  h_jp 4.8, reasoning 5.8, code 9.5, std 10.7. The top-2 kernel adds no measurable time to a step (9.364 vs 9.365 ms).

**Scheduler** (`src/sched.rs`, defaults): expected committed tokens per second per action, costs from the measured table scaled online
per width class. Copy: survival curve P(acc >= j) per suffix-match bucket (3 / 4 / 5 / 6-8 / 9-11 / >= 12) at checkpoints 1..64 from
censored rounds (posterior mean, priors pooled from the tuning traces), K <= 63 maximising E[1 + acc] / cost(K + 1). DSpark: drafted while
its realised speed (EMA, relative to plain) is above 0.9; otherwise one probe per 8 committed tokens, per 2 where the margin is >= 8, none
where it is < 5, the gap doubling after each losing probe (up to 4x). After drafting, K in 0..7 from the calibrated drafter probabilities
(0 = the draft is dropped and the bonus token runs as a plain step): a bad draft costs the draft (0.52 plain steps), not a wide verify.
The calibration and all estimates are updated online from every round.

**Online learning variants** (simulated on the 13 traces, 8 seeds, `bench/sched/sim_final.txt`; geo-mean, model estimate; then measured
on the GPU, all 13 prompts geo-mean): final (posterior means per context, gap gate, confidence trimming) sim 168.4 / measured 168.2;
no context (one copy curve) 150.7 / 152.5; Thompson sampling of the copy curves 166.6 / -; contextual bandit (Thompson sampling of copy
curves and of the DSpark net gain) 160.7 / 160.3; no confidence trimming (verify all 7) 160.8 / 160.0; no margin feature 166.8 / 166.7;
Thompson-sampled gate on the DSpark net gain alone (`XI_SCHED_GATE=ts`, no gap probes) 147.8 / -. Thompson sampling loses because its random draws send rounds to the
worse source in short requests (256 tokens leave no time to amortise exploration); the context (suffix-match bucket) is the largest single
gain; the margin feature changes code +4 %, reasoning +9 %, jsonl -5 % (net +0.9 %).

**Results (measured, decode-only median of 3 runs after a warm-up, 256 tokens; Plain = T = 1 greedy; all modes on build exp133):**

| prompt | Plain | Copy-only old / new | DSpark-only old / new | Hybrid old | Hybrid new | ORACLE estimate (not measured) |
|---|---|---|---|---|---|---|
| code | 108.6 | 106.8 / 111.3 | 159.5 / 144.8 | 152.9 | **161.2** | 209.7 |
| history | 108.4 | 117.6 / 117.2 | 102.8 / 88.1 | 107.4 | **111.1** | 148.8 |
| prose | 108.3 | 106.4 / 107.1 | 104.3 / 106.2 | 103.1 | 105.4 | 128.4 |
| repeat | 107.4 | 339.3 / 421.6 | 215.1 / 233.7 | 339.1 | **421.9** | 402.4 |
| edit_py | 108.1 | 356.9 / 391.5 | 244.7 / 244.9 | 367.6 | **408.1** | 438.9 |
| jsonl | 107.4 | 161.6 / 153.3 | 172.7 / 175.2 | 163.1 | **177.3** | 238.3 |
| std (llamaperf standard-1) | 99.0 | 217.6 / 252.9 | 148.2 / 152.6 | 197.9 | **248.1** | 309.2 |
| reasoning-v1 | 103.8 | 96.5 / 101.3 | 106.7 / 123.3 | 102.0 | **122.8** | 168.3 |
| code-v1 | 104.8 | 99.8 / 88.1 | 151.2 / 179.2 | 147.3 | **177.8** | 220.8 |
| h_sqlfix (held out) | 106.0 | 113.6 / 116.3 | 113.9 / 120.5 | 112.9 | **122.8** | 176.1 |
| h_summary (held out) | 105.8 | 115.5 / 117.3 | 109.1 / 119.7 | 107.7 | **117.4** | 176.0 |
| h_csv (held out) | 106.8 | 105.0 / 105.0 | 162.4 / 183.6 | 162.7 | **181.9** | 219.9 |
| h_jp (held out) | 107.3 | 109.0 / 108.9 | 102.0 / 104.2 | 103.7 | 105.1 | 118.5 |
| geo-mean 6 tasks | 108.0 | 172.3 / 181.2 | 158.0 / 154.5 | 180.4 | **196.5** | |
| geo-mean all 13 | 106.3 | 140.4 / 144.9 | 139.6 / 145.1 | 150.9 | **168.2** | |

Every generated token sequence of every mode and variant is identical to Plain (`bench/sched/final_table.md`). ORACLE: the
hindsight-optimal round sequence (plain, copy or DSpark, each with the exact accepted length known in advance) under the measured cost
model (`oracle.py`, `cost_real.log`): an upper bound for any scheduler with these kernels, not a measurement; repeat exceeds it because
the cost model's T > 8 verify costs are pessimistic for that prompt.

Targets: llamaperf standard-1 >= 200: 248.1 here, 244.6 with llamaperf-bench through xi-serve. Code >= 160: 161.2 (code), 177.8 (code-v1);
200 on code is not reached: the oracle estimate for code is 210, and the measured scheduler closes 52 % of the gap between plain (108.6) and the
oracle; more needs cheaper rounds (draft 0.52 plain steps, verify T = 8 2.55) or longer DSpark runs, not a better choice. Reasoning
and prose not below plain: reasoning-v1 +18 %, history +2.5 %, h_summary +11 %, h_sqlfix +16 %; **prose -2.7 % and h_jp -2.0 % (not met)**:
there DSpark accepts 0.3-0.8 tokens of 7 on average and copies rarely match; of the 23-26 speculative rounds per 256 tokens 16-18
lose against a plain step, 88-128 ms in all (`rounds.py`), and no feature available before drafting separated the few good rounds from the bad ones well
enough (the margin gate removed about half of the probe loss). DSpark-only with the new policy is worse than the old one on code
(144.8 vs 159.5): its gate closes after K = 0 rounds (speed ratio 0.66); in the hybrid the copy rounds and the high-margin probes
compensate (161.2).

**Exactness.** All proposals are verified by the target (exact verify mode, section 27); the policy only changes which tokens are proposed
and how many are verified. `xi-diverge` section 5 (`bench/sched/state/`): after a hybrid run with the new scheduler (code: 63 plain / 4
copy / 36 DSpark rounds; std; reasoning-v1; h_sqlfix, whose last round commits past the 256th token), K and V of all 48 slots at every
position (13-43 M values), the conv state of all slots, 12,240-12,432 routing visits and the next row's top-1 / top-2 logits are
bit-identical to plain T = 1 steps over the same tokens. No activation is quantised in verify; the drafter's probabilities come from its
own logits (proposals only).

**LocalMaxxing** (`bench/localmaxxing`): llamaperf standard-1 run cmx2zvdag... updated to 244.56 tok/s (was 187.71); verified runs
cmx3ulot9... reasoning-v1 110.8 (was 106.9) and cmx3ulp2m... code-v1 162.0 (was 146.0). lmx prepends a random nonce to every request,
so its prompts differ from the fixed-nonce ones above.

**Not adopted (measured or simulated, with the cause).** Net-gain trimming (E[committed] - cost / t_plain, draft as sunk cost): same as
the ratio rule within noise (sim 168.5 vs 168.4). Net-gain gate with Thompson sampling alone: closes for long stretches after K = 0 rounds on code
(sim 112). Margin bins as the main gate (`XI_SCHED_MARGIN=1`): code 151 / code-v1 161 in sim (bins learned from few rounds). Loss
guard (stricter thresholds while the request's speculative net gain is negative): prose +0.5 %, code -3 % in sim. Extra margin for
short-match copies (`XI_SCHED_CLOW`): within noise. Lower initial DSpark estimate: within noise. Earlier draft-cost reduction by
stopping the 7 sequential draft-head steps early: at most 0.8 ms of the 4.9 ms draft (the three drafter layers and the head GEMV
dominate), not tried.

## 29. Single-B60 verification of the 244.56 tok/s run, old vs new scheduler A/B, byte estimates

Data, scripts and reproduction: `bench/verify/` (README there; report `bench/verify/results/report.md`). All runs: B60 at PCI
0000:03:00.0 (UUID 868011e2-0000-0000-0300-000000000000), the second B60 (0000:08:00.0) hidden at the Level Zero driver level
(`ZE_AFFINITY_MASK=0`) and in SYCL (`ONEAPI_DEVICE_SELECTOR=level_zero:0`), no `XIK_MGPU`. Measured values and estimates are marked.

**One GPU (measured).**
- `XIK_DEVINFO`: the process sees 1 Level Zero GPU (deviceId 0xe211, 0000:03:00.0). The engine has one context with 1 device and one
  in-order queue (a Level Zero immediate command list). 1 SYCL queue is created, with 0 side queues and 0 side submissions.
- Target forward, verify, commit, DSpark ingest and draft all go to that queue. There is one `xik_ctx`, the drafter lives inside it,
  and the only other queues (`XIK_AWPF*` prefetch) are off.
- procstat: every engine process opened only `/dev/dri/renderD128`. Its xe fdinfo shows `drm-pdev 0000:03:00.0`, 18.65 GB resident
  VRAM, and the compute engine busy 92-95 % of the server's lifetime.
- gpustat, both GPUs for the whole time: 0000:08:00.0 stayed at 40 MiB VRAM, 0.1 % GT busy (1 - C6 residency), 31 W and 0 MHz in
  every run. 0000:03:00.0 ran at 92-96 % busy, 2400 MHz, 99-113 W mean.
- CPU: 93-99 % of one core, 3 threads. In all 10 stack samples the main thread was waiting on the GPU: `sched_yield` inside a
  blocking result `memcpy`, or `urEventWait` in `xik_draft`.
- No model arithmetic runs on the host. The host does the scheduler decision (0.2 ms per request), the copy suffix match and
  bookkeeping. So the CPU time is synchronization waiting, not offload.

**llamaperf-bench 1.1.0 standard-1 (measured).** Values are the median of 5 requests (after 1 warm-up), for 3 independent server
starts each; the last column is the median of those three.

| configuration | medians | median |
|---|---|---|
| original binaries of the 187.71 run | 188.20 / 181.88 / 186.77 | 186.77 |
| old scheduler, copy 31 | 187.41 / 191.47 / 192.73 | 191.47 |
| old scheduler, copy 63 | 187.89 / 185.69 / 196.97 | 187.89 |
| new scheduler, copy 31 | 228.75 / 226.70 / 228.69 | 228.69 |
| new scheduler, copy 63 (the 244.56 configuration) | 243.51 / 247.17 / 244.47 | 244.47 |
| same, library without diagnostic code, nothing enabled | 244.53 / 242.81 / 245.14 | 244.53 |

With the second GPU hidden, the 244.56 figure reproduces (244.5, range of medians 242.8-247.2), and it does not depend on the
diagnostics. The old scheduler varies more (181.9-197.0) because llamaperf adds a random nonce to each prompt, and the old controller's
per-request speed is bimodal (about 182 or 317 tok/s per request).

**A/B with the same kernels, prompt, length and GPU (measured).** xi-run on the fixed std prompt (the llamaperf standard-1 text), 256
tokens, decode-only median of 5, one library (`build_exp135`) and one binary; only `XI_SCHED` and `XI_MAX_COPY` change. Every output
is identical to plain.

| configuration | tok/s |
|---|---|
| plain | 99.1 |
| old, copy 31 | 198.0 |
| old, copy 63 | 199.2 |
| new, copy 31 | 231.6 |
| new, copy 63 | 249.2 |

Leave-one-out from new / 63:

| variant | tok/s |
|---|---|
| no match-length context (one global copy survival curve) | 231.4 |
| no confidence trimming | 241.3 |
| no margin-gated probes | 249.4 |
| no DSpark at all | 253.8 |
| old scheduler without DSpark | 217.8 |

Library without diagnostic code: 249.2.

Last request of each run (the 6 runs of the fixed prompt produce the same tokens):

| | old / 31 | new / 63 |
|---|---|---|
| plain rounds | 50 | 53 |
| copy rounds | 8 | 5 |
| DSpark rounds | 10 | 4 |
| verify passes (T > 1) | 18 | 9 |
| rejections (accepted < K) | 11 | 4 |
| candidate tokens verified | 251 | 207 |
| accepted copy tokens | 169 | 190 |
| accepted DSpark tokens | 18 | 3 |
| mean accepted run per verify | 10.4 | 21.4 |
| target passes | 68 | 62 |
| drafts | 10 | 4 |
| round time (host wall incl. sync) | 1291.5 ms | 1026.2 ms |

GPU compute-engine busy time of the whole process (fdinfo, 6 prefills + 6 decodes, measured): 14.44 s → 12.90 s. The difference,
1.54 s over 6 runs, is 257 ms per run, which matches the 265 ms decode-time difference.

All 15 llamaperf requests per configuration (xi-serve counters):

| | old / 31 | new / 63 |
|---|---|---|
| proposed tokens | 277 | 212 |
| accepted | 199 | 197 |
| accepted / proposed | 0.72 | 0.93 |
| DSpark rounds | 9.0 | 3.7 |
| accepted DSpark tokens | 20.7 | 3.6 |

**Why it is faster (measured, time per 255 committed tokens of the fixed prompt).** Time saved against plain decoding (10.3 ms per
plain step), by round kind:

| round kind | old / 31 | new / 63 |
|---|---|---|
| copy | 8 rounds commit 177 tokens in 462.4 ms (2.61 ms/token): +1354 ms | 5 rounds commit 195 tokens in 389.7 ms (2.00 ms/token): +1619 ms |
| DSpark | 10 rounds commit 28 tokens in 315.9 ms (11.3 ms/token, slower than a plain step): −28.5 ms | 4 rounds, 7 tokens: −18.4 ms |
| plain | 50 tokens | 53 tokens |

The 265 ms gain therefore comes from two changes:
- **About 225 ms: DSpark rounds that cost more than plain steps stopped.** DSpark time fell 315.9 → 90.5 ms. The 21 tokens they used to
  produce now come from copy and plain steps.
- **About 73 ms: copy rounds got cheaper per token.** Copy time fell 462.4 → 389.7 ms while copy produced 18 more tokens. The new
  scheduler sizes each copy from the survival curve of its suffix-match length. It makes fewer, longer copies (3 runs of 33-63
  tokens instead of 4 runs of at most 31) and has fewer copy rejections.
- Partly offsetting this, 3 more plain steps cost 33 ms.

Shapley decomposition of the log speed-up over two factors, scheduler (old → new) and copy cap (31 → 63):

| measurement | speed-up | scheduler | copy cap |
|---|---|---|---|
| xi-run, fixed prompt | +25.8 % | 82.8 % | 17.2 % |
| llamaperf, medians of medians | +27.7 % | 90.2 % | 9.8 % |

- The longer cap helps only together with the new scheduler: under the old scheduler it changes nothing (198.0 → 199.2).
- Within the new scheduler (leave-one-out, log share of the new / 63 speed):

  | component | log share |
  |---|---|
  | match-length context for copy | 0.074 |
  | confidence trimming | 0.032 |
  | margin-gated probes | ~0 |
  | DSpark itself on this prompt | −0.018 (copy-only is 1.8 % faster on std) |

- The old controller lost 9.5 % on std to DSpark rounds (217.8 without DSpark vs 198.0).

How 187.71 → 244.56 (+30.3 %) splits, measured on the same GPU on one day:
- The exact original binaries now give 186.77. The original binaries vs the old scheduler in this build: +2.5 %, within the old
  scheduler's request-to-request spread (medians 181.9-197.0). So the kernels and build contribute nothing measurable.
- The reproduced change is 186.77 → 244.47 = +30.9 %. Of the old → new step (+27.7 %), the scheduler accounts for 90 % and the copy cap
  for 10 %.

**XIK_BYTES_EST (an estimate, not a hardware counter).** Hardware DRAM counters (OA / PMU) need perf privileges that this host does not
grant (`perf_event_paranoid=4`, `observation_paranoid=1`), and they were not changed. The estimate counts each byte once per pass
and ignores L2 reuse:
- distinct experts per MoE call × that layer's stored per-expert bytes (3.23 MB for INT3 layers, 8.21 MB for MXFP8 layers);
- the layer's other weights, after AW4 / FP8 repacking (attention 372 MB of 409 MB dense in total);
- the K/V rows read;
- the LM head (260.5 MB) once per pass;
- the drafter (739 MB) per draft, and its K/V projections per ingest.

Estimated MB per committed token, std prompt:

| | plain | old / 31 | new / 63 |
|---|---|---|---|
| expert weights | 1401 | 754 | 513 |
| attention weights | 751 | 200 | 183 |
| other dense | 94 | 25 | 23 |
| K/V | 222 | 64 | 60 |
| LM head | 261 | 70 | 63 |
| DSpark | 0 | 34 | 12 |
| **total** | **2729** | **1146** | **854** |

Of those totals:
- expert bytes needed only by rejected verify rows: old 108.5, new 18.1 MB per token;
- drafts with nothing accepted: old 11.6, new 5.8 MB per token.

Executions per 256 tokens:

| | old | new | plain |
|---|---|---|---|
| target passes | 68 | 62 | 255 |
| rows | 326 | 269 | 255 |
| drafts | 11 | 4 | 0 |
| ingest calls | 15 | 7 | 0 |
| distinct experts per MoE call | 16.2 | 12.05 | 8 |

These estimates are consistent with the measured +25.8 %:
- The estimated bytes per token fall 25.5 %.
- Bytes per token × measured speed gives 2729 MB × 99.1 = 270 GB/s for plain, 1146 × 198.0 = 227 GB/s for old and 854 × 249.2 =
  213 GB/s for new, against the B60's 456 GB/s.
- These products are derived from the estimate. They are not measured bandwidth.

## 30. Long copies, wide verify, drafter cost: what moved and what the 300 / 200 / 120 tok/s targets would need

Data and scripts: `bench/verify/phase1/` (README there). All speed numbers are measured on the B60 at PCI 0000:03:00.0 with the second B60
hidden (`ZE_AFFINITY_MASK=0`) unless marked *simulated* or *estimate*. Exactness checks and independent experiments ran on the second GPU.

**Result.** Not reached: llamaperf-standard 300 (measured: std prompt 249 → 261), code 200 (162 → 164), Plain 120-130 (unchanged, 108). Every output
is token-identical to Plain. Gains: geo-mean over the 13 prompts 169.6 → 172.1 tok/s; std 249.3 → 260.8; code_v1 177.3 → 184.3; h_csv 184.4 → 190.4;
edit_py 406 → 415; prefill of 624 tokens 871 → 820 ms. Plain is unchanged (106.6 geo-mean both builds).

**Wide verify is exact (measured).** `max_tokens` (verify width) is now independent of the prefill chunk (`XI_PREFILL_CHUNK`; default unchanged). The
drafter's hidden-state ring `CAPR` grew from 256 to 1024 rows (a verify of 256 rows plus a backlog overflowed it). With xi-diverge
(`XI_MAX_TOKENS=256`): one T = 2, 3, 5, 8, 16, 32, 64, 128, 256 pass from the identical state is bit-identical to the T = 1 rows (0 argmax flips, bit-reproducible)
on two prompts; K / V / conv state after 128-row blocks with pseudo-random partial commits (rollback) is bit-identical; a hybrid run with copy cap 255
leaves K / V (13.5 M / 43.2 M values), conv state (958 K) and all routing visits (12,288 / 12,240) identical to T = 1 stepping.

### Phase 1: verify width (natural-text candidates, std prompt, 624-token context)

Pass time (host wall, median of 7) with `k_attn_p` / with the new shared-load attention (section below), per row, and estimated quantities
(**estimates** from `XIK_BYTES_EST`, not hardware counters):

| T | pass ms | pass ms, new attention | ms / row | per-row speed-up vs T=1 | expert reuse (row-loads / distinct loads) | est. MB / committed token | commit(T) / commit(1) ms | est. XMX use |
|---|---|---|---|---|---|---|---|---|
| 1 | 10.0 | | 10.0 | 1.0x | 1.0 | 2729 | | |
| 2 | 13.1 | 14.3 | 6.6 | 1.5x | 1.31 | 1717 | 0.20 / 0.18 | 1.4 % |
| 4 | 17.9 | 18.3 | 4.5 | 2.2x | 1.72 | 1137 | 0.19 / 0.19 | 2.2 % |
| 8 | 26.1 | 24.9 | 3.3 | 3.1x | 2.16 | 812 | 0.18 / 0.18 | 3.2 % |
| 16 | 41.0 | 40.4 | 2.6 | 3.9x | 2.78 | 585 | 0.19 / 0.19 | 4.0 % |
| 32 | 68.4 | 64.6 | 2.1 | 4.7x | 4.31 | 366 | 0.20 / 0.20 | 5.0 % |
| 64 | 113.1 | 102.9 | 1.77 | 5.7x | 7.02 | 220 | 0.25 / 0.23 | 6.2 % |
| 128 | 204.9 | 184.7 | 1.60 | 6.3x | 11.9 | 128 | 0.27 / 0.25 | 7.0 % |
| 256 | 399.9 | 356.8 | 1.56 | 6.4x | 21.3 | 71 | 0.23 / 0.23 | 7.2 % |

(`bench/verify/phase1/width_table.md` has all 14 widths and the loss column.) Findings:
- **The pass time is linear in T beyond T = 64** (1.5 ms per extra row). Expert reuse keeps growing (21x at T = 256) and the estimated bytes per token fall 38x,
  but time per row only 6.4x, so wide verify is **not memory-bound**: at T = 256 the pass needs about 1.4 ms per row against about 0.16 ms of DRAM time per row
  (estimate), and the XMX estimate is 7 % of the measured fp16 DPAS peak (97.6 TOPS, section 9-14). The cost sits in the exact-order scalar and
  per-16-row kernels.
- Kernel shares of one pass (GPU timelines, sum of kernel durations): T = 64 / 128 / 256: attention `k_attn_p<4>` 27 / 30 / 34 %, INT3 expert GEMM
  `moe_p3_t<4,4>` 29 / 24 / 20 %, dense int4 `w4z_r<16>` (re-reads the weights every 16 rows) 13 / 14 / 14 %, fused controller 11 / 12 / 13 %, MXFP8 experts 7 / 7 / 6 %,
  head 4-5 %. T = 8: INT3 experts (`moe_p3_isaT<8,1>`) 40 %, attention 19 %, MXFP8 experts 11 %, dense 11 %.
- **Rejection loss** (only the first row accepted): T = 16: 30 ms, T = 32: 55 ms, T = 64: 93 ms, T = 128: 175 ms, T = 256: 347 ms more than a plain step
  (3 / 5 / 9 / 17 / 34 plain steps). This is why a long copy has to be sure.
- **State management.** The model has no GDN / DeltaNet layers; the recurrent state is the short-conv history (3 x (2 KVD + 2 D) floats per slot) plus the K / V rows.
  commit(n) costs 0.18-0.27 ms and the rollback commit(1) the same, independent of T (about 2 % of a plain step).
- **Register spills (ISA audit,** `data/isa_verify.log`): zero scratch spills in `moe_p3_t`, `moe_p3_isaT`, `w4z_r`, `moe_fp8g_t`, `w4_gemv_r`, `router_logits_T`.
  The audit compiles without the per-kernel launch properties, so its GRF column is the 128 default for every kernel; `k_ctl_fusedT<*,16>` shows scratch
  traffic there but is launched with 256 GRF (comment in the source).
- MoE tile classes (`XIK_P3CLS`) 0..4 for T = 16..256: the default is the best or tied (T = 64: 102.9 ms default, 103.5 class 2, 105.0 class 0, 109.6-124.3 others).

**Copy cap 31 / 63 / 127 / 255.** Measured: cap 255 (`XI_MAX_TOKENS=256`) vs 63 changes nothing beyond noise (13-prompt geo-mean 172.0 vs 172.1; std 260.3 vs 260.8; code 166.9
vs 164.1, h_jp 107.1 vs 106.0); earlier measurement 31 vs 63: std 231.6 vs 249.2 (section 29). *Simulated* (oracle traces with 255-token proposals,
`cost2.log` = measured costs extended with the width profile): caps 63 / 127 / 255 give identical schedules and speeds. The reason is arithmetic: a row beyond 64
costs 0.149 plain steps (1.5 ms) and survives with probability about 0.45 (P(accepted >= 128 | >= 64) = 0.48 over 122 long-match positions), which is the same
tokens-per-cost as the round already has (3.0 vs 3.1), so the ratio-optimal K stays near 64. A wider cap cannot help until the marginal row gets cheaper.

### Phase 2: adaptive copy length
The scheduler (`src/sched.rs`) now supports K up to 255: survival checkpoints 128 and 255 (priors fitted on the 255-token traces; only the long-match bucket has
data), cost shape `vr(t)` = measured table up to 64 plus 0.149 plain steps per row beyond, width classes up to 255 with online scaling. K is still chosen per round
by maximising expected committed tokens per second with the measured verify cost, so the expert-reuse gain enters through the measured cost curve (per-row
cost falls from 6.6 ms at T = 2 to 1.6 ms at T = 128). One 128-row pass costs 204.9 ms against 226.5 ms for two 64-row passes plus a commit (-10 %); the single pass
loses when acceptance ends early (see the loss column), and the survival curve is what weighs that. Result: no measurable change (above); the default K cap
is 255 only when `XI_MAX_TOKENS` allows it (`xi-run` default 64 keeps 63).

### Phase 3: DSpark draft cost (GPU span of one draft, 4.96 ms before)
| step | span | change |
|---|---|---|
| start | 4.96 ms | profile: 3 drafter layers 3 x 780 us, target head GEMV 0.59 ms, 7 Markov steps 7 x 220 us |
| `d_attn_rb<8>` + 8-ahead V loads | 4.28 ms | drafter attention: 8 query rows share each K / V row; the PV loop issued its V loads one at a time (300-420 us per layer) |
| vector loads in `d_mk_state` | 3.92 ms | one 768-thread work-group did 1024 scalar bf16 loads per thread (62 us per step -> 16 us) |

Drafts and confidences are bit-identical to the previous drafter (256 positions, code prompt). Remaining: layer GEMVs and the head at the DRAM roofline
(about 400 GB/s), 7 sequential Markov logit kernels of 150 us (a 51 MB int8 matrix read 7 times). Pruning the Markov logits to a candidate set is not done:
the denominator of the drafter confidence needs the whole vocabulary. The gate that avoids drafting when the expected gain is below Plain is the one of
section 28; with the cheaper draft it opens more often.

### Verify attention (exact)
`k_attn_pm<4, TB>`: tokens of a block share each K / V row load; per (token, head) the operations are those of `k_attn_p` (same score chain, same per-thread softmax
partials and group reductions, same ascending PV sums, same split combine). Phase ablation at T = 64 (20.6 ms): PV 13.4 ms, QK chain 3.8, bias 0.7, rest 2.8.
Default TB = 4 for T >= 8 (T = 2..4 are slower; TB = 8 is slower than 4). Attention time at T = 8 / 64 / 256: 5.0 / 30.7 / 135 -> 3.6 / 19.2 / 83.7 ms; the pass 26.1 / 113.1 /
399.9 -> 24.9 / 102.9 / 356.8 ms. Switches: `XIK_ATTN_TB=0`, `XIK_DATTN_RB=0`.

### What the targets would take (simulated, oracle traces, sim over-predicts std by about 7 %)
| change to the measured costs | code | std | geo-mean 13 |
|---|---|---|---|
| none | 158.9 | 268 | 168.4 |
| verify x0.8 | 184.6 | 295 | 189.5 |
| draft x0.5 | 167.6 | 272 | 177.0 |
| verify x0.8 and draft x0.5 | 200.7 | 299 | 205.1 |
| verify x0.6 | 211.2 | 326 | 221.1 |
| plain step x0.8 | 171.8 | 293 | 182.6 |
| plain x0.8, verify x0.8, draft x0.5 | 204.1 | 338 | 215.6 |

Code 200 needs verify -20 % together with draft -50 %; std 300 needs verify about -35 %, or verify -20 % with plain -20 %. Reached so far: draft -21 %, verify -5 to -11 % at T >= 8.
Plain: the T = 1 step is 9.8 ms; experts, dense GEMV and head already run at about 405 GB/s of the 456 GB/s peak (5.96 ms); the other 3.2 ms are attention 1.2, controller 0.75,
router 0.4, K / V projection 0.3, norms / act-quant / conv 0.5. 120 tok/s (8.3 ms) needs those small kernels halved. The V cache is stored unrounded in fp32, so bf16
storage would not be lossless; weights and activations were not touched.

### Phase 4: physical DRAM counters (not obtained)
`perf_event_paranoid = 4` and `dev.xe.observation_paranoid = 1` block unprivileged counters. With root (sudo) the Level Zero metrics enumeration lists only `EuStallSampling`
for this device, and `/sys/class/drm/card0/metrics` is empty: the installed metrics-discovery 1.16.196 / driver 26.40 expose no OA memory-traffic groups for the B60.
Programming OA registers by hand was not attempted (risk to the host). The byte figures above remain estimates (each byte counted once per pass, no L2 reuse);
the L2 effect cannot be quantified without a counter. A ratio that can be checked: estimated bytes x measured speed = 213 GB/s (new hybrid, std) against the 456 GB/s peak.

### Not done / next
Markov-logit candidate pruning (about -1 ms per draft), vectorised SLM reads in the attention PV loop (the PV phase is 65 % of the attention kernel), a lower-latency
controller for T >= 16 (12-13 % of the pass), and a Lagrangian copy objective (maximise tokens - lambda x time with lambda the long-run speed instead of the per-round ratio).

## 31. Attention PV: vector SLM loads of the softmax weights (single B60)

Change (kernels/xik.cpp `k_attn_pm`): the softmax weights of the TB=4 tokens of a work-group are stored interleaved, `lg[(key - key0) * TB + token]`, so
the PV loop reads the four weights of one key with one `vec<float,4>` SLM load instead of four scalar loads (they were 4 SLM loads per 4 FMA per key). The
per-(token, head) arithmetic and summation order are unchanged (same key order, same partials), so results are bit-identical.

Measured (GPU timeline, one B60; sum of kernel durations of one verify pass, `bench/verify/phase2/data/tl_build_exp14[45].txt`):
T=8 24.5 -> 23.2 ms, T=64 100.7 -> 94.2 ms (-6.5 %), T=256 348.6 -> 319.2 ms (-8.4 %). k_attn_pm at T=64: 12.5 ms (13 % of the pass).
Exactness (xi-diverge, sections 2/3/5, std and code, copy cap 255): all verify rows, K/V/conv state and routing identical; hybrid output == plain.
End to end (13 prompts, xi-run decode-only median, `bench/verify/phase2/e2e_table.md`): std 260.8 -> 267.5, code 164.1 -> 165.2, code_v1 184.3 -> 190.7,
geo-mean 172.1 -> 173.9 tok/s; plain unchanged (106.8); token identity with plain on all 13 prompts.

Not done in this step (honest status): the 300 / 200 / 130 targets are NOT reached. The ISA audit script still does not take the GRF mode from kernel
metadata (it compiles the kernels stand-alone, so `grf_size` properties are lost); the DPAS-only micro-benchmark, controller rewrite, Markov-logit
fusion and plain-decode kernel fusion were not started. Largest remaining shares of a T=64 pass: moe_p3_t 34.5 %, w4z_r 15.2 %, k_ctl_fusedT 13.1 %,
k_attn_pm 13.3 %.

## 32. Two B60 for one stream, re-evaluation (branch `mgpu-single-stream`; first results)

Everything in this section that is not marked *estimate* was measured with `tools/mgpu2/l0copy.c` (Level Zero immediate command lists, host-visible event pools with kernel timestamps,
pinned host memory, every wait `zeEventHostSynchronize` with a 2 s bound; no kernel polls host memory, no engine process involved). Raw output: `tools/mgpu2/l0copy_q{0,1}.txt`.
Single-B60 records are unchanged by this work; no number here is a one-card result.

**Phase 1: transfer paths (measured, median of 100-300).**
* Direct device-to-device `zeCommandListAppendMemoryCopy` between the two cards is rejected by the driver (`ZE_RESULT_ERROR_INVALID_ARGUMENT`; `zeDeviceCanAccessPeer` = 0 both ways), consistent with section 22. The only path is device -> pinned host -> device.
* GPU-side copy time (event timestamps) vs host wall time of submit + sync (the difference is the synchronisation cost, 6-17 us per copy):

| size | D0->host GPU / wall (us) | host->D1 GPU / wall (us) | relay D0->host->D1, each synced (us) |
|---|---|---|---|
| 64 B | 1.1 / 8.4 | 2.7 / 14.0 | 29 |
| 256 B | 1.1 / 8.4 | 2.9 / 13.1 | 28 |
| 1 KB | 1.3 / 8.4 | 3.2 / 13.2 | 28 |
| 9 KB (1 token) | 1.4 / 9.7 | 5.3 / 12.0 | 28 |
| 64 KB | 11.0 / 17.1 | 22.1 / 32.3 | 56 |
| 1 MB | 185 / 194 | 316 / 326 | 525 |
| 2.25 MB (T=256 activations) | 417 / 424 | 710 / 720 | 1151 |
| 9 MB | 1666 / 1676 | 2835 / 2848 | 4538 |
| 20 MB | 3722 / 3737 | 6291 / 6308 | 10060 |

Bandwidth: 5.6 GB/s device -> host, 3.3 GB/s host -> device; latency floor ~28 us per synchronised one-way relay (copy-only queue group: the same, 29 us). The 4.8 ms of section 22 was a property of that polling experiment, not of the copy path.

**Phase 2: draft on GPU 1 (analysis from measured dependencies; not implemented).** The drafter input is the target hidden state of the newly committed tokens (and the drafter's own state): a round can only draft after the verify pass has produced those rows.
A draft started "assuming full acceptance" still needs the hidden rows of the draft tokens being verified, which exist only when the verify pass ends. So verify and the next draft are a serial chain; moving the drafter to GPU 1 can only add the relay (rows of hidden states: 9 KB per row, ~28 us for 1 row up to ~0.3 ms for 64 rows, plus the draft tokens back, <1 KB) to the 3.9 ms draft. No overlap is available, so no gain is expected; this was not built.

**Phase 3: parallel candidate verification (estimate, not implemented).** Both cards would need identical KV / conv state. The state added per committed token is ~315 KB (K bf16 + V fp32 over the layers, 52 608 values per position, section 29 data); after a round the winning card's rows must reach the other card: 63 accepted rows = ~20 MB = 3.7 ms down + 6.3 ms up (above), i.e. ~10 ms per round against a round of 25-100 ms. A second candidate raises the expected accepted run only modestly (the oracle traces show acceptance of a long copy is ~0.45 per row). Not expected to beat the single-card candidate tree; not built.

**Phase 4: splitting a wide verify pass (estimate from the measured relay + the single-card pass times of section 30/31; not implemented).** Exchange of the activations of T rows per layer: T=64: 590 KB -> 0.11 + 0.19 ms + sync ~ 0.33 ms; T=256: 2.36 MB -> ~1.2 ms. One exchange per layer (48 layers) costs 16 ms (T=64) / 55 ms (T=256); an expert-parallel + tensor-parallel split needs about two per layer: 32 / 110 ms.
Against the single-card pass of 94 ms (T=64) and 319 ms (T=256), of which at most ~75 % (experts, dense, attention) could be halved: estimated pass 79 ms (T=64, -16 %) and 270 ms (T=256, -15 %) with two exchanges per layer, before the cost of mirroring all state-changing calls and the router / combine order needed for bit-exactness. At T <= 16 (pass 20-35 ms) the same exchanges (28 us latency floor x 96) cost more than they save.
Consequently only the widest passes could gain, ~15 % of those passes (a few % end to end), far from 400 / 250 tok/s; the engineering (second worker thread, mirrored state, split expert arithmetic with identical summation order) is large. Not adopted without a prototype of a single layer.

**Status.** Phase 1 measured. Phases 2-4: dependency / cost analysis only (labelled *estimate* above); Phase 5 (end-to-end 2-card runs) not run because no 2-card engine path exists that is safe and exact. The 400 / 250 targets are not supported by the measurements.

## 33. Correction of section 32 (PCIe topology) and the single-layer token-split model

**Topology (measured from sysfs / lspci, `tools/mgpu2/l0bw.txt`).** The host is an i7-8700 on a Z390 board: **PCIe 3.0**. The B60 is a PCIe 5.0 x8 card (upstream port max 32 GT/s), but the platform runs it at 8 GT/s.
* GPU 0 (0000:03:00.0): behind the card's internal switch, upstream port 0000:01:00.0 **8 GT/s x8**, attached to the CPU root port 00:01.0 (x8 of the CPU's x16 lanes): CPU-direct.
* GPU 1 (0000:08:00.0): upstream port 0000:06:00.0 **8 GT/s x4**, behind the chipset root port 00:1b.4 (Z390 PCH; shares the DMI 3.0 x4 uplink to the CPU): chipset-attached.
* The per-GPU endpoint links read 2.5 GT/s x1 in sysfs; they are the card-internal switch ports and do not describe the host link (the upstream ports show 8 GT/s under load).
* Section 32's "5.6 GB/s device -> host, 3.3 GB/s host -> device" was **not** a direction asymmetry: it was GPU 0 (x8) for the first and GPU 1 (x4, chipset) for the second. Measured per GPU and direction (32 MB, pinned): GPU 0 5.62 / 5.79 GB/s (to / from host), GPU 1 2.79 / 3.32 GB/s; both GPUs at once and opposite directions at once do not slow each other (5.5 / 2.8, 5.7 / 3.3, 5.5 / 3.3).
* Physical limits (raw, 128b/130b): x8 Gen3 7.9 GB/s, x4 Gen3 3.9 GB/s. Measured: 71 % and 71-84 %: the copy path is near the link (typical PCIe payload / protocol overhead is 15-20 %). **No transfer-kernel optimisation is worthwhile**; the gap to the link limit is ~1.1x at best. No PCIe 5.0 figure was measured anywhere; any earlier reading of the bandwidths as Gen5 results is wrong.

**Tiled / pipelined relay (measured, `l0tile.txt`; rows of 9216 B, GPU0 -> host -> GPU1 wall, median of 100).** Splitting the relay into tiles whose host -> device copy starts as soon as the tile's device -> host event completed: 64 rows 303 us (one tile) -> 259 us (32 rows per tile), 128 rows 585 -> 485 us (64-row tiles), 16 rows 88 -> 83 us (8-row tiles); tiles of 1-2 rows are slower (per-copy cost ~10 us). Fit: **35 us + 3.5 us per row** to GPU 1, 35 us + 3.8 us per row back. Event synchronisation costs 6-17 us per copy (section 32).

**What this changes in section 32 (the exchange design).** Expert parallel (return 4 of 8 expert outputs of all T rows, `T*4*9 KB`) and tensor parallel (exchange the full activations twice per layer) do not pay: for T=64 the return alone is 4*64 rows = ~1 ms against a MoE time of ~1 ms per layer-call. A **token-direction split of the MoE sub-layer** does: the MoE block of a row depends only on that row (every T>1 pass is bit-identical to the T=1 path, so the per-row result does not depend on which rows share the launch), and the rows' dependency on the causal attention is respected because the helper receives the rows only after the attention / residual of the layer and returns the combine output before the MLP short conv (whose history stays on GPU 0). GPU 1 is then a stateless helper (weights only; no KV, no conv state, no mirroring); the exchange is h rows out and h rows back per layer-call, one round trip per layer-call (48), no further reduction is possible because layer l+1 needs layer l's output. This is not a split "ignoring causal dependence" of tokens: attention and the controller stay on GPU 0 for all rows.

**Model (`tools/mgpu2/model.py`, output `model_out.md`).** Measured: the MoE section time per layer-call on one B60 (kernel sums of the verify timeline, build_exp145: T=32 0.70, 64 0.97, 128 1.53, 256 2.66 ms) and the relay fit above. Estimated: the helper's MoE time at fewer rows (interpolated; floor 0.5 ms at <= 8 rows because the experts are still streamed), and the PCIe 4.0 / 5.0 columns (slope /2 and /4; the fixed ~35 us stays, it is host / driver dominated; a 15 us variant is shown). Estimated pass time = measured single-B60 pass - 48 * (MoE alone - MoE split):

| T | single B60 pass (measured, ms) | PCIe 3.0 (this host) | PCIe 4.0 est. | PCIe 5.0 est. |
|---|---|---|---|---|
| 32 | 59.4 | 56.0 (-5.7 %) | 55.6 | 55.5 (-6.6 %) |
| 64 | 94.2 | 86.1 (-8.6 %) | 84.8 | 84.3 (-10.5 %) |
| 128 | 167.1 | 150.4 (-10.0 %) | 147.0 | 145.3 (-13.0 %) |
| 256 | 318.6 | 281.8 (-11.6 %) | 275.8 | 271.1 (-14.9 %) |

Reading: even on this PCIe 3.0 host the model predicts ~9-12 % shorter wide passes; PCIe 5.0 adds only ~2-3 points, because the helper's own MoE time and the fixed latency dominate, not the bandwidth. An adaptive policy would use the helper only for T >= 48 (at T <= 16 the fixed 70 us round trip x 48 exceeds the saving). End-to-end effect: the verify width of the scheduler is mostly <= 64 (copy cap 63), so the average gain on the 13-prompt set is expected to be a few percent (estimate, not measured), well below the 400 / 250 targets.

**Status.** The model is an *estimate*. The requested single-layer two-GPU run (GPU 1 as the MoE helper inside the engine, with a bit-exact comparison of the combine output against the single-GPU pass) has **not** been run: it needs a helper entry point in libxik that runs router, grouping, activation quantisation, the planar expert kernels and the combine for h given rows on device 1 (its own `xik_ctx`, weights loaded on both cards, ~2x model load time), and the bounded host relay of the rows; none of this exists yet (the old mirrored two-GPU mode is not reused). Bit-exactness is argued from the row independence above and must be confirmed by that run before anything is called exact.

## 34. One-layer two-GPU MoE token split: measured, bit-exact; model check; logical-visit pipeline (estimate); independent drafter

Code (branch `mgpu-single-stream`, nothing of the single-B60 path changed; needs `XIK_MGPU=1`): `moe_block_T` (the router + expert + combine launches of `run_layer` for T > 1, copied), `xik_moe_split_bench` (end of `kernels/xik.cpp`), `xi-run --moe-split`.
Procedure per configuration: rows of a deterministic input go to GPU 0's `in[0]`; reference = all T rows on GPU 0. Split run: GPU 0 relays the last h input rows (tiles of 16 rows, Level Zero copies on a separate in-order queue, GPU0 -> pinned host -> GPU1, the host only polls event status with a 5 s bound),
GPU 1 (worker thread) runs the MoE of the h rows, relays its combine output back, while GPU 0 runs the MoE of the other T-h rows concurrently. No GPU kernel polls host memory. Result compared bitwise with the reference.
Layer 7 = planar INT3 experts (44 of the 48 visits), layer 21 = MXFP8 experts (4 visits). Medians of 20 (`tools/mgpu2/moe_split_measured.txt`, microseconds, whole sub-layer including router and combine, input relay and return included in "split").

**Bit-exactness: 0 mismatching floats in all 32 configurations** (T = 32 / 64 / 128 / 256, h = T/8 ... T/2, both expert formats; the rows computed on GPU 1 and the rows computed in a smaller batch on GPU 0 equal the one-GPU result of the full batch).

| layer | T | one GPU | best split (h) | change | GPU0 alone (T-h rows) | GPU1 alone (h rows) |
|---|---|---|---|---|---|---|
| 7 (INT3) | 32 | 895 | 842 (12) | -5.9 % | 791 | 544 |
| 7 | 64 | 1094 | 1079 (16) | -1.4 % | 1023 | 584 |
| 7 | 128 | 1426 | 1339 (32) | -6.1 % | 1254 | 886 |
| 7 | 256 | 2294 | 2005 (64) | -12.6 % | 1869 | 1119 |
| 21 (MXFP8) | 32 | 2050 | 1758 (16) | -14.2 % | 1698 | 1491 |
| 21 | 64 | 2457 | 2260 (24) | -8.0 % | 2187 | 1870 |
| 21 | 128 | 3741 | 2902 (48) | -22.4 % | 2788 | 2384 |
| 21 | 256 | 6080 | 4434 (96) | -27.1 % | 4243 | 3021 |

**Model check (section 33 model vs measurement).** The model was too optimistic for T <= 64: it assumed the MoE time of a few rows falls off linearly toward a 0.5 ms floor; measured, the MoE time is almost flat in the number of rows (GPU 0 with 48 of 64 rows still needs 94 % of the one-GPU time, 1023 vs 1094 us) because the experts are streamed whatever the row count. Predicted T=64 gain 17 % per layer-call; measured 1.4 % (planar) / 8 % (MXFP8). At T >= 128 the prediction was within a factor of 2 (predicted 23 % / 29 % for T = 128 / 256; measured 6-22 % / 13-27 %). The model's pass-level numbers of section 33 (-8.6 ... -14.9 %) are therefore withdrawn.
Pass estimate from the measured per-layer-call gains (44 INT3 visits + 4 MXFP8 visits per pass; other kernels unchanged): T=32 -3.5 ms (-5.7 %), T=64 -1.5 ms (-1.5 %), T=128 -7.2 ms (-4.3 %), T=256 -19 ms (-6.0 %). Only T >= 128 is worth a helper; the scheduler uses T <= 64 for almost all rounds, so the end-to-end effect is below 1 % (estimate). Fixed cost seen in the measurement: relay in ~0.15-0.27 ms (h = 24-64 rows), 2 events + thread hand-off per visit.

**Physical-layer / visit structure (Phase 2).** `NSLOT = 48` visits per token: layers 0-5, core layers 6-17 visited three times (pass 0 uses slots 6-17, pass 1 slots 24-35, pass 2 slots 36-47), layers 18-23. KV cache and short-convolution history are indexed by visit slot, not by physical layer, so a contiguous range of visits owns its state completely: with stage 1 = visits 0-23 and stage 2 = visits 24-47 the stream (and the controller messages) crosses GPUs **once per chunk and nothing else crosses during a pass** (the loop re-visits the same physical layers, but on a different slot and, if assigned so, on a different GPU: weights of layers 6-17 are needed on both cards). The controller between passes runs on whichever GPU holds the pass end.
Chunks of one request are causally ordered through the visit-local KV (same GPU, in-order queue), so micro-chunk pipelining keeps attention, KV, conv history and the controller exact. Costs that appear: (a) every chunk rereads the expert weights (est. bytes per pass 14.1 GB at w=64 vs 28.2 GB for two w=64... see table), (b) after a pipelined pass, plain decode steps (T=1, which cannot be pipelined) run on GPU 0 and need the KV of the slots owned by GPU 1: ~147 KB per committed token (24 slots x 6 KB), and in the other direction for tokens produced by plain steps before the next pipelined verify: ~76-83 us of relay per token, asynchronous (a plain step is 9.8 ms), plus rollback bookkeeping on both cards.
Estimate (`tools/mgpu2/pipeline_model.py`, measured one-B60 pass times of width w split evenly over the stages + the measured relay of 3 tensors per chunk):

| T | C=1 (ms) | C=2 | C=4 | C=8 |
|---|---|---|---|---|
| 32 | 61.0 | 58.6 (-4 %) | 64.9 (+6 %) | 82.4 (+35 %) |
| 64 | 95.9 | 91.9 (-4 %) | 97.5 (+2 %) | 116.7 (+22 %) |
| 128 | 169.0 | 144.6 (-14 %) | 152.9 (-10 %) | 175.3 (+4 %) |
| 256 | 320.8 | 254.9 (-21 %) | 240.5 (-25 %) | 274.9 (-14 %) |

Expert + dense bytes read per pass (estimate, XIK_BYTES_EST based): T=256: 18.2 GB (C=1), 32.8 (C=2), 56.4 (C=4), 93.6 (C=8). Both GPUs compute at the same time for 66 % (C=2) / 80 % (C=4) / 89 % (C=8) of the pass (estimate, ideal stage balance). The pipeline loses at T <= 64 (the pass time of a half-width chunk is far more than half: P(32) = 61 ms vs P(64) = 96 ms) and wins only at T >= 128 (-14 ... -25 %), the same regime as the MoE split but with a larger effect; it needs the full two-card mirrored state machine (KV for 24 visits on each card, rollback on both) and gains nothing for plain decode (T=1). Not built; the first measurement to make is a stage-split pass at T=256 (2 x 24 visits).

**Independent draft model on GPU 1 (Phase 3).** No hidden-state-independent small drafter exists in the repository, and none can be trained here. What the numbers say: DSpark conditions on the target's hidden states; without it (`XI_NO_DSPARK=1`, prompt copy only) code runs at 112.3 tok/s instead of 165.6 (+47 % from DSpark, measured), std 271.3 vs 266.5 (DSpark does not help there). Drafting itself is ~8 % of the hybrid time on code (section 23: 0.15 s of 1.91 s); a drafter that overlaps the verify completely could remove at most that 8 %, while any hidden-state-independent drafter must keep ~95 % of DSpark's accepted tokens to break even. A prompt-copy proposer is already hidden-state independent and free (host side). Excluded on these numbers; an independent drafter is a model-training question, not an engine one.

**Not done:** the pipelined stage-split pass itself, per-kernel two-GPU timelines of a whole pass (the utilisation figures above are from the per-layer medians: for layer 7, T=256, h=64 GPU 1 computes 1119 us of the 2005 us split wall = 56 %, GPU 0 93 %, both at the same time for 56 % of the wall), and an end-to-end two-card run (needs the helper integrated in `run_layer`, per visit, and a bounded host relay thread).
