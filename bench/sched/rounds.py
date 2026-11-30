# usage: python3 rounds.py <dir> names...  -> per prompt / mode: time and tokens by round kind, losing rounds (realised rate below the
# plain rate), copy rounds trimmed below the available proposal, mean decision overhead.
import json, sys, os, statistics as S
d = sys.argv[1]
for nm in sys.argv[2:]:
    for mode in ["copy", "dspark", "hybrid"]:
        f = f"{d}/{nm}.{mode}.rounds"
        if not os.path.exists(f): continue
        R = [json.loads(l) for l in open(f)]
        if not R: continue
        tot = sum(r["t_ctl_ms"] + r["t_ingest_ms"] + r["t_draft_ms"] + r["t_verify_ms"] + r["t_commit_ms"] for r in R)
        pl = [r["t_verify_ms"] for r in R if r["kind"] == "plain"]
        tp = S.median(pl) if pl else 9.4
        agg = {}
        for r in R:
            a = agg.setdefault(r["kind"], [0, 0, 0.0, 0, 0.0])
            t = r["t_ctl_ms"] + r["t_ingest_ms"] + r["t_draft_ms"] + r["t_verify_ms"] + r["t_commit_ms"]
            a[0] += 1; a[1] += r["committed"]; a[2] += t
            if r["kind"] != "plain" and r["committed"] / t < 1 / tp: a[3] += 1; a[4] += t - r["committed"] * tp
        trim = sum(1 for r in R if r["kind"] == "copy" and r["k"] < r["cand"])
        miss = sum(1 for r in R if r["kind"] != "copy" and r["copy_match"] >= 12)
        ntok = sum(r["committed"] for r in R)
        s = f"{nm:13s} {mode:6s} {ntok/tot*1e3:6.1f} tok/s (rounds only) | "
        s += " | ".join(f"{k} {v[0]}r {v[1]}tok {v[2]:.0f}ms ({v[1]/v[2]*1e3:.0f}/s) losing {v[3]} (-{v[4]:.0f}ms)" for k, v in sorted(agg.items()))
        s += f" | copy trimmed {trim} | non-copy rounds with match>=12: {miss} | ctl {sum(r['t_ctl_ms'] for r in R):.1f}ms"
        print(s)
