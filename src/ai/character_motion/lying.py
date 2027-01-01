"""A hand that rests lies on its palm (ADR-3422). A hand used to be set down by the lowest of its skin: one whose thumb is made across the palm stood on
the thumb, and one with fingers curved at rest stood on their tips. Here the thumb goes beside the hand and the fingers go straight, the side the hand then
lies on is found from its own skin, and that side is laid on what is under it, tilted or not.

What a performance says otherwise wins: `"flat": false` on the hand, a closed `curl`, or a `palm` of its own.
"""
import math
import bmesh
import numpy as np
from mathutils import Matrix, Quaternion, Vector
import takepart
from rig import frame, rot

LEGS = ("thigh", "knee")
FIST = 0.45  # a hand closed further than this holds something, or is meant as a fist
BROAD, THIN = 0.12, 0.05  # metres: what is narrower than a hand both ways, or as thin as a rail, is held and not lain on


def skins(char, s):
    """{control: the resting skin it carries} of this hand and its fingers."""
    out = {}
    for o in char.meshes:
        role, m = {g.index: char.role_of.get(g.name) or "" for g in o.vertex_groups}, char.to @ o.matrix_world
        for v in o.data.vertices:
            r = role.get(max(v.groups, key=lambda g: g.weight).group, "") if v.groups else ""
            if r == "hand." + s or any(r == x for x, _, _, side in char.finger_bones if side == s):
                out.setdefault(r, []).append(m @ v.co)
    return out


def laid(char, s):
    """How this hand is when it lies: the turn of each finger's joint inside the one before it, which way its underside looks at rest, how far that is
    from the wrist, where the middle of what it lies on is, and its skin."""
    if not hasattr(char, "laid"):
        char.laid = {}
    if s in char.laid:
        return char.laid[s]
    J, hb = char.J, char.ctl.data.bones["hand." + s]
    wrist, f, n = hb.head_local.copy(), (hb.tail_local - hb.head_local).normalized(), Vector(char.palm[s]).normalized()
    n = (n - f * n.dot(f)).normalized()
    side = f.cross(n) * (-1.0 if s == "L" else 1.0)  # where a thumb belongs
    chains = {}
    for r, name, i, side_ in char.finger_bones:
        if side_ == s:
            chains.setdefault(name, []).append(r)
    skin, placed, turns, thumb = skins(char, s), {}, {}, chains.get("thumb", [])
    placed["hand." + s] = Matrix.Identity(4)

    def put(chain, ways):
        """Each bone of a finger turned to point that way, from its first joint on."""
        out, before = {}, Matrix.Identity(4)
        for r, way in zip(chain, ways):
            b = char.ctl.data.bones[r]
            d = (b.tail_local - b.head_local).normalized()
            at = before @ b.head_local
            out[r] = Matrix.Translation(at) @ d.rotation_difference(way).to_matrix().to_4x4() @ Matrix.Translation(-b.head_local)
            before = out[r]
        return out

    def straight(bend):
        """The fingers straight, bent back at the knuckles by so many degrees."""
        up = Quaternion(f.cross(-n).normalized(), math.radians(bend))
        for name, chain in chains.items():
            if name != "thumb":
                ways = [char.ctl.data.bones[r].tail_local - char.ctl.data.bones[r].head_local for r in chain]
                placed.update(put(chain, [up @ (d - n * d.dot(n)).normalized() for d in ways]))
    points = lambda rs: [placed[r] @ p - wrist for r in rs for p in skin.get(r, [])]
    best = None
    for bend in range(0, 27, 2):  # a thick heel tilts the palm, and the fingers give at the knuckles: as far as leaves little air under the hand, and no further than looks easy
        straight(bend)
        own = points([r for r in placed if r not in thumb])
        if len(own) < 4:  # no skin to go by: the wrist's own bone
            own = [f * hb.length * u + side * v * 0.2 * hb.length for u in (0, 1) for v in (-1, 1)]
        under, deep = underside(own, f, n)
        air = hollow(own, f, under, deep) + 4e-5 / char.unit * bend * bend
        if best is None or air < best[0]:
            best = air, bend, own, under, deep
    _, bend, own, under, deep = best
    straight(bend)
    if thumb:
        a = math.radians(35)
        placed.update(put(thumb, [(d - under * d.dot(under)).normalized() for d in [f * math.cos(a) + side * math.sin(a)]] * len(thumb)))
    for _ in range(8):  # the thumb is beside the hand and carries none of it
        low = max((p.dot(under) for p in points(thumb)), default=-1e9) - deep
        if low <= 0:
            break
        a = math.degrees(math.atan2(low, max(0.6 * (J[thumb[-1]] - J[thumb[0]]).length, 1e-4)))
        at, up = placed[thumb[0]] @ J[thumb[0]], Quaternion((f + side).normalized().cross(-under).normalized(), math.radians(min(a, 12))).to_matrix().to_4x4()
        for r in thumb:
            placed[r] = Matrix.Translation(at) @ up @ Matrix.Translation(-at) @ placed[r]
    for r in placed:
        if r[:4] != "hand":
            up = char.ctl.data.bones[r].parent.name
            turns[r] = (placed[up].inverted() @ placed[r]).to_quaternion()
    along = [p.dot(f) for p in own]
    way = (f - under * f.dot(under)).normalized()
    out = {"turns": turns, "bones": (f, n), "under": under, "way": way, "deep": deep, "middle": 0.5 * (min(along) + max(along)), "tips": max(along), "skin": own + points(thumb)}
    char.laid[s] = out
    return out


