"""A performance written as data (JSON), turned into keys on the control skeleton. Proof code.

{"seconds": 9.5,
 "style": {"size": 1.0, "head_lag": 0.08, ...},
 "clips": [{"clip": "<control action>", "at": 0, "until": 2.4, "speed": 1, "influence": [[t, v], ...]}],
 "poses": [{"at": 1.2, "say": "why this pose exists", "hips": [side, fwd, up], "hips_turn": [pitch, turn, lean], "spine": [...],
            "head": [...], "shoulders": [up, fwd], "hands": {"L": {"on": "knee"}, "R": {"at": "shoulder", "place": [..]}}, "curl": 0.3,
            "feet": {"L": {"forward": 0.1}}}],
 "layers": [{"laugh": [from, to], "size": 0.4, "hz": 4.8}, {"breath": [from, to], "size": 0.3, "every": 3.0}]}

A hand goes ON a part of the body: the place is found on this body's own skin, so the same words fit a suit, a thin alien and fur.
"""
import json, math
import bpy
import numpy as np
from mathutils import Matrix, Vector
from mathutils.bvhtree import BVHTree
import edit
from perform import SIDES, curves, new_action, rot, write_curve, quats

# (out, forward, up): a start inside the body in arm lengths from a landmark, the way out to the skin, then fingers and palm there
SPOTS = {
    "knee": dict(at="knee", start=(0.0, 0.0, 0.13), out=(0.05, 1, 0.1), fingers=(0.25, 0.15, -1), palm=(0, -1, -0.1), anchor="thigh", elbow=(0.9, -0.55, 0.0)),
    "thigh": dict(at="knee", start=(0.02, 0.0, 0.6), out=(0.2, 1, 0), fingers=(-0.2, 0.1, -1), palm=(0, -1, 0), anchor="thigh", elbow=(0.9, -0.55, 0.0)),
    "belly": dict(at="belly", start=(0.12, 0.0, 0.05), out=(0.15, 1, 0), fingers=(-1, 0.15, -0.1), palm=(0, -1, 0), anchor="spine0", elbow=(1.0, -0.45, -0.4)),
    "chest": dict(at="chest", start=(0.12, 0.0, -0.4), out=(0.1, 1, 0), fingers=(-1, 0.1, 0.35), palm=(0, -1, 0), anchor="chest"),
    "mouth": dict(at="head", start=(0.0, 0.0, 0.12), out=(0.05, 1, -0.05), fingers=(-0.75, 0.1, 0.65), palm=(0, -1, 0), anchor="head"),
    "brow": dict(at="head", start=(0.08, 0.0, 0.34), out=(0.25, 1, 0), fingers=(-0.9, 0.2, 0.4), palm=(0, -1, 0), anchor="head"),
    "head_side": dict(at="head", start=(0.0, 0.0, 0.3), out=(1, 0.2, 0), fingers=(-0.1, -0.2, 1), palm=(-1, 0, 0), anchor="head"),
    "hip": dict(at="hip", start=(0.0, 0.0, 0.2), out=(1, 0.15, 0), fingers=(-0.2, 1, -0.5), palm=(-1, 0, 0), anchor="hips", elbow=(0.8, -0.8, 0.0)),
}


def surfaces(char):
    """The resting skin as two trees: the body without its arms (so a hand on a hip does not land on the arm hanging there), and
    each hand."""
    if hasattr(char, "trees"):
        return char.trees
    body = bpy.data.objects[char.cfg["skin"]] if char.cfg.get("skin") else None
    role = {}
    c = char.cfg
    for r, b in c["joints"].items():
        role[b] = r
    for s, _ in SIDES:
        for f, chain in c.get("fingers", {}).items():
            for p in chain:
                role[p.replace("{s}", s.lower())] = "hand." + s
    role.update(c.get("follow", {}))
    keep = {"body": [], "hand.L": [], "hand.R": []}
    V = []
    for o in ([body] if body else char.meshes):
        names = [g.name for g in o.vertex_groups]
        dom = []
        for v in o.data.vertices:
            g = max(v.groups, key=lambda g: g.weight, default=None)
            r = role.get(names[g.group], "") if g else ""
            dom.append(r if r.startswith(("hand", "forearm", "upperarm")) else "body")
        base = len(V)
        V += [o.matrix_world @ v.co for v in o.data.vertices]
        for p in o.data.polygons:
            d = dom[p.vertices[0]]
            if d in keep:
                keep[d].append([base + i for i in p.vertices])
    char.trees = {k: BVHTree.FromPolygons(V, f) for k, f in keep.items() if f}
    return char.trees


