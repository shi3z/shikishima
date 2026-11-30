#!/usr/bin/env python3
"""Phase-1 expert statistics from recorded T=1 routing (XIK_ROUTE_REC dump, 48 visits per decode step):
unique experts for windows of T consecutive tokens (what a T-token verification pass over the same text would stream), tokens per used expert,
re-visit overlap of the looped layers, reuse distance in streamed bytes, per-layer bytes.  usage: route_stats2.py route.bin"""
import sys, numpy as np
raw = open(sys.argv[1], 'rb').read()
n = int(np.frombuffer(raw[:8], np.uint64)[0]); ids = np.frombuffer(raw[8:8 + n * 32], np.int32).reshape(n, 8)
V = 48; nst = n // V; ids = ids[:nst * V].reshape(nst, V, 8)
layer = np.array(list(range(6)) + [l for p in range(3) for l in range(6, 18)] + list(range(18, 24)))
MB_P, MB_F = 3.24, 8.21  # planar INT3 w13 + w2 per expert, MXFP8 per expert (MB)
mb = np.array([MB_F if l >= 20 else MB_P for l in layer])
print(f"{nst} decode steps x {V} visits (6 tasks concatenated)")
print("window T | unique experts per visit (mean over visits) | tokens per used expert | expert bytes per visit vs T x (T=1 bytes)")
for T in (1, 2, 4, 8, 16, 32):
    us, tp = [], []
    for s0 in range(0, nst - T + 1, T):
        w = ids[s0:s0 + T]                       # T tokens x V visits x 8
        for v in range(V):
            u = np.unique(w[:, v, :]); us.append(len(u)); tp.append(T * 8 / len(u))
    us = np.array(us); tp = np.array(tp)
    print(f"  T={T:3d}: unique {us.mean():6.1f} (max {us.max()}), tokens/expert {tp.mean():5.2f}, bytes ratio vs independent tokens {us.mean() / (8 * T):.3f}")
# expert bytes per step at T=1 and per layer
per_layer = {}
for v in range(V): per_layer[layer[v]] = per_layer.get(layer[v], 0) + 8 * mb[v]
tot = sum(per_layer.values())
print(f"expert bytes per decode step (T=1): {tot:.0f} MB (planar visits {sum(8*mb[v] for v in range(V) if layer[v] < 20):.0f} MB, MXFP8 visits {sum(8*mb[v] for v in range(V) if layer[v] >= 20):.0f} MB)")
print("per physical layer (MB per step, incl. re-visits): " + ' '.join(f"{l}:{per_layer[l]:.0f}" for l in sorted(per_layer)))
# re-visit reuse within a step: experts of pass p of layer l also used in pass p+1 -> bytes that a perfect cache would save, and the reuse distance (bytes streamed in between)
save, dist = 0.0, []
attn_mb = 15.15
for s in range(nst):
    for p in range(2):
        for l in range(6, 18):
            v0 = 6 + p * 12 + (l - 6); v1 = v0 + 12
            common = len(set(ids[s, v0]) & set(ids[s, v1]))
            save += common * MB_P
            between = sum(8 * mb[v] + attn_mb for v in range(v0 + 1, v1))
            dist.append(between)
print(f"re-visit reuse (same token, pass p -> p+1, layers 6-17): {save / nst:.0f} MB per step could be served from a cache (= {save / nst / tot * 100:.1f} % of expert bytes); reuse distance {np.mean(dist):.0f} MB of other weights in between (L2 ~18 MB)")
# consecutive-token reuse at the same visit
cons = np.mean([len(set(ids[s, v]) & set(ids[s - 1, v])) for s in range(1, nst) for v in range(V)])
print(f"consecutive-token reuse at the same visit: {cons:.2f} of 8 experts ({cons / 8 * 100:.0f} %), distance = one full step (~{tot + 48 * attn_mb:.0f} MB)")
# frequency skew per layer (top-16 share)
sh = []
for l in range(24):
    vs = [v for v in range(V) if layer[v] == l]; c = np.bincount(ids[:, vs, :].ravel(), minlength=128).astype(float); c /= c.sum(); sh.append(np.sort(c)[::-1][:16].sum())
print(f"hottest 16 of 128 experts per layer take {np.mean(sh) * 100:.1f} % of the uses (uniform 12.5 %)")