def hollow(points, f, under, deep, parts=8):
    """The most air under a hand that lies on that side, of the parts of its length."""
    along, low = np.array([p.dot(f) for p in points]), np.array([deep - p.dot(under) for p in points])
    part = np.minimum((parts * (along - along.min()) / max(float(np.ptp(along)), 1e-9)).astype(int), parts - 1)
    return max((float(low[part == i].min()) for i in range(1, parts) if (part == i).any()), default=0.0)


def underside(points, f, n, most=35.0):
    """The way a hand's underside looks when it lies there with nothing holding it up, and how far that is from the wrist: of the flat sides of the hull of
    its skin, the one it rests on without tipping, near where the palm looks."""
    bm = bmesh.new()
    for p in points:
        bm.verts.new(p)
    bmesh.ops.remove_doubles(bm, verts=bm.verts, dist=1e-5)
    hull = bmesh.ops.convex_hull(bm, input=bm.verts, use_existing_faces=False)
    del hull
    middle = sum(points, Vector()) / len(points)
    best = None
    for face in bm.faces:
        way = face.normal.copy()
        if way.dot(face.calc_center_median() - middle) < 0:
            way.negate()
        off = way.angle(n, math.pi)
        if off > math.radians(most) or face.calc_area() < 1e-9:
            continue
        ring = [v.co for v in face.verts]
        turn = [(b - a).cross(middle - a).dot(face.normal) for a, b in zip(ring, ring[1:] + ring[:1])]
        out = 0.0 if all(t >= 0 for t in turn) or all(t <= 0 for t in turn) else 1.0
        cost = out + off
        if best is None or cost < best[0]:
            best = cost, way.normalized()
    bm.free()
    way = best[1] if best else n
    return way, max(p.dot(way) for p in points)


def rests(char, h, curl):
    """Whether a hand told this lies on something: its own leg, or a thing it meets that is broad enough."""
    if not h or h.get("flat") is False or curl > FIST:
        return False
    if "meet" in h:
        m = char.meets[h["meet"]]
        if m["hands"][1][1]:  # another's hand
            return False
        size, n = char.things[m["hands"][1][0]]["size"], [abs(x) for x in m["normal"]]
        across = [x for i, x in enumerate(size) if i != n.index(max(n))]
        return max(across) >= BROAD and min(across) >= THIN and not char.things[m["hands"][1][0]].get("gives")
    return h.get("on") in LEGS and "palm" not in h


