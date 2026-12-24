"""Foot sliding judged from the finished joints alone: a foot counts as down when it is within 25 mm of the lowest it ever gets and not rising or falling. Nothing here knows what the planter decided."""
import sys, numpy as np
C = {'astronaut': ('foot_{s}', 'ball_{s}'), 'alien': ('foot.{s}', 'toes_01.{s}'), 'sasquatch': ('foot.{s}', 'toe.{s}')}
for f in sys.argv[1:]:
    d = np.load(f); B = [str(b) for b in d['bones']]; kind = f.split('/')[-1].split('-')[0]
    for S in 'lrLR':
        c = [b for b in B if b in (C[kind][0].format(s=S), C[kind][1].format(s=S))]
        if not c: continue
        P = d['m'][:, [B.index(b) for b in c], :3]; best = np.full(len(P) - 1, 1e9); down = np.zeros(len(P) - 1, bool)
        for k in range(len(c)):  # rolling over the ball is not sliding: take whichever part is stiller
            z = P[:, k, 2]; lo = np.percentile(z, 2); v = np.diff(P[:, k], axis=0); dn = (z[1:] < lo + .025) & (abs(v[:, 2]) < .004); h = np.linalg.norm(v[:, :2], axis=1) * 1000; best = np.where(dn, np.minimum(best, h), best); down |= dn
        x = best[down]; print(f"{f.split('/')[-1][:-4]:28s} {S} parts {c} down {down.sum()}/{len(down)} mean {x.mean():.2f} p95 {np.percentile(x,95):.2f} worst {x.max():.1f} mm/frame at {np.where(down)[0][x.argmax()]+1}; frames over 5 mm: {(x>5).sum()}")