def skin(char, origin, direction, part="body"):
    """The outermost skin along a ray from inside the resting body, within most of an arm length."""
    d = Vector(direction).normalized()
    p, far = Vector(origin), char.arm_len * 0.7
    hit = surfaces(char)[part].ray_cast(p + d * far, -d, far)
    return hit[0] if hit[0] else p


def palm_offset(char, s):
    """(the wrist-to-palm length along the fingers, the palm's thickness) of this hand."""
    hb = char.ctl.data.bones["hand." + s]
    mid = hb.head_local.lerp(hb.tail_local, 0.7)
    pn = Vector(char.cfg["palm"][s]).normalized()
    return hb.length * 0.7, min((skin(char, mid, pn, "hand." + s) - mid).length, 0.2 * char.arm_len)


def meet(char, s, m, back=0.0):
    """A hand at a shared point in the world: both characters are given the same point, and the palm's own thickness is taken off,
    so palms meet rather than wrists. `back` pulls the hand away along the contact (arm lengths)."""
    inv = char.placement.inverted()
    p = inv @ Vector(m["point"])
    n = (inv.to_3x3() @ Vector(m["normal"][char.name])).normalized()  # the way this palm looks
    f = (inv.to_3x3() @ Vector(m.get("fingers", (0, 0, 1)))).normalized()
    f = (f - n * f.dot(n)).normalized()
    along, thick = palm_offset(char, s)
    w = p - n * (thick + back * char.arm_len + m.get("clear", 0.0) / 2) - f * along
    k = 1.0 if s == "L" else -1.0
    out = lambda v: (v.x * k, -v.y, v.z)
    return dict(at="shoulder", place=out((w - char.landmark("shoulder", s)) / char.arm_len), fingers=out(f), palm=out(n), anchor="root")


def on(char, s, spot, **over):
    sp = {**SPOTS[spot], **over}
    k = 1.0 if s == "L" else -1.0
    conv = lambda v: Vector((v[0] * k, -v[1], v[2]))
    J, A = char.J, char.arm_len
    side = sp.get("side", s)
    base = char.landmark(sp["at"], side) + conv(sp["start"]) * A
    hit = skin(char, base, conv(sp["out"]))
    f, n = conv(sp["fingers"]).normalized(), conv(sp["palm"]).normalized()
    f = (f - n * f.dot(n)).normalized()
    along, thick = palm_offset(char, s)
    wrist = hit - n * thick - f * along
    place = (wrist - char.landmark("shoulder", s)) / A
    place = (place.x * k, -place.y, place.z)
    anchor = {"thigh": "thigh." + side, "spine0": char.spine[0], "chest": char.chest}.get(sp["anchor"], sp["anchor"])
    out = dict(at="shoulder", place=place, anchor=anchor, fingers=sp["fingers"], palm=sp["palm"])
    if "elbow" in sp:
        out["elbow"] = sp["elbow"]
    return out


def poses(char, spec, name):
    a = char.begin(name)
    st = spec.get("style", {})
    size = st.get("size", 1.0)
    for k, attr in (("spine_lag", "SPINE_LAG"), ("head_lag", "HEAD_LAG"), ("hand_lag", "HAND_LAG")):
        if k in st:
            setattr(char, attr, st[k])
    mul = lambda v: [x * size for x in v]
    keep = {"hips": [0, 0, 0], "hips_turn": [0, 0, 0], "spine": [0, 0, 0], "head": [0, 0, 0], "shoulders": [0, 0]}
    def hand(s, h):
        h = dict(h)
        if "on" in h:
            return on(char, s, h.pop("on"), **h)
        if "meet" in h:
            return {**meet(char, s, spec["meets"][h.pop("meet")], h.pop("back", 0.0)), **h}
        return h
    # a part stays where it is until it is told to move: a new place gets a key for the old one at the pose before
    held, before = {}, None

    def hold(what, s, value, write_):
        old = held.get((what, s))
        if old and old[0] != before and before is not None:
            write_(before, old[1])
        held[(what, s)] = (t, value)
        write_(t, value)
    for p in spec["poses"]:
        t = p["at"]
        for k in keep:
            if k in p:
                keep[k] = p[k]
        char.pose(t, lead=p.get("lead", 0.0), hips=keep["hips"], shoulders=tuple(keep["shoulders"]),
                  hips_turn=mul(keep["hips_turn"]), spine=mul(keep["spine"]), head=mul(keep["head"]))
        for s, _ in SIDES:
            if s in p.get("hands", {}):
                hold("hand", s, hand(s, p["hands"][s]), lambda t_, h: char.hand(s, t_ + char.HAND_LAG, **h))
            c = p.get("curl")
            c = c.get(s) if isinstance(c, dict) else c
            if c is not None:
                hold("curl", s, c, lambda t_, c_: char.curl(s, t_ + char.HAND_LAG + 0.04, c_))
            f = p.get("feet", {}).get(s)
            if f is not None or before is None:
                hold("foot", s, f or {}, lambda t_, f_: char.foot(s, t_, **f_))
        before = t
    touch = {s: [p["at"] for p in spec["poses"] if "meet" in p.get("hands", {}).get(s, {}) and not p["hands"][s].get("back")] for s, _ in SIDES}
    for fc in curves(char.action, char.slot):  # while two hands touch they share one straight path; between other poses each eases its own way
        s = fc.data_path.split('"')[1][-1]
        if "ik_hand" in fc.data_path:
            for k in fc.keyframe_points:
                if any(abs(k.co[0] - char.f(t + char.HAND_LAG)) < 0.5 for t in touch.get(s, [])[:-1]):
                    k.interpolation = "LINEAR"
    return a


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


