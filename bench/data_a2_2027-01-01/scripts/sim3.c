/* sim.c: offline traversal simulator for ranked ORs/ANDs over dumped postings (fts_dump_postings).
 * For each query: work counters of the current traversal and of best-first windows, under each block bound. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include "pg_fts_for.h"
typedef struct { double idf; uint64_t n; uint64_t *d; uint32_t *tf,*dl; double *c; int nb; double *bb[8]; double tmax; } Term;
static double avgdl; static Term T[64]; static int nt; static int K=10;
static inline double w(const Term*t,double tf,double dl){ return t->idf*2.2*tf/(tf+1.2*0.25+1.2*0.75/avgdl*dl); }
/* ---- bounds: 0 hdr, 1..4 = 2,3,4,6 grouped frontier pairs, 5 exact */
static const int NP[8]={1,2,3,4,6,0,3,4};
#define NBT 8
static int cmpf(const void*a,const void*b){ const uint32_t*x=a,*y=b; if(x[0]!=y[0]) return x[0]>y[0]?-1:1; return x[1]<y[1]?-1:x[1]>y[1]; }
static uint32_t rdn(double x){ return fts_byte_to_doclen(fts_doclen_to_byte(x>4e9?4000000000u:(uint32_t)x)); }
static long fh[130];
static void bounds(Term*t){
  t->nb=(t->n+127)/128; for(int b=0;b<NBT;b++) t->bb[b]=malloc(sizeof(double)*(t->nb+1)); t->tmax=0;
  for(int i=0;i<t->nb;i++){ uint32_t p[128][2]; int n=0; uint64_t lo=i*128ull,hi=lo+128>t->n?t->n:lo+128;
    uint32_t mtf=0; double mr=1e300,ex=0;
    for(uint64_t j=lo;j<hi;j++){ p[n][0]=t->tf[j]; p[n][1]=t->dl[j]; n++; if(t->tf[j]>mtf)mtf=t->tf[j]; double r=(double)t->dl[j]/t->tf[j]; if(r<mr)mr=r; if(t->c[j]>ex)ex=t->c[j]; }
    t->bb[0][i]=w(t,mtf,rdn(floor(mtf*mr))); t->bb[5][i]=ex; if(ex>t->tmax)t->tmax=ex;
    qsort(p,n,8,cmpf); int f=0; uint32_t best=UINT32_MAX; for(int j=0;j<n;j++) if(p[j][1]<best){ best=p[j][1]; p[f][0]=p[j][0]; p[f][1]=p[j][1]; f++; }
    fh[f]++;
    for(int b=1;b<5;b++){ int g=NP[b]; /* DP: partition frontier into <=g groups minimising the max of group weights at avgdl */
      /* cost of group a..e = w(tf_a, floor(tf_a*min(L/tf))) ; minimise max over groups */
      static double cst[128][128]; for(int a=0;a<f;a++){ double r=1e300; for(int e=a;e<f;e++){ double q=(double)p[e][1]/p[e][0]; if(q<r)r=q; cst[a][e]=w(t,p[a][0],rdn(floor(p[a][0]*r))); } }
      double dp[8][130]; for(int e=0;e<=f;e++) dp[0][e]=e?1e300:0; for(int q=1;q<=g;q++) for(int e=0;e<=f;e++){ dp[q][e]=dp[q-1][e]; for(int a=0;a<e;a++){ double v=dp[q-1][a]>cst[a][e-1]?dp[q-1][a]:cst[a][e-1]; if(v<dp[q][e])dp[q][e]=v; } }
      t->bb[b][i]=dp[g][f]; }
    double ml=0; for(int j=0;j<n;j++) ml+=p[j][1]; ml/=n; 
    for(int z=6;z<8;z++){ double gt[130],gl[130]; int ng=f; for(int j=0;j<f;j++){gt[j]=p[j][0];gl[j]=p[j][1];}
      while(ng>NP[z]){ int bj=0; double bv=1e300,bl=0; for(int j=0;j+1<ng;j++){ double l=floor(gt[j]*gl[j+1]/gt[j+1]); if(gl[j]<l)l=gl[j]; double v=gt[j]/(gt[j]+0.3+0.9*l/ml); if(v<bv){bv=v;bj=j;bl=l;} } gl[bj]=bl; for(int j=bj+1;j+1<ng;j++){gt[j]=gt[j+1];gl[j]=gl[j+1];} ng--; }
      double bd=0; for(int j=0;j<ng;j++){ double x=w(t,gt[j],rdn(gl[j])); if(x>bd)bd=x; } if(bd>t->bb[0][i])bd=t->bb[0][i]; t->bb[z][i]=bd; } } }
