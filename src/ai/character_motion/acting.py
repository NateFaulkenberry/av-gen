"""A performance written as data, turned into keys on the control skeleton. The words are described in the character-performance instructions; they
are checked by Studio before they get here.

A hand goes ON a part of the body: the place is found on this body's own skin, so the same words fit a suit, a thin body and fur.
"""
import math
import bpy
import numpy as np
from mathutils import Matrix, Vector
from mathutils.bvhtree import BVHTree
import edits
import lying
import takepart
import ways
from rig import SIDES, curves, new_action, rot, write_curve

# (out, forward, up): a start inside the body in arm lengths from a landmark, the way out to the skin, then fingers and palm there
SPOTS = {
    "knee": dict(at="knee", start=(0.0, 0.0, 0.13), out=(0.05, 1, 0.1), fingers=(0.25, 0.15, -1), palm=(0, -1, -0.1), anchor="thigh", elbow=(0.9, -0.55, 0.0)),
    "thigh": dict(at="knee", start=(0.02, 0.0, 0.6), out=(0.2, 1, 0), fingers=(-0.2, 0.1, -1), palm=(0, -1, 0), anchor="thigh", elbow=(0.9, -0.55, 0.0)),
    "belly": dict(at="belly", start=(0.12, 0.0, 0.05), out=(0.15, 1, 0), fingers=(-1, 0.15, -0.1), palm=(0, -1, 0), anchor="spine0", elbow=(1.0, -0.45, -0.4)),
    "chest": dict(at="chest", start=(0.12, 0.0, -0.4), out=(0.1, 1, 0), fingers=(-1, 0.1, 0.35), palm=(0, -1, 0), anchor="chest"),
    "mouth": dict(at="head", start=(0.0, 0.0, 0.12), out=(0.05, 1, -0.05), fingers=(-0.75, 0.1, 0.65), palm=(0, -1, 0), anchor="head"),
    "brow": dict(at="head", start=(0.08, 0.0, 0.34), out=(0.25, 1, 0), fingers=(-0.9, 0.2, 0.4), palm=(0, -1, 0), anchor="head"),
    "head_side": dict(at="head", start=(0.0, 0.0, 0.3), out=(1, 0.2, 0), fingers=(-0.1, -0.2, 1), palm=(-1, 0, 0), anchor="head"),
    "chin": dict(at="head", start=(0.05, 0.0, 0.02), out=(0.05, 1, -0.25), fingers=(-0.8, 0.1, 0.6), palm=(0, -1, 0.3), anchor="head"),
    "head_back": dict(at="head", start=(0.06, 0.0, 0.3), out=(0.2, -1, 0.1), fingers=(-0.8, -0.1, 0.5), palm=(0, 1, 0), anchor="head", elbow=(1.0, 0.1, 0.4)),
    "hip": dict(at="hip", start=(0.0, 0.0, 0.2), out=(1, 0.15, 0), fingers=(-0.2, 1, -0.5), palm=(-1, 0, 0), anchor="hips", elbow=(0.8, -0.8, 0.0)),
}


# free places, from the shoulder in arm lengths, for a hand that touches nothing
PLACES = {
    "side": dict(at="shoulder", place=(0.2, 0.12, -0.94), fingers=(0, 0.2, -1), palm=(-1, 0.1, 0)),
    "front": dict(at="shoulder", place=(0.05, 0.62, -0.35), fingers=(-0.1, 0.9, 0.4), palm=(-0.4, 0, -1)),
    "offer": dict(at="shoulder", place=(0.2, 0.5, -0.6), fingers=(0.5, 0.75, -0.35), palm=(0.25, 0.55, 1), elbow=(0.15, -0.8, -0.7)),
    "stop": dict(at="shoulder", place=(0.12, 0.7, 0.0), fingers=(0, 0.25, 1), palm=(0, 1, -0.2)),
    "point": dict(at="shoulder", place=(0.05, 0.96, -0.05), fingers=(0, 1, 0), palm=(-1, 0, -0.2)),
    "wide": dict(at="shoulder", place=(0.9, 0.2, 0.1), fingers=(1, 0.2, 0.3), palm=(0, 1, 0.3), elbow=(0.6, -0.4, -0.9)),
    "raised": dict(at="shoulder", place=(0.3, 0.12, 0.88), fingers=(0.1, 0, 1), palm=(0, 1, 0), elbow=(1.0, 0.1, 0.2)),
}


def surfaces(char):
    """The resting skin as trees: the body without its arms (so a hand on a hip does not land on the arm hanging there), and each hand."""
    if hasattr(char, "trees"):
        return char.trees
    keep, V = {"body": [], "hand.L": [], "hand.R": []}, []
    for o in char.meshes:
        part = {}
        for g in o.vertex_groups:
            r = char.role_of.get(g.name, "")
            finger = r[:-3] in ("thumb", "index", "middle", "ring", "pinky") and r[-2:] in (".L", ".R")
            part[g.index] = "hand" + r[-2:] if finger or r.startswith("hand") else "arm" if r.startswith(("forearm", "upperarm")) else "body"
        dom = []
        for v in o.data.vertices:
            g = max(v.groups, key=lambda g: g.weight, default=None)
            dom.append(part.get(g.group, "body") if g else "body")
        base, m = len(V), char.to @ o.matrix_world
        V += [m @ v.co for v in o.data.vertices]
        for p in o.data.polygons:
            if dom[p.vertices[0]] in keep:
                keep[dom[p.vertices[0]]].append([base + i for i in p.vertices])
    char.trees = {k: BVHTree.FromPolygons(V, f) for k, f in keep.items() if f}
    return char.trees


def skin(char, origin, direction, part="body"):
    """The outermost skin along a ray from inside the resting body, within most of an arm length."""
    d = Vector(direction).normalized()
    p, far = Vector(origin), char.arm_len * 0.7
    tree = surfaces(char).get(part)
    if tree is None:
        return p
    hit = tree.ray_cast(p + d * far, -d, far)
    return hit[0] if hit[0] else p


def palm_offset(char, s):
    """(the wrist-to-palm length along the fingers, the palm's thickness) of this hand."""
    hb = char.ctl.data.bones["hand." + s]
    mid = hb.head_local.lerp(hb.tail_local, 0.7)
    pn = char.palm[s]
    return hb.length * 0.7, min((skin(char, mid, pn, "hand." + s) - mid).length, 0.2 * char.arm_len)


