"""The Sasquatch on a skeleton that bends where the body bends (character animation, plan section 9): the v1 model's own meshes, materials and
textures, unchanged but for a scrap of the scan that floated beside the left hand, with new joints and new skin weights. The v1 file is only read.

    Blender -b --factory-startup --python examples/strange-attractor/hero/build_sasquatch_v2.py -- <sasquatch-a-v1.glb> <out.glb>

v1's elbow is 12 cm below its shoulder, inside the upper arm, so every bent arm folds in the wrong place. Here the joints are at the shoulder, elbow,
wrist, hip, knee, ankle and the ball of the foot of the body as it was scanned (metres in its rest pose, -y forward). The weights come from Blender's
bone heat on a watertight copy of the body, are cleaned where the hands hang against the thighs, and are given to the fur from the skin below it:
the shells point by point, each lock of the cards as one piece, so that no lock is ever pulled apart. The joints keep v1's names; two toes are new.
The file has no clips: v1's idle comes over with motion.add and performance.build, which also measure it.
"""
import sys

import bmesh
import bpy
from mathutils import Vector
from mathutils.kdtree import KDTree

SRC, OUT = sys.argv[sys.argv.index("--") + 1:][:2]
MIDDLE = {"hips": (0, 0.04, 1.05), "spine": (0, 0.05, 1.22), "chest": (0, 0.05, 1.45), "neck": (0, 0.02, 1.80), "head": (0, -0.06, 1.93),
          "head_end": (0, -0.10, 2.33)}
SIDE = {"shoulder": (0.10, 0.02, 1.74), "upperarm": (0.40, 0.08, 1.74), "forearm": (0.60, 0.16, 1.39), "hand": (0.60, 0.12, 1.11),
        "hand_end": (0.49, 0.10, 0.94), "thigh": (0.17, 0.04, 1.02), "shin": (0.21, 0.05, 0.60), "foot": (0.24, 0.17, 0.10),
        "toe": (0.25, -0.03, 0.03), "toe_end": (0.25, -0.14, 0.02)}
LEG = ("hips", "thigh", "shin", "foot", "toe")

bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.gltf(filepath=SRC, bone_heuristic="BLENDER", disable_bone_shape=True)
old = next(o for o in bpy.data.objects if o.type == "ARMATURE")
old.animation_data_clear()
for pb in old.pose.bones:
    pb.matrix_basis.identity()
for a in list(bpy.data.actions):
    bpy.data.actions.remove(a)
meshes = [o for o in bpy.data.objects if o.type == "MESH" and any(m.type == "ARMATURE" for m in o.modifiers)]
body = next(o for o in meshes if not o.name.startswith("sasquatch_"))


def only(*objects):
    bpy.context.view_layer.update()  # an object just removed is still listed otherwise
    for o in bpy.context.view_layer.objects:
        o.select_set(o in objects)
    bpy.context.view_layer.objects.active = objects[-1]


def pieces(count, pairs):
    root = list(range(count))

    def find(a):
        while root[a] != a:
            root[a] = root[root[a]]
            a = root[a]
        return a

    for a, b in pairs:
        root[find(a)] = find(b)
    return [find(i) for i in range(count)]


# ---- what the scan left in the air: skin that touches no other skin, and the fur that grew on it ----
at = [body.matrix_world @ v.co for v in body.data.vertices]
skin = KDTree(len(at))
for i, p in enumerate(at):
    skin.insert(p, i)
skin.balance()
joined = [tuple(e.vertices) for e in body.data.edges] + [(i, j) for i, p in enumerate(at) for _, j, _ in skin.find_range(p, 1e-5)]  # the file splits points at seams
piece = pieces(len(at), joined)
whole = max(set(piece), key=piece.count)


def drop(o, points):
    bm = bmesh.new()
    bm.from_mesh(o.data)
    bm.verts.ensure_lookup_table()
    bmesh.ops.delete(bm, geom=[bm.verts[i] for i in points], context="VERTS")
    bm.to_mesh(o.data)
    bm.free()
    print("dropped", len(points), "loose points of", o.name)


for o in meshes:
    if o is not body:
        lock = pieces(len(o.data.vertices), [tuple(e.vertices) for e in o.data.edges])
        nearest = {}
        for v in o.data.vertices:
            _, i, far = skin.find(o.matrix_world @ v.co)
            nearest[lock[v.index]] = min(nearest.get(lock[v.index], (far, i)), (far, i))
        drop(o, [i for i, k in enumerate(lock) if piece[nearest[k][1]] != whole])
drop(body, [i for i, k in enumerate(piece) if k != whole])

# ---- the skeleton ----
data = bpy.data.armatures.new("rig2")
arm = bpy.data.objects.new("rig2", data)
bpy.context.scene.collection.objects.link(arm)
only(arm)
bpy.ops.object.mode_set(mode="EDIT")


def bone(name, head, tail, parent):
    b = data.edit_bones.new(name)
    b.head, b.tail, b.parent = head, tail, data.edit_bones[parent] if parent else None