/* ---- top-k, ties by docid */
typedef struct { double s; uint64_t d; } E; static E H[4096]; static int hn; static double thr; static uint64_t thrd;
static int worse(E a,E b){ return a.s!=b.s? a.s<b.s : a.d>b.d; }
static void hp_reset(void){ hn=0; thr=-1; thrd=UINT64_MAX; }
static void offer(double s,uint64_t d){ E e={s,d}; if(hn<K){ int i=hn++; while(i>0&&worse(e,H[i-1])==0){ H[i]=H[i-1]; i--; } H[i]=e; } else { if(!worse(H[K-1],e)) return; int i=K-1; while(i>0&&!worse(e,H[i-1])){ H[i]=H[i-1]; i--; } H[i]=e; } if(hn==K){ thr=H[K-1].s; thrd=H[K-1].d; } }
static double fullscore(uint64_t d, uint64_t*pos){ double s=0; for(int t=0;t<nt;t++){ while(pos[t]<T[t].n&&T[t].d[pos[t]]<d)pos[t]++; if(pos[t]<T[t].n&&T[t].d[pos[t]]==d) s+=T[t].c[pos[t]]; } return s; }
typedef struct { long vis,cand,probe,dec; } C;
/* brute force */
static void brute(void){ uint64_t pos[64]={0}; hp_reset(); for(;;){ uint64_t m=UINT64_MAX; for(int t=0;t<nt;t++) if(pos[t]<T[t].n&&T[t].d[pos[t]]<m) m=T[t].d[pos[t]]; if(m==UINT64_MAX)break; double s=0; for(int t=0;t<nt;t++) if(pos[t]<T[t].n&&T[t].d[pos[t]]==m){ s+=T[t].c[pos[t]]; pos[t]++; } offer(s,m);} }
static uint64_t gal(const Term*t,uint64_t p,uint64_t d){ uint64_t st=1,lo=p; if(p>=t->n||t->d[p]>=d)return p; while(p+st<t->n&&t->d[p+st]<d){ lo=p+st; st*=2; } uint64_t hi=p+st<t->n?p+st:t->n; while(lo<hi){ uint64_t m=(lo+hi)/2; if(t->d[m]<d)lo=m+1; else hi=m; } return lo; }
/* current MaxScore: term-wide bounds at |D| = 0 (kind 0) or the exact term maximum (kind 1) */
static C maxscore(int kind){ C c={0}; uint64_t pos[64]={0}; int o[64]; double m[64],pre[65]; long lb[64]; for(int t=0;t<nt;t++){ o[t]=t; lb[t]=-1; uint32_t mt=0; for(uint64_t j=0;j<T[t].n;j++) if(T[t].tf[j]>mt)mt=T[t].tf[j]; m[t]=kind?T[t].tmax:w(&T[t],mt,0); if(!T[t].n)m[t]=0; }
  for(int i=0;i<nt;i++)for(int j=i+1;j<nt;j++) if(m[o[j]]<m[o[i]]){ int x=o[i];o[i]=o[j];o[j]=x; } pre[0]=0; for(int i=0;i<nt;i++)pre[i+1]=pre[i]+m[o[i]];
  hp_reset(); int fe=0; for(;;){ if(hn==K) while(fe<nt&&pre[fe+1]<=thr)fe++; uint64_t d=UINT64_MAX; for(int i=fe;i<nt;i++){ int t=o[i]; if(pos[t]<T[t].n&&T[t].d[pos[t]]<d)d=T[t].d[pos[t]]; } if(d==UINT64_MAX)break; c.cand++;
    double s=0; for(int i=fe;i<nt;i++){ int t=o[i]; if(pos[t]<T[t].n&&T[t].d[pos[t]]==d){ s+=T[t].c[pos[t]]; if((long)(pos[t]/128)!=lb[t]){lb[t]=pos[t]/128;c.dec++;} pos[t]++; } }
    if(!(hn==K&&s+pre[fe]<=thr)){ for(int i=0;i<fe;i++){ int t=o[i]; c.probe++; pos[t]=gal(&T[t],pos[t],d); if(pos[t]<T[t].n){ if((long)(pos[t]/128)!=lb[t]){lb[t]=pos[t]/128;c.dec++;} if(T[t].d[pos[t]]==d)s+=T[t].c[pos[t]]; } } offer(s,d);} } return c; }
