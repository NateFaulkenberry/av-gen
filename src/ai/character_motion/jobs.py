"""What Studio's character tools run in Blender. Each job takes checked data and returns a small answer; anything long goes into a file of the folder
Studio made for the run. `helpers` are the art lane's own functions (importing a model with every clip, a .bvh file)."""
import json
import math
import os
import bpy
import numpy as np
from mathutils import Matrix, Vector
import acting
import bones
import edits
import pictures
import rig

FPS = 30


def at_project(helpers, p):
    return os.path.join(os.path.dirname(helpers["AVGEN_ART"]), p)


def quiet(meshes, on):
    """A dense skin is not needed while joints are read, and costs most of the time."""
    for o in meshes:
        o.hide_viewport = on


def clip_name(act):
    """The name a clip has in its own file. Blender numbers the second of two actions with one name, and libraries share names."""
    return act.get("avgen_clip") or act.name


def mesh_name(mesh):
    """The same for a mesh, or for the object that holds it. A mesh's name is what a clip's face is kept by, an object's what `skin` names."""
    return mesh.get("avgen_name") or mesh.name


def set_aside(meshes):
    """Gives the meshes' names free, for others that have the same."""
    for i, d in enumerate(list(meshes)):
        d["avgen_name"] = mesh_name(d)
        d.name = "~earlier %d" % i


def bring_in(helpers, path):
    """(armature, meshes, clips) of a rigged file; a .bvh brings an armature with one clip."""
    sc = bpy.context.scene
    sc.render.fps, sc.render.fps_base = FPS, 1.0
    full = at_project(helpers, path)
    fps = None
    if path.lower().endswith(".bvh"):
        got = helpers["avgen_import_bvh"](full)
        with open(full, "r", errors="replace") as f:
            for line in f:
                if line.strip().lower().startswith("frame time"):
                    fps = 1.0 / max(1e-4, float(line.split(":")[1]))
                    break
        arm = bpy.data.objects[got["armature"]]
        return arm, [], [arm.animation_data.action] if arm.animation_data and arm.animation_data.action else [], fps
    before = set(bpy.data.actions)
    for i, act in enumerate(before):
        act["avgen_clip"] = clip_name(act)
        act.name = "~earlier %d" % i
    set_aside(bpy.data.meshes)
    here = [(o, o.name) for o in bpy.data.objects if o.type == "MESH"]
    for i, (o, _) in enumerate(here):
        o.name = "~earlier %d" % i
    got = helpers["avgen_import_model"](full)
    if not got["armature"]:
        raise ValueError("%s has no skeleton" % os.path.basename(path))
    fps = sc.render.fps / sc.render.fps_base
    sc.render.fps, sc.render.fps_base = FPS, 1.0
    arm = bpy.data.objects[got["armature"]]
    mine = [a for a in bpy.data.actions if a not in before and a.slots and helpers["_avgen_action_bones"](a) & set(b.name for b in arm.data.bones)]
    meshes = [bpy.data.objects[m] for m in got["meshes"]]
    for i, o in enumerate(meshes):
        o["avgen_name"], o.name = o.name, "~new %d" % i
    for o, name in here + [(o, o["avgen_name"]) for o in meshes]:
        o.name = name
    for act in mine:
        act["avgen_clip"] = act.name
        remember_faces(act, meshes)
    return arm, meshes, mine, fps


def remember_faces(act, meshes):
    """Which mesh each of a clip's face slots moves: two meshes of one character often have the same shapes, so it cannot be told later."""
    of = {}
    for o in meshes:
        ad = o.data.shape_keys.animation_data if o.type == "MESH" and o.data.shape_keys else None
        for x in ([ad] + [s for tr in ad.nla_tracks for s in tr.strips]) if ad else []:
            if x.action == act and x.action_slot:
                of[x.action_slot.identifier] = mesh_name(o.data)
    act["avgen_faces"] = json.dumps(of)


def face_slots(act, meshes):
    """[(mesh, slot)] for a clip's face."""
    of, by_name = json.loads(act.get("avgen_faces", "{}")), {mesh_name(o.data): o for o in meshes if o.type == "MESH"}
    return [(by_name[of[s.identifier]], s) for s in act.slots if s.target_id_type == "KEY" and of.get(s.identifier) in by_name]


def skins(arm, meshes):
    return [o for o in meshes if any(m.type == "ARMATURE" and m.object == arm for m in o.modifiers)]