for n, t, p in (("hips", "spine", None), ("spine", "chest", "hips"), ("chest", "neck", "spine"), ("neck", "head", "chest"), ("head", "head_end", "neck")):
    bone(n, MIDDLE[n], MIDDLE[t], p)
for s, k in (("L", 1), ("R", -1)):
    at = {n: Vector((x * k, y, z)) for n, (x, y, z) in SIDE.items()}
    for n, t, p in (("shoulder", "upperarm", "chest"), ("upperarm", "forearm", "shoulder." + s), ("forearm", "hand", "upperarm." + s), ("hand", "hand_end", "forearm." + s),
                    ("thigh", "shin", "hips"), ("shin", "foot", "thigh." + s), ("foot", "toe", "shin." + s), ("toe", "toe_end", "foot." + s)):
        bone(n + "." + s, at[n], at[t], p)
bpy.ops.object.mode_set(mode="OBJECT")

# ---- weights for the skin ----
proxy = body.copy()
proxy.data = body.data.copy()
bpy.context.scene.collection.objects.link(proxy)
where = proxy.matrix_world.copy()
proxy.parent, proxy.matrix_world = None, where
proxy.modifiers.clear()
proxy.vertex_groups.clear()
closed = proxy.modifiers.new("closed", "REMESH")
closed.mode, closed.voxel_size = "VOXEL", 0.022
only(proxy)
bpy.ops.object.modifier_apply(modifier="closed")
only(proxy, arm)
bpy.ops.object.parent_set(type="ARMATURE_AUTO")
only(proxy)
bpy.ops.object.mode_set(mode="WEIGHT_PAINT")
bpy.ops.object.vertex_group_smooth(group_select_mode="ALL", factor=0.5, repeat=8)  # about 4 cm: a bend as wide as the limb, not a crease
bpy.ops.object.mode_set(mode="OBJECT")

for o in meshes:
    place = o.matrix_world.copy()
    o.parent, o.matrix_world = arm, place
    o.modifiers.clear()
    o.vertex_groups.clear()
for g in proxy.vertex_groups:
    body.vertex_groups.new(name=g.name)
move = body.modifiers.new("move", "DATA_TRANSFER")
move.object, move.use_vert_data, move.data_types_verts, move.vert_mapping = proxy, True, {"VGROUP_WEIGHTS"}, "POLYINTERP_NEAREST"
move.layers_vgroup_select_src, move.layers_vgroup_select_dst = "ALL", "NAME"
only(body)
bpy.ops.object.modifier_apply(modifier="move")
bpy.ops.object.vertex_group_limit_total(group_select_mode="ALL", limit=4)
bpy.data.objects.remove(proxy)

names = [g.name for g in body.vertex_groups]
weights = [{names[g.group]: g.weight for g in v.groups if g.weight > 1e-4} for v in body.data.vertices]
for i, w in enumerate(weights):  # the hands hang against the thighs: neither may pull the other
    most = max(w, key=w.get) if w else ""
    if most.startswith(("hand", "forearm")):
        w = {k: x for k, x in w.items() if not k.startswith(LEG)}
    elif most.startswith(LEG):
        w = {k: x for k, x in w.items() if not k.startswith(("hand", "forearm"))}
    total = sum(w.values())
    weights[i] = {k: x / total for k, x in w.items()} if total else {}
at = [body.matrix_world @ v.co for v in body.data.vertices]
sure = KDTree(len(at))
for i, w in enumerate(weights):
    if w:
        sure.insert(at[i], i)
sure.balance()
weights = [w or dict(weights[sure.find(at[i])[1]]) for i, w in enumerate(weights)]
skin = KDTree(len(at))
for i, p in enumerate(at):
    skin.insert(p, i)
skin.balance()


def give(o, per_point):
    o.vertex_groups.clear()
    groups = {}
    for i, w in enumerate(per_point):
        for k, x in w.items():
            if k not in groups:
                groups[k] = o.vertex_groups.new(name=k)
            groups[k].add([i], x, "REPLACE")
    o.modifiers.new("Armature", "ARMATURE").object = arm


give(body, weights)

# ---- and for the fur ----
for o in meshes:
    if o is body:
        continue
    points = [skin.find(o.matrix_world @ v.co) for v in o.data.vertices]
    lock = pieces(len(points), [tuple(e.vertices) for e in o.data.edges])
    locks = {}
    for i, k in enumerate(lock):
        locks.setdefault(k, []).append(i)
    if max(len(v) for v in locks.values()) < 200:  # cards: a lock moves as one with the skin it grows from
        nearest = {}
        for r, of in locks.items():
            nearest[r] = weights[min((points[i] for i in of), key=lambda x: x[2])[1]]
        give(o, [nearest[k] for k in lock])
    else:
        give(o, [weights[p[1]] for p in points])

bpy.data.objects.remove(old)
arm.name = "rig"
only(*meshes, arm)
bpy.ops.export_scene.gltf(filepath=OUT, export_format="GLB", use_selection=True, export_yup=True, export_apply=False, export_skins=True, export_animations=False,
                          export_rest_position_armature=True, export_def_bones=False, export_materials="EXPORT", export_cameras=False, export_lights=False)
print("wrote", OUT)
