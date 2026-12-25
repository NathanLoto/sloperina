#!/usr/bin/env python3
"""Reproduce the bounded quadratic release-pose correction (requires numpy).

Pass paths to earlier diagnostic logs and a separate holdout log:
  python tools/fit_hss_release_pose.py --holdout "log2(2).txt" earlier*.txt

This script never calls the game; storage coordinates are used as regression
targets only. The holdout does not enter the fit. Outputs coefficients for
the C++ helper, plus per-log cross-validation and holdout statistics.
"""
import argparse
import re
from pathlib import Path
import numpy as np

NUM = r"[-+]?\d+(?:\.\d+)?"
def vals(s):
    return np.array([float(x) for x in re.findall(NUM, s)])

def parse(path):
    pre = active = block = stored = None
    rows = []
    for line in path.open(errors="replace"):
        match = re.search(r"f(\d+)\] HSS aim: (.*)", line)
        if not match:
            continue
        frame, s = int(match[1]), match[2]
        if s.startswith("BEGIN PRE-RELEASE"):
            pre = {"frame": frame}
            block = pre
        elif s.startswith("BEGIN FIRST-ACTIVE"):
            active = {"frame": frame}
            block = active
        elif s.startswith("END "):
            block = None
        elif s.startswith("STORED hookshot "):
            stored = frame, vals(s.split("contact=")[0])[:3]
        elif (s.startswith("ESTIMATE ERROR hookshot ") and stored and pre and active
              and 0 <= frame-pre["frame"] <= 5 and frame == stored[0]
              and "estimate" in pre):
            if not all(k in pre for k in ("feet", "cam", "L0", "L1", "L2", "R0", "R1", "R2")):
                continue
            aim = pre["cam"][3:] - pre["cam"][:3]
            forward = aim.copy()
            forward[1] = 0
            forward /= np.linalg.norm(forward)
            right = np.array([-forward[2], 0, forward[0]])
            basis = np.array([forward, right, [0, 1, 0]])
            left = np.array([pre["L"+str(i)][3] for i in range(3)])
            rb = np.array([pre["R"+str(i)][3] for i in range(3)])
            l = basis @ (left-pre["feet"])
            r = basis @ (rb-pre["feet"])
            x = [1, aim[1]/np.linalg.norm(aim),
                 np.linalg.norm(aim[[0,2]])/np.linalg.norm(aim),
                 l[1], l[0], l[2], *r]
            rows.append((x, basis@(stored[1]-left), basis@(pre["estimate"]-left), frame))
        elif block is not None:
            if s.startswith("feet "):
                block["feet"] = vals(s[5:])
            elif s.startswith("camera eye "):
                block["cam"] = vals(s)
            elif s.startswith("ESTIMATE "):
                block["estimate"] = vals(s[9:])
            elif (m := re.match(r"bone Weapon_([LR]) row(\d) (.*)", s)):
                block[m[1]+m[2]] = vals(m[3])
    return rows

# Frozen pre-refinement model: compare against the same algorithm for
# all historical logs rather than their varying contemporaneous estimates.
REV = np.array([
    [-.0039462325,-.0292667418,.3836501360],
    [-.0027307740,.0620810725,.2499911316],
    [.1226149706,-.0189314532,.2783540182],
    [-.9506058478,-.9134751009,.2534089344],
    [-.1235936360,.0703064225,-.3459098345],
    [-.0110147581,-.0688893154,-.4758634056]])
STEEP = np.array([
    [-.03663036,-.10025300,-.01970119],
    [.02542695,.02051338,.09137576],
    [.08398913,-.01024998,-.04806549],
    [-.84801032,-1.25838802,.02303685]])