def is_skin(meshes, chosen):
    """The meshes hands are measured against: all of them, or, under fur or cards, the ones that were named."""
    if not chosen:
        return meshes
    out = [o for o in meshes if mesh_name(o) in chosen]
    if not out:
        raise ValueError("the model has no skinned mesh %s; it has %s" % (", ".join(chosen), ", ".join(mesh_name(o) for o in meshes)))
    return out


def lowest(meshes, to):
    z = [(to @ o.matrix_world @ v.co).z for o in meshes for v in o.data.vertices]
    return (min(z), max(z)) if z else (0.0, 0.0)


def touches(char):
    """For each part of the body, whether this character's hand gets there standing up, only when it bends, or not at all."""
    out = {}
    for spot in acting.SPOTS:
        h = acting.on(char, "L", spot)
        far = Vector(h["place"]).length
        out[spot] = "standing" if far < 0.97 else "bent over" if spot in ("knee", "thigh") else "not reached" if far > 1.1 else "only just"
    return out


def character(helpers, a):
    """What a skeleton is and what this body can do, and a picture of it moving on the controls."""
    arm, meshes, clips, _ = bring_in(helpers, a["model"])
    given = a.get("roles") or {}
    roles = bones.guess(arm, given)
    out = {"roles": roles, "bones": len(arm.data.bones), "boneNames": [b.name for b in arm.data.bones][:400],
           "shapes": shapes(skins(arm, meshes))[:200],
           "clips": [{"name": clip_name(c), "seconds": round((c.frame_range[1] - c.frame_range[0]) / FPS, 3)} for c in clips], "lacks": bones.lacks(roles)}
    if out["lacks"]:
        return out
    meshes = skins(arm, meshes)
    char = rig.Character(a["name"], arm, roles, FPS)
    char.meshes = is_skin(meshes, a.get("skin"))
    lo, hi = lowest(meshes, char.to)
    u = char.unit
    faces = [(char.J["toe." + s] - char.J["foot." + s]).y for s in "LR" if "toe." + s in char.J]
    notes = []
    if faces and max(faces) > 0:
        notes.append("the toes point backwards: left and right may be swapped in the names, or the model stands turned")
    if abs(lo) > 0.03:
        notes.append("the lowest point of the skin at rest is %.0f mm %s the model's own floor" % (abs(lo * u * 1000), "above" if lo > 0 else "below"))
    if not char.finger_bones:
        notes.append("no fingers: `curl` does nothing, and a hand's shape cannot be read")
    if max(abs(x) for x in char.pole_error.values()) > 2:
        notes.append("a knee or an elbow does not bend cleanly: look at the picture")
    parents = {b.name: b.parent.name if b.parent else None for b in arm.data.bones}
    chain = [("forearm.", "upperarm."), ("hand.", "forearm."), ("shin.", "thigh."), ("foot.", "shin.")]
    J = roles["joints"]
    loose = sorted({J[b + s] for s in "LR" for b, p in chain if J[p + s] not in ancestors(parents, J[b + s])})
    if loose:
        notes.append("some limb bones are not joined to the limb they belong to (%s): fine here, but a walk made for another skeleton cannot be used by the engine as it is" % ", ".join(loose[:6]))
    out.update({
        "facing": round(char.facing, 2), "height": round((hi - lo) * u, 3), "legLength": round(char.leg_len * u, 3), "armLength": round(char.arm_len * u, 3),
        "unit": u, "floor": round(lo * u, 4), "fingers": sorted({f for _, f, _, _ in char.finger_bones}), "touch": touches(char), "notes": notes,
        "standing": round((char.J["foot.L"].x - char.J["foot.R"].x), 3)})
    test = {"seconds": 2.0, "poses": [
        {"at": 0.0, "hands": {"L": {"on": "side"}, "R": {"on": "side"}}, "curl": 0.2},
        {"at": 0.5, "hips": [0, 0, -0.12], "spine": [20, 0, 0], "hands": {"L": {"on": "hip"}, "R": {"on": "raised"}}, "curl": 0.9},
        {"at": 1.2, "weight": 0.9, "hips": [0, 0, 0], "spine": [0, 25, 0], "head": [0, 40, 0], "hands": {"L": {"on": "chest"}, "R": {"on": "wide"}}, "curl": 0.0,
         "feet": {"R": {"forward": 0.3}}}]}
    quiet(meshes, True)
    act = acting.build(char, test, "controls_test")
    quiet(meshes, False)
    show(char, act)
    frames = [1, 1 + int(0.65 * FPS), 1 + int(1.4 * FPS)]
    for o in bpy.data.objects:
        o.hide_render = o.type == "MESH" and o not in meshes
    lo, hi = pictures.bounds(arm, frames, meshes)
    cam = pictures.stage(meshes)
    order = [f for f in frames for _ in range(2)]
    turn = [char.facing + d for _ in frames for d in (0, 90)]
    pictures.sheet(at_project(helpers, a["picture"]), order, FPS, 6, before=lambda i, f: pictures.aim(cam, lo, hi, turn[i]))
    return out


