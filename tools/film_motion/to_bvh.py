"""Joints from read_take.py -> a .bvh any program can read. usage: to_bvh.py <joints.npz> <motion.bvh>
 Rotations are turns from the rest pose, so the file stands in the rest pose at zero."""
import sys, numpy as np
from math import asin, atan2, degrees
z = np.load(sys.argv[1]); out = sys.argv[2]; tag = sys.argv[3] if len(sys.argv) > 3 else 'post'
N = [str(x) for x in z['names']]; T = z[tag + '_T']; R0 = z[tag + '_rest']
keep = ['Hips','Spine1','Spine2','Chest','Neck1','Neck2','Head'] + [S + n for S in ('Left','Right') for n in ('Shoulder','Arm','ForeArm','Hand')] + [S + n for S in ('Left','Right') for n in ('Leg','Shin','Foot','ToeBase')]
par = {'Spine1':'Hips','Spine2':'Spine1','Chest':'Spine2','Neck1':'Chest','Neck2':'Neck1','Head':'Neck2'}
for S in ('Left','Right'): par |= {S+'Shoulder':'Chest',S+'Arm':S+'Shoulder',S+'ForeArm':S+'Arm',S+'Hand':S+'ForeArm',S+'Leg':'Hips',S+'Shin':S+'Leg',S+'Foot':S+'Shin',S+'ToeBase':S+'Foot'}
end = {'Head':'HeadEnd','LeftHand':'LeftHandMiddle1','RightHand':'RightHandMiddle1','LeftToeBase':'LeftToeEnd','RightToeBase':'RightToeEnd'}
I = N.index
# the tool picks its own heading: turn the motion (never the rig) so that the first frame faces front
h = T[0, I('LeftLeg'), :3, 3] - T[0, I('RightLeg'), :3, 3]; a = -np.arctan2(-h[2], h[0]); Y = np.eye(4); Y[0, 0] = Y[2, 2] = np.cos(a); Y[0, 2] = np.sin(a); Y[2, 0] = -np.sin(a); T = Y @ T; print('turned', round(float(np.degrees(a))))
pos = lambda n: R0[I(n)][:3, 3] * 100
D = {n: T[:, I(n), :3, :3] @ R0[I(n)][:3, :3].T for n in keep}
def eul(R): # Z X Y
    x = asin(max(-1, min(1, R[2, 1]))); return degrees(atan2(-R[0, 1], R[1, 1])), degrees(x), degrees(atan2(-R[2, 0], R[2, 2]))
order = []; L = ['HIERARCHY']
def w(n, d):
    t = '  ' * d; order.append(n); o = pos(n) - (pos(par[n]) if n in par else 0); L.append(f"{t}{'JOINT' if n in par else 'ROOT'} {n}"); L.append(t + '{'); L.append(f"{t}  OFFSET {o[0]:.4f} {o[1]:.4f} {o[2]:.4f}" if n in par else f"{t}  OFFSET 0 0 0")
    L.append(f"{t}  CHANNELS " + ('3' if n in par else '6 Xposition Yposition Zposition') + ' Zrotation Xrotation Yrotation'); [w(c, d + 1) for c in keep if par.get(c) == n]
    if n in end: e = pos(end[n]) - pos(n); L.extend([f'{t}  End Site', t + '  {', f'{t}    OFFSET {e[0]:.4f} {e[1]:.4f} {e[2]:.4f}', t + '  }'])
    L.append(t + '}')
w('Hips', 0); F = len(T); L += ['MOTION', f'Frames: {F}', 'Frame Time: 0.0333333']
for f in range(F):
    v = list(T[f, I('Hips'), :3, 3] * 100)
    for n in order: v += eul((D[par[n]][f].T if n in par else np.eye(3)) @ D[n][f])
    L.append(' '.join(f'{x:.5f}' for x in v))
names = {S + a: S + b for S in ('Left', 'Right') for a, b in (('Leg', 'UpLeg'), ('Shin', 'Leg'))}  # the names every other tool knows
L = [x if not x.strip().startswith(('ROOT', 'JOINT')) else ' '.join([x[:x.rindex(' ')], names.get(x.split()[-1], x.split()[-1])]) for x in L]
open(out, 'w').write('\n'.join(L) + '\n'); print(out, F, 'frames; rest hips', pos('Hips'), 'left arm', pos('LeftHand') - pos('LeftArm'))
