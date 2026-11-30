# usage: python3 oracle.py <dir with <name>.oracle.json> <cost log> names...
# Per-position acceptance of every source along the plain greedy output, and the hindsight-optimal schedule (ORACLE: knows every
# acceptance in advance; an upper bound, not achievable) under the measured cost model.
import json, sys, re
d, costf, names = sys.argv[1], sys.argv[2], sys.argv[3:]
C = {m.group(1): float(m.group(2)) for m in re.finditer(r"COST (\S+) ([0-9.]+)", open(costf).read())}
def cv(T):  # verify(T) + commit
    return C["plain"] if T == 1 else C[f"verify{T}"] + C[f"commit{T}"]
def pref(a, b):
    k = 0
    while k < len(a) and k < len(b) and a[k] == b[k]: k += 1
    return k
for nm in names:
    o = json.load(open(f"{d}/{nm}.oracle.json")); out = o["out"]; n = len(out)
    ad = [pref(o["drafts"][i], out[i + 1:]) for i in range(n)]
    ac = [pref(o["copies"][i], out[i + 1:]) for i in range(n)]
    INF = 1e18; f = [0.0] * (n + 70); ch = [None] * n
    for i in range(n - 1, -1, -1):
        best = (C["plain"] + f[i + 1], ("p", 0))
        if ac[i] > 0: best = min(best, (cv(1 + ac[i]) + f[min(n, i + 1 + ac[i])], ("c", ac[i])))
        if ad[i] > 0: best = min(best, (C["draft"] + cv(1 + ad[i]) + f[min(n, i + 1 + ad[i])], ("d", ad[i])))
        f[i], ch[i] = best
    # single-source oracles (hindsight K, one source + plain)
    def one(src, extra):
        g = [0.0] * (n + 70)
        for i in range(n - 1, -1, -1):
            g[i] = C["plain"] + g[i + 1]
            if src[i] > 0: g[i] = min(g[i], extra + cv(1 + src[i]) + g[min(n, i + 1 + src[i])])
        return g[0]
    i, seq = 0, []
    while i < n - 1:
        k, a = ch[i]; seq.append(k + (str(a) if a else "")); i += 1 + a
    tot = f[0]
    print(f"{nm:13s} oracle {(n-1)/tot*1e3:6.1f} tok/s | copy-only oracle {(n-1)/one(ac,0)*1e3:6.1f} | dspark-only oracle {(n-1)/one(ad,C["draft"])*1e3:6.1f} | plain {1e3/C['plain']:5.1f} | "
          f"mean acc dspark(K7) {sum(ad)/n:.2f} copy {sum(ac)/n:.2f} | rounds {len(seq)} p{sum(s=='p' for s in seq)} c{sum(s[0]=='c' for s in seq)} d{sum(s[0]=='d' for s in seq)}")