def ancestors(parents, b):
    out = set()
    while parents.get(b):
        b = parents[b]
        out.add(b)
    return out


def show(char, action):
    ad = char.arm.animation_data_create()
    ad.action, ad.action_slot = action, action.slots[0]


def source_action(clips, name, path):
    if name and not path.lower().endswith(".bvh"):  # a .bvh holds one motion, called after its file; the project keeps the file under another name
        hit = [c for c in clips if clip_name(c) == name]
        if not hit:
            raise ValueError("%s has no clip %r; it has %s" % (os.path.basename(path), name, ", ".join(clip_name(c) for c in clips[:60]) or "none"))
        return hit[0]
    if len(clips) != 1:
        raise ValueError("%s has %d clips, say which: %s" % (os.path.basename(path), len(clips), ", ".join(clip_name(c) for c in clips[:60])))
    return clips[0]


def motion(helpers, a):
    """What a motion file holds, and, on a character, what it looks like there."""
    arm, meshes, clips, fps = bring_in(helpers, a["file"])
    act = source_action(clips, a.get("clip"), a["file"])
    roles = bones.guess(arm, a.get("roles") or {})
    f0, f1 = act.frame_range
    rate = fps if a["file"].lower().endswith(".bvh") else (fps if a["file"].lower().endswith(".fbx") else FPS)
    out = {"clip": clip_name(act), "roles": roles, "lacks": bones.lacks(roles), "seconds": round((f1 - f0) / rate, 3), "rate": round(rate, 3),
           "clips": [clip_name(c) for c in clips][:200], "boneNames": [b.name for b in arm.data.bones][:400]}
    if out["lacks"] or not a.get("character"):
        return out
    for o in meshes:
        o.hide_viewport = o.hide_render = True
    who = a["character"]
    body, skin, _, _ = bring_in(helpers, who["model"])
    skin = skins(body, skin)
    quiet(skin, True)
    char = rig.Character(who["name"], body, who["roles"], FPS)
    char.meshes = is_skin(skin, who.get("skin"))
    until = min(f1, f0 + 12 * rate)
    ctl, seconds = rig.retarget(char, arm, roles, act, "try", (f0, until), rate)
    done = acting.build(char, {"seconds": seconds, "clips": [{"clip": "try", "at": 0.0, "influence": [[0.0, 1.0]]}]}, "tried", {"try": ctl})
    h = char.S["hips"][:, :2, 3]
    out["travels"] = round(float(np.linalg.norm(h - h[0], axis=1).max()) * char.unit, 2)
    out["paceMetresPerSecond"] = round(edits.ground_speed(char, ctl) * char.unit, 2)
    quiet(skin, False)
    show(char, done)
    n = int(done.frame_range[1])
    frames = sorted({1 + int(round(i * (n - 1) / 5)) for i in range(6)})
    lo, hi = pictures.bounds(body, frames, skin)
    cam = pictures.stage(skin)
    pictures.aim(cam, lo, hi, char.facing + 35)
    pictures.sheet(at_project(helpers, a["picture"]), frames, FPS)
    return out


def to_engine(v):
    return [v[0], v[2], -v[1]]


def bring_on(helpers, a):
    """One of the cast, ready to perform: its controls, and the clips it uses brought onto them."""
    arm, meshes, own, _ = bring_in(helpers, a["model"])
    meshes = skins(arm, meshes)
    quiet(meshes, True)
    char = rig.Character(a["character"], arm, a["roles"], FPS)
    char.skin, clips = meshes, {}
    char.meshes = is_skin(meshes, a.get("skin"))
    for key, m in a["motions"].items():
        if m.get("own"):
            src, act, roles, rate = arm, source_action(own, m["clip"], a["model"]), a["roles"], FPS
        else:
            before = set(bpy.data.objects)
            src, _, acts, _ = bring_in(helpers, m["file"])
            for o in set(bpy.data.objects) - before:
                if o.type == "MESH":
                    bpy.data.objects.remove(o)
            act, roles, rate = source_action(acts, m["clip"], m["file"]), m["roles"], m["rate"]
        f0, f1 = act.frame_range
        clips[key], _ = rig.retarget(char, src, roles, act, key, (f0, min(f1, f0 + 60 * rate)), rate)
    missing = sorted({s for p in a["performance"].get("poses", []) for s in (p.get("face") or {})} - set(shapes(meshes)))
    if missing:
        raise ValueError("%s has no face shape %s; it has %s" % (a["character"], ", ".join(missing), ", ".join(shapes(meshes)) or "none"))
    return char, clips