/* windows */
typedef struct { uint64_t lo,hi; double b; } W; static int cmpw(const void*a,const void*b){ const W*x=a,*y=b; if(x->b!=y->b) return x->b>y->b?-1:1; return x->lo<y->lo?-1:1; }
static int cmpl(const void*a,const void*b){ const W*x=a,*y=b; return x->lo<y->lo?-1:x->lo>y->lo; }
static int cmpu(const void*a,const void*b){ uint64_t x=*(uint64_t*)a,y=*(uint64_t*)b; return x<y?-1:x>y; }
static W*win; static long nw; static int *bfirst[64];
static void mkwin(int gran,int bt){ if(gran>=3){ long cap=2; int add=gran-2; for(int t=0;t<nt;t++)cap+=T[t].nb; win=realloc(win,sizeof(W)*cap); nw=0; long ps[64]={0}; uint64_t cur=0; while(cur!=UINT64_MAX){ uint64_t e=UINT64_MAX; for(int t=0;t<nt;t++){ while(ps[t]+1<T[t].nb&&T[t].d[(ps[t]+1)*128ull]<=cur)ps[t]++; if(ps[t]+add<T[t].nb&&T[t].d[(ps[t]+add)*128ull]<e)e=T[t].d[(ps[t]+add)*128ull]; } win[nw].lo=cur; win[nw].hi=e; win[nw].b=0; for(int t=0;t<nt;t++){ double m=0; for(long j=ps[t];j<T[t].nb&&T[t].d[j*128ull]<e;j++) if(T[t].bb[bt][j]>m)m=T[t].bb[bt][j]; win[nw].b+=m; } nw++; cur=e; } return; } /* gran 0: densest term's blocks; 1: every block boundary; 2: boundaries of all terms, merged to >= the densest term's half block */
  long cap=2; for(int t=0;t<nt;t++)cap+=T[t].nb; uint64_t*cut=malloc(cap*8); long nc=0; cut[nc++]=0; int dn=0; for(int t=1;t<nt;t++) if(T[t].n>T[dn].n)dn=t;
  for(int t=0;t<nt;t++) if(gran||t==dn) for(int b=0;b<T[t].nb;b++) cut[nc++]=T[t].d[b*128ull]; qsort(cut,nc,8,cmpu); long u=0; for(long i=0;i<nc;i++) if(!u||cut[i]!=cut[u-1])cut[u++]=cut[i]; nc=u;
  if(gran==2&&T[dn].n){ uint64_t span=(T[dn].d[T[dn].n-1]-T[dn].d[0])/(T[dn].nb*2)+1; u=1; for(long i=1;i<nc;i++) if(cut[i]-cut[u-1]>=span)cut[u++]=cut[i]; nc=u; }
  win=realloc(win,sizeof(W)*nc); nw=nc; for(long i=0;i<nc;i++){ win[i].lo=cut[i]; win[i].hi=i+1<nc?cut[i+1]:UINT64_MAX; win[i].b=0; }
  for(int t=0;t<nt;t++){ long j=0; if(!T[t].n)continue; for(long i=0;i<nc;i++){ while(j+1<T[t].nb&&T[t].d[(j+1)*128ull]<=win[i].lo)j++; double m=0; for(long jj=j;jj<T[t].nb&&T[t].d[jj*128ull]<win[i].hi;jj++){ uint64_t last=(jj+1)*128ull<=T[t].n?(jj+1)*128ull-1:T[t].n-1; (void)last; if(T[t].bb[bt][jj]>m)m=T[t].bb[bt][jj]; } win[i].b+=m; } } free(cut); }
