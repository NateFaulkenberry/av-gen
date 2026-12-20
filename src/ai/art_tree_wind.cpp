#include "ai/art_tree_wind.hpp"

namespace avgen::ai {

const std::string& treeWindBlenderHelpers() {
    static const std::string text = R"PY(# ---- AV Gen tree wind helpers: a wind skeleton for a tree, and its export (see the art-apps skill) ----
def _avgen_islands(obj):
    """Connected pieces of a mesh, as arrays of vertex indices (world-space positions in _avgen_world)."""
    import numpy as _np
    me = obj.data
    n = len(me.vertices)
    parent = list(range(n))
    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a
    ev = _np.empty(len(me.edges) * 2, dtype=_np.int64)
    me.edges.foreach_get("vertices", ev)
    for a, b in ev.reshape(-1, 2).tolist():
        ra, rb = find(a), find(b)
        if ra != rb:
            parent[ra] = rb
    groups = {}
    for v in range(n):
        groups.setdefault(find(v), []).append(v)
    return [_np.array(g, dtype=_np.int64) for g in groups.values()]

def _avgen_world(obj):
    import numpy as _np
    me = obj.data
    co = _np.empty(len(me.vertices) * 3, dtype=_np.float64)
    me.vertices.foreach_get("co", co)
    co = co.reshape(-1, 3)
    m = _np.array(obj.matrix_world)
    return co @ m[:3, :3].T + m[:3, 3]

def _avgen_seg_dist(p, a, b):
    """Distance from points p (N,3) to segments a->b (M,3): (N, M)."""
    import numpy as _np
    ab = b - a
    denom = _np.maximum((ab * ab).sum(1), 1e-12)
    t = _np.clip(((p[:, None, :] - a[None]) * ab[None]).sum(2) / denom[None], 0.0, 1.0)
    q = a[None] + t[..., None] * ab[None]
    return _np.linalg.norm(p[:, None, :] - q, axis=2)

def avgen_add_wind_rig(objects=None, wood=None, name="WindRig", trunk_joints=4, max_limbs=60, limb_joints=2,
                       foliage_rigid=True):
    """Give a tree you built a wind skeleton, from its own structure, so the engine can move its limbs.

    objects: the tree's mesh objects (default: every visible mesh). wood: the ones that are bark (default: those whose
    material or name says bark, wood, trunk, branch or stem; else the one holding the tallest piece). The trunk is the
    tallest connected piece of wood; every other piece of wood is a limb. The longest `max_limbs` limbs get a chain of
    `limb_joints` bones from where they leave the trunk to their tip; the rest ride the trunk. Foliage (everything not
    wood) is bound piece by piece to the nearest bone, whole, so a leaf card never stretches. Bones are named trunk_<i>
    and limb_<n>_<k>, which is how the engine reads their tier. Returns a summary."""
    import bpy, numpy as _np
    from mathutils import Vector
    if objects is None:
        objects = [o for o in bpy.context.scene.objects if o.type == "MESH" and o.visible_get()]
    objects = [o for o in objects if o.type == "MESH" and len(o.data.vertices) > 0]
    if not objects:
        raise RuntimeError("avgen_add_wind_rig: no mesh objects to rig")
    for o in objects:
        if any(m.type == "ARMATURE" for m in o.modifiers):
            raise RuntimeError(f"avgen_add_wind_rig: '{o.name}' already has an Armature modifier")
    keys = ("bark", "wood", "trunk", "branch", "stem")
    def says_wood(o):
        names = [o.name.lower()] + [m.name.lower() for m in o.data.materials if m]
        return any(k in n for n in names for k in keys)
    world = {o.name: _avgen_world(o) for o in objects}
    islands = {o.name: _avgen_islands(o) for o in objects}
    if wood is None:
        wood = [o for o in objects if says_wood(o)]
        if not wood:
            tallest = max(objects, key=lambda o: max(float(_np.ptp(world[o.name][i][:, 2])) for i in islands[o.name]))
            wood = [tallest]
    wood_names = {o.name for o in wood}
    # The trunk: the tallest connected piece of wood.
    pieces = [(o.name, idx) for o in wood for idx in islands[o.name]]
    t_obj, t_idx = max(pieces, key=lambda p: float(_np.ptp(world[p[0]][p[1]][:, 2])))
    tp = world[t_obj][t_idx]
    z0, z1 = float(tp[:, 2].min()), float(tp[:, 2].max())
    n_trunk = max(2, int(trunk_joints))
    heads = []
    for i in range(n_trunk + 1):
        z = z0 + (z1 - z0) * i / n_trunk
        band = tp[_np.abs(tp[:, 2] - z) <= max((z1 - z0) / (2 * n_trunk), 1e-3)]
        c = band[:, :2].mean(0) if len(band) else tp[:, :2].mean(0)
        heads.append(_np.array([c[0], c[1], z]))
    def trunk_bone_at(z):
        return int(min(n_trunk - 1, max(0, (z - z0) / max(z1 - z0, 1e-6) * n_trunk)))
        # Limbs: every other piece of wood, longest first.
    limbs = []
    for oname, idx in pieces:
        if oname == t_obj and idx is t_idx:
            continue
        p = world[oname][idx]
        hz = _np.array([h[2] for h in heads])
        ax = _np.stack([_np.interp(p[:, 2], hz, [h[0] for h in heads]), _np.interp(p[:, 2], hz, [h[1] for h in heads])], 1)
        d_axis = _np.linalg.norm(p[:, :2] - ax, axis=1)
        base = p[int(d_axis.argmin())]
        tip = p[int(_np.linalg.norm(p - base, axis=1).argmax())]
        limbs.append({"obj": oname, "idx": idx, "base": base, "tip": tip, "length": float(_np.linalg.norm(tip - base))})
    limbs.sort(key=lambda l: -l["length"])
    n_limb_joints = max(1, int(limb_joints))
    budget = max(0, (240 - n_trunk) // n_limb_joints)
    chosen = limbs[: min(int(max_limbs), budget)]
    riding = limbs[len(chosen):]

    # The armature, in edit mode.
    for o in bpy.context.selected_objects:
        o.select_set(False)
    arm_data = bpy.data.armatures.new(name)
    arm = bpy.data.objects.new(name, arm_data)
    bpy.context.scene.collection.objects.link(arm)
    bpy.context.view_layer.objects.active = arm
    arm.select_set(True)
    bpy.ops.object.mode_set(mode="EDIT")
    eb = arm_data.edit_bones
    segs = []  # (bone name, head, tail)
    prev = None
    for i in range(n_trunk):
        b = eb.new(f"trunk_{i}")
        b.head, b.tail = Vector(heads[i]), Vector(heads[i + 1])
        if prev is not None:
            b.parent = prev
            b.use_connect = True
        prev = b
        segs.append((b.name, heads[i], heads[i + 1]))
    limb_chains = []
    for n, l in enumerate(chosen):
        parent = eb[f"trunk_{trunk_bone_at(float(l['base'][2]))}"]
        pts = [l["base"] + (l["tip"] - l["base"]) * k / n_limb_joints for k in range(n_limb_joints + 1)]
        chain = []
        for k in range(n_limb_joints):
            b = eb.new(f"limb_{n}_{k}")
            b.head, b.tail = Vector(pts[k]), Vector(pts[k + 1])
            b.parent = parent
            b.use_connect = k > 0
            parent = b
            chain.append(b.name)
            segs.append((b.name, pts[k], pts[k + 1]))
        limb_chains.append(chain)
    bpy.ops.object.mode_set(mode="OBJECT")

    seg_a = _np.array([s[1] for s in segs])
    seg_b = _np.array([s[2] for s in segs])
    seg_names = [s[0] for s in segs]
    def groups_for(o):
        return {nm: (o.vertex_groups.get(nm) or o.vertex_groups.new(name=nm)) for nm in seg_names}
    vg = {o.name: groups_for(o) for o in objects}
    def assign(oname, verts, bone, w=1.0):
        if len(verts):
            vg[oname][bone].add([int(v) for v in verts], float(w), "REPLACE")
    # Trunk: blended between the two trunk bones around each vertex's height.
    f = _np.clip((tp[:, 2] - z0) / max(z1 - z0, 1e-6) * n_trunk - 0.5, 0.0, n_trunk - 1.0)
    k = _np.minimum(_np.floor(f), n_trunk - 2).astype(int)
    q = _np.round((f - k) * 32).astype(int)  # the blend, in 1/32 steps (one call per step, not per vertex)
    for kk, qq in set(zip(k.tolist(), q.tolist())):
        sel = t_idx[(k == kk) & (q == qq)]
        assign(t_obj, sel, f"trunk_{kk}", 1.0 - qq / 32.0)
        assign(t_obj, sel, f"trunk_{kk + 1}", qq / 32.0)
    # Chosen limbs: rigid segments along the chain.
    for l, chain in zip(chosen, limb_chains):
        p = world[l["obj"]][l["idx"]]
        ab = l["tip"] - l["base"]
        t = _np.clip(((p - l["base"]) @ ab) / max(float(ab @ ab), 1e-12), 0.0, 0.999)
        k = (t * n_limb_joints).astype(int)
        for j, bone in enumerate(chain):
            assign(l["obj"], l["idx"][k == j], bone)
    # Wood too small to have its own bones rides the trunk where it leaves it.
    for l in riding:
        assign(l["obj"], l["idx"], f"trunk_{trunk_bone_at(float(l['base'][2]))}")
    # Foliage: each piece, whole, to the bone nearest its centre (per vertex for a piece larger than a leaf cluster).
    foliage_pieces = 0
    for o in objects:
        if o.name in wood_names:
            continue
        p = world[o.name]
        small = [i for i in islands[o.name] if len(i) <= 2000] if foliage_rigid else []
        large = [i for i in islands[o.name] if not foliage_rigid or len(i) > 2000]
        if small:
            cents = _np.array([p[i].mean(0) for i in small])
            nearest = []
            for c0 in range(0, len(cents), 4096):
                nearest.extend(_avgen_seg_dist(cents[c0:c0 + 4096], seg_a, seg_b).argmin(1).tolist())
            for i, s in zip(small, nearest):
                assign(o.name, i, seg_names[s])
            foliage_pieces += len(small)
        for i in large:
            for c0 in range(0, len(i), 4096):
                part = i[c0:c0 + 4096]
                near = _avgen_seg_dist(p[part], seg_a, seg_b).argmin(1)
                for s in _np.unique(near):
                    assign(o.name, part[near == s], seg_names[int(s)])
            foliage_pieces += 1
    # Bound to the armature, transforms kept.
    for o in objects:
        mw = o.matrix_world.copy()
        o.parent = arm
        o.matrix_world = mw
        mod = o.modifiers.new("WindRig", "ARMATURE")
        mod.object = arm
    return {"armature": arm.name, "bones": len(seg_names), "trunk": n_trunk, "limbs": len(chosen),
            "limbJoints": n_limb_joints, "ridingTrunk": len(riding), "foliagePieces": foliage_pieces,
            "height": round(z1 - z0, 3)}

def avgen_export_wind_tree(asset, armature="WindRig"):
    """Export the rigged tree as AVGEN_OUT/<asset>.glb: the armature, its meshes and their skin, no animation."""
    import bpy, os
    arm = bpy.data.objects.get(armature)
    if arm is None or arm.type != "ARMATURE":
        raise RuntimeError(f"avgen_export_wind_tree: no armature called '{armature}' (run avgen_add_wind_rig first)")
    bpy.ops.object.mode_set(mode="OBJECT") if bpy.context.object and bpy.context.object.mode != "OBJECT" else None
    for o in bpy.context.selected_objects:
        o.select_set(False)
    arm.select_set(True)
    for o in arm.children:
        o.select_set(True)
    path = os.path.join(AVGEN_OUT, asset + ".glb")
    bpy.ops.export_scene.gltf(filepath=path, export_format="GLB", use_selection=True, export_skins=True,
                              export_animations=False, export_yup=True, export_apply=False)
    return path
)PY";
    return text;
}

} // namespace avgen::ai
