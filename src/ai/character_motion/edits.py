"""Changing a clip without touching the clip: every function here returns a new action."""
import math
import bpy
import numpy as np
from mathutils import Quaternion
from rig import SIDES, curves, new_action, write_curve


def table(action):
    """{path: (F, channels)} on whole frames."""
    out = {}
    f0, f1 = (int(round(x)) for x in action.frame_range)
    for fc in curves(action, action.slots[0]):
        out.setdefault(fc.data_path, {})[fc.array_index] = np.array([fc.evaluate(f) for f in range(f0, f1 + 1)])
    return {k: np.stack([v[i] for i in sorted(v)], 1) for k, v in out.items()}


def write(char, name, tab):
    act, slot = new_action(char.ctl, name)
    fcs = curves(act, slot)
    n = 1
    for p, v in tab.items():
        n = max(n, len(v))
        if "quaternion" in p and v[:, 0].mean() < 0:  # the same turn either way, but a blend with rest must take the short road
            v = -v
        for i in range(v.shape[1]):
            write_curve(fcs, p, i, np.arange(1, len(v) + 1, dtype=float), v[:, i])
    act.use_frame_range = True
    act.frame_start, act.frame_end = 1, n
    char.ctl.animation_data.action = None
    return act


def rounds(source_frame, n):
    """(which time round, frame of the clip): a clip's last frame belongs to the round it ends."""
    s = np.asarray(source_frame, dtype=float)
    k = np.maximum(np.ceil(s / n - 1e-6) - 1, 0) if n else np.zeros(len(s))
    return k, np.clip(s - k * n, 0, n)


def retime(char, action, name, source_frame):
    """`source_frame[i]` = which frame of the source shows on new frame i (fractions blend; a loop wraps)."""
    out = {}
    for p, v in table(action).items():
        n = len(v) - 1
        s = rounds(source_frame, n)[1]
        i = np.floor(s).astype(int)
        w = (s - i)[:, None]
        a, b = v[i], v[np.minimum(i + 1, n)]
        if "quaternion" in p:
            b = np.where((a * b).sum(1, keepdims=True) < 0, -b, b)
            q = a * (1 - w) + b * w
            q /= np.linalg.norm(q, axis=1, keepdims=True)
            for k in range(1, len(q)):
                if q[k] @ q[k - 1] < 0:
                    q[k] = -q[k]
            out[p] = q
        else:
            out[p] = a * (1 - w) + b * w
    return write(char, name, out)


GROUND = ('pose.bones["hips"].location', 'pose.bones["ik_foot.L"].location', 'pose.bones["ik_foot.R"].location')  # what a clip that goes somewhere takes along


def onward(char, action, name, source_frame, start):
    """`retime`, going on from `start` (left, back) with every repeat beginning where the one before it ended. Returns (action, places): where the
    hips are on each new frame."""
    tab = table(action)
    hips = tab[GROUND[0]] @ np.array(char.rest["hips"].to_3x3()).T
    n = len(hips) - 1
    net = (hips[-1] - hips[0]) * (1, 1, 0)
    move = rounds(source_frame, n)[0][:, None] * net + (start[0], start[1], 0)
    act = retime(char, action, name, source_frame)
    tab = table(act)
    for p in GROUND:
        if p in tab:
            tab[p] = tab[p] + move @ np.array(char.rest[p.split('"')[1]].to_3x3())
    return write(char, name, tab), (tab[GROUND[0]] @ np.array(char.rest["hips"].to_3x3()).T)[:, :2]


def exaggerate(char, action, name, amount):
    """Pushes each part further from its own average pose: `amount` = {part: factor}; hands are pushed in the chest's space."""
    from acting import PARTS
    out = {}
    for p, v in table(action).items():
        b = p.split('"')[1]
        k = next((f for part, f in amount.items() if b.startswith(PARTS[part])), 1.0)
        if k == 1.0 or "weight" in p or "influence" in p:
            out[p] = v
        elif "quaternion" in p:
            m = v[0] * 0
            for q in v:
                m = m + (q if q @ v[0] >= 0 else -q)
            m = Quaternion(m / np.linalg.norm(m))
            r = []
            for q in v:
                d = m.inverted() @ Quaternion(q)
                ax, an = d.to_axis_angle()
                an = (an + math.pi) % (2 * math.pi) - math.pi
                x = np.array((m @ Quaternion(ax, an * k))[:])
                r.append(-x if r and x @ r[-1] < 0 else x)
            out[p] = np.array(r)
        else:
            out[p] = v.mean(0) + (v - v.mean(0)) * k
    return write(char, name, out)


def ground_speed(char, action):
    """How fast an in-place walk or run wants to travel (metres a second), from the planted foot going backwards."""
    ad = char.ctl.animation_data
    ad.action, ad.action_slot = action, action.slots[0]
    n = int(action.frame_range[1])
    P = {s: [] for s, _ in SIDES}
    for f in range(1, n + 1):
        bpy.context.scene.frame_set(f)
        still = (char.ctl.pose.bones["root"].matrix @ char.rest["root"].inverted()).inverted()  # what lies under this action may be moving the body
        for s, _ in SIDES:
            P[s].append((still @ char.ctl.pose.bones["foot." + s].tail)[:])  # the ball of the foot, on a body with toes and on one without
    ad.action = None
    v = []
    for s, _ in SIDES:
        p = np.array(P[s])
        low = p[:, 2] <= p[:, 2].min() + 0.25 * np.ptp(p[:, 2])
        k = low[1:] & low[:-1]
        v += list(np.diff(p[:, 1])[k] * char.fps)
    return float(np.median(v)) if v else 0.0