static void visit(W*v,int bt,C*c,long*lb){ double m[64],pre[65]; int o[64]; c->vis++; uint64_t st[64],en[64];
  for(int t=0;t<nt;t++){ o[t]=t; m[t]=0; if(!T[t].n){st[t]=en[t]=0;continue;} st[t]=gal(&T[t],0,v->lo); en[t]=v->hi==UINT64_MAX?T[t].n:gal(&T[t],st[t],v->hi); long j=0,l=0,h=T[t].nb-1; while(l<=h){ long q=(l+h)/2; if(T[t].d[q*128ull]<=v->lo){j=q;l=q+1;}else h=q-1; } for(;j<T[t].nb&&T[t].d[j*128ull]<v->hi;j++) if(T[t].bb[bt][j]>m[t])m[t]=T[t].bb[bt][j]; }
  for(int i=0;i<nt;i++)for(int j=i+1;j<nt;j++) if(m[o[j]]<m[o[i]]){ int x=o[i];o[i]=o[j];o[j]=x; } pre[0]=0; for(int i=0;i<nt;i++)pre[i+1]=pre[i]+m[o[i]];
  int fe=0; if(hn==K) while(fe<nt&&pre[fe+1]<thr)fe++; if(fe==nt)return;
  for(int i=fe;i<nt;i++){ int t=o[i]; for(long b=st[t]/128;st[t]<en[t]&&b<=(long)((en[t]-1)/128);b++) if(b!=lb[t]){ lb[t]=b; c->dec++; } }
  for(;;){ uint64_t d=UINT64_MAX; for(int i=fe;i<nt;i++){ int t=o[i]; if(st[t]<en[t]&&T[t].d[st[t]]<d)d=T[t].d[st[t]]; } if(d==UINT64_MAX)break; c->cand++; double s=0; for(int i=fe;i<nt;i++){ int t=o[i]; if(st[t]<en[t]&&T[t].d[st[t]]==d){ s+=T[t].c[st[t]]; st[t]++; } }
    int i; for(i=fe-1;i>=0;i--){ if(hn==K&&s+pre[i+1]<thr)break; int t=o[i]; c->probe++; st[t]=gal(&T[t],st[t],d); if(st[t]<T[t].n){ if((long)(st[t]/128)!=lb[t]){lb[t]=st[t]/128;c->dec++;} if(T[t].d[st[t]]==d)s+=T[t].c[st[t]]; } } if(i<0){ double z=0; for(int t=0;t<nt;t++){ uint64_t p=gal(&T[t],0,d); if(p<T[t].n&&T[t].d[p]==d)z+=T[t].c[p]; } offer(z,d);} } }
static C windows(int gran,int bt,int mode){ /* mode 0 pure best-first; n>0: n windows best-first, then docid order */
  C c={0}; long lb[64]; for(int t=0;t<64;t++)lb[t]=-1; mkwin(gran,bt); qsort(win,nw,sizeof(W),cmpw); hp_reset(); long i=0; for(;i<nw;i++){ if(hn==K&&(win[i].b<thr||(win[i].b==thr&&win[i].lo>thrd)))break; if(mode&&i>=mode)break; visit(&win[i],bt,&c,lb); }
  if(mode&&i<nw){ long e=i; while(e<nw&&win[e].b>=thr)e++; qsort(win+i,e-i,sizeof(W),cmpl); for(;i<e;i++) if(!(win[i].b<thr||(win[i].b==thr&&win[i].lo>thrd))) visit(&win[i],bt,&c,lb); } return c; }
