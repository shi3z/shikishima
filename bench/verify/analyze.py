#!/usr/bin/env python3
"""Report for bench/verify/run_all.sh output: single-GPU evidence, both-GPU monitor, llamaperf / xi-run speeds, old vs new scheduler
round statistics, XIK_BYTES_EST estimates (not hardware counters), speed-up decomposition.  usage: analyze.py <run dir> [more run dirs for
serve repeats]"""
import glob, json, math, os, re, statistics as st, sys

D = sys.argv[1]; REP = sys.argv[2:]
def rd(p):
    try: return open(p).read()
    except OSError: return ''
def med(v): return st.median(v) if v else float('nan')
out = []
def P(s=''): out.append(s)

# ---------------------------------------------------------------- monitor (both GPUs)
t0 = float(rd(f'{D}/gpustat_t0').split()[1])
devs, rows = {}, []
for l in rd(f'{D}/gpustat_all.txt').splitlines():
    m = re.match(r'# dev(\d) .* pci=(\S+) uuid=(\S+)', l)
    if m: devs[int(m[1])] = (m[2], m[3]); continue
    if l.startswith('#') or '|' not in l: continue
    f = l.split('|'); t = t0 + float(f[0])
    r = {'t': t}
    for x in f[1:]:
        w = x.split(); d = int(w[0][3:])
        r[d] = dict(vram=float(w[1]), busy=float(w[3]), mhz=float(w[4]), w=float(w[5]))
    rows.append(r)
def window(n):
    w = rd(f'{D}/{n}.window').split()
    return (float(w[1]), float(w[3])) if len(w) >= 4 else None
def mon(n):
    w = window(n)
    if not w: return None
    sel = [r for r in rows if w[0] <= r['t'] <= w[1]]
    res = {}
    for d, (pci, uuid) in devs.items():
        v = [r[d] for r in sel if d in r]
        if not v: continue
        res[pci] = dict(vram_max=max(x['vram'] for x in v), busy=st.mean(x['busy'] for x in v if x['busy'] >= 0),
                        w=st.mean(x['w'] for x in v if x['w'] > 0), w_max=max(x['w'] for x in v), mhz=max(x['mhz'] for x in v), n=len(v))
    return res

# ---------------------------------------------------------------- engine process (procstat)
def proc(n):
    L = [json.loads(l) for l in rd(f'{D}/{n}.proc.jsonl').splitlines() if l.strip()]
    if len(L) < 2: return None
    nodes = sorted({x for s in L for x in s['nodes']})
    pdevs = sorted({c.get('drm-pdev') for s in L for c in s['clients'].values()})
    def eng(s, e):
        a = b = 0
        for c in s['clients'].values():
            a += int(c.get(f'drm-cycles-{e}', 0)); b = max(b, int(c.get(f'drm-total-cycles-{e}', 0)))
        return a, b
    a0, b0 = eng(L[0], 'ccs'); a1, b1 = eng(L[-1], 'ccs')
    c0, _ = eng(L[0], 'bcs'); c1, _ = eng(L[-1], 'bcs')
    vr = max(sum(int(c.get('drm-resident-vram0', '0 KiB').split()[0]) for c in s['clients'].values()) for s in L) / 1024
    wall = L[-1]['t'] - L[0]['t']
    cpu = (L[-1]['utime_s'] + L[-1]['stime_s']) - (L[0]['utime_s'] + L[0]['stime_s'])
    # timestamp frequency from total-cycles vs wall
    hz = (b1 - b0) / wall if wall > 0 and b1 > b0 else float('nan')
    return dict(nodes=nodes, pdevs=pdevs, vram=vr, ccs=(a1 - a0) / (b1 - b0) * 100 if b1 > b0 else float('nan'),
                ccs_s=(a1 - a0) / hz if hz == hz else float('nan'), bcs=(c1 - c0) / (b1 - b0) * 100 if b1 > b0 else float('nan'),
                cpu=cpu / wall * 100, wall=wall, threads=max(s['threads'] for s in L))

def devinfo(n):
    t = rd(f'{D}/{n}.server.log') + rd(f'{D}/{n}.log')
    return [l for l in t.splitlines() if l.startswith('DEVINFO')]

