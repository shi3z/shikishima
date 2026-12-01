#!/usr/bin/env python3
"""Phase 1 table: verify width -> pass time, per-token time, expert reuse, estimated bytes per committed token, rollback loss, XMX utilisation estimate.
usage: width_report.py <width_std.txt (old attention)> <wtb4.txt (shared-load attention)> <width_std.bytes>   (bytes and XMX columns are ESTIMATES)"""
import re, statistics as st, sys
def wp(p):
    d = {}
    for l in open(p):
        w = l.split()
        if w and w[0] == 'WIDTH': d[int(w[1])] = tuple(map(float, w[2:5]))
    return d
A, B = wp(sys.argv[1]), wp(sys.argv[2])
# per-pass byte log of the width runs: "P pos T fixed cum_1 .. cum_T" (cum_t = expert bytes of the distinct experts used by rows 1..t)
by = {}
for l in open(sys.argv[3]):
    w = l.split()
    if w and w[0] == 'P':
        T = int(w[2]); by.setdefault(T, []).append((float(w[3]), list(map(float, w[4:4 + T]))))
one = st.median(c[0] for f, c in by[1]) if 1 in by else None
PEAK = 97.6e12          # measured fp16 DPAS peak, docs section 9-14
FLOP_ROW = 2 * 4.9e9    # estimated MACs per row: experts 3.06 G + attention 1.34 G + other dense 0.05 G + head 0.46 G (from the tensor sizes)
print('| T | pass ms (k_attn_p) | pass ms (shared-load attention) | ms per row | speed-up over T=1 per row | distinct-expert reuse (row-loads / loads) | est. MB per committed token (full accept) | commit(T) ms | commit(1) = rollback of T-1 rows ms | est. XMX use (fp16 peak) | pass(T) - 1 step: lost if only 1 row is accepted ms |')
print('|---|---|---|---|---|---|---|---|---|---|---|')
p1 = A[1][0]
for T in sorted(A):
    if T == 1: continue
    a = A[T][0]; b = B[T][0] if T in B else None
    reuse = est = '-'
    if T in by and one:
        fixed = st.median(f for f, c in by[T]); ex = st.median(c[T - 1] for f, c in by[T])
        reuse = f'{T * one / ex:.2f}'; est = f'{(fixed + ex) / T / 1e6:.0f}'
    bb = b if b else a; xmx = T * FLOP_ROW / (bb * 1e-3) / PEAK * 100
    print(f'| {T} | {a:.1f} | {(f"{b:.1f}" if b else "n/m")} | {bb / T:.2f} | {p1 / (bb / T):.1f}x | {reuse} | {est} | {A[T][1]:.2f} | {A[T][2]:.2f} | {xmx:.1f} % | {bb - p1:.1f} |')
