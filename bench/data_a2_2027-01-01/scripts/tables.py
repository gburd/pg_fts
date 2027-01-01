import glob,re,math,collections
R='/scratch/pg_fts/scratch-120-a/results/'
med=lambda v:(lambda s:(s[(len(s)-1)//2]+s[len(s)//2])/2)(sorted(v)); gm=lambda v: math.exp(sum(map(math.log,v))/len(v))
def load(o,ext='hn'):
    V=collections.defaultdict(lambda: collections.defaultdict(dict)); md={}; bad=0
    for f in glob.glob(R+'raw/%s/*.%s'%(o,ext)):
        m=re.match(r'.*/([a-z0-9]*?)(16|32|64)\.(\d+)\.%s$'%ext,f)
        for l in open(f):
            p=l.rstrip('\n').split('|'); V[p[1]][m.group(1)][m.group(2),m.group(3)]=float(p[4]); bad+=md.setdefault(p[1],p[3])!=p[3]
    return V,bad
def shape(q):
    n=len(re.findall(r"'[^']+'",q))
    return '1 word' if n==1 else 'phrase' if '<' in q else 'AND' if '&' in q else 'OR of %s'%(n if n<6 else '6-8')
for o,q,arms in (('of1','trq',['base','pairs','walk','final']),('of3','held',['base','pairs','walk','final']),('of4','trq',['base','final2']),('of2','trq',['base','segs','walk','final']),('of5','trq',['segs','final2'])):
    V,bad=load(o); lex=dict(l.rstrip('\n').split('\t') for l in open(R+q+'.tsv.lex')); G=collections.defaultdict(list)
    for k in V: G[shape(lex[k])].append(k); G['~all'].append(k)
    runs=len(next(iter(V.values()))[arms[0]]); print('==',o,q,'queries',len(V),'mismatch',bad,'runs per arm',runs)
    for s in sorted(G):
        out=[]
        for a in arms:
            x=[gm([V[k][a][r] for k in G[s]]) for r in V[G[s][0]][a]]; out.append('%s %.2f [%.2f-%.2f] mean %.2f'%(a,med(x),min(x),max(x),sum(med(list(V[k][a].values())) for k in G[s])/len(G[s])))
        print('  %-9s %3d '%(s,len(G[s]))+' | '.join(out))
    a,b=arms[0],arms[-1]; sl=[k for k in V if min(V[k][b].values())>max(V[k][a].values())]; fa=[k for k in V if max(V[k][b].values())<min(V[k][a].values())]; print('  apart: slower',len(sl),'faster',len(fa))
bs=collections.defaultdict(list)
for l in open(R+'raw/fin2.out'):
    m=re.match(r'bb\d (\w+?)\d\d (\w+) build_s (\S+) size (\d+)',l)
    if m: bs[m.group(2),m.group(1)].append(float(m.group(3)))
for k,v in sorted(bs.items()): print(k,'median %.1f range %.1f-%.1f n %d'%(med(v),min(v),max(v),len(v)))
print('size',983990272/968278016,1475346432/1453563904)