# ---------------------------------------------------------------- rounds
def requests(path, drop_first=True):
    reqs, cur = [], []
    for l in rd(path).splitlines():
        if not l.strip(): continue
        r = json.loads(l)
        if r['round'] == 0 and cur: reqs.append(cur); cur = []
        cur.append(r)
    if cur: reqs.append(cur)
    return reqs[1:] if drop_first and len(reqs) > 1 else reqs
def rstats(reqs):
    S = []
    for q in reqs:
        s = dict(plain=0, copy=0, dspark=0, dspark_k0=0, verify=0, reject=0, acc_copy=0, acc_dspark=0, cand=0, committed=0, t=0.0,
                 t_verify=0.0, t_draft=0.0, t_ingest=0.0, t_commit=0.0, t_ctl=0.0, t_plain=0.0, t_copy=0.0, t_dspark=0.0, runs=[])
        for r in q:
            k = r['kind']; tt = r['t_ctl_ms'] + r['t_ingest_ms'] + r['t_draft_ms'] + r['t_verify_ms'] + r['t_commit_ms']
            if k == 'dspark' and r['k'] == 0: s['dspark_k0'] += 1
            else: s[k] += 1
            if r['k'] > 0:
                s['verify'] += 1; s['cand'] += r['k']; s['runs'].append(r['acc'])
                if r['acc'] < r['k']: s['reject'] += 1
                s['acc_' + k] += r['acc']
            s['committed'] += r['committed']; s['t'] += tt
            for c in ('verify', 'draft', 'ingest', 'commit', 'ctl'): s['t_' + c] += r[f't_{c}_ms']
            s['t_' + ('plain' if (k == 'plain' or r['k'] == 0) and k != 'copy' else k)] += tt
        S.append(s)
    keys = [k for k in S[0] if k != 'runs']
    m = {k: st.mean(s[k] for s in S) for k in keys}
    m['runs'] = [x for s in S for x in s['runs']]; m['n'] = len(S)
    return m

# ---------------------------------------------------------------- bytes estimate
def bytes_est(n):
    lines = [l for l in rd(f'{D}/d_{n}.log').splitlines() if l.startswith('BYTES_EST decode')]
    sizes = [l for l in rd(f'{D}/d_{n}.log').splitlines() if l.startswith('BYTES_EST sizes')]
    if not lines: return None
    l = lines[-1]  # the measured run (the first block is the warm-up run)
    g = dict(re.findall(r'(experts|dense|attention|kv|head|drafter|ingest|total) ([0-9.]+)', l.split('GB:')[1]))
    g = {k: float(v) for k, v in g.items()}
    cnt = dict(passes=int(re.search(r'target passes (\d+)', l)[1]), rows=int(re.search(r'rows (\d+)', l)[1]),
               drafts=int(re.search(r'drafts (\d+)', l)[1]), ingests=int(re.search(r'ingest calls (\d+)', l)[1]),
               dist=float(re.search(r'experts/call ([0-9.]+)', l)[1]))
    # wasted: rows past the committed count of each verify pass (expert bytes of experts only those rows needed)
    ev = rd(f'{D}/d_{n}.bytes').split('R\n')[-1].splitlines()
    passes = [list(map(float, x.split()[1:])) for x in ev if x.startswith('P')]
    drafts = [float(x.split()[1]) for x in ev if x.startswith('D')]
    wasted = wd = 0.0; acc_hist = {}
    if n != 'plain':
        rq = requests(f'{D}/d_{n}.rounds', drop_first=False)[-1]
        if len(rq) != len(passes): print(f'warn {n}: {len(rq)} rounds vs {len(passes)} passes', file=sys.stderr)
        for r, p in zip(rq, passes):
            T = int(p[1]); cum = p[3:]
            c = min(r['committed'], T)
            wasted += cum[T - 1] - cum[c - 1]
            if r['kind'] == 'dspark' and r['acc'] == 0: wd += drafts[0] if drafts else 0
    return dict(g=g, cnt=cnt, wasted=wasted / 1e9, wasted_draft=wd / 1e9, sizes=sizes[0] if sizes else '')

def ids_equal(a, b):
    x, y = rd(f'{D}/{a}').strip(), rd(f'{D}/{b}').strip()
    return bool(x) and x == y