def shapes(meshes):
    """The names of the shapes the skin can take, without the one it rests in."""
    out = []
    for o in meshes:
        for k in (o.data.shape_keys.key_blocks[1:] if o.data.shape_keys else []):
            if k.name not in out:
                out.append(k.name)
    return out


def hand_skin(char, s, dg):
    """One hand's skin as it is on this frame, on the stage: (points, triangles)."""
    names_ = {b for r, b in char.cfg["joints"].items() if r[-2:] == "." + s and (r.startswith("hand") or r[:-3] in bones.FINGERS)}
    to, V, F = char.stage @ acting.gone(char, bpy.context.scene.frame_current - 1) @ char.to, [], []  # the clip is in place, the hand is where the path has it
    for o in char.meshes:
        ids = {g.index for g in o.vertex_groups if g.name in names_}
        keep = {v.index for v in o.data.vertices if sum(g.weight for g in v.groups if g.group in ids) > 0.5}
        e = o.evaluated_get(dg)
        m = e.to_mesh()
        at = {}
        for i in keep:
            at[i] = len(V)
            V.append(to @ e.matrix_world @ m.vertices[i].co)
        F += [[at[i] for i in p.vertices] for p in o.data.polygons if all(i in keep for i in p.vertices)]
        e.to_mesh_clear()
    return V, F


def within(points, V, T):
    """Which points are inside a skin that may be open, as a hand's is at the wrist: over half of what they see is its inside (the winding number)."""
    a, b, c = (V[T[:, i]] for i in range(3))
    out = np.zeros(len(points), dtype=bool)
    for i, p in enumerate(points):
        x, y, z = a - p, b - p, c - p
        lx, ly, lz = (np.linalg.norm(v, axis=1) for v in (x, y, z))
        up = np.einsum("ij,ij->i", x, np.cross(y, z))
        down = lx * ly * lz + np.einsum("ij,ij->i", x, y) * lz + np.einsum("ij,ij->i", y, z) * lx + np.einsum("ij,ij->i", z, x) * ly
        out[i] = 2 * np.arctan2(up, down).sum() > 2 * math.pi
    return out


def box(t, at_second=0.0):
    """A thing of the stage as Blender has it at a second: (points, faces that look out)."""
    x, y, z = (0.5 * v for v in t["size"])
    turn = Matrix.Rotation(math.radians(t["heading"]), 4, "Z")
    at = Vector((t["at"][0], -t["at"][1], t["up"] + y)) + acting.given(t, at_second)
    V = [at + turn @ Vector((i * x, j * z, k * y)) for k in (-1, 1) for j in (-1, 1) for i in (-1, 1)]
    return V, [[0, 2, 3, 1], [4, 5, 7, 6], [0, 1, 5, 4], [2, 6, 7, 3], [0, 4, 6, 2], [1, 3, 7, 5]]


def palm_gap(chars, m, things):
    """The two hands' skins through a meeting, metres: (most apart, deepest one is in the other, how far they overlap along the way the palms look). The
    last is what they have to be moved by: a finger inside another is never deeper than it is thick, however far it went through."""
    from mathutils.bvhtree import BVHTree
    apart = inside = 0.0
    over, n = -1e9, acting.on_stage(m["normal"]).normalized()
    first, last = 1 + int(math.ceil(m["from"] * FPS - 1e-6)), 1 + int(math.floor(m["to"] * FPS + 1e-6))
    for f in sorted({int(round(x)) for x in np.linspace(first, last, min(8, last - first + 1))}):  # a long rest is settled on some; Studio measures all of them
        bpy.context.scene.frame_set(f)
        dg = bpy.context.evaluated_depsgraph_get()
        dg.update()
        hands = [hand_skin(chars[who], s, dg) if s else box(things[who], (f - 1) / FPS) for who, s in m["hands"]]
        if any(not V or not F for V, F in hands):
            raise ValueError("a hand that should meet another has no skin of its own")
        gap, deep = 1e9, 0.0
        for (va, _), (vb, fb), way in ((hands[0], hands[1], n), (hands[1], hands[0], -n)):
            tree = BVHTree.FromPolygons(vb, fb)
            for v in va:
                hit = tree.ray_cast(v - way, way)[0]  # the first of the other hand's skin on this line, seen from this hand
                if hit is not None:
                    over = max(over, (v - hit).dot(way))
            far = np.array([tree.find_nearest(v)[3] for v in va])
            tri = np.array([[p[0], p[i], p[i + 1]] for p in fb for i in range(1, len(p) - 1)])
            near = np.flatnonzero(far < 0.12)  # further from its skin than this, a point is in no hand
            deep_ = near[within(np.array(va)[near], np.array(vb), tri)] if len(near) else near
            gap, deep = min(gap, far.min()), max(deep, far[deep_].max() if len(deep_) else 0.0)
        apart, inside = max(apart, 0.0 if deep > 0 else gap), max(inside, deep)
    return float(apart), float(inside), float(over)