def seated(char, s, hips, turn, foot):
    """How far this leg is that of a seated body, 0 to 1: how level the thigh is, from where the hips and the foot are."""
    H, K, F = char.J["thigh." + s], char.J["shin." + s], char.J["foot." + s]
    c = char.J["hips"]
    hip = c + rot(*turn) @ (H - c) + Vector((hips[0], -hips[1], hips[2]))
    ankle = F + Vector((foot[0], -foot[1], 0))
    a, b, d = (K - H).length, (F - K).length, (ankle - hip).length
    d = min(max(d, abs(a - b) + 1e-4), a + b - 1e-4)
    down = math.atan2(-(ankle - hip).y, -(ankle - hip).z) + math.acos(min(1.0, max(-1.0, (a * a + d * d - b * b) / (2 * a * d))))
    return float(takepart.smooth(np.array(math.degrees(down)), 50, 72))


def on_leg(char, s, h, sits, spots, surface):
    """Where a hand lies on a thigh or a knee, in the words of `acting.on`: along the leg and a little inward on a seated body, on the skin that is there."""
    side, k = h.get("side", s), 1.0 if s == "L" else -1.0
    conv = lambda v: Vector((v[0] * k, -v[1], v[2]))
    sp, hand, A = spots[h["on"]], laid(char, s), char.arm_len
    hip, knee = char.J["thigh." + side], char.J["shin." + side]
    leg, axis = (hip - knee).length, (hip - knee).normalized()
    # on a seated leg the fingers end where the knee does, and over it nothing holds them; a hand about as long as the leg goes over it all the same,
    # or it would be in the belly
    least = min((hand["tips"] - hand["middle"]) / leg, 0.3)
    up = h["along"] * (1 - least) + least if "along" in h else max(sp["start"][2] * A / leg, least * sits) if h["on"] == "knee" else 0.42 * sits + sp["start"][2] * A / leg * (1 - sits)
    own = 1.0 if side == s else -1.0
    base = knee + axis * leg * up
    base += conv((own, 0, 0)) * across(char, base, conv((own, 0, 0)), surface)
    f = conv(h["fingers"]) if "fingers" in h else conv(sp["fingers"]).normalized().lerp(conv((-0.22 * own, 0.0, 0.0)) - axis, sits)
    n = conv((0, -1, 0)).normalized()
    n = lie_of(char, base, f, n, hand, surface)
    f = (f - n * f.dot(n)).normalized()
    # the hand's own skin over the leg's: moved until it touches, a little of it in where cloth and flesh give
    turn = frame(f, n).to_matrix() @ frame(hand["way"], hand["under"]).to_matrix().inverted()
    wrist, far, gaps = base - f * hand["middle"], 0.7 * A, []
    for p in hand["skin"]:
        q = wrist + turn @ p
        hit = surface.ray_cast(q - n * far, n, far * 1.6)[0]
        if hit:
            gaps.append((hit - q).dot(n))
    gaps.sort()
    wrist += n * (gaps[int(0.06 * (len(gaps) - 1))] if gaps else 0.0)
    f0, n0 = hand["bones"]
    out = lambda v: (v.x * k, -v.y, v.z)
    elbow = h.get("elbow") or [a + (b_ - a) * sits for a, b_ in zip(sp["elbow"], (0.42, -0.5, -0.9))]
    return dict(at="shoulder", place=out((wrist - char.landmark("shoulder", s)) / A), anchor="thigh." + side, fingers=out(turn @ f0), palm=out(turn @ n0), elbow=elbow)


def across(char, base, out, surface):
    """How far outward the middle of the leg's top is from its bone: a leg's flesh is not the same on both sides."""
    ends = []
    for way in (out, -out):
        hit = surface.ray_cast(base, way, 0.3 * char.arm_len)[0]
        ends.append((hit - base).length if hit else 0.0)
    return 0.5 * (ends[0] - ends[1]) if all(ends) else 0.0