# ================================================================= report
cfg = ['orig_old', 'old31', 'old63', 'new31', 'new63', 'new63_nodiag']
lp = {}
for c in cfg:
    vals = []
    for d in [D] + REP:
        try: vals.append([r['genTps'] for r in json.load(open(f'{d}/{c}.llamaperf.json'))['results']])
        except Exception: pass
    lp[c] = vals
P('## Single-GPU evidence (engine process, every configuration)')
P()
P('| run | process-visible GPUs (Level Zero) | engine queue device (PCI / UUID) | queues | /dev/dri opened | xe fdinfo pdev | process VRAM MiB | process ccs busy % | CPU % of one core | threads |')
P('|---|---|---|---|---|---|---|---|---|---|')
for n in cfg + [f'x_{c}' for c in ['old31', 'old63', 'new31', 'new63']]:
    di = devinfo(n); pr = proc(n)
    if not pr: continue
    vis = next((re.search(r'GPUs: (\d+)', l)[1] for l in di if 'process-visible' in l), 'n/a (no DEVINFO)')
    eq = next((re.search(r'pci=(\S+) uuid=(\S+)', l) for l in di if 'engine queue device' in l), None)
    q = next((re.search(r'main=(\d+) side=(\d+)', l) for l in di if 'exit' in l), None)
    P(f"| {n} | {vis} | {eq[1] + ' / ' + eq[2] if eq else 'n/a'} | {('main ' + q[1] + ', side ' + q[2]) if q else 'n/a'} | {', '.join(pr['nodes'])} | {', '.join(pr['pdevs'])} | {pr['vram']:.0f} | {pr['ccs']:.1f} | {pr['cpu']:.0f} | {pr['threads']} |")
P()
P('## Both GPUs during each run (gpustat: Sysman VRAM, GT busy = 1 - C6 residency, card power from hwmon energy; 250 ms samples)')
P()
P('| run | GPU | VRAM max MiB | GT busy % (mean) | power W mean / max | max MHz | samples |')
P('|---|---|---|---|---|---|---|')
for n in cfg + [f'x_{c}' for c in ['old31', 'old63', 'new31', 'new63', 'new63_lib0']]:
    m = mon(n)
    if not m: continue
    for pci, v in sorted(m.items()):
        P(f"| {n} | {pci} | {v['vram_max']:.0f} | {v['busy']:.1f} | {v['w']:.1f} / {v['w_max']:.1f} | {v['mhz']:.0f} | {v['n']} |")
P()
P('## llamaperf-bench 1.1.0 standard-1 (genTps per measured request; median; one line per repeat of the serve stage)')
P()
P('| configuration | runs | median | median of medians |')
P('|---|---|---|---|')
for c in cfg:
    if not lp[c]: continue
    meds = [med(v) for v in lp[c]]
    P(f"| {c} | {' / '.join(' '.join(f'{x:.1f}' for x in v) for v in lp[c])} | {', '.join(f'{x:.2f}' for x in meds)} | {med(meds):.2f} |")
P()
xr = {}
for f in sorted(glob.glob(f'{D}/x_*.log')):
    n = os.path.basename(f)[:-4]; m = re.search(r'decode-only median ([0-9.]+)', rd(f))
    if m: xr[n] = float(m[1])
pm = re.search(r'decode-only median ([0-9.]+)', rd(f'{D}/plain.log'))
P('## xi-run, std prompt (fixed), 256 tokens, decode-only median of 5 (+1 warm-up), same library / binary / GPU')
P()
P('| configuration | tok/s | output == plain |')
P('|---|---|---|')
if pm: P(f'| plain | {float(pm[1]):.1f} | (reference) |')
for n, v in xr.items(): P(f"| {n[2:]} | {v:.1f} | {'yes' if ids_equal(n + '.ids', 'plain.ids') else 'NO'} |")
P()
P('## Old vs new scheduler: per-request round statistics (llamaperf requests through xi-serve, warm-up dropped; and xi-run std runs)')
P()
hdr = ['plain rounds', 'copy rounds', 'DSpark rounds (K>0)', 'DSpark drafted, K trimmed to 0', 'verify passes (T>1)', 'rejections (acc < K)',
       'candidate tokens verified', 'accepted copy', 'accepted DSpark', 'mean accepted per verify', 'target passes total', 'ms: verify', 'ms: draft', 'ms: ingest', 'ms: commit', 'ms: decision',
       'ms: plain rounds', 'ms: copy rounds', 'ms: DSpark rounds', 'ms total (host wall, sync)', 'committed tokens']
