import sys,subprocess,re,collections
def dm(n):
    try: return subprocess.run(['c++filt'],input=n,capture_output=True,text=True).stdout.strip()
    except Exception: return n
cache={}
def short(n):
    if n not in cache:
        d=dm(n); d=re.sub(r'^typeinfo name for ','',d)
        d=re.sub(r'\(lambda at [^)]*\)','λ',d); d=re.sub(r'xik_ctx\*|::operator\(\)','',d)
        cache[n]=d[:110]
    return cache[n]
PRE=sys.argv[1]
for T in sys.argv[2:]:
    agg=collections.defaultdict(lambda:[0,0.0])
    tot=0
    for l in open(f'{PRE}.T{T}.tl'):
        t,a,b,n=l.rstrip('\n').split('\t',3); d=float(b)-float(a); k=short(n); agg[k][0]+=1; agg[k][1]+=d; tot+=d
    print(f'== T={T}: total {tot/1e3:.1f} ms, {sum(v[0] for v in agg.values())} kernels')
    for k,(c,d) in sorted(agg.items(),key=lambda x:-x[1][1])[:12]: print(f'  {d/1e3:8.2f} ms {100*d/tot:5.1f}%  x{c:4d}  {k}')
