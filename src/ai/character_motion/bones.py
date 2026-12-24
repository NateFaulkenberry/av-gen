"""Which bone of a two-legged skeleton is which part, from the names people give bones and from where the bones are.

A guess, made once per skeleton and written down (character.json, motion.json); whoever uses the character can correct it.
"""
import re
from mathutils import Matrix, Vector

SIDES = (("L", 1.0), ("R", -1.0))
FINGERS = ("thumb", "index", "middle", "ring", "pinky")
LIMBS = ("shoulder", "upperarm", "forearm", "hand", "thigh", "shin", "foot", "toe")
# what a performance cannot do without; the other parts are made up where the skeleton has no bone for them
NEEDED = ("hips", "head", "upperarm.L", "upperarm.R", "forearm.L", "forearm.R", "hand.L", "hand.R", "thigh.L", "thigh.R",
          "shin.L", "shin.R", "foot.L", "foot.R")

SIDED = {
    "thigh": ("thigh", "upleg", "upperleg", "legupper", "thightwist", "thighstretch", "uplegtwist", "hip"),
    "shin": ("shin", "calf", "lowerleg", "leglower", "lowleg", "knee", "leg", "legstretch", "legtwist"),
    "foot": ("foot", "ankle"),
    "toe": ("toebase", "ball", "toe", "toes"),
    "shoulder": ("clavicle", "collar", "collarbone", "shoulder"),
    "upperarm": ("upperarm", "uparm", "armupper", "arm", "armtwistoffset", "armstretch", "armtwist", "shoulder"),
    "forearm": ("forearm", "lowerarm", "armlower", "lowarm", "elbow", "forearmstretch", "forearmtwist"),
    "hand": ("hand", "wrist"),
}
FINGER_WORDS = {"thumb": ("thumb",), "index": ("index", "pointer"), "middle": ("middle", "mid"), "ring": ("ring",), "pinky": ("pinky", "little")}
TRUNK = {"hips": ("hips", "pelvis", "hip", "root"), "neck": ("neck",), "head": ("head",)}
SPINE = ("spine", "chest", "upperchest", "torso", "abdomen", "belly", "waist", "ribcage", "ribs", "lowerback", "upperback", "back", "stomach")
NOT_A_PART = {"ik", "pole", "target", "ctrl", "control", "end", "tip", "nub", "top", "socket", "helper", "base", "fk", "mch", "org", "roll"}


def words(name):
    """("L", "upperarm", 2) from mixamorig:LeftArm, upperarm_twist_02_l, DEF-upper_arm.L.001 and the like."""
    n = name.split(":")[-1]
    n = re.sub(r"^(DEF|ORG|MCH|def)[-_]", "", n)
    n = re.sub(r"^(ValveBiped[._])?Bip\d*[ _.]?", "", n, flags=re.I)
    t = [x.lower() for x in re.findall(r"[A-Z]+(?![a-z])|[A-Z]?[a-z]+|\d+", n)]
    side = None
    kept, number = [], None
    for x in t:
        if x in ("l", "left") and side is None:
            side = "L"
        elif x in ("r", "right") and side is None:
            side = "R"
        elif x.isdigit():
            number = int(x)
        elif x in ("x", "c", "jnt", "joint", "bone", "j", "b", "def", "mixamorig"):
            pass
        else:
            kept.append(x)
    if side is None and kept:  # lefthand, rthigh, lhand
        whole = "".join(kept)
        for word, s in (("left", "L"), ("right", "R")):
            if whole.startswith(word) and len(whole) > len(word):
                side, kept = s, [whole[len(word):]]
    whole = "".join(kept)
    return side, whole, number, whole != "toebase" and bool(set(kept) & NOT_A_PART)


def guess(arm, given=None):
    """{"joints": {role: bone}, "spine": [bones, hips to neck]}. `given` is a person's or an agent's own answer for some roles and
    always wins ("spine" as a list; a role set to None is left out)."""
    given = dict(given or {})
    mw = arm.matrix_world
    bones = {b.name: b for b in arm.data.bones}
    for r, b in given.items():
        for x in (b if isinstance(b, list) else [b]):
            if x is not None and x not in bones:
                raise ValueError("no bone %r in this skeleton (asked for as %s)" % (x, r))
    at = {n: mw @ b.head_local for n, b in bones.items()}
    seen = {n: words(n) for n in bones}
    use = [n for n in bones if bones[n].use_deform and not seen[n][3]] or [n for n in bones if not seen[n][3]]
    joints = {}

    def named(options, side):
        for w in options:
            hit = [n for n in use if seen[n][0] == side and seen[n][1] == w]
            if hit:
                return hit
        return []
    spare = [n for n in use if n not in {x for v in given.values() for x in (v if isinstance(v, list) else [v])}]
    use = spare
    for r in ("hips", "head", "neck"):
        hit = named(TRUNK[r], None)
        if hit:
            joints[r] = (max if r == "head" and len(hit) > 1 else min)(hit, key=lambda n: (len(bones[n].parent_recursive), at[n].z))
    if "hips" in given:
        joints["hips"] = given["hips"]
    for s, _ in SIDES:
        collar = bool(named(("clavicle", "collar", "collarbone"), s))
        for r in LIMBS:
            opts = SIDED[r]
            if r == "shoulder" and not collar and not named(("upperarm", "uparm", "armupper", "arm", "armstretch", "armtwistoffset"), s):
                continue  # "shoulder" is then the upper arm
            if r == "upperarm" and not collar and "shoulder." + s in joints:
                opts = opts[:-1]
            if r == "thigh" and named(("thigh", "upleg", "upperleg", "thightwist"), s):
                opts = opts[:-1]
            hit = named(opts, s)
            if hit:  # of several (a twist chain) the one nearest the body starts the part
                ref = at.get(joints.get("hips")) if r in ("thigh", "shin") else None
                near = (lambda n: -at[n].z) if r in ("thigh", "shin", "foot") else (lambda n: abs(at[n].x))
                best = min(hit, key=near)
                same = [n for n in hit if (at[n] - at[best]).length < 1e-3]
                joints[r + "." + s] = min(same, key=lambda n: (len(bones[n].parent_recursive), seen[n][2] or 0))
        wrist = at.get(given.get("hand." + s) or joints.get("hand." + s))
        for f, names in FINGER_WORDS.items():
            hit = [n for n in use if seen[n][0] == s and any(seen[n][1].endswith(w) for w in names) and "toe" not in seen[n][1]]
            byplace = []
            for n in sorted(hit, key=lambda n: ((at[n] - wrist).length if wrist else 0, len(bones[n].parent_recursive))):
                if not byplace or (at[n] - at[byplace[-1]]).length > 1e-3:
                    byplace.append(n)
            for i, n in enumerate(byplace[:3]):
                joints["%s%d.%s" % (f, i + 1, s)] = n
    joints.update({r: b for r, b in given.items() if r != "spine"})
    joints = {r: b for r, b in joints.items() if b is not None}
    if given.get("spine") is not None:
        spine = list(given["spine"])
    else:
        lo, hi = at.get(joints.get("hips")), at.get(joints.get("neck") or joints.get("head"))
        taken = set(joints.values())
        spine = [n for n in use if seen[n][0] is None and seen[n][1] in SPINE and n not in taken]
        spine = sorted((n for n in spine if lo is None or hi is None or lo.z - 0.15 * (hi.z - lo.z) <= at[n].z < hi.z), key=lambda n: at[n].z)
        thin = []
        for n in spine:
            if not thin or (at[n] - at[thin[-1]]).length > 1e-3:
                thin.append(n)
        spine = thin
    return {"joints": joints, "spine": spine}


