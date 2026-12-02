#!/usr/bin/env python3
"""One-layer token-split MoE offload model (GPU1 = stateless MoE helper, GPU0 keeps all state).  Per layer-call: GPU0 sends h rows of the MoE input
(9216 B each) to GPU1 through host memory, runs the MoE of the other T-h rows itself, GPU1 returns the h combine outputs.  Per-row arithmetic is independent of T
(exact verify), so the split is bit-exact by construction (to be confirmed by the 1-layer run).
MEASURED inputs: M(T) = MoE-section kernel time per layer-call on one B60 (sum of kernel durations / 48, verify timeline of build_exp145, T>=32);
relay time of h tiled rows = LAT + SLOPE*h  (tools/mgpu2/l0tile.txt: 35 us + 3.5 us/row to GPU1, 35 us + 3.8 us/row back; Gen3: x8 + chipset x4).
ESTIMATED: M(h) for h not measured (linear interpolation, M(16)=0.55, M(8)=0.50 ms (memory-bound floor: a helper with few rows still streams most experts; optimistic variant 0.45 / 0.30 in the notes)), and the PCIe 4.0 / 5.0 columns (slope / 2, / 4; fixed latency unchanged
because it is software / host dominated)."""
import sys
M = {8: .50, 16: .55, 32: .699, 64: .973, 128: 1.531, 256: 2.662}
def m(h):
    if h <= 0: return 0.0
    ks = sorted(M)
    if h >= ks[-1]: return M[ks[-1]] * h / ks[-1]
    for a, b in zip(ks, ks[1:]):
        if a <= h <= b: return M[a] + (M[b] - M[a]) * (h - a) / (b - a)
    return M[ks[0]] * h / ks[0]
def layer(T, h, div, lat=35.0):
    if h == 0: return m(T)
    chain = (lat + 3.5 * h / div) * 1e-3 + m(h) + (lat + 3.8 * h / div) * 1e-3
    return max(m(T - h), chain)
def best(T, div, lat=35.0):
    return min(((layer(T, h, div, lat), h) for h in range(0, T, 4)), key=lambda x: x[0])
PASS = {32: 59.4, 64: 94.2, 128: 167.1, 256: 318.6}
print("| T | pass 1 B60 (ms, measured) | link | best h rows to GPU1 | MoE/layer-call alone -> split (ms) | pass estimate (ms) | change |")
print("|---|---|---|---|---|---|---|")
for T in (32, 64, 128, 256):
    for name, div, lat in (("PCIe3 (this host)", 1, 35), ("PCIe4 est.", 2, 35), ("PCIe5 est.", 4, 35), ("PCIe5 est., latency 15 us", 4, 15)):
        t, h = best(T, div, lat); p = PASS[T] - 48 * (m(T) - t)
        print(f"| {T} | {PASS[T]:.1f} | {name} | {h} | {m(T):.2f} -> {t:.2f} | {p:.1f} | {100*(p/PASS[T]-1):+.1f} % |")
