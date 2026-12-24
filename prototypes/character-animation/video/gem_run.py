# GEM-X body motion from a video, on the CPU, with person boxes from Apple's Vision instead of the detector it ships instructions for.
import os, sys, json, time, functools, torch, numpy as np
video, boxes, out = sys.argv[1:4]; G = os.environ['ANIMATION_LAB'] + '/downloads/'
torch.set_num_threads(4); real = torch.load
def safe(*a, **k): k['weights_only'] = True; return real(*a, **k)
torch.load = safe  # never unpickle code from a downloaded weight file
import gem.inference.body_video as bv
class Boxes:
    def __init__(self, *a, **k): self.b = json.load(open(boxes)); self.i = 0
    def detect(self, bgr):
        h, w = bgr.shape[:2]; r = self.b[min(self.i, len(self.b) - 1)]; self.i += 1
        if 'box' not in r: return np.zeros((0, 4)), np.zeros(0)
        x, y, bw, bh = r['box']; return np.array([[x * w, (1 - y - bh) * h, (x + bw) * w, (1 - y) * h]]), np.array([max(.9, r['confidence'])])
bv.YOLOXONNX = Boxes
c = bv.load_body_video_config(sys.argv[4]); c['camera'] = {'mode': 'static'}
t = time.time(); r = bv.run_body_video(video, c, device='cpu', progress=lambda m: print('%6.1f' % (time.time() - t), m, flush=True)); print('TOTAL', time.time() - t)
from gem.inference.postprocess import postprocess_motion_result
r = postprocess_motion_result(r, soma_assets=G + 'soma-x-v0.3.3', device='cpu'); print('POST', time.time() - t)
torch.save(r, out)
def show(x, p=''):
    for k, v in x.items():
        if isinstance(v, dict): show(v, p + k + '.')
        elif hasattr(v, 'shape'): print(p + k, tuple(v.shape))
show(r)
