# query sets for the simulator: real ORs from trace.tsv (3, 4, 8 words) plus 15-word ORs from the corpus text, and the wiki queries
import random,re,sys
tr=[l.rstrip('\n').split('\t') for l in open('/nvme/hn/trace.tsv')]
out=open('/nvme/bench/simq_hn.tsv','w'); cnt={}
for b,f,s in tr:
    if f!='ranked' or not b.startswith('or_') and b!='and_2': continue
    if b not in('or_2','or_3','or_4','or_8'): continue
    if cnt.get(b,0)>=12: continue
    cnt[b]=cnt.get(b,0)+1
    out.write(b+'\t'+re.search(r"\$q\$(.*?)\$q\$",s).group(1)+'\n')
W=re.compile(r"[a-z]{1,20}"); rng=random.Random(7)
import subprocess
def or15(path,n,o):
    lines=subprocess.run(['tail','-n','4000',path],capture_output=True,text=True).stdout.split('\n'); k=0; rng.shuffle(lines)
    for l in lines:
        ws=W.findall(l.split('\t',1)[-1].lower())
        if len(ws)<20: continue
        i=rng.randrange(0,len(ws)-15); o.write('or_15\t'+' | '.join("'"+w+"'" for w in ws[i:i+15])+'\n'); k+=1
        if k==n: break
or15('/nvme/hn/hn_10m.tsv',12,out)
o=open('/nvme/bench/simq_docs.tsv','w')
for q in ["film | music | album | band","world | war","film | music | album","year | world | city | school","united | states | american | national | state | world | war | city","game | team | season | league | player | club | cup | football","born | american | actor | film","river | lake | mountain"]: o.write('wiki\t'+q+'\n')
lines=subprocess.run(['tail','-n','4000','/nvme/c.tsv'],capture_output=True,text=True).stdout.split('\n'); rng.shuffle(lines)
for n in (3,4,8,15):
    k=0
    for l in lines:
        ws=W.findall(l.split('\t',1)[-1].lower())
        if len(ws)<40: continue
        i=rng.randrange(0,len(ws)-n); o.write(f'or_{n}\t'+' | '.join("'"+w+"'" for w in ws[i:i+n])+'\n'); k+=1
        if k==8: break