def take(helpers, a):
    """A performance on each of the cast, on one clock: the clip on the character's own bones, and beside it where the body goes, where each foot stands,
    where each hand was asked to be and where every joint is, for Studio to check."""
    cast, meets = a["cast"], a.get("meets") or {}
    chars, clips = {}, {}
    for c in cast:
        chars[c["character"]], clips[c["character"]] = bring_on(helpers, c)
    for c in cast:
        char = chars[c["character"]]
        acting.place(char, c["at"], c["heading"], c["scale"])
        char.things = a.get("things") or {}
        char.way = c.get("way", 2)
        char.meets, char.others = meets, {n: o for n, o in chars.items() if o is not char}
    done = {}

    def perform(rough=True):
        for c in cast:
            char = chars[c["character"]]
            char.rough = rough
            old = done.get(char.name)
            done[char.name] = acting.build(char, c["performance"], c["name"], clips[char.name])
            show(char, done[char.name])
            if old:
                bpy.data.actions.remove(old)
    perform()
    if any(p.get("look", "ahead") != "ahead" for c in cast for p in c["performance"].get("poses", [])):
        perform()  # now it is known where everybody's head is
    tries, best = [], None
    if meets:
        for char in chars.values():
            quiet(char.skin, False)
        for i in range(6):
            now = {k: palm_gap(chars, m, a.get("things") or {}) for k, m in meets.items()}
            worst = max(max(g[:2]) for g in now.values())
            tries.append({k: [round(1000 * x, 1) for x in g] for k, g in now.items()})
            if best is None or worst < best[0]:
                best = (worst, {k: m.get("clear", 0.0) for k, m in meets.items()})
            if worst <= 0.0025 or i == 5:
                break
            for k, m in meets.items():
                if now[k][2] > -1.0:  # else no part of one is in front of the other: the point or the palms' direction is wrong, and the measuring will say so
                    m["clear"] = m.get("clear", 0.0) + now[k][2] - 0.0005
            perform()
        if {k: m.get("clear", 0.0) for k, m in meets.items()} != best[1]:  # skin is not a ball: a correction can overshoot, so the best seen is kept
            for k, m in meets.items():
                m["clear"] = best[1][k]
            perform()
        for char in chars.values():
            quiet(char.skin, True)
    if any(char.clear or char.way > 1 for char in chars.values()):  # keeping arms clear of bodies takes longer than all the rest: once, when the rest is settled
        perform(False)
    faces = {}
    for c in cast:
        char = chars[c["character"]]
        faces[char.name] = acting.face(char, c["performance"])
        if faces[char.name]:
            put_face(char, done[char.name], faces[char.name])
    out = {"cast": {}, "meets": tries}
    # the exporter takes every action a skeleton could play, and two of a cast may share their bones' names: one at a time
    store = os.path.join(a["folder"], "others.blend")
    if len(cast) > 1:
        bpy.data.libraries.write(store, set(done.values()), fake_user=True)
    names_ = {n: act.name for n, act in done.items()}
    for i, c in enumerate(cast):
        char = chars[c["character"]]
        act = done[char.name]
        if i:
            with bpy.data.libraries.load(store) as (_, to):
                to.actions = [names_[char.name]]
            act = to.actions[0]
        out["cast"][char.name] = write_take(helpers, c, char, act, faces[char.name])
        for o in char.skin:
            bpy.data.objects.remove(o)
        bpy.data.objects.remove(char.arm)
    if os.path.exists(store):
        os.remove(store)
    return out


