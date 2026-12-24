"""Score video-to-motion tools against the known joints of the stand-in actor. numpy only."""
import sys, json, numpy as np
V = sys.argv[1]
t = np.load(V + '/truth.npz'); roles = [str(r) for r in t['roles']]; G = t['joints']; fps = 30
use = ['upperarm.L','upperarm.R','forearm.L','forearm.R','hand.L','hand.R','thigh.L','thigh.R','shin.L','shin.R','foot.L','foot.R']
limbs = [('upperarm.L','forearm.L'),('forearm.L','hand.L'),('upperarm.R','forearm.R'),('forearm.R','hand.R'),('thigh.L','shin.L'),('shin.L','foot.L'),('thigh.R','shin.R'),('shin.R','foot.R'),('hips','neck'),('neck','head')]
g = np.stack([G[:, roles.index(r)] for r in use], 1)
def fit(a, b, scale=True):
    ma, mb = a.mean(0), b.mean(0); U, S, Vt = np.linalg.svd((a - ma).T @ (b - mb)); d = np.sign(np.linalg.det(U @ Vt)); D = np.diag([1, 1, d])
    R = (U @ D @ Vt).T; s = (S * [1, 1, d]).sum() / ((a - ma) ** 2).sum() if scale else 1.; return s, R, mb - s * R @ ma
def score(name, P, up=None):  # P: dict role -> [F,3]
    n = min(len(g), len(next(iter(P.values())))); p = np.stack([P[r] for r in use], 1)[:n]; q = g[:n]; ok = np.isfinite(p).all((1, 2)); out = {'found': f'{ok.sum()}/{n}'}
    p, q = p[ok], q[ok]
    pa = np.array([np.linalg.norm(s * (R @ a.T).T + T - b, axis=1) for a, b in zip(p, q) for s, R, T in [fit(a, b)]]) * 1000
    out['per-frame aligned joint error mm: mean / p95'] = [round(float(pa.mean()), 1), round(float(np.percentile(pa, 95)), 1)]
    s, R, T = fit(p.reshape(-1, 3), q.reshape(-1, 3)); w = np.linalg.norm(s * p @ R.T + T - q, axis=2) * 1000
    out['one alignment for the whole take, mm: mean / p95'] = [round(float(w.mean()), 1), round(float(np.percentile(w, 95)), 1)]; out['scale found'] = round(float(s), 3)
    ang = {}
    for a, b in limbs:
        if a not in P or b not in P: continue
        u = (P[b] - P[a])[:n][ok] @ R.T; v = (G[:n, roles.index(b)] - G[:n, roles.index(a)])[ok]
        c = np.degrees(np.arccos(np.clip((u * v).sum(1) / np.linalg.norm(u, axis=1) / np.linalg.norm(v, axis=1), -1, 1))); ang[a] = [round(float(c.mean()), 1), round(float(np.percentile(c, 95)), 1)]
    out['limb direction error, degrees: mean / p95'] = ang
    acc = lambda x: np.linalg.norm(np.diff(x, 2, axis=0), axis=2).mean() * 1000
    out['jitter (mm per frame^2) result / truth'] = [round(float(acc(s * p @ R.T)), 2), round(float(acc(q)), 2)]
    # feet: speed of whichever foot is still in the truth
    for i in ('foot.L', 'foot.R'):
        k = use.index(i); still = np.linalg.norm(np.diff(q[:, k], axis=0), axis=1) < .001; v = np.linalg.norm(np.diff(s * p[:, k] @ R.T, axis=0), axis=1) * 1000
        out['speed of a foot that is still, mm/frame ' + i] = [round(float(v[still].mean()), 2), round(float(np.percentile(v[still], 95)), 2), int(still.sum())]
    print(name); [print('  ', k, v) for k, v in out.items()]; return out
res = {}
pre = sys.argv[2] if len(sys.argv) > 2 else 'full'
z = np.load(f'{V}/{pre}_gem.npz'); N = [str(x) for x in z['names']]
M = {'hips':'Hips','neck':'Neck1','head':'Head'}
for s, S in (('L','Left'),('R','Right')): M |= {f'upperarm.{s}':S+'Arm', f'forearm.{s}':S+'ForeArm', f'hand.{s}':S+'Hand', f'thigh.{s}':S+'Leg', f'shin.{s}':S+'Shin', f'foot.{s}':S+'Foot'}
for tag in ('raw', 'post'):
    T = z[tag + '_T'][..., :3, 3]; res['GEM-X ' + tag] = score('GEM-X ' + tag, {r: T[:, N.index(n)] for r, n in M.items()})
j = np.load(f'{V}/{pre}_mp.npz')['joints']; I = {'upperarm':11,'forearm':13,'hand':15,'thigh':23,'shin':25,'foot':27}
P = {f'{r}.{s}': j[:, i + k] for r, i in I.items() for k, s in enumerate('LR')}; P['hips'] = (j[:, 23] + j[:, 24]) / 2; P['neck'] = (j[:, 11] + j[:, 12]) / 2; P['head'] = (j[:, 7] + j[:, 8]) / 2
res['MediaPipe'] = score('MediaPipe heavy', P)
a = json.load(open(f'{V}/{pre}_vision.json')); fr = a['frames'] if isinstance(a, dict) else a

K = {'neck':'center_shoulder','head':'center_head','hips':'root'}
for s_, S in (('L','left'),('R','right')): K |= {f'{r}.{s_}': f'{S}_{n}' for r, n in {'upperarm':'shoulder','forearm':'elbow','hand':'wrist','thigh':'hip','shin':'knee','foot':'ankle'}.items()}
nan = [np.nan] * 3; P = {}
for r, n in K.items():
    x = []
    for q in fr:
        v = (q.get('joints') or {}).get(f'human_{n}_3D')
        if v is None or not q.get('camera'): x.append(nan); continue
        x.append(v)
    P[r] = np.array(x, float)
res['Apple Vision'] = score('Apple Vision 3D', P)
json.dump(res, open(f'{V}/{pre}_scores.json', 'w'), indent=1)
