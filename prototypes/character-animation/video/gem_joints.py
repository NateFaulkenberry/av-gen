import os, sys, torch, numpy as np
real = torch.load; pt, out = sys.argv[1:3]
import numpy._core.multiarray as _m
torch.serialization.add_safe_globals([_m._reconstruct, _m.scalar, np.ndarray, np.dtype, bytes, *{type(np.dtype(t)) for t in ('f4','f8','i4','i8','?','u1')}])
r = real(pt, map_location='cpu', weights_only=True)
from gem.motion.geometry import MotionGeometry
g = MotionGeometry(os.environ['ANIMATION_LAB'] + '/downloads/soma-x-v0.3.3', device='cpu', apply_correctives=False)
save = {}
def run(p, zero=False):
    k = {n: v[0].float() for n, v in p.items()}
    if zero: k = {n: (torch.zeros_like(v[:1]) if n in ('body_pose', 'global_orient', 'transl') else v[:1]) for n, v in k.items()}
    with torch.inference_mode(): o = g.body_model(**k, pose2rot=True, apply_correctives=False, repose_to_bind_pose=True)
    return o
for tag, src in (('raw', r.get('raw_predictions', r)), ('post', r)):
    p = src['pred_soma_params_global']; o = run(p); z = run(p, True)
    if tag == 'raw': print({k: tuple(v.shape) for k, v in o.items() if hasattr(v, 'shape')})
    save[tag + '_T'] = o['transforms'].numpy(); save[tag + '_rest'] = z['transforms'].numpy()[0]; save[tag + '_J'] = o['joints'].numpy()
rt = g.body_model.runtime; save['names'] = np.array([str(x) for x in rt.public_joint_names])
for n in dir(rt):
    if 'parent' in n.lower(): print(n, getattr(rt, n) if not callable(getattr(rt, n)) else '')
save['contact'] = r['static_conf_logits'].numpy(); np.savez(out, **save); print(list(save['names']))
