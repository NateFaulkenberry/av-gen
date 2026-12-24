"""A take -> the joints of the person in it, with GEM-X on the processor. usage: read_take.py <install folder> <video> <people.json> <joints.npz>
The person boxes come from the Mac's own finder (people.swift), not from the detector GEM-X suggests. The camera is taken as still."""
import json, sys, time
import numpy as np, torch

root, video, people, out = sys.argv[1:5]
torch.set_num_threads(4)
_load = torch.load
torch.load = lambda *a, **k: _load(*a, **{**k, 'weights_only': True})  # a downloaded weight file never gets to run code
import gem.inference.body_video as body_video
from gem.inference.postprocess import postprocess_motion_result
from gem.motion.geometry import MotionGeometry


class People:
    def __init__(self, *a, **k):
        self.rows, self.i = json.load(open(people)), 0

    def detect(self, picture):
        h, w = picture.shape[:2]
        r = self.rows[min(self.i, len(self.rows) - 1)]
        self.i += 1
        if 'box' not in r: return np.zeros((0, 4)), np.zeros(0)
        x, y, bw, bh = r['box']
        return np.array([[x * w, (1 - y - bh) * h, (x + bw) * w, (1 - y) * h]]), np.array([max(.9, r['confidence'])])


rows = json.load(open(people))
missing = sum('box' not in r for r in rows)
if missing > len(rows) / 2: sys.exit('No person was found in %d of %d frames. Film one person, whole body in frame, in good light.' % (missing, len(rows)))
if missing: print('no person found in %d of %d frames' % (missing, len(rows)))
body_video.YOLOXONNX = People
config = body_video.load_body_video_config(root + '/weights/body_video_native77.yaml')
config['camera'] = {'mode': 'static'}
t = time.time()
r = body_video.run_body_video(video, config, device='cpu', progress=lambda m: print('%6.1f' % (time.time() - t), m, flush=True))
r = postprocess_motion_result(r, soma_assets=root + '/body', device='cpu')
model = MotionGeometry(root + '/body', device='cpu', apply_correctives=False).body_model


def joints(p, rest=False):
    k = {n: v[0].float() for n, v in p.items()}
    if rest: k = {n: torch.zeros_like(v[:1]) if n in ('body_pose', 'global_orient', 'transl') else v[:1] for n, v in k.items()}
    with torch.inference_mode(): return model(**k, pose2rot=True, apply_correctives=False, repose_to_bind_pose=True)['transforms'].numpy()


p = r['pred_soma_params_global']
np.savez(out, post_T=joints(p), post_rest=joints(p, True)[0], names=np.array([str(x) for x in model.runtime.public_joint_names]))
print('read in %.0f s' % (time.time() - t))