PARTS = {"arms": ("shoulder", "upperarm", "forearm", "hand", "ik_hand", "pole_elbow", "thumb", "index", "middle", "ring", "pinky"),
         "legs": ("thigh", "shin", "foot", "toe", "ik_foot", "pole_knee", "hips"), "head": ("neck", "head"), "torso": ("spine",)}


def only(char, action, parts):
    """A copy of a clip that keeps only some of the body, so a borrowed pair of arms can ride on an authored body."""
    a = action.copy()
    a.name = action.name + "." + "+".join(parts)
    want = tuple(x for p in parts for x in PARTS[p])
    fcs = curves(a, a.slots[0])
    for fc in [c for c in fcs if not c.data_path.split('"')[1].startswith(want)]:
        fcs.remove(fc)
    return a


def path(char, spec):
    """Where the character goes: keys on the root. Returns the distance covered by each frame, which is what paces a walk or run."""
    act, slot = new_action(char.ctl, "path")
    char.action, char.slot = act, slot
    for k in spec["path"]:
        char.move("root", k["at"], k["to"][0], k["to"][1], 0.0)
        char.turn("root", k["at"], turn=k.get("yaw", 0.0))
    n = int(round(spec["seconds"] * char.fps)) + 1
    fcs = curves(act, slot)
    P = np.array([[fcs.find('pose.bones["root"].location', index=i).evaluate(f) for i in range(3)] for f in range(1, n + 1)])
    char.ctl.animation_data.action = None
    return act, np.concatenate([[0], np.cumsum(np.linalg.norm(np.diff(P, axis=0), axis=1))])


def build(char, spec, name, clips=None):
    """Everything stacked, not merged: each source stays its own action on its own track. Returns the baked action."""
    for tr in list((char.ctl.animation_data or char.ctl.animation_data_create()).nla_tracks):
        char.ctl.animation_data.nla_tracks.remove(tr)
    if spec.get("poses"):
        a = poses(char, spec, name + ".poses")
        char.layer(a, 0, "REPLACE")
    gone = None
    if spec.get("path"):
        walk, gone = path(char, spec)
        char.layer(walk, 0, "REPLACE")
    for c in spec.get("clips", []):
        a = (clips or {})[c["clip"]]
        if c.get("exaggerate"):
            a = edit.exaggerate(char, a, c["clip"] + ".bigger", c["exaggerate"])
        if c.get("pace") == "path":  # the ground covered decides the frame shown, so feet hold through starts and stops
            v = edit.ground_speed(char, a)
            i0, i1 = int(c["at"] * char.fps), int(c["until"] * char.fps)
            a = edit.retime(char, a, c["clip"] + ".paced", c.get("from", 0) + (gone[i0:i1 + 1] - gone[i0]) / v * char.fps)
            a["ground_speed"] = v
        elif c.get("time"):  # [[seconds in the performance, seconds in the clip], ...]
            t = np.arange(int((c["until"] - c["at"]) * char.fps) + 1) / char.fps
            tt, ss = zip(*c["time"])
            a = edit.retime(char, a, c["clip"] + ".retimed", np.interp(t + c["at"], tt, ss) * char.fps)
        a = only(char, a, c["parts"]) if c.get("parts") else a
        char.layer(a, c["at"], "REPLACE", c.get("speed", 1.0), influence=c.get("influence"), end=c.get("until"), hold=c.get("hold", False))
    sec = spec["seconds"]
    bursts = [l for l in spec.get("layers", []) if "laugh" in l]
    if bursts:
        char.layer(laugh(char, sec, bursts, spec.get("style", {}).get("laugh")), 0, "COMBINE")
    for l in spec.get("layers", []):
        if "breath" in l:
            char.layer(breath(char, sec, l), 0, "COMBINE")
    char.solo()
    return char.bake(name, sec, spring=[tuple(x) for x in spec.get("spring", [])])


