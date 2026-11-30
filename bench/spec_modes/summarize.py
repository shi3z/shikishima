# usage: python3 summarize.py <outdir>  -> markdown table: decode-only tok/s, accepted (copy / dspark), fallbacks, identical tokens vs plain
import re, sys, os, math
d = sys.argv[1]
names = ["code", "history", "prose", "repeat", "edit_py", "jsonl", "std"]
modes = ["plain", "copy", "dspark", "hybrid", "fallback", "xplain", "xhybrid"]
def tps(f):
    if not os.path.exists(f): return float("nan")
    m = re.search(r"decode-only median ([0-9.]+)", open(f).read()); return float(m.group(1)) if m else float("nan")
def acc(f):
    if not os.path.exists(f): return None
    m = re.search(r"accepted: copy (\d+) dspark (\d+) \| near-tie fallbacks (\d+) \(T=1 changed the token (\d+), accepted tokens given up (\d+)", open(f).read())
    return m.groups() if m else None
def ids(f):
    return open(f).read().strip().split(",") if os.path.exists(f) else []
print("| task | " + " | ".join(modes) + " | copy acc (hybrid) | dspark acc (hybrid) | fallbacks (changed, lost) | identical-to-plain prefix in tokens, = all 256 (copy / dspark / hybrid / fallback / exact-mode hybrid vs exact-mode plain) |")
print("|" + "---|" * (len(modes) + 5))
geo = {m: [] for m in modes}
for t in names:
    v = {m: tps(f"{d}/{t}.{m}.log") for m in modes}
    for m in modes:
        if v[m] == v[m]: geo[m].append(v[m])
    ah = acc(f"{d}/{t}.hybrid.log"); af = acc(f"{d}/{t}.fallback.log")
    p = ids(f"{d}/{t}.plain.ids")
    def pre(m):
        h = ids(f"{d}/{t}.{m}.ids"); pp = ids(f"{d}/{t}.xplain.ids") if m == "xhybrid" else p; n = min(len(pp), len(h))
        k = next((i for i in range(n) if pp[i] != h[i]), n)
        return "=" if k == n and len(pp) == len(h) else str(k)
    print(f"| {t} | " + " | ".join(f"{v[m]:.1f}" for m in modes) + f" | {ah[0] if ah else '-'} | {ah[1] if ah else '-'} | " + (f"{af[2]} ({af[3]}, {af[4]})" if af else "-") + f" | {pre('copy')} / {pre('dspark')} / {pre('hybrid')} / {pre('fallback')} / exact: {pre('xhybrid')} |")
six = names[:6]
for m in modes:
    xs = [tps(f"{d}/{t}.{m}.log") for t in six]
    if any(x != x for x in xs): continue
    print(f"geo-mean 6 tasks {m}: {math.exp(sum(map(math.log, xs)) / len(xs)):.1f}")
