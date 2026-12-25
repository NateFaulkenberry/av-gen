"""Changing a clip without touching the clip: every function here returns a new action."""
import math
import bpy
import numpy as np
from mathutils import Quaternion, Vector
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


def shortest(char, action, name, at, speed, influence, under):
    """A turn is written two ways, q and -q, and a strip that fades mixes the numbers: from one way of writing it to the other a hand goes right round.
    For each fade every turn is written the way of what lies `under` it there, [(action, first frame, last frame, speed)], the uppermost last."""
    tab, first = table(action), char.f(at)
    fades = [(p + q) / 2 for (p, v), (q, w) in zip(influence, influence[1:]) if q > p and v != w]
    if not fades:
        return action
    for path, v in tab.items():
        if "quaternion" not in path:
            continue
        seen = []
        for t in fades:
            f, i = char.f(t), int(round((char.f(t) - first) * speed))
            for act, a, b, pace in reversed(under) if i < len(v) else ():
                fc = [curves(act, act.slots[0]).find(path, index=k) for k in range(4)] if a <= f <= b else [None]
                if None not in fc:
                    q = np.array([c.evaluate(1 + (f - a) * pace) for c in fc])
                    seen.append((i, 1.0 if q @ v[i] >= 0 else -1.0))
                    break
        if seen:
            i = np.arange(len(v))[:, None] - np.array([s[0] for s in seen])[None]
            tab[path] = v * np.array([s[1] for s in seen])[np.abs(i).argmin(1)][:, None]
    out = write(char, name, tab)
    for fc in curves(out, out.slots[0]):
        if "quaternion" not in fc.data_path:
            continue
        v = tab[fc.data_path]
        if v[:, 0].mean() < 0:  # `write` has turned it round
            for k in fc.keyframe_points:
                k.co[1] = -k.co[1]
        for i in np.nonzero((v[1:] * v[:-1]).sum(1) < 0)[0]:  # between two fades, where nothing is mixed, the way of writing may change
            fc.keyframe_points[int(i)].interpolation = "CONSTANT"
        fc.update()
    return out


def exaggerate(char, action, name, amount):
    """Pushes each part further from its own average pose: `amount` = {part: factor}; hands are pushed in the chest's space."""
    from acting import of_part
    out = {}
    for p, v in table(action).items():
        b = p.split('"')[1]
        k = next((f for part, f in amount.items() if of_part(b, part)), 1.0)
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


def soft_step(x):
    x = np.clip(x, 0.0, 1.0)
    return x * x * (3 - 2 * x)


def no_leaps(q, most, over):
    """One picture in which the reader changes its mind: a limb is somewhere else from one frame to the next, with calm on both sides, and stays there.
    The two sides are led to each other over `over` frames before and after."""
    q = q.copy()
    step = np.diff(q, axis=0)
    size = np.linalg.norm(step, axis=1)
    for i in np.flatnonzero(size > most):
        beside = np.concatenate([size[max(0, i - 2):i], size[i + 1:i + 3]])
        if len(beside) < 2 or size[i] < 3 * beside.max():
            continue
        near = [step[j] for j in (i - 1, i + 1) if 0 <= j < len(step)]
        leap = (step[i] - np.mean(near, axis=0)) / 2
        for k in range(over):
            w = 1 - soft_step((k + 0.5) / over)
            if i - k >= 0:
                q[i - k] += leap * w
            if i + 1 + k < len(q):
                q[i + 1 + k] -= leap * w
    return q