static C andbf(int bt,int tie){ C c={0}; int dr=0; for(int t=1;t<nt;t++) if(T[t].n<T[dr].n)dr=t; nw=T[dr].nb; win=realloc(win,sizeof(W)*(nw+1)); hp_reset();
  for(long i=0;i<nw;i++){ win[i].lo=T[dr].d[i*128]; win[i].hi=i+1<nw?T[dr].d[(i+1)*128]:UINT64_MAX; win[i].b=T[dr].bb[bt][i]; }
  for(int t=0;t<nt;t++){ if(t==dr)continue; long j=0; for(long i=0;i<nw;i++){ while(j+1<T[t].nb&&T[t].d[(j+1)*128ull]<=win[i].lo)j++; double m=-1; for(long jj=j;jj<T[t].nb&&T[t].d[jj*128ull]<win[i].hi;jj++) if(T[t].bb[bt][jj]>m)m=T[t].bb[bt][jj]; if(m<0)win[i].b=-1e9; else win[i].b+=m; } }
  qsort(win,nw,sizeof(W),cmpw); for(long i=0;i<nw;i++){ if(win[i].b<0)break; if(hn==K&&(win[i].b<thr||(tie&&win[i].b==thr&&win[i].lo>thrd)))break; c.vis++; uint64_t a=gal(&T[dr],0,win[i].lo); for(uint64_t j=a;j<a+128&&j<T[dr].n;j++){ double z=0; int all=1; c.cand++; for(int t=0;t<nt&&all;t++){ uint64_t p=t==dr?j:gal(&T[t],0,T[dr].d[j]); if(p<T[t].n&&T[t].d[p]==T[dr].d[j])z+=T[t].c[p]; else all=0; } if(all)offer(z,T[dr].d[j]); } } return c; }
static int same(E*a,E*b,int n){ for(int i=0;i<n;i++) if(a[i].d!=b[i].d&&fabs(a[i].s-b[i].s)>1e-12) return 0; return 1; }
int main(int argc,char**argv){ FILE*f=fopen(argv[1],"rb"); int q=0; if(argc>2)K=atoi(argv[2]);
  printf("q\tnt\tpost\tblocks\talg\tbound\twin\tvis\tcand\tprobe\tdec\tok\n");
  for(;;q++){ uint32_t h[2]; if(fread(h,8,1,f)!=1)break; fread(&avgdl,8,1,f); nt=0; long post=0,blk=0;
    for(uint32_t i=0;i<h[0];i++){ Term t={0}; fread(&t.idf,8,1,f); fread(&t.n,8,1,f); uint32_t*b=malloc(t.n*16+16); fread(b,16,t.n,f); t.d=malloc(t.n*8+8); t.tf=malloc(t.n*4+4); t.dl=malloc(t.n*4+4); t.c=malloc(t.n*8+8); for(uint64_t j=0;j<t.n;j++){ memcpy(&t.d[j],b+4*j,8); t.tf[j]=b[4*j+2]; t.dl[j]=b[4*j+3]; t.c[j]=w(&t,t.tf[j],t.dl[j]); } free(b); bounds(&t); post+=t.n; blk+=t.nb; T[nt++]=t; }
    static E ref[4096]; int rn;
#define OK (hn==rn&&same(ref,H,rn))
#define P(a,bn) printf("%d\t%d\t%ld\t%ld\t%s\t%s\t%ld\t%ld\t%ld\t%ld\t%ld\t%d\n",q,nt,post,blk,a,bn,nw,c.vis,c.cand,c.probe,c.dec,OK)
    static const char*bn[]={"hdr","f2","f3","f4","f6","exact","g3","g4"}; static const int use[]={0,2,6,3,7,5}; C c; char a[32];
    for(int b=0;b<6;b++){ c=andbf(use[b],0); memcpy(ref,H,sizeof(ref)); rn=hn; P("and",bn[use[b]]); c=andbf(use[b],1); }
    brute(); memcpy(ref,H,sizeof(ref)); rn=hn; nw=0; c=maxscore(0);P("maxscore","len0");
    for(int b=0;b<6;b++){ c=windows(0,use[b],32); P("win+32",bn[use[b]]); if(use[b]==6){ for(int g=3;g<6;g++){ c=windows(g,6,32); sprintf(a,"gran%d+32",g); P(a,"g3"); c=windows(g,6,128); sprintf(a,"gran%d+128",g); P(a,"g3"); } } }
    for(int t=0;t<nt;t++){ free(T[t].d);free(T[t].tf);free(T[t].dl);free(T[t].c); for(int b=0;b<NBT;b++)free(T[t].bb[b]); } fflush(stdout); }
  fprintf(stderr,"frontier size hist:"); for(int i=0;i<30;i++)fprintf(stderr," %ld",fh[i]); fprintf(stderr,"\n"); return 0; }