cols = [('old31', 'old31'), ('old63', 'old63'), ('new31', 'new31'), ('new63', 'new63'), ('x_old31', 'x_old31'), ('x_new63', 'x_new63')]
RS = {}
for n, _ in cols:
    q = requests(f'{D}/{n}.rounds')
    if q: RS[n] = rstats(q)
P('| metric | ' + ' | '.join(n for n in RS) + ' |')
P('|---|' + '---|' * len(RS))
def row(lbl, f):
    P(f'| {lbl} | ' + ' | '.join(f(RS[n]) for n in RS) + ' |')
row('requests averaged', lambda s: str(s['n']))
for lbl, k in [('plain rounds', 'plain'), ('copy rounds', 'copy'), ('DSpark rounds (K>0)', 'dspark'), ('DSpark drafted, K trimmed to 0 (run as plain)', 'dspark_k0'),
               ('verify passes (T>1)', 'verify'), ('rejections (acc < K)', 'reject'), ('candidate tokens verified', 'cand'), ('accepted copy tokens', 'acc_copy'),
               ('accepted DSpark tokens', 'acc_dspark'), ('committed tokens', 'committed')]:
    row(lbl, lambda s, k=k: f'{s[k]:.1f}')
row('target passes (plain + verify + K=0)', lambda s: f"{s['plain'] + s['copy'] + s['dspark'] + s['dspark_k0']:.1f}")
row('drafts (DSpark rounds incl. K=0)', lambda s: f"{s['dspark'] + s['dspark_k0']:.1f}")
row('mean accepted run per verify', lambda s: f"{st.mean(s['runs']):.2f}" if s['runs'] else '-')
for lbl, k in [('ms verify/forward', 't_verify'), ('ms draft', 't_draft'), ('ms ingest', 't_ingest'), ('ms commit', 't_commit'), ('ms decision', 't_ctl'),
               ('ms in plain rounds', 't_plain'), ('ms in copy rounds', 't_copy'), ('ms in DSpark rounds', 't_dspark'), ('ms total (host wall incl. sync)', 't')]:
    row(lbl, lambda s, k=k: f'{s[k]:.1f}')
row('tok/s from round times', lambda s: f"{s['committed'] / s['t'] * 1e3:.1f}")
P()
P('Round logs (XI_ROUND_LOG) are rewritten per request: columns hold the last request of the run (xi-run: the 6 runs of the fixed prompt give the same tokens).')
P()
P('### Every llamaperf request (xi-serve per-request counters, warm-up request dropped; prompts carry a random nonce)')
P()
P('| configuration | requests | plain rounds | copy rounds | DSpark rounds | proposed tokens | accepted copy | accepted DSpark | accepted / proposed |')
P('|---|---|---|---|---|---|---|---|---|')
for c in cfg:
    reqs = []
    for d in [D] + REP:
        L = [json.loads(l.split('xi-serve spec: ', 1)[1]) for l in rd(f'{d}/{c}.server.log').splitlines() if 'xi-serve spec: ' in l]
        reqs += L[1:]
    if not reqs: continue
    m = lambda f: st.mean(f(r) for r in reqs)
    P(f"| {c} | {len(reqs)} | {m(lambda r: r['plain_rounds']):.1f} | {m(lambda r: r['copy']['rounds']):.1f} | {m(lambda r: r['dspark']['rounds']):.1f} | {m(lambda r: r['draft_tokens']):.1f} | {m(lambda r: r['copy']['accepted']):.1f} | {m(lambda r: r['dspark']['accepted']):.1f} | {m(lambda r: r['accepted_tokens']) / m(lambda r: r['draft_tokens']):.2f} |")