def smooth(char, action, name, hz, accents=False):
    """Takes the shake off a filmed or captured clip and leaves its timing: what goes to and fro faster than `hz` times a second goes, forwards and
    back alike, so nothing arrives late. `hz` is one number or {part: number}. A place that is wild for a frame or two is mended first. With
    `accents` a leap from one frame to the next is too, and a part is smoothed less while it moves fast: shake shows on a body that is still, and a clap or a turn of the head keeps its edge."""
    from acting import of_part
    out = {}
    for p, v in table(action).items():
        b = p.split('"')[1]
        f = hz if not isinstance(hz, dict) else next((x for part, x in hz.items() if of_part(b, part)), None)
        if f is None or "weight" in p or "influence" in p or len(v) < 8:
            out[p] = v
            continue
        q = v.copy()
        if "quaternion" in p:
            for i in range(1, len(q)):
                if q[i] @ q[i - 1] < 0:
                    q[i] = -q[i]
        pad = lambda x, r: np.pad(x, ((r, r), (0, 0)), mode="reflect", reflect_type="odd")
        near = np.median(np.lib.stride_tricks.sliding_window_view(pad(q, 3), 7, axis=0), axis=2)
        off = np.linalg.norm(q - near, axis=1)
        usual = np.median(np.lib.stride_tricks.sliding_window_view(np.pad(off, 15, mode="reflect"), 31), axis=1)
        wild = off > 6 * usual + (0.06 if "quaternion" in p else 0.03 * char.arm_len)
        run = np.flatnonzero(np.diff(np.concatenate([[0], wild, [0]])))
        for a, z in zip(run[::2], run[1::2]):
            if z - a <= 2 and a > 0 and z < len(q):
                for i in range(a, z):
                    u = (i - a + 1) / (z - a + 1)
                    q[i] = q[a - 1] * (1 - u) + q[z] * u

        if accents:
            q = no_leaps(q, 0.2 if "quaternion" in p else 0.12 * char.arm_len, max(2, round(0.2 * char.fps)))

        def calm(f):
            r = min(int(math.ceil(1.6 * char.fps / f)), len(q) - 1)
            t = np.arange(-r, r + 1)
            k = np.sinc(2 * f / char.fps * t) * np.blackman(2 * r + 3)[1:-1]
            k /= k.sum()
            return np.stack([np.convolve(pad(q, r)[:, i], k, "valid") for i in range(q.shape[1])], 1)
        slow = calm(f)
        if accents and f < 0.4 * char.fps:
            v = np.linalg.norm(np.gradient(slow, axis=0), axis=1) * char.fps
            a, z = (0.6, 2.0) if "quaternion" in p else (0.8 * char.arm_len, 2.5 * char.arm_len)  # half radians, metres a second
            k = np.exp(-0.5 * (np.arange(-6, 7) / 2.0) ** 2)
            w = np.convolve(np.pad(soft_step((v - a) / (z - a)), 6, mode="edge"), k / k.sum(), "valid")[:, None]
            slow = slow * (1 - w) + calm(min(2.2 * f, 0.4 * char.fps)) * w
        q = slow
        out[p] = q / np.linalg.norm(q, axis=1, keepdims=True) if "quaternion" in p else q
    return write(char, name, out)


def ground(char, action, name):
    """Puts the feet of a filmed clip on the floor: a camera's idea of where the floor is tilts and sinks, and the body hangs over it or stands in it.
    Whatever height a foot stands at is taken for the floor under it; between two stands that is a straight line, and the hips go with the feet."""
    tab, over = table(action), []
    for s, _ in SIDES:
        loc, turn = GROUND[1 if s == "L" else 2], 'pose.bones["ik_foot.%s"].rotation_quaternion' % s
        if loc not in tab or turn not in tab:
            return action
        r, ankle = char.rest["ik_foot." + s], char.J["foot." + s]
        ball, rq = char.toe_at(s) - ankle, r.to_quaternion()
        A = tab[loc] @ np.array(r.to_3x3()).T
        B = A + np.array([((rq @ Quaternion(q) @ rq.inverted()) @ ball - ball)[:] for q in tab[turn]])
        h, n = np.minimum(A[:, 2], B[:, 2]), len(A)
        v = np.zeros(n)
        v[1:] = np.linalg.norm(np.diff(B[:, :2], axis=0), axis=1) * char.fps
        v[0] = v[1]
        down = (v < 0.3) & (np.abs(np.gradient(h) * char.fps) < 0.25) & (np.abs(h) < 0.13)
        edge = np.flatnonzero(np.diff(np.concatenate([[0], down, [0]])))
        for a, z in zip(edge[::2], edge[1::2]):
            if z - a < 5:
                down[a:z] = False
        if not down.any():
            return action
        t = np.arange(n)
        over.append(np.interp(t, t[down], h[down]))
    k = np.exp(-0.5 * (np.arange(-9, 10) / 3.0) ** 2)
    soft = lambda x: np.convolve(np.pad(x, 9, mode="edge"), k / k.sum(), "valid")
    over = [soft(x) for x in over]
    out = dict(tab)
    for p, d in zip(GROUND, (soft((over[0] + over[1]) / 2), *over)):
        up = np.zeros((len(d), 3))
        up[:, 2] = d
        out[p] = tab[p] - up @ np.array(char.rest[p.split('"')[1]].to_3x3())
    return write(char, name, out)


