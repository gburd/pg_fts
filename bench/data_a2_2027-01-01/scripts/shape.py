# shape.py <outdir> <queryfile> arm...: groups by what the query is AFTER analysis (stop words dropped), and counts of slower queries with no absolute floor
import sys,glob,re,math,collections,subprocess,os
d,qf=sys.argv[1:3]; arms=sys.argv[3:]
env=dict(os.environ,PGPORT='6818',PGHOST='/tmp',PGUSER='admin',PGDATABASE='postgres')
cache=qf+'.lex'
if not os.path.exists(cache):
    open('/tmp/shape.sql','w').write("create temp table q(i int,b text,q text);\n\\copy q from '%s'\nselect i, to_ftsquery('english', q)::text from q;\n"%qf)
    o=subprocess.run(['/nvme/bench/pg18/bin/psql','-XAtq','-F','\t','-f','/tmp/shape.sql'],capture_output=True,text=True,env=env); assert o.stdout,o.stderr; open(cache,'w').write(o.stdout)
lex=dict(l.rstrip('\n').split('\t') for l in open(cache))
def shape(q):
    n=len(re.findall(r"'[^']+'",q))
    if n==0: return None
    if n==1: return '1 word'
    return 'phrase' if '<' in q else 'AND of %d'%n if '&' in q else 'OR of %s'%(n if n<6 else '6-8')
V=collections.defaultdict(lambda: collections.defaultdict(list)); md={}; bad=0
for f in glob.glob(d+'/*.hn'):
    a=re.match(r'.*/([a-z0-9]*?)(16|32|64)\.(\d+)\.hn$',f)
    for l in open(f):
        p=l.rstrip('\n').split('|'); V[p[1]][a.group(1)].append(float(p[4])); bad+=md.setdefault(p[1],p[3])!=p[3]
med=lambda v:(lambda s:(s[(len(s)-1)//2]+s[len(s)//2])/2)(sorted(v)); gm=lambda v: math.exp(sum(map(math.log,v))/len(v))
G=collections.defaultdict(list)
for k in V: G[shape(lex[k])].append(k)
print(d,'queries',len(V),'mismatches',bad)
for s in sorted(G,key=str)+['all']:
    ks=G[s] if s!='all' else list(V); print('%-10s %3d  '%(s,len(ks))+'  '.join('%s %.3f/%.3f'%(a,gm([med(V[k][a]) for k in ks]),sum(med(V[k][a]) for k in ks)/len(ks)) for a in arms))
b,n=arms[0],arms[-1]
for s in sorted(G,key=str):
    sl=[k for k in G[s] if min(V[k][n])>max(V[k][b])]; fa=[k for k in G[s] if max(V[k][n])<min(V[k][b])]
    w=sorted(sl,key=lambda k:-med(V[k][n])/med(V[k][b]))[:3]
    print('  %-10s ranges apart: %d slower, %d faster of %d;'%(s,len(sl),len(fa),len(G[s])),'; '.join('%s %.3f -> %.3f'%(lex[k],med(V[k][b]),med(V[k][n])) for k in w))