def put_face(char, act, weights):
    """The face's weights as slots of the body's own action, so one clip holds both."""
    n = len(next(iter(weights.values())))
    frames = np.arange(1, n + 1, dtype=float)
    for o in char.skin:
        key = o.data.shape_keys
        mine = [s for s in weights if key and s in key.key_blocks]
        if not mine:
            continue
        slot = act.slots.new(id_type="KEY", name=key.name)
        fcs = rig.curves(act, slot)
        for s in mine:
            rig.write_curve(fcs, 'key_blocks["%s"].value' % s, 0, frames, weights[s])
        ad = key.animation_data_create()
        ad.action, ad.action_slot = act, slot
    remember_faces(act, char.skin)


def write_take(helpers, a, char, done, face):
    arm, meshes, spec = char.arm, char.skin, a["performance"]
    n = int(done.frame_range[1])
    out = os.path.join(at_project(helpers, a["folder"]))
    # placements in the file's own axes and size: what the engine will read the joints as
    back = np.linalg.inv(np.array(char.to))
    names_ = {r: b for r, b in list(a["roles"]["joints"].items()) + [("spine%d" % (i + 1), b) for i, b in enumerate(a["roles"]["spine"])]}
    keep = [r for r in names_ if r[:-3] not in bones.FINGERS]
    joints = {names_[r]: [[round(float(x), 6) for x in to_engine((back @ char.world[names_[r]][f])[:3, 3])] for f in range(n)] for r in keep}
    # The body turns about the middle of its feet, and the scene turns the file about the file's own origin, which may lie beside them: the place that goes
    # with a turn is the file's, or the feet swing round it.
    path, to = [], np.array(char.to)
    for f in range(n):
        v = (back @ np.linalg.inv(char.home[f]) @ to)[:3, 3]
        path.append([round(f / FPS, 6), round(float(v[0]), 6), round(float(-v[1]), 6), round(float(char.path[f][2]), 4)])
    contacts = []
    for s, _ in rig.SIDES:
        for x, y in char.planted.get(s, []):
            contacts.append({"joint": names_.get("toe." + s) or names_["foot." + s], "kind": "foot", "from": round(x / FPS, 4), "to": round(y / FPS, 4)})
    asked = []
    for i, (t, s, touch) in enumerate(char.asked):
        f = int(math.ceil(t * FPS))
        later = min([u for u, o, _ in char.asked if o == s and u > t + 1e-6], default=1e9)
        if f >= n or not touch or (later - t) < 0.12:
            continue
        p = char.S["ik_hand." + s][f].copy()
        if s in char.cleared:  # taken out of the body on purpose: where it was led to is where it should be
            p[:3, 3] += char.cleared[s][f]
        p = back @ (char.home[f] @ p)
        asked.append({"joint": names_["hand." + s], "side": s, "at": round(t, 3), "frame": f, "point": [round(float(x), 6) for x in to_engine(p[:3, 3])]})
    looks = []
    for t0, t1, look in char.looks:  # once the head has arrived, and as the hold ends
        for t in sorted({t0, max(t0, t1 - 0.1)}):
            f = min(int(math.ceil(t * FPS)), n - 1)
            p = back @ (char.home[f] @ np.array([*acting.seen(char, look, f / FPS), 1.0]))
            looks.append({"joint": names_["head"], "at": round(f / FPS, 3), "frame": f, "what": look if isinstance(look, str) else "a point",
                          "point": [round(float(x), 6) for x in to_engine(p[:3])]})
    made = {"version": 1, "fps": FPS, "frames": n, "seconds": spec["seconds"], "facing": round(char.facing, 4), "unit": char.unit, "clip": a["name"],
            "path": path if np.abs(char.path[:, :2]).max() > 1e-4 or np.abs(char.path[:, 2]).max() > 0.01 else [], "contacts": contacts, "asked": asked,
            "looks": looks, "face": {k: [round(float(x), 4) for x in v] for k, v in face.items()},
            "feet": {s: [b for b in (names_.get("foot." + s), names_.get("toe." + s)) if b] for s in "LR"}, "joints": joints,
            "limbs": [[names_[x + s], names_[y + s]] for s in ("." + k for k in "LR") for x, y in (("upperarm", "forearm"), ("forearm", "hand"), ("thigh", "shin"), ("shin", "foot"))]}
    with open(os.path.join(out, "made.json"), "w") as f:
        json.dump(made, f, separators=(",", ":"))
    # the take's own file: the body without its materials, and this one clip
    clear_tracks(arm)
    for x in list(bpy.data.actions):
        if x != done:
            bpy.data.actions.remove(x)
    done.name = a["name"]
    export(helpers, arm, meshes, [done], os.path.join(out, "take.glb"), materials="NONE")
    return {"frames": n, "seconds": spec["seconds"], "lowered": round(float(char.drop.max()) * char.unit, 3), "moved": {k: round(v * char.unit, 3) for k, v in char.moved.items()},
            "travels": round(float(np.linalg.norm(char.path[:, :2], axis=1).max()) * char.unit, 3)}