def wrists(char, action, name, most):
    """No hand bends further from its forearm than `most` degrees: what a camera cannot see of a hand comes out as one bent back too far. The arm stays
    where it is, the bend goes smoothly into the limit and the hand's turn about the forearm is left."""
    tab = table(action)
    out, knee = dict(tab), 0.7 * most
    for s, _ in SIDES:
        at, turn, pole, collar = ('pose.bones["%s.%s"].%s' % (b, s, w) for b, w in (
            ("ik_hand", "location"), ("ik_hand", "rotation_quaternion"), ("pole_elbow", "location"), ("shoulder", "rotation_quaternion")))
        if any(p not in tab for p in (at, turn, pole)):
            continue
        rest, far = char.rest["ik_hand." + s], char.rest["pole_elbow." + s]
        rq, cq = rest.to_quaternion(), char.rest["shoulder." + s].to_quaternion()
        root, tip = char.J["shoulder." + s], char.J["upperarm." + s]
        upper, fore = (char.J["forearm." + s] - tip).length, (char.J["hand." + s] - char.J["forearm." + s]).length
        new = []
        for i, q in enumerate(tab[turn]):
            sh = tip if collar not in tab else root + (cq @ Quaternion(tab[collar][i]) @ cq.inverted()) @ (tip - root)
            wr = rest @ Vector(tab[at][i])
            ax = wr - sh
            d = min(max(ax.length, abs(upper - fore) + 1e-4), upper + fore - 1e-4)
            ax.normalize()
            side = far @ Vector(tab[pole][i]) - sh
            side = (side - ax * side.dot(ax)).normalized()
            x = (d * d + upper * upper - fore * fore) / (2 * d)
            arm = (wr - (sh + ax * x + side * math.sqrt(max(upper * upper - x * x, 0.0)))).normalized()
            Q = rq @ Quaternion(q)
            hand = Q @ Vector((0, 1, 0))
            bend = math.degrees(hand.angle(arm))
            if bend > knee:
                less = knee + (most - knee) * math.tanh((bend - knee) / (most - knee))
                about = hand.cross(arm)
                if about.length > 1e-6:
                    Q = Quaternion(about.normalized(), math.radians(bend - less)) @ Q
            r = np.array((rq.inverted() @ Q)[:])
            new.append(-r if new and r @ new[-1] < 0 else r)
        out[turn] = np.array(new)
    return write(char, name, out)


def air(char, action, name, spans):
    """Lifts hips and feet off the ground and lets them fall as a thrown thing does: [(first frame, last frame, how high)]. One camera reads the shape
    of a jump and not that the body leaves the floor."""
    tab = table(action)
    n = len(next(iter(tab.values())))
    up = np.zeros((n, 3))
    for a, z, high in spans:
        u = np.clip((np.arange(n) - a) / max(z - a, 1e-6), 0.0, 1.0)
        up[:, 2] = np.maximum(up[:, 2], 4 * high * u * (1 - u))
    for p in GROUND:
        if p in tab:
            tab[p] = tab[p] + up @ np.array(char.rest[p.split('"')[1]].to_3x3())
    return write(char, name, tab)


def loop(char, action, name, first, length, speed, over):
    """The clip from frame `first`, `length` frames long, made to repeat: over its last `over` frames it goes into what the clip did just before its
    first frame, so the end runs into the beginning at the pace it has there."""
    i = np.arange(length + 1, dtype=float)
    a, b = (table(retime(char, action, name + s, first + np.maximum(i - back, -first / speed) * speed)) for s, back in ((".here", 0), (".before", length)))
    w = soft_step((i - (length - over)) / over)[:, None]
    out = {}
    for p, v in a.items():
        u = b[p]
        if "quaternion" in p:
            u = np.where((u * v).sum(1, keepdims=True) < 0, -u, u)
            q = v * (1 - w) + u * w
            out[p] = q / np.linalg.norm(q, axis=1, keepdims=True)
        else:
            out[p] = v * (1 - w) + u * w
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