def hand_points(char, s):
    """Some of the skin of this hand and its fingers, at rest."""
    if not hasattr(char, "handskin"):
        char.handskin = {}
    if s not in char.handskin:
        P = []
        for o in char.meshes:
            mine = {g.index for g in o.vertex_groups if (r := char.role_of.get(g.name) or "").endswith("." + s) and
                    (r.startswith("hand") or r[:-3] in ("thumb", "index", "middle", "ring", "pinky"))}
            m = char.to @ o.matrix_world
            P += [m @ v.co for v in o.data.vertices if v.groups and max(v.groups, key=lambda g: g.weight).group in mine]
        char.handskin[s] = P[:: max(1, len(P) // 200)]
    return char.handskin[s]


def long_hand(char, s, sp, base, conv):
    """A hand on the hip whose fingers would reach round the body and lie across its front has them down the outside instead, and higher, so that they
    end where the thigh begins and a leg that lifts does not meet them. What a short hand does stays as it is."""
    hb = char.ctl.data.bones["hand." + s]
    way = (hb.tail_local - hb.head_local).normalized()
    tips = max(((p - hb.head_local).dot(way) for p in hand_points(char, s)), default=0.0) - palm_offset(char, s)[0]  # from the palm's middle
    beside, front = skin(char, base, conv(sp["out"])), skin(char, base, conv((0, 1, 0)))
    if (beside + conv(sp["fingers"]).normalized() * tips - front).dot(conv((0, 1, 0))) <= 0.02 / char.unit:
        return sp
    up = min(max(sp["start"][2], tips / char.arm_len), 0.26)
    return {**sp, "start": (*sp["start"][:2], up), "fingers": (0.08, 0.25, -1.0), "palm": (-1, 0, 0)}


def sunk(char, s, wrist, f, n, give=0.015):
    """How far the hand's own skin, laid flat there, is in the resting body along its palm: a big hand on a round body is more than one point. A tenth
    of it may be further in, where fingers wrap."""
    tree = surfaces(char).get("body")
    if tree is None:
        return 0.0
    hb = char.ctl.data.bones["hand." + s]
    f0, n0 = (hb.tail_local - hb.head_local).normalized(), Vector(char.palm[s]).normalized()
    f0 = (f0 - n0 * f0.dot(n0)).normalized()
    turn = Matrix((f, n, f.cross(n))).transposed() @ Matrix((f0, n0, f0.cross(n0)))
    far, deep = 0.5 * char.arm_len, []
    for p in hand_points(char, s):
        q = wrist + turn @ (p - hb.head_local)
        hit = tree.ray_cast(q - n * far, n, far)
        deep.append(far - hit[3] if hit[0] else 0.0)
    deep.sort()
    return max(0.0, deep[int(0.9 * (len(deep) - 1))] - give / char.unit) if deep else 0.0


def on(char, s, spot, **over):
    if spot in PLACES:
        return {**PLACES[spot], **over}
    sp = {**SPOTS[spot], **over}
    k = 1.0 if s == "L" else -1.0
    conv = lambda v: Vector((v[0] * k, -v[1], v[2]))
    J, A = char.J, char.arm_len
    side = sp.get("side", s)
    base = char.landmark(sp["at"], side) + conv(sp["start"]) * A
    if spot == "hip" and "fingers" not in over:
        sp = long_hand(char, s, sp, base, conv)
        base = char.landmark(sp["at"], side) + conv(sp["start"]) * A
    hit = skin(char, base, conv(sp["out"]))
    f, n = conv(sp["fingers"]).normalized(), conv(sp["palm"]).normalized()
    f = (f - n * f.dot(n)).normalized()
    along, thick = palm_offset(char, s)
    wrist = hit - n * thick - f * along
    wrist = wrist - n * sunk(char, s, wrist, f, n)
    place = (wrist - char.landmark("shoulder", s)) / A
    place = (place.x * k, -place.y, place.z)
    anchor = {"thigh": "thigh." + side, "spine0": char.spine[0], "chest": char.chest}.get(sp["anchor"], sp["anchor"])
    out = dict(at="shoulder", place=place, anchor=anchor, fingers=sp["fingers"], palm=sp["palm"])
    if "elbow" in sp:
        out["elbow"] = sp["elbow"]
    return out


def layer_action(char, name, seconds, tracks):
    """tracks: {bone: (F,3) degrees (pitch, turn, lean)} and {("move", bone): (F,3) metres}"""
    act, slot = new_action(char.ctl, name)
    fcs = curves(act, slot)
    for k, v in tracks.items():
        fr = np.arange(1, len(v) + 1, dtype=float)
        if isinstance(k, tuple):
            r = np.array(char.rest[k[1]].to_3x3().inverted())
            for i in range(3):
                write_curve(fcs, 'pose.bones["%s"].location' % k[1], i, fr, (v @ r.T)[:, i])
        else:
            rq = char.rest[k].to_quaternion()
            q = np.array([(rq.inverted() @ rot(*x) @ rq)[:] for x in v])
            for i in range(4):
                write_curve(fcs, 'pose.bones["%s"].rotation_quaternion' % k, i, fr, q[:, i])
    char.ctl.animation_data.action = None
    return act


def laugh(char, seconds, bursts, amp=None):
    """Laughter: short pushes of breath that shorten the body, dying away inside a burst; the head and shoulders ride late."""
    n = int(round(seconds * char.fps)) + 1
    t = np.arange(n) / char.fps
    e = np.zeros((4, n))
    amp = {"chest": 7.0, "shoulders": 9.0, "head": -5.0, "drop": 0.012, **(amp or {})}
    lag = [0.0, 0.02, 0.05, 0.035]  # chest, shoulders, head, hips
    for b in bursts:
        a, z = b["laugh"]
        for j in range(4):
            u = t - a - lag[j]
            x = np.clip(u / (z - a), 0, 1)
            phase = b.get("hz", 4.8) * (u - 0.09 * u * x)
            pulse = (0.5 - 0.5 * np.cos(2 * np.pi * phase)) ** 0.75
            env = np.clip(u / 0.08, 0, 1) * (1 - 0.55 * x) * np.clip((z - a - u) / 0.15, 0, 1) * (u > 0)
            e[j] += b.get("size", 1.0) * env * (pulse if b.get("kind") != "held" else pulse * (0.75 + 0.25 * np.sin(u * 5.1)))
    z = np.zeros(n)
    nsp = len(char.spine)
    tr = {b: np.stack([e[0] * amp["chest"] / nsp, z, z], 1) for b in char.spine}
    tr["head"] = np.stack([e[2] * amp["head"], z, z], 1)
    tr["neck"] = np.stack([e[2] * 3.0, z, z], 1)
    for s, k in SIDES:
        tr["shoulder." + s] = np.stack([z, z, -k * e[1] * amp["shoulders"]], 1)
    tr[("move", "hips")] = np.stack([z, z, -e[3] * amp["drop"] * char.leg_len], 1)
    return layer_action(char, "laugh", seconds, tr)


def breath(char, seconds, b):
    n = int(round(seconds * char.fps)) + 1
    t = np.arange(n) / char.fps
    a, z = b["breath"]
    w = np.clip((t - a) / 0.5, 0, 1) * np.clip((z - t) / 0.5, 0, 1)
    c = np.sin(2 * np.pi * (t - a) / b.get("every", 3.4)) * w * b.get("size", 1.0)
    o = np.zeros(n)
    tr = {x: np.stack([-c * 1.6 / len(char.spine), o, o], 1) for x in char.spine}
    tr["neck"] = np.stack([c * 1.2, 0.8 * np.sin(t * 1.3) * w, o], 1)
    for s, k in SIDES:
        tr["shoulder." + s] = np.stack([o, o, -k * c * 1.8], 1)
    return layer_action(char, "breath", seconds, tr)


def tremble(char, seconds, b):
    """A shake too fast to be a movement: fear, cold, rage held in. Two rates that do not repeat together, so it never looks like a machine."""
    n = int(round(seconds * char.fps)) + 1
    t = np.arange(n) / char.fps
    a, z = b["tremble"]
    w = np.clip((t - a) / 0.3, 0, 1) * np.clip((z - t) / 0.3, 0, 1) * b.get("size", 1.0)
    hz = b.get("hz", 7.0)
    c = (np.sin(2 * np.pi * hz * t) + 0.6 * np.sin(2 * np.pi * hz * 0.73 * t + 1.1)) * w / 1.6
    d = (np.sin(2 * np.pi * hz * 0.81 * t + 0.4) + 0.6 * np.sin(2 * np.pi * hz * 1.13 * t)) * w / 1.6
    o = np.zeros(n)
    tr = {x: np.stack([c * 1.2 / len(char.spine), d * 1.2 / len(char.spine), o], 1) for x in char.spine}
    tr["head"] = np.stack([d * 2.5, c * 3.5, o], 1)
    for s, k in SIDES:
        tr["shoulder." + s] = np.stack([o, d * 1.0, -k * c * 2.0], 1)
        # a hand that is held somewhere shakes there: turning the arm's bones would not move it
        u, v = (c, d) if k > 0 else (d, c)  # and the two do not shake as one
        tr["ik_hand." + s] = np.stack([u * 4.0, v * 4.0, o], 1)
        tr[("move", "ik_hand." + s)] = np.stack([0.5 * v, 0.3 * u, u], 1) * 0.07 * char.arm_len
        tr["hand." + s] = np.stack([c * 3.0, d * 3.0, o], 1)
    return layer_action(char, "tremble", seconds, tr)


# ---- two or more on one stage ----

def place(char, at, heading, scale):
    """Where a character stands on the shared stage: metres, the engine's axes laid down for Blender. Kept outside the controls, so its own movement
    does not care where on the stage it happens."""
    node = Matrix.Translation((at[0], -at[1], 0)) @ Matrix.Rotation(math.radians(heading - char.facing), 4, "Z") @ Matrix.Scale(scale, 4)
    char.stage = node @ char.to.inverted()


def on_stage(v):
    """The engine's (x, y up, z) as Blender's."""
    return Vector((v[0], -v[2], v[1]))


def gone(char, i):
    """Where the path has the character on frame `i`, in its own controls' space."""
    P = getattr(char, "goes", None)
    if P is None:
        return Matrix.Identity(4)
    x, y, yaw = P[max(0, min(i, len(P) - 1))]
    return Matrix.Translation((x, y, 0)) @ Matrix.Rotation(math.radians(yaw), 4, "Z")


def given(thing, t):
    """How far a thing that is caught has gone on with the hands by second `t`, on the stage: fast at first, slowing to a stop. As StageBox::gone."""
    g = (thing or {}).get("gives")
    if not g:
        return Vector((0, 0, 0))
    return on_stage(g["by"]) * (1 - (1 - min(max((t - g["from"]) / (g["to"] - g["from"]), 0.0), 1.0)) ** 5)


def meet(char, s, m, t, back=0.0, flat=False):
    """This hand's palm at the point the meeting has at second `t`: every hand in it is given the same point, and the palm's own thickness is taken off,
    so palms meet rather than wrists. `flat`: it lies on its palm (`lying`). A thing it lies on does not give way: then the hand alone is moved. `back` pulls the hand away from it (arm lengths)."""
    inv = char.stage.inverted()
    u = min(max((t - m["from"]) / (m["to"] - m["from"]), 0.0), 1.0)
    p = inv @ (on_stage(m["point"]) + on_stage(m.get("push", (0, 0, 0))) * u + given(char.things.get(m["hands"][1][0]), t))
    first = [char.name, s] == m["hands"][0]
    n = (inv.to_3x3() @ (on_stage(m["normal"]) * (1 if first else -1))).normalized()
    f = (inv.to_3x3() @ on_stage(m.get("fingers", (0, 1, 0)))).normalized()
    f = (f - n * f.dot(n)).normalized()
    along, thick = palm_offset(char, s)
    size = inv.to_scale()[0]
    w = p - n * (thick + back * char.arm_len + m.get("clear", 0.0) / (2 if m["hands"][1][1] else 1) * size) - f * along
    if flat:
        w, f, n = lying.flat_on(char, s, p, f, n, back * char.arm_len + m.get("clear", 0.0) * size)
    here = gone(char, int(round(t * char.fps))).inverted()  # on a path the hand is keyed on the body, and the point stays where it is while the body goes by
    w, f, n = here @ w, here.to_3x3() @ f, here.to_3x3() @ n
    k = 1.0 if s == "L" else -1.0
    out = lambda v: (v.x * k, -v.y, v.z)
    return dict(at="shoulder", place=out((w - char.landmark("shoulder", s)) / char.arm_len), fingers=out(f), palm=out(n), anchor="root")


# ---- looking at something ----

def seen(char, look, t):
    """What the character looks at, at second `t`, in its own controls' space; None for straight ahead."""
    if look == "ahead":
        return None
    if not isinstance(look, str):
        return Vector((look[0], -look[1], look[2]))
    who, _, part = look.partition(".")
    o = char.others[who]
    role = {"": "head", "hand.L": "hand.L", "hand.R": "hand.R"}[part]
    if hasattr(o, "S"):
        p = Vector(o.S[role][min(int(round(t * o.fps)), len(o.S[role]) - 1)][:3, 3])
    else:
        p = o.J[role].copy()
    if role == "head":
        p.z += 0.12 * o.arm_len  # the eyes, not the joint
    return char.stage.inverted() @ o.stage @ p


def aim(char, look, t):
    """(pitch, turn) of the head on top of the trunk that points the face there, inside what a neck does. The trunk is where the last pass had it."""
    p = seen(char, look, t)
    if p is None:
        return 0.0, 0.0
    if hasattr(char, "S"):
        f = min(int(round(t * char.fps)), len(char.S["head"]) - 1)
        eye = Vector(char.S["head"][f][:3, 3])
        trunk = Matrix(char.S[char.chest][f][:3, :3]).normalized() @ char.rest[char.chest].to_3x3().normalized().inverted()
    else:
        eye, trunk = char.J["head"].copy(), Matrix.Identity(3)
    eye.z += 0.12 * char.arm_len
    d = (trunk.inverted() @ (p - eye)).normalized()
    turn, pitch = math.degrees(math.atan2(d.x, -d.y)), -math.degrees(math.asin(max(-1.0, min(1.0, d.z))))
    return max(-50.0, min(50.0, pitch)), max(-75.0, min(75.0, turn))


def gaze(char, spans):
    """Head keys for the stretches that look at something, over what the poses wrote there: at the pose, and on through the hold, because what is
    looked at moves and so does the trunk."""
    char.looks = []
    for t, lead, end, look, head in spans:
        if look == "ahead":
            continue
        # The last second belongs to a pose's own drift, which writes a key there too.
        times = [t]  # always: a short stretch had its first key left to the pose, which knows nothing of what is looked at
        while times[-1] + 0.15 < end:
            times.append(times[-1] + 0.1)
        if end > t + 1e-3:
            times.append(end)
        for i, u in enumerate(times):
            at = max(0.0, u + char.HEAD_LAG - (lead if i == 0 else 0.0))
            pitch, turn = aim(char, look, at)
            for b, w in (("neck", 0.4), ("head", 0.6)):
                char.turn(b, at, (head[0] + pitch) * w, (head[1] + turn) * w, head[2] * w)
        char.looks.append((max(0.0, t + char.HEAD_LAG), max(end, t), look))


# ---- the face ----

def face(char, spec):
    """{shape: its weight on every frame}: a face moves on the poses' own seconds, and keeps what no pose changes."""
    n = int(round(spec["seconds"] * char.fps)) + 1
    t = np.arange(n) / char.fps
    out, was, before = {}, {}, 0.0
    for p in spec.get("poses", []):
        for shape, v in (p.get("face") or {}).items():
            w = out.setdefault(shape, np.zeros(n))
            took = min(p.get("face_takes", min(p.get("takes", 0.7), 0.25)), p["at"] - before) if p["at"] > 0 else 0.0
            u = np.clip((t - (p["at"] - took)) / took, 0, 1) if took > 0 else np.ones(n)
            w[:] = np.where(t >= p["at"] - took, was.get(shape, 0.0) + (v - was.get(shape, 0.0)) * u * u * (3 - 2 * u), w)
            was[shape] = v
        before = p["at"]
    return out


PARTS = {"arms": ("shoulder", "upperarm", "forearm", "hand", "ik_hand", "pole_elbow", "thumb", "index", "middle", "ring", "pinky"),
         "legs": ("thigh", "shin", "foot", "toe", "ik_foot", "pole_knee", "hips"), "head": ("neck", "head"), "torso": ("spine",)}


def of_part(bone, part):
    """Whether this control belongs to one of the parts; "arm.L" and "arm.R" are one of the "arms"."""
    if part[:4] == "arm.":
        return bone.startswith(PARTS["arms"]) and bone.endswith(part[3:])
    return bone.startswith(PARTS[part])


def only(char, action, parts):
    """A copy of a clip that keeps only some of the body, so a borrowed pair of arms can ride on an authored body."""
    a = action.copy()
    a.name = action.name + "." + "+".join(parts)
    fcs = curves(a, a.slots[0])
    for fc in [c for c in fcs if not any(of_part(c.data_path.split('"')[1], p) for p in parts)]:
        fcs.remove(fc)
    return a


def legs_from_clips(spec):
    return any("legs" in (c.get("parts") or ["legs"]) for c in spec.get("clips", []))


def held(spec, what, s, rest):
    """[(time, value)] of one hand or foot through the poses: it stays as it was until a pose says otherwise."""
    out = [(0.0, rest)]
    for p in spec.get("poses", []):
        v = p.get(what, {}).get(s)
        if v is not None:
            out = [x for x in out if x[0] < p["at"]] + [(p["at"], v)]
    return out


def feet(char, spec):
    """Keys for both feet from the poses: each foot stands where it was told to until a pose puts it somewhere else, and then it steps there and
    lands on the pose's own second. Returns where each foot is on the ground at every frame, for the weight."""
    n = int(round(spec["seconds"] * char.fps)) + 1
    ground, char.stands = {}, {}
    for s, k in SIDES:
        keys = held(spec, "feet", s, {})
        stands, since, up = [], 0, bool(keys[0][1].get("up"))
        xy = np.zeros((n, 2))
        char.foot(s, 0.0, **keys[0][1])
        xy[:] = keys[0][1].get("out", 0.0) * k, keys[0][1].get("forward", 0.0)
        for (t0, a), (t1, b) in zip(keys, keys[1:]):
            far = math.hypot(a.get("out", 0) - b.get("out", 0), a.get("forward", 0) - b.get("forward", 0))
            turned = abs(a.get("turn", 0) - b.get("turn", 0))
            if a == b:
                continue
            took = min(t1 - t0, 0.24 + 0.35 * far + turned / 400)
            off = t1 - took
            f0, f1 = int(math.floor(off * char.fps)), int(math.ceil(t1 * char.fps))
            char.foot(s, off, **a)
            if not a.get("up") and not b.get("up") and (far > 0.01 or turned > 3):
                mid = {x: (a.get(x, 0) + b.get(x, 0)) / 2 for x in ("out", "forward", "turn")}
                char.foot(s, off + took * 0.45, **mid, up=min(0.12, 0.04 + 0.2 * far), pitch=12 if b.get("forward", 0) > a.get("forward", 0) else 5)
            char.foot(s, t1, **b)
            if not up:
                stands.append((since, f0))
            since, up = f1, bool(b.get("up"))
            u = np.clip((np.arange(n) / char.fps - off) / took, 0, 1)[:, None]
            u = u * u * (3 - 2 * u)
            to = np.array([b.get("out", 0.0) * k, b.get("forward", 0.0)])
            xy = np.where(np.arange(n)[:, None] >= f0, xy[f0] * (1 - u) + to * u, xy)
        if not up:
            stands.append((since, n - 1))
        char.stands[s], ground[s] = stands, xy
    return ground


def eased(keys, what, n, fps):
    """One number of a foot on every frame, going over from pose to pose: what the pose says on its second, and not all at once there."""
    out = np.full(n, float(keys[0][1].get(what, 0.0)))
    t = np.arange(n) / fps
    for (t0, a), (t1, b) in zip(keys, keys[1:]):
        x, y = a.get(what, 0.0), b.get(what, 0.0)
        if x != y:
            u = np.clip((t - t1) / min(t1 - t0, 0.24) + 1, 0, 1)
            out = np.where(u > 0, x + (y - x) * u * u * (3 - 2 * u), out)
    return out


def leaps(spec, own, n, fps):
    """[(the frame both feet leave the ground, the frame they are back)]: the stretches where the poses have both feet up."""
    out, off, before = [], None, 0.0
    air = lambda t: all(next(v for x, v in reversed(own[s]) if x <= t + 1e-6).get("up", 0.0) > 0.05 for s, _ in SIDES)
    for p in spec.get("poses", []):
        up = air(p["at"])
        if up and off is None:
            off = max(before, p["at"] - min(p.get("takes", 0.7), 0.24))
        elif off is not None and not up:
            out.append((int(round(off * fps)), min(int(round(p["at"] * fps)), n - 1)))
            off = None
        before = p["at"]
    return out


def walked(char, spec, P, stand=0.17):
    """Feet for a body that goes somewhere with no clip to walk it: each foot stands until the body has left it behind or turned away from it, and
    then steps ahead to where it will be wanted. Turning on the spot, a step back and a shuffle come out of the same rule."""
    n, fps = len(P), char.fps
    act, slot = char.action, char.slot
    fcs = curves(act, slot)
    own = {s: held(spec, "feet", s, {}) for s, _ in SIDES}

    def told(s, i):
        return next(v for t, v in reversed(own[s]) if t <= i / fps + 1e-6)

    def ideal(s, i):
        i = min(max(i, 0), n - 1)
        k = 1.0 if s == "L" else -1.0
        o, (x, y, a) = told(s, i), P[i]
        r = char.J["foot." + s]
        q = Vector((r.x + o.get("out", 0.0) * k, r.y - o.get("forward", 0.0)))
        c, z = math.cos(math.radians(a)), math.sin(math.radians(a))
        return np.array([x + c * q.x - z * q.y, y + z * q.x + c * q.y, a + o.get("turn", 0.0)])
    v = np.concatenate([[0], np.linalg.norm(np.diff(P[:, :2], axis=0), axis=1)]) * fps
    lifted = {s: {k: eased(own[s], k, n, fps) for k in ("up", "pitch")} for s, _ in SIDES}
    flights = leaps(spec, own, n, fps)
    track = {s: np.zeros((n, 5)) for s, _ in SIDES}  # x, y, turn, up, pitch
    at = {s: ideal(s, 0) for s, _ in SIDES}
    swing, last = None, "R"
    stands = {s: [] for s, _ in SIDES}
    since = {"L": 0, "R": 0}
    fly = None
    for i in range(n):
        if fly is None and flights and i >= flights[0][0]:
            a, b = flights.pop(0)
            if swing:  # it was in the middle of a step: that foot leaves from where it had got to
                at[swing[0]] = track[swing[0]][i - 1, :3].copy()
            fly = a, b, {s: at[s].copy() for s, _ in SIDES}, {s: ideal(s, b) for s, _ in SIDES}
            for s, _ in SIDES:
                if not (swing and swing[0] == s):
                    stands[s].append((since[s], i))
            swing = None
        if fly:  # nothing holds a body in the air: both feet go with it, and come down together
            a, b, p, q = fly
            u = min(1.0, (i - a) / max(1, b - a))
            for s, _ in SIDES:
                track[s][i, :3] = p[s] + (q[s] - p[s]) * u
            if i >= b:
                at, fly = {s: q[s] for s, _ in SIDES}, None
                since = {s: i for s, _ in SIDES}
            continue
        if swing is None:
            ahead = min(i + 4, n - 1)
            miss = {}
            for s, _ in SIDES:
                e = ideal(s, ahead) - at[s]
                rest = v[i:i + 8].max() < 0.05
                miss[s] = max(np.hypot(e[0], e[1]) / (0.03 if rest else stand), abs(e[2]) / (8.0 if rest else 22.0))
            s = max(miss, key=lambda x: (miss[x] - (0.4 if x == last and v[i] > 0.05 else 0)))
            if miss[s] > 1 and i < n - 3:
                took = int(round(max(0.2, 0.36 - 0.08 * v[i]) * fps))
                swing = (s, i, min(i + took, n - 1), at[s].copy(), ideal(s, i + int(took * 1.5)))
                stands[s].append((since[s], i))
        for s, _ in SIDES:
            track[s][i, :3] = at[s]
        if swing:
            s, a, b, p, q = swing
            u = (i - a) / max(1, b - a)
            e = u * u * (3 - 2 * u)
            far = np.hypot(*(q - p)[:2])
            track[s][i, :3] = p * (1 - e) + q * e
            track[s][i, 3] = min(0.12, 0.04 + 0.2 * far) * math.sin(math.pi * u)
            track[s][i, 4] = 14 * math.sin(math.pi * u) * (1 - u)
            if i >= b:
                at[s], last, swing, since[s] = q, s, None, i
    fr = np.arange(1, n + 1, dtype=float)
    ground = {}
    for s, k in SIDES:
        if swing is None or swing[0] != s:
            stands[s].append((since[s], n - 1))
        b, T = "ik_foot." + s, track[s]
        rest, r = char.rest[b], char.J["foot." + s]
        loc, turn = [], []
        for i in range(n):
            c, z = math.cos(math.radians(-P[i, 2])), math.sin(math.radians(-P[i, 2]))
            x, y = T[i, 0] - P[i, 0], T[i, 1] - P[i, 1]
            loc.append(rest.to_3x3().inverted() @ Vector((c * x - z * y - r.x, z * x + c * y - r.y, T[i, 3] + lifted[s]["up"][i])))
            rq = rest.to_quaternion()
            q = rq.inverted() @ rot(T[i, 4] + lifted[s]["pitch"][i], T[i, 2] - P[i, 2], 0) @ rq
            if turn:
                q.make_compatible(turn[-1])
            turn.append(q)
        for j in range(3):
            write_curve(fcs, 'pose.bones["%s"].location' % b, j, fr, np.array([x[j] for x in loc]))
        for j in range(4):
            write_curve(fcs, 'pose.bones["%s"].rotation_quaternion' % b, j, fr, np.array([x[j] for x in turn]))
        char.ik("leg", s, 0.0, 1.0)
        # in the body's own place, for the weight
        there = [rest.to_3x3() @ v for v in loc]
        ground[s] = np.array([[v.x, -v.y] for v in there])
    char.stands = stands
    return ground


def poses(char, spec, name, P=None):
    a = char.begin(name)
    st = spec.get("style", {})
    size = st.get("size", 1.0)
    for k, attr in (("spine_lag", "SPINE_LAG"), ("head_lag", "HEAD_LAG"), ("hand_lag", "HAND_LAG")):
        if k in st:
            setattr(char, attr, st[k])
    mul = lambda v: [x * size for x in v]
    char.stands = None
    if legs_from_clips(spec):  # a clip may own the legs for part of the time, so where a foot stands is found from the movement
        ground = {s: np.zeros((len(P) if P is not None else int(round(spec["seconds"] * char.fps)) + 1, 2)) for s, _ in SIDES}
        for s, _ in SIDES:
            keys = held(spec, "feet", s, {})
            for i, (t, v) in enumerate(keys):
                if i:
                    char.foot(s, max(keys[i - 1][0], t - 0.3), **keys[i - 1][1])
                char.foot(s, t, **v)
    elif P is not None:
        ground = walked(char, spec, P)
    else:
        ground = feet(char, spec)
    keep = {"hips": [0, 0, 0], "hips_turn": [0, 0, 0], "spine": [0, 0, 0], "head": [0, 0, 0], "shoulders": [0, 0], "weight": 0.0, "look": "ahead"}
    spans = []
    standing = char.J["foot.L"].x - char.J["foot.R"].x

    def hand(s, h, t):
        flat, h = char.way > 1 and lying.rests(char, h, shut[s]), dict(h)
        h.pop("flat", None)
        if "meet" in h:
            return {**meet(char, s, char.meets[h.pop("meet")], t, h.pop("back", 0.0), flat), **h}
        if "on" in h and flat:
            return lying.on_leg(char, s, h, sits[s], SPOTS, surfaces(char)["body"])
        h.pop("along", None)
        if "on" in h:
            return on(char, s, h.pop("on"), **h)
        if "anchor" in h:
            h["anchor"] = {"chest": char.chest, "knee": "shin." + s, "thigh": "thigh." + s}.get(h["anchor"], h["anchor"])
        return h
    # a pose is arrived at on its second, by a move that takes `takes` seconds; until the move begins the last pose is held, not frozen: the body
    # is already a little on its way. A hand stays where it is until it is told to move.
    was, before = {}, None

    def leaves(t, p, since):
        return max(since, t - p.get("takes", 0.7))

    def hold(what, s, value, write_):
        old = was.get((what, s))
        if old and leaves(t, p, old[0]) > old[0] + 0.05:
            write_(leaves(t, p, old[0]), old[1])
        was[(what, s)] = (t, value)
        write_(t, value)
    char.asked, char.told, old_body = [], {}, None
    shut, sits, lies = {s: 0.0 for s, _ in SIDES}, {}, {s: [] for s, _ in SIDES}  # how closed each hand is, whether its leg is a seated one, and from when to when it lies on something
    slides = {s: [] for s, _ in SIDES}  # from when to when it goes from one place to another of the leg it lies on, and which leg
    char.moves, holds = [], {}  # what each hand is told to do, for the body's part in it; and what it does now
    for p in spec.get("poses", []):
        t = p["at"]
        says = {k for k in keep if k in p and (p[k] != keep[k] or k == "look")}  # the numbers of the pose before, written again, say nothing
        for k in keep:
            if k in p:
                keep[k] = p[k]
        # the hips are carried over the feet, and over one of them as far as the weight is on it
        i, w = min(int(round(t * char.fps)), len(ground["L"]) - 1), keep["weight"]
        l, r = ground["L"][i], ground["R"][i]
        over = (l + r) / 2 + w * 0.42 * (l - r + np.array([standing, 0.0]))
        h, turn, spine = keep["hips"], keep["hips_turn"], keep["spine"]
        both = keep["shoulders"]
        both = both if isinstance(both, dict) else {"L": both, "R": both}
        new = dict(hips=[h[0] + over[0], h[1] + over[1], h[2]], hips_turn=[a + b for a, b in zip(mul(turn), (0, 0, -4.0 * w))],
                   spine=[a + b for a, b in zip(mul(spine), (0, 0, 5.0 * w))], head=mul(keep["head"]),
                   shoulders={s: list(both.get(s, [0, 0])) for s, _ in SIDES})
        if old_body and leaves(t, p, before) > before + 0.25:
            part = lambda a, b: {s: part(a[s], b[s]) for s in a} if isinstance(a, dict) else [x + 0.1 * (y - x) for x, y in zip(a, b)]
            char.pose(leaves(t, p, before), **{k: part(old_body[k], new[k]) for k in new})
        char.pose(t, lead=p.get("lead", 0.0), **new)
        old_body = new
        for s, k in SIDES:
            foot = ground[s][i]
            sits[s] = lying.seated(char, s, new["hips"], new["hips_turn"], (foot[0], foot[1]))
            c = p.get("curl")
            c = c.get(s) if isinstance(c, dict) else c
            shut[s] = c if c is not None else shut[s]
        char.moves.append(({**p, "_says": says}, []))
        for s, _ in SIDES:
            if s in p.get("hands", {}):
                if ("hand", s) in was:
                    d, o = 0.0 if "meet" in p["hands"][s] else char.HAND_LAG, "R" if s == "L" else "L"
                    d0 = was[("hand", s)][1][1]
                    h, meets = p["hands"][s], getattr(char, "meets", {})
                    m = meets.get(h.get("meet"))
                    thing = m if m and not m["hands"][1][1] else None  # not another's hand, nor one of its own
                    char.moves[-1][1].append({
                        "side": s, "from": leaves(t, p, was[("hand", s)][0]) + d0, "to": t + d, "bore": takepart.bears(holds.get(s), meets),
                        "passes": thing is not None and bool(h.get("back")), "lands": thing is not None and not h.get("back"),
                        "stays": 0.0 if o in p["hands"] and p["hands"][o] != holds.get(o) else takepart.bears(holds.get(o), meets), "looks": keep["look"] != "ahead",
                        "home": "meet" not in h and (h.get("on") in SPOTS or h.get("on") == "side" or h.get("anchor") in ("knee", "thigh")), "stage": thing is not None,
                        "thing": gone(char, int(round(t * char.fps))).inverted() @ char.stage.inverted() @ (on_stage(m["point"]) + given(char.things.get(m["hands"][1][0]), t))
                        if thing and not h.get("back") and holds.get(s) != h else None})
                stays = holds.get(s) == p["hands"][s]
                if lies[s] and lies[s][-1][1] is None and not stays and lying.same_leg(char, s, holds[s], p["hands"][s], shut[s]):  # it slides along the leg, and lies all the while
                    slides[s].append((leaves(t, p, was[("hand", s)][0]) + was[("hand", s)][1][1], t + char.HAND_LAG, "thigh." + holds[s].get("side", s)))
                    stays = True
                if lies[s] and lies[s][-1][1] is None and not stays:
                    lies[s][-1][1] = leaves(t, p, was[("hand", s)][0]) + was[("hand", s)][1][1]
                h = hand(s, p["hands"][s], t)
                late = 0.0 if "meet" in p["hands"][s] else char.HAND_LAG  # two hands that meet are both there on the second
                # one that lies on a thing is still there when it sets off, though the body may have gone on since
                hold("hand", s, (h, late, p["hands"][s]), lambda t_, x: char.hand(s, t_ + x[1], **(hand(s, x[2], t_) if "meet" in x[2] else x[0])))
                m = char.meets[p["hands"][s]["meet"]] if "meet" in p["hands"][s] else None
                if m and abs(t - m["from"]) < 1e-3:  # while two hands touch they go along one line: left to ease, each would do it in its own way
                    for f in range(int(math.floor(t * char.fps + 1e-3)) + 1, int(math.ceil(m["to"] * char.fps - 1e-3))):
                        char.hand(s, f / char.fps, **hand(s, p["hands"][s], f / char.fps))
                char.asked.append((t + late, s, p["hands"][s].get("on") in SPOTS or p["hands"][s].get("at") == "head"))
                holds[s] = p["hands"][s]
                if char.way > 1 and not (stays and lies[s] and lies[s][-1][1] is None) and not holds[s].get("back") and lying.rests(char, holds[s], shut[s]):
                    lies[s].append([t + late, None])
            c = p.get("curl")
            c = c.get(s) if isinstance(c, dict) else c
            if c is not None:
                hold("curl", s, c, lambda t_, c_: char.curl(s, t_ + char.HAND_LAG + 0.04, c_))
        if spans:
            spans[-1][2] = leaves(t, p, before)
        spans.append([t, p.get("lead", 0.0), spec["seconds"], keep["look"], mul(keep["head"])])
        before = t
    char.lies = {s: [(a, spec["seconds"] + 1 if b is None else b) for a, b in v] for s, v in lies.items()}
    char.slides = slides
    char.flows = ways.one_reach(char.moves) if char.way > 1 else {}
    gaze(char, spans)
    char.ease(("neck", "head"), spec["seconds"])
    return a


def path(char, spec):
    """Where the character goes: keys on the root, and its place on every frame (left, back, turn)."""
    act, slot = new_action(char.ctl, "path")
    char.action, char.slot = act, slot
    for k in spec["path"]:
        char.move("root", k["at"], k.get("left", 0.0), -k.get("forward", 0.0), 0.0)
        char.turn("root", k["at"], turn=k.get("turn", 0.0))
    n = int(round(spec["seconds"] * char.fps)) + 1
    P = np.zeros((n, 3))
    for i in range(n):
        bpy.context.scene.frame_set(1 + i)
        m = char.ctl.pose.bones["root"].matrix @ char.rest["root"].inverted()
        P[i] = m[0][3], m[1][3], math.degrees(math.atan2(m[1][0], m[0][0]))
    P[:, 2] = np.degrees(np.unwrap(np.radians(P[:, 2])))
    char.ctl.animation_data.action = None
    return act, P


# what a clip read from a film needs unless its entry says otherwise
FILMED = {"smooth": {"legs": 4, "torso": 5, "head": 5, "arms": 5.5}, "ground": True, "wrists": 65, "clear": True}


def build(char, spec, name, clips=None):
    """Everything stacked, not merged: each source stays its own action on its own track. Returns the action on the character's own bones."""
    ad = char.ctl.animation_data or char.ctl.animation_data_create()
    for tr in list(ad.nla_tracks):
        ad.nla_tracks.remove(tr)
    walk = P = gone = None
    if spec.get("path"):
        walk, P = path(char, spec)
        gone = np.concatenate([[0], np.cumsum(np.linalg.norm(np.diff(P[:, :2], axis=0), axis=1))])
    char.goes = P
    posed = poses(char, spec, name + ".poses", P)
    char.leads = {}
    part = takepart.tracks(char, spec, char.moves, P is not None or legs_from_clips(spec)) if char.way > 1 else None
    if part:
        takepart.fingers(char, char.moves)
    char.layer(posed, 0, "REPLACE")
    if walk:
        char.layer(walk, 0, "REPLACE")
    sec = spec["seconds"]
    under = [(x, 1.0, char.f(sec), 1.0) for x in (posed, walk) if x]
    went = 0, np.zeros((1, 2))  # from which frame on, and where, the last clip with legs has the hips
    for i, c in enumerate(spec.get("clips", [])):
        a, label = clips[c["clip"]], "%s.%d" % (c["clip"], i)
        until = min(c.get("until", sec), sec)
        if c.get("filmed"):
            c = {**FILMED, **c}
        if c.get("smooth"):
            a = edits.smooth(char, a, label + ".smooth", c["smooth"], accents=bool(c.get("filmed")))
        if c.get("ground"):
            a = edits.ground(char, a, label + ".ground")
        if c.get("exaggerate"):
            a = edits.exaggerate(char, a, label + ".bigger", c["exaggerate"])
        if c.get("wrists"):
            a = edits.wrists(char, a, label + ".wrists", c["wrists"])
        paced = c.get("pace") == "path" and gone is not None
        if paced:  # the ground covered decides the frame shown, so feet hold through starts and stops
            v = edits.ground_speed(char, a)
            i0, i1 = int(c["at"] * char.fps), int(until * char.fps)
            if v > 0.05:
                a = edits.retime(char, a, label + ".paced", (c.get("from", 0) + (gone[i0:i1 + 1] - gone[i0]) / v) * char.fps)
        else:
            t = np.arange(int((until - c["at"]) * char.fps) + 1) / char.fps
            speed = c.get("speed", 1.0)
            source = (c.get("from", 0) + t * speed) * char.fps
            if c.get("loop"):
                a = edits.loop(char, a, label + ".loop", c.get("from", 0) * char.fps, len(t) - 1, speed, c["loop"] * char.fps)
                source = t * char.fps
            if c.get("time"):  # [[seconds in the performance, seconds in the clip], ...]
                source = np.interp(t + c["at"], *zip(*c["time"])) * char.fps
            if c.get("hold"):
                source = np.minimum(source, a.frame_range[1] - 1.001)
            if gone is None and "legs" in (c.get("parts") or ["legs"]) and edits.GROUND[0] in edits.table(a):
                k = min(int(c["at"] * char.fps) - went[0], len(went[1]) - 1)
                a, places = edits.onward(char, a, label + ".on", source, went[1][max(k, 0)])
                went = int(c["at"] * char.fps), places
                speed = 1.0
            elif c.get("loop"):
                speed = 1.0
            elif c.get("time") or c.get("from"):
                a = edits.retime(char, a, label + ".cut", source)
                speed = 1.0
        if c.get("air"):
            a = edits.air(char, a, label + ".air", [((x - c["at"]) * char.fps * speed, (y - c["at"]) * char.fps * speed, h) for x, y, h in c["air"]])
        a = only(char, a, c["parts"]) if c.get("parts") else a
        whole = set(PARTS)  # one that a later clip takes over stays until that one is there: fading, it would let the poses through
        over = any(d["at"] + 0.3 <= until + 1e-6 and d.get("until", sec) >= until and "influence" not in d and set(d.get("parts") or whole) >= set(c.get("parts") or whole)
                   for d in spec["clips"][i + 1:])
        ease = [[c["at"], 1.0 if c["at"] <= 0 else 0.0], [min(c["at"] + 0.3, until), 1.0], [max(until - 0.3, c["at"]), 1.0], [until, 1.0 if until >= sec or over else 0.0]]
        speed, ease = 1.0 if paced else speed, c.get("influence") or ease
        a = edits.shortest(char, a, label + ".short", c["at"], speed, ease, under)
        under.append((a, char.f(c["at"]), char.f(until), speed))
        char.layer(a, c["at"], "REPLACE", speed, influence=ease, end=until, hold=c.get("hold", False))
    if part:
        char.layer(layer_action(char, "whole", sec, part), 0, "COMBINE")
    laughs = [l for l in spec.get("layers", []) if "laugh" in l]
    if laughs:
        char.layer(laugh(char, sec, laughs, spec.get("style", {}).get("laugh")), 0, "COMBINE")
    for l in spec.get("layers", []):
        if "breath" in l:
            char.layer(breath(char, sec, l), 0, "COMBINE")
        if "tremble" in l:
            char.layer(tremble(char, sec, l), 0, "COMBINE")
    char.solo()
    char.clear = [(c["at"], c.get("until", sec)) for c in spec.get("clips", []) if c.get("clear", c.get("filmed"))]
    char.filmed = [(c["at"], c.get("until", sec)) for c in spec.get("clips", []) if c.get("filmed")]
    if spec.get("clear"):
        char.clear = [(0.0, sec)]
    char.lent = {s: [] for s, _ in SIDES}
    for c in spec.get("clips", []):
        while_ = c.get("influence") or [[c["at"], 1.0], [min(c.get("until", sec), sec), 1.0]]
        for s in char.lent:
            if {"arms", "arm." + s} & set(c.get("parts") or ["arms"]):
                char.lent[s] += [(a, b) for (a, v), (b, w) in zip(while_, while_[1:]) if v > 0 or w > 0]
    char.lead_root = not spec.get("path") and legs_from_clips(spec)
    return char.bake(name, sec, spring=[(x["bones"], x.get("hz", 3.0), x.get("damping", 0.2)) for x in spec.get("loose", [])])
