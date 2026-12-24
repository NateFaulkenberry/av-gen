import sys, glob, json, time, mediapipe as mp, numpy as np
from mediapipe.tasks.python import vision, BaseOptions
d, model, out = sys.argv[1:4]
o = vision.PoseLandmarkerOptions(base_options=BaseOptions(model_asset_path=model, delegate=BaseOptions.Delegate.CPU), running_mode=vision.RunningMode.VIDEO)
t = time.time(); J = []; I = []
with vision.PoseLandmarker.create_from_options(o) as p:
    for i, f in enumerate(sorted(glob.glob(d + '/*.png'))):
        r = p.detect_for_video(mp.Image.create_from_file(f), int(i * 1000 / 30))
        J.append([[k.x, k.y, k.z] for k in r.pose_world_landmarks[0]] if r.pose_world_landmarks else np.full((33, 3), np.nan).tolist())
print('frames', len(J), 'seconds', time.time() - t); np.savez(out, joints=np.array(J))