def reach(char, seconds):
    """How far each hand ended from where it was asked to be (an arm that is too short says so here)."""
    sc, out = bpy.context.scene, {}
    for s, _ in SIDES:
        w = (0.0, 0)
        for f in range(1, int(seconds * char.fps) + 2):
            sc.frame_set(f)
            pb = char.ctl.pose.bones
            if pb["forearm." + s].constraints["ik"].influence < 0.99:
                continue
            d = (pb["ik_hand." + s].head - pb["hand." + s].head).length
            if d > w[0]:
                w = (d, f)
        out[s] = {"worst_mm": round(w[0] * 1000, 1), "frame": w[1]}
    return out


def place(char, at, yaw):
    """Where a character stands. Kept outside the controls, so a performance does not care where in the scene it happens."""
    char.placement = Matrix.Translation((at[0], at[1], 0)) @ Matrix.Rotation(math.radians(yaw), 4, "Z")


def stand(char):
    """Moves the finished character to its place."""
    char.arm.matrix_world = char.placement @ char.arm.matrix_world


def palm_gap(a, sa, b, sb, frames):
    """Two palms, measured on the moving skin: the closest approach and how far one hand is inside the other, in millimetres."""
    dg, out = bpy.context.evaluated_depsgraph_get(), []

    def hand(c, s):
        names = {c.cfg["joints"]["hand." + s]} | {p.replace("{s}", s.lower()) for ch in c.cfg.get("fingers", {}).values() for p in ch}
        V, F = [], []
        for o in ([bpy.data.objects[c.cfg["skin"]]] if c.cfg.get("skin") else c.meshes):
            ids = {g.index for g in o.vertex_groups if g.name in names}
            keep = {v.index for v in o.data.vertices if sum(g.weight for g in v.groups if g.group in ids) > 0.5}
            e = o.evaluated_get(dg)
            m = e.to_mesh()
            idx = {}
            for i in keep:
                idx[i] = len(V)
                V.append(e.matrix_world @ m.vertices[i].co)
            F += [[idx[i] for i in p.vertices] for p in o.data.polygons if all(i in keep for i in p.vertices)]
            e.to_mesh_clear()
        return V, BVHTree.FromPolygons(V, F)
    for f in frames:
        bpy.context.scene.frame_set(f)
        dg.update()
        (va, _), (_, tb) = hand(a, sa), hand(b, sb)
        near = min((tb.find_nearest(v) for v in va), key=lambda h: h[3])
        deep = 0.0
        for v in va:
            loc, nr, _, d = tb.find_nearest(v)
            if (v - loc).dot(nr) < 0:
                hits, o = 0, v.copy()  # inside only if a ray out crosses the skin an odd number of times
                while True:
                    h = tb.ray_cast(o, Vector((0.31, 0.17, 0.93)).normalized())
                    if not h[0]:
                        break
                    hits, o = hits + 1, h[0] + Vector((0.31, 0.17, 0.93)).normalized() * 1e-4
                if hits % 2:
                    deep = max(deep, d)
        out.append({"frame": f, "gap_mm": round(near[3] * 1000, 1), "inside_mm": round(deep * 1000, 1)})
    return out


def settle(a, sa, b, sb, spec, rebuild, frames, tries=4, allowed=4.0):
    """Moves both hands along the contact until the skins touch and neither is inside the other: measure, correct, measure again."""
    log = []
    for i in range(tries):
        g = palm_gap(a, sa, b, sb, frames)
        deep, gap = max(x["inside_mm"] for x in g), max(x["gap_mm"] for x in g)
        log.append({"inside_mm": deep, "gap_mm": gap, "clear": {k: m.get("clear", 0.0) for k, m in spec["meets"].items()}})
        if deep <= allowed and gap <= allowed:
            return log
        for m in spec["meets"].values():
            m["clear"] = m.get("clear", 0.0) + (deep - allowed / 2 if deep > allowed else -(gap - allowed / 2)) / 1000
        rebuild()
    best = min(log, key=lambda x: max(x["inside_mm"], x["gap_mm"]))  # skin is not a ball: a correction can overshoot, so keep the best seen
    for k, m in spec["meets"].items():
        m["clear"] = best["clear"][k]
    rebuild()
    return log