def lie_of(char, base, f, n, hand, surface):
    """How the skin lies under a hand there: the plane of what the rays meet, no more than 30 degrees from `n`."""
    f = (f - n * f.dot(n)).normalized()
    side, far, P = f.cross(n), 0.7 * char.arm_len, []
    half = 0.5 * hand["tips"]
    for u in np.linspace(-half, half, 5):
        for v in np.linspace(-0.3 * half, 0.3 * half, 3):
            hit = surface.ray_cast(base + f * float(u) + side * float(v) - n * far, n, far * 1.6)[0]
            if hit:
                P.append(hit[:])
    if len(P) < 6:
        return n
    P = np.array(P)
    way = Vector(np.linalg.svd(P - P.mean(0))[2][2])
    way = way if way.dot(n) > 0 else -way
    a = way.angle(n)
    return n.slerp(way, min(1.0, math.radians(30) / max(a, 1e-6))) if a > 1e-4 else n


def flat_on(char, s, point, f, n, back=0.0):
    """(wrist, fingers, palm) of a hand that lies with the middle of its underside on a point, in the controls' space; the last two as its bones have them."""
    hand = laid(char, s)
    f = (f - n * f.dot(n)).normalized()
    turn = frame(f, n).to_matrix() @ frame(hand["way"], hand["under"]).to_matrix().inverted()
    f0, n0 = hand["bones"]
    return point - n * (hand["deep"] + back) - f * hand["middle"], turn @ f0, turn @ n0


def same_leg(char, s, a, b, curl):
    """Whether a hand told `a` and then `b` lies on the same leg both times."""
    both = "on" in a and "on" in b and rests(char, a, curl) and rests(char, b, curl)
    return both and a.get("side", s) == b.get("side", s)


def with_leg(char, s, slides):
    """A hand that slides along a leg is turned as the leg is, all the way: left to the arm, its fingers go into a leg that lifts meanwhile."""
    H = char.S["hand." + s]
    for a, b, leg in slides:
        i, j = max(int(math.floor(a * char.fps)), 0), min(int(math.ceil(b * char.fps)), len(H) - 1)
        T = char.S[leg]
        if j - i < 2:
            continue
        inside = lambda f: (Matrix(T[f]).to_quaternion().inverted() @ Matrix(H[f]).to_quaternion())
        q0, q1 = inside(i), inside(j)
        q1 = -q1 if q0.dot(q1) < 0 else q1
        before = np.linalg.inv(H[i:j + 1])
        for f in range(i + 1, j):
            u = (f - i) / (j - i)
            H[f, :3, :3] = np.array((Matrix(T[f]).to_quaternion() @ q0.slerp(q1, u * u * (3 - 2 * u))).to_matrix())
        for r, _, _, side in char.finger_bones:
            if side == s:
                char.S[r][i:j + 1] = H[i:j + 1] @ before @ char.S[r][i:j + 1]


def flatten(char, s, spans):
    """Lays the fingers down while the hand lies, over what `curl` made of them: they are open just before it is there and close after it has left."""
    S = char.S
    n, hand = len(S["hand." + s]), laid(char, s)
    t, w = np.arange(n) / char.fps, np.zeros(n)
    for a, b in spans:
        w = np.maximum(w, takepart.smooth(t, a - 0.28, a + 0.04) * (1 - takepart.smooth(t, b, b + 0.3)))
    if w.max() < 1e-3:
        return
    mw = char.ctl.matrix_world
    rest = lambda r: mw @ char.rest[r]
    was = {}
    for r, _, _, side in char.finger_bones:
        if side == s:
            was[r] = S[r].copy()
    hands = S["hand." + s]
    for r, _, i, side in char.finger_bones:
        if side != s:
            continue
        up = char.ctl.data.bones[r].parent.name
        inside = rest(up).inverted() @ rest(r)
        flat = inside.to_quaternion() @ (rest(r).to_quaternion().inverted() @ hand["turns"][r] @ rest(r).to_quaternion())
        before = was[up] if up in was else hands
        for g in np.flatnonzero(w > 1e-3):
            now = (Matrix(before[g]).to_quaternion().inverted() @ Matrix(was[r][g]).to_quaternion())
            q = now.slerp(flat if now.dot(flat) >= 0 else -flat, float(w[g]))
            S[r][g] = np.array(Matrix(S[up][g]) @ Matrix.Translation(inside.to_translation()) @ q.to_matrix().to_4x4())


