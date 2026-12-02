#!/usr/bin/env python3
"""Logical-visit pipeline over two GPUs, estimate.  Visits (execution order): layers 0-5, core layers 6-17 (pass 0), 24-35 (pass 1), 36-47 (pass 2), layers 18-23.
KV cache and short-convolution history exist per VISIT slot (48 slots), so a visit's state lives on the GPU that executes it.  Stage 1 = visits 0..23, stage 2 = 24..47
(24 visits each).  The activation stream + the controller messages (3 tensors x D floats per row) cross once per chunk (35 us + 3.5 us/row/tensor, tiled relay, measured).
MEASURED inputs: GPU span of one verify pass at width w on one B60 (build_exp145 timeline; w=4 from width_table, wall) and the estimated bytes of a pass (bench/verify/phase1/width_table.md).
Pass time of a width-w chunk is split evenly over the two stages (estimate: visits cost about the same; the LM head is only ~0.6 ms).  Chunks of one request are causally ordered:
chunk j+1's attention at a visit needs chunk j's K/V of the same visit, which is on the same GPU (in-order queue), so no cross-GPU KV traffic inside a pass."""
P = {4: 18.3, 8: 25.9, 16: 38.9, 32: 61.0, 64: 95.9, 128: 169.0, 256: 320.8}   # ms, measured (one B60)
GB = {4: 4.55, 8: 6.50, 16: 9.36, 32: 11.7, 64: 14.1, 128: 16.4, 256: 18.2}     # GB per pass, estimate (XIK_BYTES_EST)
def handoff(w): return (35 + 3.5 * 3 * w) * 1e-3   # ms
print("| T | chunks C | chunk width | est. pass time (ms) | vs one B60 | est. bytes read per pass (GB) | stream crossings per pass | GPU0 / GPU1 busy share of wall |")
print("|---|---|---|---|---|---|---|---|")
for T in (32, 64, 128, 256):
    for C in (1, 2, 4, 8):
        w = T // C
        if w not in P: continue
        if C == 1: t = P[T]; busy = "100 % / 0 % (GPU 1 idle)"; cross = 0
        else:
            s = P[w] / 2; t = C * s + handoff(w) + s; cross = C
            busy = f"{100*C*s/t:.0f} % / {100*C*s/t:.0f} %"
        print(f"| {T} | {C} | {w} | {t:.1f} | {100*(t/P[T]-1):+.0f} % | {C*GB[w]:.1f} | {cross} | {busy} |")
