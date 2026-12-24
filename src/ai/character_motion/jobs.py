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
    got = helpers["avgen_import_model"](full)
    if not got["armature"]:
        raise ValueError("%s has no skeleton" % os.path.basename(path))
    fps = sc.render.fps / sc.render.fps_base
    sc.render.fps, sc.render.fps_base = FPS, 1.0
    arm = bpy.data.objects[got["armature"]]
    mine = [a for a in bpy.data.actions if a not in before and a.slots and helpers["_avgen_action_bones"](a) & set(b.name for b in arm.data.bones)]
    for act in mine:
        act["avgen_clip"] = act.name
    return arm, [bpy.data.objects[m] for m in got["meshes"]], mine, fps


def skins(arm, meshes):
    return [o for o in meshes if any(m.type == "ARMATURE" and m.object == arm for m in o.modifiers)]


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
           "clips": [{"name": clip_name(c), "seconds": round((c.frame_range[1] - c.frame_range[0]) / FPS, 3)} for c in clips], "lacks": bones.lacks(roles)}
    if out["lacks"]:
        return out
    meshes = skins(arm, meshes)
    char = rig.Character(a["name"], arm, roles, FPS)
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
    if name:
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


def take(helpers, a):
    """A performance on a character: the clip on the character's own bones, and beside it where the body goes, where each foot stands, where each hand was
    asked to be and where every joint is, for Studio to check."""
    arm, meshes, own, _ = bring_in(helpers, a["model"])
    meshes = skins(arm, meshes)
    quiet(meshes, True)
    char = rig.Character(a["character"], arm, a["roles"], FPS)
    spec, clips = a["performance"], {}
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
        cut = m.get("frames")
        clips[key], _ = rig.retarget(char, src, roles, act, key, (f0, min(f1, f0 + 60 * rate)), rate)
    done = acting.build(char, spec, a["name"], clips)
    n = int(done.frame_range[1])
    out = os.path.join(at_project(helpers, a["folder"]))
    # placements in the file's own axes and size: what the engine will read the joints as
    back = np.linalg.inv(np.array(char.to))
    names_ = {r: b for r, b in list(a["roles"]["joints"].items()) + [("spine%d" % (i + 1), b) for i, b in enumerate(a["roles"]["spine"])]}
    keep = [r for r in names_ if r[:-3] not in bones.FINGERS]
    joints = {names_[r]: [[round(float(x), 6) for x in to_engine((back @ char.world[names_[r]][f])[:3, 3])] for f in range(n)] for r in keep}
    turn = np.array(Matrix.Rotation(math.radians(char.facing), 3, "Z"))
    path = []
    for f in range(n):
        x, fwd, yaw = char.path[f]
        v = turn @ np.array([x, -fwd, 0.0]) * char.unit
        path.append([round(f / FPS, 6), round(float(v[0]), 6), round(float(-v[1]), 6), round(float(yaw), 4)])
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
        p = back @ (char.home[f] @ p)
        asked.append({"joint": names_["hand." + s], "side": s, "at": round(t, 3), "frame": f, "point": [round(float(x), 6) for x in to_engine(p[:3, 3])]})
    made = {"version": 1, "fps": FPS, "frames": n, "seconds": spec["seconds"], "facing": round(char.facing, 4), "unit": char.unit, "clip": a["name"],
            "path": path if np.abs(char.path[:, :2]).max() > 1e-4 or np.abs(char.path[:, 2]).max() > 0.01 else [], "contacts": contacts, "asked": asked,
            "feet": {s: [b for b in (names_.get("foot." + s), names_.get("toe." + s)) if b] for s in "LR"}, "joints": joints,
            "limbs": [[names_[x + s], names_[y + s]] for s in ("." + k for k in "LR") for x, y in (("upperarm", "forearm"), ("forearm", "hand"), ("thigh", "shin"), ("shin", "foot"))]}
    with open(os.path.join(out, "made.json"), "w") as f:
        json.dump(made, f, separators=(",", ":"))
    # the take's own file: the body without its materials, and this one clip
    ad = arm.animation_data
    ad.action = None
    for t in list(ad.nla_tracks):
        ad.nla_tracks.remove(t)
    for x in list(bpy.data.actions):
        if x != done:
            bpy.data.actions.remove(x)
    done.name = a["name"]
    export(helpers, arm, meshes, [done], os.path.join(out, "take.glb"), materials="NONE")
    return {"frames": n, "seconds": spec["seconds"], "lowered": round(float(char.drop.max()) * char.unit, 3), "moved": {k: round(v * char.unit, 3) for k, v in char.moved.items()},
            "travels": round(float(np.linalg.norm(char.path[:, :2], axis=1).max()) * char.unit, 3)}


def export(helpers, arm, objects, actions, path, materials="EXPORT"):
    for a in actions:
        helpers["_avgen_stash"](arm, a)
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
        export_rest_position_armature=True, export_def_bones=False, export_morph=False, export_cameras=False, export_lights=False, export_materials=materials)


def look(helpers, a):
    """Pictures of a take."""
    arm, meshes, clips, _ = bring_in(helpers, a["take"])
    meshes = skins(arm, meshes)
    act = source_action(clips, None, "the take")
    ad = arm.animation_data
    for t in list(ad.nla_tracks):
        t.mute = True
    ad.action, ad.action_slot = act, act.slots[0]
    n = int(round(act.frame_range[1]))
    if a["path"]:  # a performance that goes somewhere is shown going there
        base = arm.matrix_world.copy()
        holder = bpy.data.objects.new("travel", None)
        bpy.context.scene.collection.objects.link(holder)
        arm.parent = holder
        arm.matrix_world = base
        for i, (t, x, z, yaw) in enumerate(a["path"]):
            holder.location, holder.rotation_euler = (x, -z, 0), (0, 0, math.radians(yaw))
            holder.keyframe_insert("location", frame=1 + i)
            holder.keyframe_insert("rotation_euler", frame=1 + i)
    first, last = max(1, 1 + int(round(a["from"] * FPS))), min(n, 1 + int(round(a["to"] * FPS)))
    if a["kind"] == "film":
        frames = list(range(first, last + 1))
    elif a.get("times"):
        frames = [min(n, 1 + int(round(t * FPS))) for t in a["times"]]
    else:
        frames = sorted({first + int(round(i * (last - first) / max(1, a["count"] - 1))) for i in range(a["count"])})
    lo, hi = pictures.bounds(arm, frames[::max(1, len(frames) // 40)], meshes)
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
        each = {f: pictures.bounds(arm, [f], meshes) for f in frames}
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
    new = []
    for t in a["takes"]:
        if any(clip_name(c) == t["clip"] for c in own):
            raise ValueError("the character already has a clip %r: give the performance another name" % t["clip"])
        other, extra, acts, _ = bring_in(helpers, t["file"])
        act = source_action(acts, None, t["file"])
        act.use_fake_user = True
        for o in [x for x in bpy.data.objects if x not in before]:
            bpy.data.objects.remove(o)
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
