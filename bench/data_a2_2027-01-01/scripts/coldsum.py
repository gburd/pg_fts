import math,collections
O='/nvme/bench/cold/'; gm=lambda v: math.exp(sum(map(math.log,v))/len(v)); med=lambda v:(lambda s:(s[(len(s)-1)//2]+s[len(s)//2])/2)(sorted(v))
B={}
for a in ('base16','final216'):
    B[a]={l.split('|')[0]:(l.split('|')[1],int(l.split('|')[2])) for l in open(O+'buf.%s.txt'%a) if l.strip() and l.rstrip().split('|')[2]}
ks=sorted(set(B['base16'])&set(B['final216']),key=int); print('buffers, warm, queries',len(ks))
for b in sorted({B['base16'][k][0] for k in ks}):
    q=[k for k in ks if B['base16'][k][0]==b]; print('  %-9s n %2d base gmean %6.0f mean %6.0f   new gmean %6.0f mean %6.0f   more buffers than base: %d'%(b,len(q),gm([B['base16'][k][1] for k in q]),sum(B['base16'][k][1] for k in q)/len(q),gm([B['final216'][k][1] for k in q]),sum(B['final216'][k][1] for k in q)/len(q),sum(B['final216'][k][1]>B['base16'][k][1] for k in q)))
w=sorted(ks,key=lambda k:B['base16'][k][1]-B['final216'][k][1])[:4]; print('  largest increases',[(k,B['base16'][k],B['final216'][k][1]) for k in w])
C=collections.defaultdict(lambda: collections.defaultdict(list)); qs={l.split('\t')[0]:l.rstrip('\n').split('\t')[2] for l in open('/nvme/bench/coldq.tsv')}
for a in ('base16','final216'):
    for r in '12':
        for l in open(O+'cold.%s.%s.txt'%(a,r)):
            i,b,t=l.split(); C[i][a].append(float(t))
print('cold, queries',len(C),'runs',{len(C[i][a]) for i in C for a in C[i]})
for a in ('base16','final216'):
    print('  %-9s gmean %.1f ms mean %.1f, per round %s'%(a,gm([med(C[i][a]) for i in C]),sum(med(C[i][a]) for i in C)/len(C),[round(gm([C[i][a][r] for i in C]),1) for r in (0,1)]))
sl=[i for i in C if min(C[i]['final216'])>max(C[i]['base16'])]; print('  ranges apart: slower',len(sl),'faster',sum(max(C[i]['final216'])<min(C[i]['base16']) for i in C),[(qs[i][:60],C[i]['base16'],C[i]['final216']) for i in sl[:6]])