def clear_tracks(owner):
    ad = owner.animation_data
    if ad:
        ad.action = None
        for t in list(ad.nla_tracks):
            ad.nla_tracks.remove(t)


def stash_faces(objects, action):
    """A clip's face slots kept with the meshes they move, as the armature keeps its own."""
    for o, slot in face_slots(action, objects):
        ad = o.data.shape_keys.animation_data_create()
        ad.action = None
        track = ad.nla_tracks.new()
        track.name = action.name
        strip = track.strips.new(action.name, int(action.frame_range[0]), action)
        strip.action_slot = slot
        track.mute = True


def export(helpers, arm, objects, actions, path, materials="EXPORT"):
    set_aside(bpy.data.meshes)
    set_aside(o for o in bpy.data.objects if o.type == "MESH")
    for o in objects:
        o.name = mesh_name(o)
        if o.type == "MESH":
            o.data.name = mesh_name(o.data)
            if o.data.shape_keys:
                clear_tracks(o.data.shape_keys)
    for a in actions:
        helpers["_avgen_stash"](arm, a)
        stash_faces(objects, a)
    arm.animation_data.action = None
    for pb in arm.pose.bones:
        pb.matrix_basis = Matrix.Identity(4)
    quiet(objects, False)
    for o in bpy.context.view_layer.objects:
        o.select_set(o is arm or o in objects)
    bpy.context.view_layer.objects.active = arm
    bpy.ops.export_scene.gltf(
        filepath=path, export_format="GLB", use_selection=True, export_yup=True, export_apply=False, export_skins=True, export_animations=True,
        export_animation_mode="ACTIONS", export_anim_single_armature=False, export_force_sampling=True, export_reset_pose_bones=True,
        export_rest_position_armature=True, export_def_bones=False, export_morph=True, export_morph_normal=False, export_morph_animation=True, export_cameras=False, export_lights=False, export_materials=materials)


def put_on(helpers, file, path, at=(0, 0), turn=0.0, scale=1.0):
    """A take, playing, where it stands on the stage and going where it goes: (armature, meshes, its last frame, whether it travels)."""
    arm, meshes, clips, _ = bring_in(helpers, file)
    meshes = skins(arm, meshes)
    act = source_action(clips, None, "the take")
    clear_tracks(arm)
    ad = arm.animation_data
    ad.action = act
    ad.action_slot = next(s for s in act.slots if s.target_id_type == "OBJECT")
    for key in [o.data.shape_keys for o in meshes if o.data.shape_keys]:
        clear_tracks(key)
    for o, slot in face_slots(act, meshes):
        kd = o.data.shape_keys.animation_data_create()
        kd.action, kd.action_slot = act, slot
    base = arm.matrix_world.copy()
    node = bpy.data.objects.new("node", None)
    travel = bpy.data.objects.new("travel", None)
    for o in (node, travel):
        bpy.context.scene.collection.objects.link(o)
    travel.parent = node
    arm.parent = travel
    arm.matrix_parent_inverse = Matrix.Identity(4)
    arm.matrix_basis = base
    node.location, node.rotation_euler, node.scale = (at[0], -at[1], 0), (0, 0, math.radians(turn)), (scale,) * 3
    for i, (t, x, z, yaw) in enumerate(path):
        travel.location, travel.rotation_euler = (x, -z, 0), (0, 0, math.radians(yaw))
        travel.keyframe_insert("location", frame=1 + i)
        travel.keyframe_insert("rotation_euler", frame=1 + i)
    return arm, meshes, int(round(act.frame_range[1]))


