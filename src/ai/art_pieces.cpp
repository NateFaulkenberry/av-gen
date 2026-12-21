#include "ai/art_pieces.hpp"

namespace avgen::ai {

const std::string& piecesBlenderHelpers() {
    static const std::string text = R"PY(# ---- AV Gen rigid pieces: Houdini's moving pieces as a skinned model (see the rigged-models skill) ----
def avgen_import_pieces(obj, motion, asset, clip="Play"):
    """Make rigid pieces from Houdini (avgen_export_pieces: the pieces OBJ and the .motion.json) a skinned model the
    engine plays: one mesh, a joint per piece at its pivot, each piece skinned wholly to its joint, the movement keyed
    as one clip named `clip` at the file's fps, exported as art/out/<asset>.glb (avgen_export_rigged checks one skin
    and the clip). Returns {path, clips, joints, pieces, seconds, frames}."""
    with open(_avgen_abs(motion)) as f:
        m = _avgen_json.load(f)
    pieces = m["pieces"]
    tracks = m["tracks"]
    if not pieces or not tracks or any(len(row) != len(pieces) for row in tracks):
        raise ValueError("%s: every frame must give one move per piece" % motion)
    if len(pieces) > 255:
        raise ValueError("%d pieces; the engine plays at most 255 in one model" % len(pieces))
    scene = _avgen_bpy.context.scene
    before = set(_avgen_bpy.data.objects)
    _avgen_bpy.ops.wm.obj_import(filepath=_avgen_abs(obj), forward_axis="NEGATIVE_Z", up_axis="Y",
                                 import_vertex_groups=False, use_split_objects=False, use_split_groups=False)
    meshes = [o for o in _avgen_bpy.data.objects if o not in before and o.type == "MESH"]
    if not meshes:
        raise ValueError("%s holds no mesh" % obj)
    if len(meshes) > 1:
        for o in _avgen_bpy.context.view_layer.objects:
            o.select_set(o in meshes)
        _avgen_bpy.context.view_layer.objects.active = meshes[0]
        _avgen_bpy.ops.object.join()
    mesh = meshes[0]
    mesh.name = asset
    # Houdini's Y-up metres to Blender's Z-up, as the OBJ importer turned the mesh: (x, y, z) -> (x, -z, y).
    def to_b(v):
        return _AvgenVec((v[0], -v[2], v[1]))

    # A vertex group per piece: each connected island of the mesh goes to the piece whose pivot (the centroid of its
    # points) is nearest the island's centroid, so the skin does not hang on how the OBJ importer reads groups.
    import numpy as _np
    for g in list(mesh.vertex_groups):
        mesh.vertex_groups.remove(g)
    groups = {p["bone"]: mesh.vertex_groups.new(name=p["bone"]) for p in pieces}
    pivots = _np.array([list(to_b(p["pivot"])) for p in pieces], dtype=_np.float64)
    co = _avgen_world(mesh)
    claimed = set()
    for island in _avgen_islands(mesh):
        k = int(_np.argmin(((pivots - co[island].mean(axis=0)) ** 2).sum(axis=1)))
        groups[pieces[k]["bone"]].add(island.tolist(), 1.0, "REPLACE")
        claimed.add(k)
    unclaimed = [pieces[k]["bone"] for k in range(len(pieces)) if k not in claimed]
    if unclaimed:
        raise ValueError("no part of the OBJ lies at the pieces %s: the OBJ and the motion file do not match" %
                         unclaimed[:8])

    data = _avgen_bpy.data.armatures.new(asset + "_rig")
    arm = _avgen_bpy.data.objects.new(asset + "_rig", data)
    scene.collection.objects.link(arm)
    for o in _avgen_bpy.context.view_layer.objects:
        o.select_set(o == arm)
    _avgen_bpy.context.view_layer.objects.active = arm
    size = max(0.02, min(0.25, 0.1 * max(mesh.dimensions)))
    _avgen_bpy.ops.object.mode_set(mode="EDIT")
    for p in pieces:
        b = data.edit_bones.new(p["bone"])
        b.head = to_b(p["pivot"])
        b.tail = b.head + _AvgenVec((0.0, size, 0.0))  # along +Y with no roll: the bone's frame is the scene's
        b.roll = 0.0
        b.use_deform = True
    _avgen_bpy.ops.object.mode_set(mode="OBJECT")
    mesh.parent = arm
    mesh.matrix_parent_inverse = _AvgenMatrix.Identity(4)
    mod = mesh.modifiers.new("Armature", "ARMATURE")
    mod.object = arm
    fps = float(m.get("fps", 24.0))
    scene.render.fps = max(1, int(round(fps)))
    scene.render.fps_base = scene.render.fps / fps
    if _avgen_bpy.data.actions.get(clip) is not None:
        raise ValueError("a clip named %r already exists: choose another name" % clip)
    action = _avgen_bpy.data.actions.new(clip)
    action.use_fake_user = True
    _avgen_set_action(arm, action)
    for k, row in enumerate(tracks):
        for p, move in zip(pieces, row):
            pb = arm.pose.bones[p["bone"]]
            pb.rotation_mode = "QUATERNION"
            pb.location = to_b(move[0:3])
            qx, qy, qz, qw = move[3:7]
            pb.rotation_quaternion = _AvgenQuat((qw, qx, -qz, qy))
            pb.keyframe_insert("location", frame=1 + k, group=pb.name)
            pb.keyframe_insert("rotation_quaternion", frame=1 + k, group=pb.name)
    action.use_frame_range = True
    action.frame_start = 1
    action.frame_end = max(2, len(tracks))
    scene.frame_start = 1
    scene.frame_end = max(2, len(tracks))
    _avgen_stash(arm, action)
    arm.animation_data.action = None
    for pb in arm.pose.bones:
        pb.matrix_basis = _AvgenMatrix.Identity(4)
    weighted = sum(1 for v in mesh.data.vertices if len(v.groups))
    if weighted != len(mesh.data.vertices):
        raise ValueError("%d of %d vertices belong to no piece" % (len(mesh.data.vertices) - weighted,
                                                                   len(mesh.data.vertices)))
    try:
        out = avgen_export_rigged(asset, armature=arm)
    except Exception as e:
        raise RuntimeError("%s (the mesh %s: parent %s, modifiers %s, %d vertices in %d groups)" % (
            e, mesh.name, mesh.parent.name if mesh.parent else None,
            [(m.type, m.object.name if getattr(m, "object", None) else None) for m in mesh.modifiers],
            weighted, len(mesh.vertex_groups)))
    out.update({"pieces": len(pieces), "frames": len(tracks), "seconds": (len(tracks) - 1) / fps})
    return out
)PY";
    return text;
}

} // namespace avgen::ai
