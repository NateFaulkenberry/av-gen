"""A take -> the joints of the person in it, with GEM-X on the processor. usage: read_take.py <weights folder> <body folder> <video, 30 fps> <people.json> <joints.npz>
The person boxes come from the Mac's own finder (people.swift), not from the detector GEM-X suggests. The camera is taken as still."""
import json, os, shutil, sys, threading, time


def when_studio_goes():
    """Studio holds the other end of stdin. When it closes, Studio is gone: leave no picture of anybody behind."""
    while os.read(0, 1): pass
    shutil.rmtree(os.environ['AVGEN_TAKE_FOLDER'], ignore_errors=True)
    os._exit(9)


if 'AVGEN_TAKE_FOLDER' in os.environ: threading.Thread(target=when_studio_goes, daemon=True).start()
import numpy as np, torch

weights, body, video, people, out = sys.argv[1:6]
torch.set_num_threads(4)


def say(done, what): print('@@ %.4f %s' % (done, what), flush=True)
_load = torch.load
torch.load = lambda *a, **k: _load(*a, **{**k, 'weights_only': True})  # a downloaded weight file never gets to run code
import gem.inference.body_video as body_video
import gem.inference.video as gem_video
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


# The take is already at 30 frames a second: it is used as it is, not squeezed a second time (and no ffmpeg is needed).
def as_it_is(given, made, **k):
    shutil.copyfile(given, made)
    return {'source': {}, 'normalized': {}}


gem_video.normalize_video = as_it_is

# Which share of the work each stage is, measured: finding the joints and reading the body are nearly all of it.
STAGES = {'Normalizing': (0, .01), 'Detecting': (.01, .02), 'Extracting native77': (.03, .47), 'Extracting frozen': (.50, .45), 'Predicting': (.95, .03)}
stage = [0, 0]


def told(message):
    print('%6.1f' % (time.time() - t), message, flush=True)
    for k, v in STAGES.items():
        if message.startswith(k): stage[:] = v
    say(stage[0], 'reading the body')


picture = gem_video.VideoFrames.__getitem__
def counted(self, index):
    if isinstance(index, slice): say(stage[0] + stage[1] * index.indices(len(self))[0] / len(self), 'reading the body')
    return picture(self, index)


gem_video.VideoFrames.__getitem__ = counted

rows = json.load(open(people))
missing = sum('box' not in r for r in rows)
if missing > len(rows) / 2: sys.exit('No person was found in %d of %d frames. Film one person, whole body in frame, in good light.' % (missing, len(rows)))
if missing: print('no person found in %d of %d frames' % (missing, len(rows)))
body_video.YOLOXONNX = People
config = body_video.load_body_video_config(weights + '/body_video_native77.yaml')
config['camera'] = {'mode': 'static'}
t = time.time()
r = body_video.run_body_video(video, config, device='cpu', progress=told)
say(.98, 'reading the body')
r = postprocess_motion_result(r, soma_assets=body, device='cpu')
model = MotionGeometry(body, device='cpu', apply_correctives=False).body_model


def joints(p, rest=False):
    k = {n: v[0].float() for n, v in p.items()}
    if rest: k = {n: torch.zeros_like(v[:1]) if n in ('body_pose', 'global_orient', 'transl') else v[:1] for n, v in k.items()}
    with torch.inference_mode(): return model(**k, pose2rot=True, apply_correctives=False, repose_to_bind_pose=True)['transforms'].numpy()


p = r['pred_soma_params_global']
np.savez(out, post_T=joints(p), post_rest=joints(p, True)[0], names=np.array([str(x) for x in model.runtime.public_joint_names]))
print('read in %.0f s' % (time.time() - t))
