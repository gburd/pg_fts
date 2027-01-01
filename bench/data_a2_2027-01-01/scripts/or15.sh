#!/bin/bash
# or15.sh: the simulator's query sets (ORs of 3, 4, 8, 15 words of real text, both corpora) at LIMIT 10 and LIMIT 100, base vs final2, 3 layouts, 2 rounds
set -uo pipefail
while pgrep -x cbmc >/dev/null; do sleep 5; done
R=/nvme/bench; cp ~/a/lat.sql ~/a/lat10.keep
for t in hn docs; do awk -F'\t' '{n=gsub(/\x27/,"\x27",$2); print NR-1 "\t" $1 "\t" $2}' $R/simq_$t.tsv > $R/l15_$t.tsv; done
A=(); for a in 16 32 64; do A+=(base$a=arm0 final2$a=arm1); done
HQ=$R/l15_hn.tsv DQ=$R/l15_docs.tsv RH=5 RD=5 bash ~/a/ab.sh 2 of6 "${A[@]}" | tail -1
sed 's/LIMIT 10)/LIMIT 100)/' ~/a/lat10.keep > ~/a/lat.sql; grep -c "LIMIT 100)" ~/a/lat.sql
HQ=$R/l15_hn.tsv DQ=$R/l15_docs.tsv RH=5 RD=5 bash ~/a/ab.sh 2 of7 "${A[@]}" | tail -1
cp ~/a/lat10.keep ~/a/lat.sql
python3 - <<'PY'
import glob,re,math,collections
med=lambda v:(lambda s:(s[(len(s)-1)//2]+s[len(s)//2])/2)(sorted(v)); gm=lambda v: math.exp(sum(map(math.log,v))/len(v))
for o,lim in (('of6',10),('of7',100)):
    V=collections.defaultdict(lambda: collections.defaultdict(list)); md={}; bad=0; band={}
    for f in glob.glob('/nvme/bench/%s/*.hn'%o)+glob.glob('/nvme/bench/%s/*.docs'%o):
        a=re.match(r'.*/(base|final2)(16|32|64)\.(\d)\.(hn|docs)$',f)
        for l in open(f):
            p=l.rstrip('\n').split('|'); k=(p[0],int(p[1])); band[k]=p[2]; V[k][a.group(1)].append(float(p[4])); bad+=md.setdefault(k,p[3])!=p[3]
    print('LIMIT',lim,'queries',len(V),'mismatches',bad,'runs',{len(v) for k in V for v in V[k].values()})
    for b in sorted({(k[0],band[k]) for k in V},key=lambda b:(b[0],len(b[1]),b[1])):
        ks=[k for k in V if (k[0],band[k])==b]; x=[med(V[k]['base']) for k in ks]; y=[med(V[k]['final2']) for k in ks]
        print('  %-5s %-6s n %2d  base gmean %7.3f mean %7.3f  new gmean %7.3f mean %7.3f  slower (ranges apart) %d'%(*b,len(ks),gm(x),sum(x)/len(x),gm(y),sum(y)/len(y),sum(min(V[k]['final2'])>max(V[k]['base']) for k in ks)))
PY
echo OR15_DONE