def keep_out(char, s, before=0.35, after=0.5, most=15.0):
    """Coming down on a thing and leaving it, a hand turns to where it goes next, and its fingertips would go into what it lay on: it is bent up at the
    wrist for as long as that is so."""
    import acting
    skin = None
    for m in getattr(char, "meets", {}).values():
        if m["hands"][0] != [char.name, s] or m["hands"][1][1] or char.things[m["hands"][1][0]].get("gives"):
            continue
        if not any(a - 0.1 < m["to"] and b > m["from"] for a, b in char.lies.get(s, ())):
            continue
        if skin is None:
            skin = {r: np.array([p[:] for p in v]) for r, v in skins(char, s).items() if r in char.S}
            skin = {r: (np.c_[v, np.ones(len(v))] @ np.array((char.ctl.matrix_world @ char.rest[r]).inverted()).T) for r, v in skin.items()}
        thing, H = char.things[m["hands"][1][0]], char.S["hand." + s]
        box = Matrix.Translation(acting.on_stage((thing["at"][0], thing.get("up", 0.0), thing["at"][1]))) @ Matrix.Rotation(math.radians(thing.get("heading", 0.0)), 4, "Z")
        wide = np.array([0.5 * thing["size"][0], 0.5 * thing["size"][2]])
        out = -acting.on_stage(m["normal"])
        if out.normalized().z < 0.9:  # on a wall the arm brings it, and takes it away, square to it
            continue
        fingers = ["hand." + s] + [x for x, _, _, side in char.finger_bones if side == s]
        bent = np.zeros((len(H), 3))  # each frame's turn about the wrist, as an axis times an angle
        for f in range(max(0, int((m["from"] - before) * char.fps)), min(len(H), int((m["to"] + after) * char.fps) + 1)):
            if m["from"] * char.fps <= f <= m["to"] * char.fps:
                continue
            to = box.inverted() @ char.stage @ acting.gone(char, f)
            turn, up, size = np.array(to), (to.to_3x3().inverted() @ Vector((0, 0, 1))).normalized(), to.to_scale()[0]
            w, Q = Vector(H[f, :3, 3]), Quaternion()
            P = np.concatenate([v @ char.S[r][f].T for r, v in skin.items()])[:, :3] - np.array(w)
            for _ in range(3):
                now = P @ np.array(Q.to_matrix()).T
                L = np.c_[now + np.array(w), np.ones(len(now))] @ turn.T
                deep = np.where((np.abs(L[:, :2]) < wide).all(1), (thing["size"][1] - L[:, 2]) / size, 0.0)
                deep[deep > 0.5 * thing["size"][1] / size] = 0.0
                i = int(deep.argmax())
                arm = Vector(now[i])
                flat = arm - up * arm.dot(up)
                if deep[i] * char.unit < 0.002 or flat.length < 0.02 * char.arm_len:
                    break
                Q = Quaternion(flat.cross(up).normalized(), min(math.atan2(deep[i], flat.length), math.radians(most) / 3)) @ Q
            bent[f] = Q.to_exponential_map()
        if not bent.any():
            continue
        # begun before it is needed and gone after it, so nothing flicks
        much = np.pad(np.linalg.norm(bent, axis=1), 3)
        bent = np.stack([bent[f + int(much[f:f + 7].argmax()) - 3] if much[f:f + 7].any() else bent[f] for f in range(len(H))])
        k = np.exp(-0.5 * (np.arange(-4, 5) / 2.0) ** 2)
        bent = np.stack([np.convolve(np.pad(bent[:, a], 4, mode="edge"), k / k.sum(), "valid") for a in range(3)], 1)
        for f in np.flatnonzero(np.linalg.norm(bent, axis=1) > 1e-4):
            w = Vector(H[f, :3, 3])
            M = np.array(Matrix.Translation(w) @ Quaternion(Vector(bent[f])).to_matrix().to_4x4() @ Matrix.Translation(-w))
            for r in fingers:
                char.S[r][f] = M @ char.S[r][f]
