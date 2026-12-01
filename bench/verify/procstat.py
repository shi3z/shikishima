#!/usr/bin/env python3
"""Sample one process (and its threads) until it exits: open /dev/dri nodes, the xe driver's per-client fdinfo (drm-pdev,
drm-cycles-<engine>, drm-total-cycles-<engine>, drm-resident-*), CPU time (utime/stime) and thread count.
usage: procstat.py <pid> <interval s> <out.jsonl>     Read-only (procfs); no root needed for one's own processes."""
import json, os, sys, time
pid, dt, out = int(sys.argv[1]), float(sys.argv[2]), sys.argv[3]
tck = os.sysconf('SC_CLK_TCK')
def sample():
    r = {'t': time.time(), 'nodes': set(), 'clients': {}}
    try:
        st = open(f'/proc/{pid}/stat').read().rsplit(')', 1)[1].split()
        r['utime_s'], r['stime_s'], r['threads'] = int(st[11]) / tck, int(st[12]) / tck, int(st[17])
        for fd in os.listdir(f'/proc/{pid}/fd'):
            try: tgt = os.readlink(f'/proc/{pid}/fd/{fd}')
            except OSError: continue
            if not tgt.startswith('/dev/dri/'): continue
            r['nodes'].add(tgt)
            kv = {}
            for l in open(f'/proc/{pid}/fdinfo/{fd}'):
                if l.startswith('drm-'):
                    k, v = l.split(':', 1); kv[k.strip()] = v.strip()
            cid = kv.get('drm-client-id')
            if cid and cid not in r['clients']: r['clients'][cid] = kv
    except (FileNotFoundError, ProcessLookupError): return None
    r['nodes'] = sorted(r['nodes']); return r
with open(out, 'w') as f:
    while True:
        s = sample()
        if s is None: break
        f.write(json.dumps(s) + '\n'); f.flush(); time.sleep(dt)
