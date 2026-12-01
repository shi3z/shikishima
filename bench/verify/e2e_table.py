#!/usr/bin/env python3
"""Table of decode-only medians per prompt for the configurations of an e2e sweep + token identity with plain.
usage: e2e_table.py <dir> label=subdir:mode ...   (mode plain|hybrid; identity checked against the plain ids of the first plain label)"""
import math, os, re, sys
D = sys.argv[1]; cols = [a.split('=', 1) for a in sys.argv[2:]]
names = "code history prose repeat edit_py jsonl std reasoning_v1 code_v1 h_sqlfix h_summary h_csv h_jp".split()
def val(sub, mode, n):
    try: m = re.search(r'decode-only median ([0-9.]+)', open(f'{D}/{sub}/{n}.{mode}.log').read()); return float(m[1])
    except Exception: return None
def ids(sub, mode, n):
    try: return open(f'{D}/{sub}/{n}.{mode}.ids').read().strip()
    except Exception: return None
ref = next((c[1].split(':')[0] for c in cols if c[1].endswith(':plain')), None)
print('| prompt | ' + ' | '.join(c[0] for c in cols) + ' |'); print('|---|' + '---|' * len(cols))
g = [[] for _ in cols]; bad = []
for n in names:
    row = []
    for i, (lab, spec) in enumerate(cols):
        sub, mode = spec.split(':'); v = val(sub, mode, n); row.append(f'{v:.1f}' if v else '-')
        if v: g[i].append(math.log(v))
        if mode == 'hybrid' and ref:
            a, b = ids(sub, 'hybrid', n), ids(ref, 'plain', n)
            if a and b and a != b: bad.append((lab, n))
    print(f'| {n} | ' + ' | '.join(row) + ' |')
print('| geo-mean | ' + ' | '.join(f'{math.exp(sum(x)/len(x)):.1f}' if x else '-' for x in g) + ' |')
six = ['code', 'history', 'prose', 'repeat', 'edit_py', 'jsonl']
print('| geo-mean 6 tasks | ' + ' | '.join(
    (f"{math.exp(sum(math.log(val(*spec.split(':')[:1], spec.split(':')[1], n)) for n in six if val(spec.split(':')[0], spec.split(':')[1], n))/max(1,sum(1 for n in six if val(spec.split(':')[0], spec.split(':')[1], n)))):.1f}") for _, spec in cols) + ' |')
print('\ntoken-identity failures vs plain:', bad if bad else 'none')