P()
P('### Time saved against plain decoding, by round kind (xi-run std, measured round times; plain step = mean plain-round time of the run)')
P()
P('| run | kind | rounds | committed tokens | ms | ms the same tokens cost as plain steps | saved ms |')
P('|---|---|---|---|---|---|---|')
for n in ['x_old31', 'x_old63', 'x_new31', 'x_new63']:
    q = requests(f'{D}/{n}.rounds')
    if not q: continue
    q = q[-1]; tt = lambda r: r['t_ctl_ms'] + r['t_ingest_ms'] + r['t_draft_ms'] + r['t_verify_ms'] + r['t_commit_ms']
    t1 = st.mean(tt(r) for r in q if r['kind'] == 'plain')
    tot = 0
    for k in ['plain', 'copy', 'dspark']:
        rr = [r for r in q if r['kind'] == k]
        c = sum(r['committed'] for r in rr); t = sum(tt(r) for r in rr); tot += c * t1 - t
        P(f'| {n} | {k} | {len(rr)} | {c} | {t:.1f} | {c * t1:.1f} | {c * t1 - t:+.1f} |')
    P(f'| {n} | all (plain step {t1:.2f} ms) | {len(q)} | {sum(r["committed"] for r in q)} | {sum(tt(r) for r in q):.1f} | | {tot:+.1f} |')
P()
P('Accepted run length per verify pass (consecutive accepted proposal tokens; histogram over all measured requests):')
P()
for n, s in RS.items():
    h = {}
    for x in s['runs']: b = x if x <= 8 else (16 if x <= 16 else (32 if x <= 32 else 63)); h[b] = h.get(b, 0) + 1
    P(f"- {n}: " + ', '.join(f"{'<=' if b in (16, 32, 63) else ''}{b}: {h[b]}" for b in sorted(h)))
P()
P('## XIK_BYTES_EST (model-based estimate of weight / KV bytes the passes must read; NOT a DRAM hardware counter), std prompt, measured run')
P()
BE = {n: bytes_est(n) for n in ['plain', 'old31', 'old63', 'new31', 'new63']}
BE = {n: v for n, v in BE.items() if v}
if BE:
    P(next(iter(BE.values()))['sizes'].replace('BYTES_EST sizes: ', 'Sizes: '))
    P()
    P('| per committed token (MB) | ' + ' | '.join(BE) + ' |')
    P('|---|' + '---|' * len(BE))
    ntok = 255  # committed decode tokens per run (256 generated, the first from the prompt pass)
    def brow(lbl, f): P(f'| {lbl} | ' + ' | '.join(f(v) for v in BE.values()) + ' |')
    brow('expert weights', lambda v: f"{v['g']['experts'] * 1e3 / ntok:.1f}")
    brow('attention weights', lambda v: f"{v['g']['attention'] * 1e3 / ntok:.1f}")
    brow('other dense (controllers, router, norms, conv)', lambda v: f"{(v['g']['dense'] - v['g']['attention']) * 1e3 / ntok:.1f}")
    brow('K/V cache', lambda v: f"{v['g']['kv'] * 1e3 / ntok:.1f}")
    brow('LM head', lambda v: f"{v['g']['head'] * 1e3 / ntok:.1f}")
    brow('DSpark drafter (draft + ingest)', lambda v: f"{(v['g']['drafter'] + v['g']['ingest']) * 1e3 / ntok:.1f}")
    brow('total', lambda v: f"{v['g']['total'] * 1e3 / ntok:.1f}")
    brow('of which: experts needed only by rejected verify rows', lambda v: f"{v['wasted'] * 1e3 / ntok:.1f}")
    brow('of which: drafts with nothing accepted', lambda v: f"{v['wasted_draft'] * 1e3 / ntok:.1f}")
    brow('target passes / drafts / ingest calls (per 256 tokens)', lambda v: f"{v['cnt']['passes']} / {v['cnt']['drafts']} / {v['cnt']['ingests']}")
    brow('rows processed by the target', lambda v: f"{v['cnt']['rows']}")
    brow('distinct experts per MoE call', lambda v: f"{v['cnt']['dist']:.2f}")
    brow('total GB per 256 tokens', lambda v: f"{v['g']['total']:.1f}")
    for n in BE:
        if n != 'plain': P(f"\n{n} output == plain: {'yes' if ids_equal(f'd_{n}.ids', 'plain.ids') else 'NO'}")
print('\n'.join(out))