def look(helpers, a):
    """Pictures of a take, or of all the takes made together."""
    if a.get("cast"):
        on = [put_on(helpers, c["take"], c["path"], c["at"], c["turn"], c["scale"]) for c in a["cast"]]
    else:
        on = [put_on(helpers, a["take"], a["path"])]
    meshes, n = [o for _, m, _ in on for o in m], max(k for _, _, k in on)
    if a["kind"] not in ("outline", "sequence"):  # as a black shape a wall would hide who is behind it
        for name, t in (a.get("things") or {}).items():
            mesh = bpy.data.meshes.new(name)
            V, F = box(t)
            mesh.from_pydata(V, [], F)
            meshes.append(bpy.data.objects.new(name, mesh))
            bpy.context.scene.collection.objects.link(meshes[-1])
            if t.get("gives"):  # it goes on with the hands that catch it
                for f in range(1 + int(t["gives"]["from"] * FPS), 3 + int(t["gives"]["to"] * FPS)):
                    meshes[-1].location = acting.given(t, (f - 1) / FPS)
                    meshes[-1].keyframe_insert("location", frame=f)

    def bounds(frames):
        each = [pictures.bounds(arm, frames, m) for arm, m, _ in on]
        return np.min([lo for lo, _ in each], axis=0), np.max([hi for _, hi in each], axis=0)
    first, last = max(1, 1 + int(round(a["from"] * FPS))), min(n, 1 + int(round(a["to"] * FPS)))
    if a["kind"] == "film":
        frames = list(range(first, last + 1))
    elif a.get("times"):
        frames = [min(n, 1 + int(round(t * FPS))) for t in a["times"]]
    else:
        frames = sorted({first + int(round(i * (last - first) / max(1, a["count"] - 1))) for i in range(a["count"])})
    lo, hi = bounds(frames[::max(1, len(frames) // 40)])
    outline = a["kind"] in ("outline", "sequence")
    small = dict(width=200, height=260) if a["kind"] == "sequence" else {}
    cam = pictures.stage(meshes, outline, **small)
    pictures.aim(cam, lo, hi, a["facing"] + a["angle"])
    path = at_project(helpers, a["picture"])
    if a["kind"] == "film":
        pictures.film(path, frames[0], frames[-1], FPS)
        return {"frames": len(frames)}
    follow = None
    if a["path"] and a["kind"] != "motion":  # somebody who walks off would be a speck in every cell: go along, all cells at one size
        each = {f: bounds([f]) for f in frames}
        big = np.max([h - l for l, h in each.values()], axis=0)
        floor = min(l[2] for l, _ in each.values())

        def follow(i, f):
            mid = (each[f][0] + each[f][1]) / 2
            mid[2] = floor + big[2] / 2
            pictures.aim(cam, mid - big / 2, mid + big / 2, a["facing"] + a["angle"])
    size = pictures.sheet(path, frames, FPS, a.get("columns", 0), before=follow, numbered=a["kind"] == "sequence")
    return {"frames": len(frames), "times": [round((f - 1) / FPS, 2) for f in frames], "size": size}


def whole_frames(act):
    """A key read from a file can lie a hair before its frame (124.99999), and the export then drops the clip's last frame."""
    for layer in act.layers:
        for strip in layer.strips:
            for bag in strip.channelbags:
                for fc in bag.fcurves:
                    n = len(fc.keyframe_points)
                    co = np.empty(2 * n)
                    fc.keyframe_points.foreach_get("co", co)
                    near = np.round(co[0::2])
                    co[0::2] = np.where(np.abs(co[0::2] - near) < 0.01, near, co[0::2])
                    fc.keyframe_points.foreach_set("co", co)
                    fc.update()


def publish(helpers, a):
    """The supplied character with every clip it came with, and the chosen takes as new clips."""
    full = at_project(helpers, a["model"])
    arm, meshes, own, _ = bring_in(helpers, a["model"])
    before = set(bpy.data.objects)
    kept_meshes = set(bpy.data.meshes)
    new = []
    for t in a["takes"]:
        if any(clip_name(c) == t["clip"] for c in own):
            raise ValueError("the character already has a clip %r: give the performance another name" % t["clip"])
        other, extra, acts, _ = bring_in(helpers, t["file"])
        act = source_action(acts, None, t["file"])
        act.use_fake_user = True
        for o in [x for x in bpy.data.objects if x not in before]:
            bpy.data.objects.remove(o)
        for d in [x for x in bpy.data.meshes if x not in kept_meshes]:
            bpy.data.meshes.remove(d)
        act["avgen_clip"] = t["clip"]
        new.append(act)
    kept = own + new
    for act in list(bpy.data.actions):
        if act not in kept:
            bpy.data.actions.remove(act)
    for i, act in enumerate(kept):
        act.name = "~kept %d" % i
        whole_frames(act)
    for act in kept:
        act.name = clip_name(act)
    export(helpers, arm, [o for o in bpy.data.objects if o in before and o.type != "ARMATURE" and helpers["_avgen_child_of"](o, arm) or o in skins(arm, meshes)],
           kept, os.path.join(at_project(helpers, a["folder"]), "model.glb"))
    return {"clips": [c.name for c in kept]}
