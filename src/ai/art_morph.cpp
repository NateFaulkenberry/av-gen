#include "ai/art_morph.hpp"

namespace avgen::ai {

const std::string& morphBlenderHelpers() {
    static const std::string text = R"PY(# ---- AV Gen morph targets: bending shapes as shape keys, exported as glTF morph targets (see the art-apps skill) ----
AVGEN_MAX_MORPH_TARGETS = 256


def _avgen_glb_doc(path):
    with open(_avgen_abs(path), "rb") as f:
        data = f.read()
    if data[:4] == b"glTF":
        clen, _ctype = _avgen_struct.unpack_from("<II", data, 12)
        return _avgen_json.loads(data[20:20 + clen].decode("utf-8"))
    return _avgen_json.loads(data.decode("utf-8"))


def avgen_morph_summary(path):
    """What a GLB holds for morph targets, from its JSON: {targets (per mesh), names (per mesh), clips (animation names),
    weights (the clips with a weights channel)}."""
    doc = _avgen_glb_doc(path)
    meshes = doc.get("meshes", [])
    targets = [len(m["primitives"][0].get("targets", [])) if m.get("primitives") else 0 for m in meshes]
    names = [m.get("extras", {}).get("targetNames", []) for m in meshes]
    clips = [a.get("name", "") for a in doc.get("animations", [])]
    weights = [a.get("name", "") for a in doc.get("animations", [])
               if any(c.get("target", {}).get("path") == "weights" for c in a.get("channels", []))]
    return {"targets": targets, "names": names, "clips": clips, "weights": weights}


def _avgen_shape_key_clips(obj):
    key = obj.data.shape_keys
    ad = key.animation_data if key is not None else None
    out = []
    if ad is not None:
        if ad.action is not None:
            out.append(ad.action.name)
        for track in ad.nla_tracks:
            for strip in track.strips:
                if strip.action is not None and strip.action.name not in out:
                    out.append(strip.action.name)
    return out


def _avgen_write_morph_glb(obj, asset):
    """Export `obj` (and its armature, if it is skinned to one) with its shape keys as morph targets and every shape key
    clip as a weights animation, to art/out/<asset>.glb; checks the file. Returns {path, targets, names, clips}."""
    if not _avgen_re.fullmatch(r"[A-Za-z0-9_-]+", asset):
        raise ValueError("asset is a plain name: letters, digits, - and _")
    key = obj.data.shape_keys
    if key is None or len(key.key_blocks) < 2:
        raise ValueError("%s has no shape keys to export" % obj.name)
    targets = len(key.key_blocks) - 1
    if targets > AVGEN_MAX_MORPH_TARGETS:
        raise ValueError("%s has %d shape keys; the engine takes at most %d on a mesh: key fewer frames" %
                         (obj.name, targets, AVGEN_MAX_MORPH_TARGETS))
    path = _avgen_os.path.join(AVGEN_OUT, asset + ".glb")
    for src in _avgen_rig_sources:
        if _avgen_os.path.realpath(path) == src:
            raise ValueError("%s would replace the model you imported: export under another asset name" %
                             _avgen_rel(path))
    clips = _avgen_shape_key_clips(obj)
    scene = _avgen_bpy.context.scene
    scene.frame_set(scene.frame_start)
    keep = [obj]
    arm = next((m.object for m in obj.modifiers if m.type == "ARMATURE" and m.object is not None), None)
    if arm is not None:
        keep.append(arm)
    for o in _avgen_bpy.context.view_layer.objects:
        o.select_set(o in keep)
    _avgen_bpy.context.view_layer.objects.active = obj
    _avgen_bpy.ops.export_scene.gltf(
        filepath=path, export_format="GLB", use_selection=True, export_yup=True, export_apply=False,
        export_skins=arm is not None, export_morph=True, export_morph_normal=True, export_morph_tangent=False,
        export_morph_animation=True, export_animations=True, export_animation_mode="ACTIONS",
        export_force_sampling=True, export_cameras=False, export_lights=False)
    got = avgen_morph_summary(path)
    if targets not in got["targets"]:
        raise RuntimeError("the export carries %s morph targets where %s has %d shape keys (apply its other "
                           "modifiers first: a modifier stack can stop the shape keys exporting)" %
                           (got["targets"], obj.name, targets))
    missing = sorted(set(clips) - set(got["weights"]))
    if missing:
        raise RuntimeError("the shape key clips %s did not export as weights animations" % missing)
    return {"path": _avgen_rel(path), "targets": targets, "names": [b.name for b in key.key_blocks[1:]],
            "clips": got["weights"]}


def avgen_export_morph(asset, obj=None):
    """Export a mesh whose shape keys you authored in Blender (a squash, a growth, a face) as art/out/<asset>.glb: each
    shape key a morph target (with normals), each shape key action a clip of weights, and the armature with it when
    the mesh is skinned. `obj` is the object or its name (default: the active object). Checks the file. Returns
    {path, targets, names, clips}."""
    o = _avgen_bpy.data.objects.get(obj) if isinstance(obj, str) else (obj or _avgen_bpy.context.view_layer.objects.active)
    if o is None or o.type != "MESH":
        raise ValueError("give the mesh with the shape keys (an object or its name)")
    return _avgen_write_morph_glb(o, asset)


def avgen_import_point_cache(cache, asset, clip="Play", tolerance=None, max_keys=48):
    """Make Houdini's point cache (avgen_export_point_cache: art/out/<asset>.pointcache.json, the rest OBJ and the
    positions) a GLB with morph targets the engine plays, art/out/<asset>.glb. The frames are compressed to key shapes:
    the fewest keys such that interpolating linearly between neighbouring keys reproduces every frame within
    `tolerance` metres (default 0.2% of the mesh's size), at most `max_keys` (the tolerance is relaxed until they fit).
    Each key is a shape key, and the clip `clip` ramps them so exactly the two keys either side of a moment are on.
    Returns {path, targets, keys (the cache frames keyed), frames, seconds, error (the largest miss, metres),
    tolerance, clip}."""
    import numpy as _np
    with open(_avgen_abs(cache)) as f:
        h = _avgen_json.load(f)
    frames, points = int(h["frames"]), int(h["points"])
    if frames < 2 or points < 3:
        raise ValueError("%s: a point cache needs at least 2 frames and 3 points" % cache)
    max_keys = max(1, min(int(max_keys), AVGEN_MAX_MORPH_TARGETS))
    raw = _np.fromfile(_avgen_abs(h["points_bin"]), dtype="<f4")
    if raw.size != frames * points * 3:
        raise ValueError("%s holds %d values; the header says %d frames of %d points" %
                         (h["points_bin"], raw.size, frames, points))
    hy = raw.reshape(frames, points, 3).astype(_np.float64)
    # Houdini's Y-up metres to Blender's Z-up, as the OBJ importer turns the mesh: (x, y, z) -> (x, -z, y).
    pos = _np.stack([hy[..., 0], -hy[..., 2], hy[..., 1]], axis=-1)
    before = set(_avgen_bpy.data.objects)
    _avgen_bpy.ops.wm.obj_import(filepath=_avgen_abs(h["obj"]), forward_axis="NEGATIVE_Z", up_axis="Y",
                                 use_split_objects=False, use_split_groups=False)
    meshes = [o for o in _avgen_bpy.data.objects if o not in before and o.type == "MESH"]
    if not meshes:
        raise ValueError("%s holds no mesh" % h["obj"])
    if len(meshes) > 1:
        for o in _avgen_bpy.context.view_layer.objects:
            o.select_set(o in meshes)
        _avgen_bpy.context.view_layer.objects.active = meshes[0]
        _avgen_bpy.ops.object.join()
    mesh = meshes[0]
    mesh.name = asset
    # Smooth: a bending surface is one sheet, and flat faces would split every vertex the export writes.
    mesh.data.polygons.foreach_set("use_smooth", [True] * len(mesh.data.polygons))
    if mesh.data.shape_keys is not None:
        raise ValueError("the imported mesh already has shape keys")
    # Each Blender vertex to its Houdini point, by rest position: the OBJ's order when it holds, else the nearest.
    world = _np.array([list(mesh.matrix_world @ v.co) for v in mesh.data.vertices])
    size = float(_np.max(_np.ptp(pos[0], axis=0))) or 1.0
    if len(world) == points and float(_np.max(_np.abs(world - pos[0]))) < 1e-4 * max(size, 1.0):
        order = _np.arange(points)
    else:
        from mathutils.kdtree import KDTree as _AvgenKD
        tree = _AvgenKD(points)
        for i, p in enumerate(pos[0]):
            tree.insert(p.tolist(), i)
        tree.balance()
        order = _np.empty(len(world), dtype=_np.int64)
        for i, p in enumerate(world):
            _co, idx, dist = tree.find(p.tolist())
            if dist > 1e-3 * size:
                raise ValueError("vertex %d of the OBJ is %.4g m from every cached point: the OBJ and the cache do not "
                                 "match" % (i, dist))
            order[i] = idx
    shapes = pos[:, order]  # frames x vertices x 3, world space
    tol = float(tolerance) if tolerance else 0.002 * size

    def misses(keys):
        worst = 0.0
        for a, b in zip(keys, keys[1:]):
            if b - a < 2:
                continue
            u = (_np.arange(a + 1, b) - a) / float(b - a)
            lerp = shapes[a][None] + u[:, None, None] * (shapes[b] - shapes[a])[None]
            worst = max(worst, float(_np.max(_np.linalg.norm(shapes[a + 1:b] - lerp, axis=2))))
        return worst

    def choose(limit):
        keys, i = [0], 0
        while i < frames - 1:
            j = i + 1
            while j + 1 < frames and misses([i, j + 1]) <= limit:
                j += 1
            keys.append(j)
            i = j
        return keys

    keys = choose(tol)
    while len(keys) - 1 > max_keys:
        tol *= 1.5
        keys = choose(tol)
    error = misses(keys)
    inverse = mesh.matrix_world.inverted()
    mesh.shape_key_add(name="Basis", from_mix=False)
    first = int(h.get("firstFrame", 1))
    blocks = []
    for kf in keys[1:]:
        sk = mesh.shape_key_add(name="F%04d" % (first + kf), from_mix=False)
        local = _np.array([list(inverse @ _AvgenVec(p)) for p in shapes[kf]], dtype=_np.float64)
        sk.data.foreach_set("co", local.ravel())
        blocks.append(sk)
    key = mesh.data.shape_keys
    key.use_relative = True
    scene = _avgen_bpy.context.scene
    fps = float(h.get("fps", 24.0))
    scene.render.fps = max(1, int(round(fps)))
    scene.render.fps_base = scene.render.fps / fps
    if _avgen_bpy.data.actions.get(clip) is not None:
        raise ValueError("a clip named %r already exists: choose another name" % clip)
    action = _avgen_bpy.data.actions.new(clip)
    action.use_fake_user = True
    key.animation_data_create()
    key.animation_data.action = action
    # Key m is fully on at its frame and falls linearly to 0 at its neighbouring keys: between two keys the shape is
    # exactly the linear blend of the two, and the rest pose (frame 0) is the basis with every weight at 0.
    for m, sk in enumerate(blocks, start=1):
        ramp = [(keys[m - 1], 0.0), (keys[m], 1.0)]
        if m + 1 < len(keys):
            ramp.append((keys[m + 1], 0.0))
        for f, value in ramp:
            sk.value = value
            sk.keyframe_insert("value", frame=1 + f)
    for fc in _avgen_fcurves(action):
        for kp in fc.keyframe_points:
            kp.interpolation = "LINEAR"
    action.use_frame_range = True
    action.frame_start = 1
    action.frame_end = frames
    scene.frame_start = 1
    scene.frame_end = frames
    out = _avgen_write_morph_glb(mesh, asset)
    out.update({"keys": [first + k for k in keys], "frames": frames, "seconds": (frames - 1) / fps,
                "error": round(error, 6), "tolerance": round(tol, 6), "clip": clip})
    return out
)PY";
    return text;
}

} // namespace avgen::ai
