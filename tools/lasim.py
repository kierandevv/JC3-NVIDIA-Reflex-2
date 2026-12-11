"""Offline look-ahead simulator. Loads telemetry, extracts the game's 30 Hz mouse polls, fits how the game's
camera follows the counts it is given, then evaluates prediction strategies by the warp they would need."""
import csv, math, bisect, sys

def load(fn):
    R=[r for r in csv.DictReader(open(fn)) if r['haveCam']=='1']
    F=lambda r,k: float(r[k])
    t=[F(r,'t_ms') for r in R]; A=[int(r['actualX']) for r in R]; C=[int(r['consX']) for r in R]
    yaw=[];acc=0;prev=None
    for r in R:
        y=F(r,'yaw')
        if prev is not None: acc+=math.remainder(y-prev,2*math.pi)
        yaw.append(acc); prev=y
    k=float(R[-1]['kYaw'])
    lp=[F(r,'lastPollAge') for r in R]
    # polls: given counter changes between frames; poll time = frame time - lastPollAge
    polls=[]
    for i in range(1,len(R)):
        if C[i]!=C[i-1]: polls.append((t[i]-lp[i], C[i]-C[i-1]))
    return dict(t=t,A=A,C=C,yaw=yaw,k=k,polls=polls,R=R)

def hand_at(d,tq):
    t,A=d['t'],d['A']; i=bisect.bisect_left(t,tq)
    if i<=0: return A[0]
    if i>=len(t): return A[-1]
    f=(tq-t[i-1])/max(t[i]-t[i-1],1e-6); return A[i-1]+(A[i]-A[i-1])*f

def game_model(d, given_polls, delay, T):
    """camera (in counts) at each frame time: each poll's batch is turned through linearly over T, starting after delay"""
    out=[]; ps=given_polls
    for tq in d['t']:
        s=0.0
        for tp,b in ps:
            u=(tq-(tp+delay))/T
            if u<=0: break
            s+= b*min(max(u,0),1)
        out.append(s)
    return out

def simulate(d, predictor, k=-0.00132, delay=8.0, T=30.0):
    """Replays the recorded hand and poll times. predictor(d, tp) -> predicted extra counts handed to the game at poll tp.
    Returns per-frame warp needed (deg, signed so + = render behind hand along motion)."""
    t=d['t']; given=0.0; polls=[]
    hand0=hand_at(d,d['polls'][0][0]) if d['polls'] else 0
    given=hand0
    for tp,_ in d['polls']:
        h=hand_at(d,tp)
        b=(h-given)+predictor(d,tp)
        polls.append((tp,b)); given+=b
    # camera in counts: starts at hand0 then each batch spread over T after delay
    out=[]; j0=0
    for i,tq in enumerate(t):
        if tq < d['polls'][0][0]+100 or tq > d['polls'][-1][0]: continue
        s=hand0
        for tp,b in polls:
            u=(tq-(tp+delay))/T
            if u<=0: break
            s+=b*min(u,1.0)
        h=d['A'][i]
        # hand velocity sign
        j=i
        while j>0 and t[i]-t[j]<30: j-=1
        v=(d['A'][i]-d['A'][j])
        e=(h-s)*math.degrees(abs(k))
        out.append(e if v>=0 else -e)
    return out

def vel_at(d,tp,win):
    return (hand_at(d,tp)-hand_at(d,tp-win))/win

def stats(w):
    a=sorted(abs(x) for x in w); n=len(a)
    fwd=sum(1 for x in w if x>0.3)/n; bwd=sum(1 for x in w if x<-0.3)/n
    return dict(mean=sum(a)/n, p90=a[int(n*.9)], p99=a[int(n*.99)], fwd=fwd, bwd=bwd)