COR = np.array([
    [-.2786308202,-.1840731288,-.1323643375],
    [.0535113745,.0843680331,.0208414161],
    [.1432892735,.0276156981,.1077161832],
    [.4125703719,.0494792583,-.1982098492],
    [-.0479998022,.1206712424,.0605472412],
    [-.1470806690,-.1633231884,-.1532094824],
    [-.2914521602,-.1098909865,-.2360076314],
    [.9508251243,.4549868750,-.3219147625],
    [.1433648730,.2130914101,.3884504071]])

def baseline(x):
    b = np.clip((x[:,1]-.8)/.15,0,1)[:,None]
    c = x @ COR
    c *= np.minimum(1,.04/np.maximum(1e-10,np.linalg.norm(c,axis=1)))[:,None]
    return ((x[:,:6]@REV)*(1-b) + (x[:,:4]@STEEP)*b
            + c*np.clip((.8-x[:,1])/.15,0,1)[:,None])

def features(x):
    return np.column_stack([x,*[x[:,i]*x[:,j] for i in range(1,9) for j in range(i,9)]])

def fit(x,y):
    # Ridge 1, standardized feature columns; intercept is not penalized.
    m = x[:,1:].mean(0)
    sd = x[:,1:].std(0)
    sd[sd<1e-8] = 1
    a = np.column_stack([x[:,0],(x[:,1:]-m)/sd])
    reg = np.eye(a.shape[1])
    reg[0,0] = 0
    coef = np.linalg.solve(a.T@a+reg,a.T@y)
    coef[1:] /= sd[:,None]
    coef[0] -= m@coef[1:]
    return coef

def apply(x,coef,lo,hi):
    p = features(x)@coef
    excess = np.maximum(np.maximum(lo-x[:,1:],x[:,1:]-hi),0)
    scale = np.clip(1-np.max(excess,axis=1)/.05,0,1)
    scale *= np.minimum(1,.07/np.maximum(np.linalg.norm(p,axis=1),1e-10))
    scale *= np.all(np.abs(p)<1,axis=1)
    return p*scale[:,None]

def metrics(y,p):
    e = 100*np.linalg.norm(y-p,axis=1)
    return f"mean {e.mean():.3f}, p90 {np.percentile(e,90):.3f}, max {e.max():.3f} cm"

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("training",type=Path,nargs="+")
    ap.add_argument("--holdout",type=Path,required=True)
    args = ap.parse_args()
    if args.holdout.resolve() in [p.resolve() for p in args.training]:
        ap.error("holdout must not be present among training logs")
    paths = sorted(set(args.training))
    rows, groups = [], []
    for path in paths:
        parsed = parse(path)
        if parsed:
            print(path.name, len(parsed))
            rows.extend(parsed)
            groups.extend([str(path)]*len(parsed))
    hold = parse(args.holdout)
    if not rows or not hold:
        ap.error("no complete samples")
    x,y,_,_ = map(np.array,zip(*rows))
    h,hy,hlogged,_ = map(np.array,zip(*hold))
    base = baseline(x)
    hb = baseline(h)
    groups = np.array(groups)
    cv = np.zeros_like(y)
    for g in sorted(set(groups)):
        t = groups!=g
        k = fit(features(x[t]),(y-base)[t])
        cv[~t] = base[~t]+apply(x[~t],k,x[t,1:].min(0),x[t,1:].max(0))
    coef = fit(features(x),y-base)
    lo,hi = x[:,1:].min(0),x[:,1:].max(0)
    hp = hb+apply(h,coef,lo,hi)
    print("Train",len(x),"holdout",len(h))
    print("Historical frozen baseline:",metrics(y,base))
    print("Leave-one-log-out residual:",metrics(y,cv))
    print("Holdout logged:",metrics(hy,hlogged))
    print("Holdout prior:",metrics(hy,hb))
    print("Holdout refined:",metrics(hy,hp))
    print("lower:",lo.tolist(),"upper:",hi.tolist())
    print("coefficients:")
    for row in coef:
        print("    {"+", ".join(f"{v:.10e}f" for v in row)+"},")

if __name__=="__main__":
    main()
