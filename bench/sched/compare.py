# usage: python3 compare.py <cost log> <oracle dir> <col=dir:mode>...   e.g. plain=old:plain old=old:hybrid new=new1:hybrid
# Measured decode-only median tok/s per prompt for every column, token-sequence identity against the plain run (same prompt),
# and, separately, the hindsight ORACLE estimate (oracle.py model: perfect knowledge of every acceptance; not measured).
import sys, re, os, math, json, subprocess
cost, odir, cols = sys.argv[1], sys.argv[2], [c.split("=") for c in sys.argv[3:]]
names = ["code", "history", "prose", "repeat", "edit_py", "jsonl", "std", "reasoning_v1", "code_v1", "h_sqlfix", "h_summary", "h_csv", "h_jp"]
def tps(f):
    if not os.path.exists(f): return float("nan")
    m = re.search(r"decode-only median ([0-9.]+)", open(f).read()); return float(m.group(1)) if m else float("nan")
def ids(f): return open(f).read().strip().split(",") if os.path.exists(f) else None
orc = {}
out = subprocess.run(["python3", os.path.join(os.path.dirname(__file__), "oracle.py"), odir, cost] + names, capture_output=True, text=True).stdout
for l in out.splitlines():
    w = l.split(); orc[w[0]] = float(w[2])
print("| prompt | " + " | ".join(c[0] for c in cols) + " | identical to plain | ORACLE estimate (not measured) |")
print("|---" * (len(cols) + 3) + "|")
geo = {c[0]: [] for c in cols}
for nm in names:
    row = []; same = []
    pl = None
    for c in cols:
        d, mode = c[1].split(":")
        v = tps(f"{d}/{nm}.{mode}.log"); row.append(v)
        if v == v: geo[c[0]].append((nm, v))
        if mode == "plain": pl = ids(f"{d}/{nm}.plain.ids")
    for c in cols:
        d, mode = c[1].split(":")
        if mode == "plain": continue
        h = ids(f"{d}/{nm}.{mode}.ids")
        if h is not None and pl is not None: same.append(f"{c[0]}:{'yes' if h == pl else 'NO'}")
    print(f"| {nm} | " + " | ".join(f"{v:.1f}" for v in row) + f" | {' '.join(same)} | {orc.get(nm, float('nan')):.1f} |")
for sub, lab in [(names[:6], "6 tasks"), (names, "all 13")]:
    s = []
    for c in cols:
        xs = [v for n, v in geo[c[0]] if n in sub]
        s.append(f"{c[0]} {math.exp(sum(map(math.log, xs)) / len(xs)):.1f}" if len(xs) == len(sub) else f"{c[0]} -")
    print(f"geo-mean {lab}: " + ", ".join(s))