def lacks(roles):
    out = [r for r in NEEDED if r not in roles["joints"]]
    return out + ([] if roles["spine"] else ["spine"])


def canonical(arm, roles):
    """The placement every calculation is done in: metres, Z up, facing -Y, standing at the origin, and the legs 0.9 long, so a number
    in a performance means the same on a small body and on a big one. Returns (matrix, unit, facing in degrees)."""
    mw, B = arm.matrix_world, arm.data.bones
    at = lambda r: mw @ B[roles["joints"][r]].head_local
    left = at("thigh.L") - at("thigh.R")
    if Vector((left.x, left.y)).length < 1e-6:
        left = at("upperarm.L") - at("upperarm.R")
    ahead = Vector((left.y, -left.x, 0)).normalized()  # the left hand side turned a quarter to the right
    yaw = Vector((0, -1)).angle_signed(Vector((ahead.x, ahead.y)), 0.0)  # clockwise seen from above
    leg = sum((((at("thigh." + s) - at("shin." + s)).length + (at("shin." + s) - at("foot." + s)).length) / 2) for s, _ in SIDES)
    if leg < 1e-6:
        raise ValueError("the legs of this skeleton have no length")
    unit = leg / 0.9
    mid = (at("foot.L") + at("foot.R")) / 2
    to = Matrix.Scale(1 / unit, 4) @ Matrix.Rotation(yaw, 4, "Z") @ Matrix.Translation((-mid.x, -mid.y, 0))
    return to, unit, -yaw


def follow(arm, roles, at):
    """{bone: role} for every other bone: the part its parents belong to, or, where the skeleton hangs a limb's helper bones off the
    trunk (or off nothing), the part it lies on. `at` gives a bone's place."""
    role = {b: r for r, b in roles["joints"].items()}
    role.update({b: "spine%d" % (i + 1) for i, b in enumerate(roles["spine"])})
    J = {r: at(b) for b, r in role.items()}
    n = len(roles["spine"])
    chest = "spine%d" % n
    ends = {"hips": ["spine1"], "neck": ["head"], chest: ["neck", "head"], **{"spine%d" % i: ["spine%d" % (i + 1)] for i in range(1, n)}}
    for s, _ in SIDES:
        for a, b in (("shoulder", "upperarm"), ("upperarm", "forearm"), ("forearm", "hand"), ("thigh", "shin"), ("shin", "foot"), ("foot", "toe")):
            ends[a + "." + s] = [b + "." + s]
    size = (J["head"] - J["hips"]).length if "head" in J else 1.0
    middle = {"hips", "neck", "head", chest} | {"spine%d" % i for i in range(1, n + 1)}

    def lies_on(name):
        p, best = at(name), (1e9, None)
        side = words(name)[0]
        for r, a in J.items():
            if r[:-1].endswith(".") and side and r[-1] != side:
                continue
            b = next((J[e] for e in ends.get(r, []) if e in J), a)
            d = b - a
            u = min(1.0, max(0.0, (p - a).dot(d) / d.length_squared)) if d.length_squared > 1e-12 else 0.0
            away = (p - (a + d * u)).length
            if away < best[0] - 1e-6:
                best = (away, r)
        return best

    out = {}
    todo = [b for b in arm.data.bones if b.parent is None]
    while todo:
        b = todo.pop(0)
        todo.extend(b.children)
        if b.name in role:
            continue
        p = b.parent
        up = role.get(p.name) or out.get(p.name) if p is not None else None
        if up is None or up in middle:
            away, r = lies_on(b.name)
            limb = r is not None and r not in middle
            if up is None or (limb and away < 0.06 * size and words(b.name)[0] is not None):
                up = r if up is None else (r if limb else up)
        out[b.name] = up or "hips"
    return out
