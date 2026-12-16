# warm-frames.py <folder with cpu.csv and gpu.csv from tracy-csvexport -u / -g, separator |>: what the long frames after load-in hold beyond a normal one
import sys,collections,bisect,re
D=sys.argv[1]; thr=float(sys.argv[2]) if len(sys.argv)>2 else 45
pres=[];rows=collections.defaultdict(list)
for l in open(D+'/cpu.csv',errors='replace'):
    p=l.rstrip('\n').split('|')
    if len(p)<6 or not p[4].isdigit(): continue
    s,d,n,t=int(p[3]),int(p[4]),p[0],p[5]
    if n=="the title's present": pres.append((s,t))
    if d>=20000: rows[t].append((s,s+d,n,p[6] if len(p)>6 else ''))
g=[]
for l in open(D+'/gpu.csv',errors='replace'):
    p=l.rstrip('\n').split('|')
    try: g.append((int(p[2]),int(p[3]),p[0]))
    except Exception: continue
g.sort(); gs=[x[0] for x in g]
pres.sort(); ft=collections.Counter(t for _,t in pres).most_common(1)[0][0]
P=[s for s,_ in pres]; fr=list(zip(P,P[1:]))
load=max((f for f in fr),key=lambda f:(f[1]-f[0]) if f[0]>P[0]+15e9 else 0)
t0=P[0]; print('frames',len(fr),'frame thread',ft,'load-in at %.1f s'%((load[0]-t0)/1e9))
for t in rows: rows[t].sort()
st={t:[r[0] for r in rows[t]] for t in rows}
def selft(t,a,b):
    R=rows[t]; i=bisect.bisect_left(st[t],a-400_000_000); out=collections.Counter(); ev=[]
    for s,e,n,v in R[i:]:
        if s>=b: break
        s2,e2=max(s,a),min(e,b)
        if e2>s2: ev.append((s2,-e2,n))
    ev.sort(); stack=[]; last=a
    for s,e,n in ev+[(b,-b,'end')]:
        while stack and stack[-1][0]<=s:
            E,N=stack.pop()
            if E>last: out[N]+=E-last; last=E
        if s>last: out[stack[-1][1] if stack else '(outside marks)']+=s-last; last=s
        stack.append((-e,n))
    return out
def gpu(a,b):
    i=bisect.bisect_left(gs,a); c=collections.Counter()
    for s,d,n in g[i:]:
        if s>=b: break
        c[n]+=d
    return c
norm=[f for f in fr if f[0]>load[1]+20e9 and 32.5e6<f[1]-f[0]<34.5e6][::12]
gn=collections.Counter(); cn=collections.Counter()
for a,b in norm:
    gn.update(gpu(a,b)); cn.update(selft(ft,a,b))
N=len(norm)

KEYS=["mips: the handles' copies","texture_drain: slots made again","texture_send: held slots made","host texture: placed in a heap","texture_send: which held slots are due","wait: the line of flights"]
cuts=[(9.8,11.0),(65.3,66.3)]
def grp(x): return any(a<=x<=b for a,b in cuts)
print('normal frame, frame thread ms:',{k[:28]:round(cn[k]/N/1e6,2) for k in KEYS},'card copies %.2f'%(gn["layer: mip handles' copies"]/N/1e6))
for lo,hi in ((36,40),(40,45),(45,55),(55,200)):
    T=[f for f in fr if f[0]>load[1]+3e9 and lo<=(f[1]-f[0])/1e6<hi]
    w=[f for f in T if not grp((f[0]-load[1])/1e9)]
    c=collections.Counter(); over=0; m=0; gm=0; tx=0
    for a,b in w:
        q=selft(ft,a,b); x=sum(q[k]-cn[k]/N for k in KEYS[:5])/1e6; g1=(gpu(a,b)["layer: mip handles' copies"]-gn["layer: mip handles' copies"]/N)/1e6
        for k in KEYS: c[k]+=q[k]-cn[k]/N
        tx+=x; gm+=g1; over+=(b-a)/1e6-33.3
        if x+g1>4: m+=1
    print(f'{lo}-{hi} ms: {len(T)} frames, {len(w)} outside the two cuts; texture work over 4 ms in {m}; over budget {over:.0f} ms, texture work on the frame thread {tx:.0f} ms, on the card {gm:.0f} ms |',{k[:26]:round(v/1e6) for k,v in c.most_common(6)})
# the copy call itself: each one
M=sorted([(e-s0,s0,v) for s0,e,n,v in rows[ft] if n=="mips: the handles' copies"])[::-1]
print('largest copy calls on the frame thread:',[('%.1f s'%((s0-load[1])/1e9),'%.1f ms'%(d/1e6)) for d,s0,v in M[:14]])
big=M[:8]
for d,s0,v in big[:5]:
    c=collections.Counter(); k=collections.Counter(); i=bisect.bisect_left(st[ft],s0)
    for s1,e1,n,v1 in rows[ft][i:]:
        if s1>=s0+d: break
        if n!="mips: the handles' copies": c[n]+=e1-s1; k[n]+=1
    print('  inside %.1f ms:'%(d/1e6),{n:(k[n],round(t/1e6,1)) for n,t in c.most_common(6)})
