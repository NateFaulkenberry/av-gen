"""The body's part in what a hand does (ADR-3387). A pose that moves a hand and says nothing about the body used to leave the body dead: an arm on a
statue. Here the rest joins in, as much as the hand goes far and as it bore weight: the weight goes off the hand before the hand lets go, the shoulder
and the elbow lead it, the chest and the eyes go along, the arm that stays gives a little, the fingers close last and the chest settles after them.

It is added over the poses, and they win: what a pose says about a part is not touched.
"""
import bpy
import numpy as np
from mathutils import Vector
from rig import SIDES

TRUNK = ("hips", "hips_turn", "spine", "weight")
BEARS = {"thigh": 0.6, "knee": 0.6, "hip": 0.3}  # how much of a body leans on a hand that lies there


def smooth(t, a, b):
    """0 before `a`, 1 after `b`."""
    u = np.clip((t - a) / max(b - a, 1e-3), 0, 1)
    return u * u * u * (10 - 15 * u + 6 * u * u)


def swell(t, a, top, b):
    """Up from `a` to `top` and down again to `b`."""
    return smooth(t, a, top) * (1 - smooth(t, top, b))


def share(spec, pose):
    """How much of it a pose wants: 1 unless it or the whole performance says otherwise."""
    return float(pose.get("body", (spec.get("style") or {}).get("body", 1.0)))


def bears(hand, meets):
    """How much of the body a hand bears where it is: on a thing's upper side most of it."""
    if not hand:
        return 0.0
    if "meet" in hand:
        m = meets[hand["meet"]]
        return (1.0 if m["normal"][1] < -0.7 else 0.3) if not m["hands"][1][1] else 0.2
    return BEARS.get(hand.get("on"), BEARS["thigh"] if hand.get("anchor") == "thigh" or (hand.get("at") == "knee" and "anchor" not in hand) else 0.0)


def lent(spec, part, a, b):
    """Whether a clip has this part of the body for some of the time."""
    return any(c.get("at", 0.0) < b and c.get("until", spec["seconds"]) > a and part in (c.get("parts") or [part]) for c in spec.get("clips", []))


def tracks(char, spec, moves, walks):
    """What is added to the poses, as `acting.layer_action` takes it, or None. `moves`: the hands' moves as `acting.poses` keyed them, whose action is on
    the controls now; each {"side", "from", "to", "pose", "bore", "stays": what the other hand bears, "looks": it already looks at something}."""
    sec, n = spec["seconds"], int(round(spec["seconds"] * char.fps)) + 1
    t, size = np.arange(n) / char.fps, (spec.get("style") or {}).get("size", 1.0)
    A = char.arm_len
    seen = {}

    def at(second):
        f = min(max(int(round(second * char.fps)), 0), n - 1)
        if f not in seen:
            bpy.context.scene.frame_set(1 + f)
            pb = char.ctl.pose.bones
            seen[f] = {b: pb[b].matrix.copy() for b in ("ik_hand.L", "ik_hand.R", "upperarm.L", "upperarm.R", "head", char.chest, "hips")}
        return seen[f]
    zero = lambda: np.zeros(n)
    out = {k: zero() for k in ("pitch", "turn", "lean", "nod", "glance", "aside", "roll", "up.L", "up.R", "fwd.L", "fwd.R")}
    level, reach, firsts, any_ = {}, {"L": 0.0, "R": 0.0}, {s: at(0.0)["ik_hand." + s].translation.copy() for s, _ in SIDES}, False
    char.leads = {s: [] for s, _ in SIDES}

    def go(channel, key, value, a, b):
        """One part of a channel that lasts goes over to a value."""
        was = level.get((channel, key), 0.0)
        if value != was:
            out[channel] += (value - was) * smooth(t, max(a, 0.0), b)
            level[(channel, key)] = value

    def bump(channel, value, a, top, b):
        w = value * swell(t, max(a, 0.0), max(top, 0.05), b)
        both = np.where(np.sign(w) == np.sign(out_b[channel]), np.where(np.abs(w) > np.abs(out_b[channel]), w, out_b[channel]), w + out_b[channel])
        out_b[channel] = both
    out_b = {k: zero() for k in out}
    for p, mine in moves:
        said = {k for k in p if k in TRUNK + ("head", "look", "shoulders", "curl")}
        trunk, head = not said & set(TRUNK), not said & {"head", "look"}
        came = min([m["from"] for m in mine], default=p["at"] - p.get("takes", 0.7))
        # a part the pose speaks for goes back to what it says
        for (channel, key), v in list(level.items()):
            if (not trunk and channel in ("pitch", "turn", "lean", "aside", "roll")) or (not head and channel in ("nod", "glance")) or \
                    ("shoulders" in said and channel[:2] in ("up", "fw")):
                go(channel, key, 0.0, came, p["at"])
        for m in mine:
            s, k, a, b = m["side"], 1.0 if m["side"] == "L" else -1.0, m["from"], m["to"]
            want = share(spec, p) * size
            if want <= 0 or lent(spec, "arms", a, b) or lent(spec, "arm." + s, a, b):
                continue
            m0, m1 = at(a), at(b)
            H0, H = m0["ik_hand." + s].translation, m1["ik_hand." + s].translation
            far = (H - H0).length / A
            bore = m["bore"] * max(0.0, min(1.0, (m0["upperarm." + s].translation.z - H0.z) / (0.5 * A)))  # nobody leans on what is as high as the shoulder
            # a long way asks something of a body, and so does a short one of a hand that bore weight
            much = max(float(smooth(np.array(far), 0.25, 1.0)), 0.9 * bore * float(smooth(np.array(far), 0.15, 0.5))) * want * (0.65 if len(mine) > 1 else 1.0)
            if much < 0.01:
                continue
            any_, m["much"] = True, much
            took = b - a
            early = min(1.0, took / 0.45)  # what is sudden has no time to get ready
            sh, eye = m1["upperarm." + s].translation, m1["head"].translation + Vector((0, 0, 0.12 * A))
            v = (H - sh) / A
            flat = min(1.0, (v.x * v.x + v.y * v.y) ** 0.5)
            home = (H - firsts[s]).length < 0.05 * A
            reach[s] = 0.0 if home else max(much, reach[s] if flat > 0.4 else 0.0)
            out_ = reach[s]
            t_ = H - m1[char.chest].translation
            side = max(-1.0, min(1.0, np.degrees(np.arctan2(t_.x, -t_.y)) / 60.0))
            high = max(-1.0, min(1.0, v.z))
            torso = trunk and not lent(spec, "torso", a, b)
            if torso:
                go("pitch", s, out_ * (8.0 * max(0.0, -v.y) * flat - 5.0 * max(0.0, high)), a - 0.12 * early, b + 0.15)
                go("turn", s, out_ * 12.0 * side * flat, a - 0.15 * early, b + 0.15)
                go("lean", s, out_ * k * 5.0 * max(0.0, k * v.x) * flat, a - 0.1 * early, b + 0.15)
                bump("pitch", 5.0 * much * max(-1.0, min(1.0, (H0.z - H.z) / A)), a - 0.05 * early, b, b + 0.55)
                bump("pitch", 2.0 * much, b - 0.1, b + 0.2, b + 0.8)  # and it settles
                bump("lean", -k * much * (1.5 + 6.0 * bore), a - 0.3 * early, a + 0.3 * took, b + 0.2)
            if trunk and not walks:
                sits = float(smooth(np.array(char.J["hips"].z - m1["hips"].translation.z), 0.15, 0.3))
                go("aside", s, -k * out_ * 0.014 * flat * (1 - sits), a - 0.2 * early, b + 0.1)
                bump("aside", -k * much * (0.008 + 0.02 * bore) * (1 - 0.75 * sits), a - 0.32 * early, a + 0.25 * took, b + 0.3)
                bump("roll", -k * much * (0.5 + 3.0 * bore), a - 0.32 * early, a + 0.25 * took, b + 0.25)
            if "shoulders" not in said and not lent(spec, "arms", a, b):
                go("up." + s, s, out_ * 9.0 * max(0.0, high + 0.1), a, b)
                go("fwd." + s, s, out_ * 7.0 * max(0.0, -v.y) * flat, a, b)
                bump("up." + s, much * (6.0 + 5.0 * bore), a - 0.12 * early, a + 0.3 * took, b + 0.1)
                o = "R" if s == "L" else "L"
                bump("up." + o, much * 4.0 * m["stays"], a - 0.2 * early, a + 0.4 * took, b + 0.3)  # the arm it leans on instead
            if head and not lent(spec, "head", a, b) and not m["looks"]:
                to = H - eye
                if to.length > 0.6 * A:  # nobody looks at what is at their own face
                    R = m1["head"].to_3x3().normalized() @ char.rest["head"].to_3x3().normalized().inverted()
                    d = (R.inverted() @ to).normalized()
                    turn, nod = np.degrees(np.arctan2(d.x, -d.y)), -np.degrees(np.arcsin(max(-1.0, min(1.0, d.z))))
                    some = much * (0.45 + 0.55 * flat)
                    turn, nod = some * max(-18.0, min(18.0, 0.5 * turn)), some * max(-12.0, min(12.0, 0.5 * nod))
                    for c, x in (("glance", turn), ("nod", nod)):
                        bump(c, x, a - 0.25 * early, a + 0.35 * took, b + 0.75)
                        go(c, s, 0.3 * x * (out_ > 0), a + 0.35 * took, b + 0.75)
            char.leads[s].append((a, b, much))
    if not any_:
        return None
    k = np.exp(-0.5 * (np.arange(-6, 7) / 2.0) ** 2)
    out = {c: np.convolve(np.pad(out[c] + out_b[c], 6, mode="edge"), k / k.sum(), "valid") for c in out}
    z, tr, ns = zero(), {}, len(char.spine)
    for i, b in enumerate(char.spine):
        w = (i + 1) / (ns * (ns + 1) / 2)
        tr[b] = np.stack([out["pitch"], out["turn"], out["lean"]], 1) * w
    looks = np.zeros(n)
    for _, mine in moves:  # eyes that are on something stay there
        for m in mine:
            if m["looks"]:
                looks = np.maximum(looks, swell(t, m["from"] - 0.5, m["from"] - 0.2, sec + 9))
    keep = 0.5 * (1 - looks)  # `gaze` has seen to those
    face = np.stack([out["nod"] - keep * out["pitch"], out["glance"] - keep * out["turn"], -keep * (out["lean"] + out["roll"])], 1)
    tr["neck"], tr["head"] = 0.4 * face, 0.6 * face
    for s, k in SIDES:
        tr["shoulder." + s] = np.stack([z, -k * out["fwd." + s], -k * out["up." + s]], 1)
    tr["hips"] = np.stack([z, z, out["roll"]], 1)
    tr[("move", "hips")] = np.stack([out["aside"], z, z], 1)
    return tr


def fingers(char, moves):
    """Fingers that no pose speaks for trail a little as the hand sets off, open before it arrives and close last."""
    now, keys = {}, []
    for p, mine in moves:
        for s, _ in SIDES:
            c = p.get("curl")
            c = c.get(s) if isinstance(c, dict) else c
            for m in mine:
                if m["side"] == s:
                    keys.append((s, m, None if c is not None else now.get(s, 0.0)))
            now[s] = c if c is not None else now.get(s, 0.0)
    for i, (s, m, c) in enumerate(keys):
        much, a, b = m.get("much", 0.0), m["from"], m["to"]
        if c is None or c > 0.45 or much < 0.05:  # a pose says it, or it holds something
            continue
        until = min((o["from"] for q, o, _ in keys[i + 1:] if q == s), default=1e9)
        for t, v in ((a, c), (a + 0.4 * (b - a), c + 0.14 * much), (b - 0.05, max(0.0, c - 0.05 * much)), (min(b + 0.16, max(until, b + 0.03)), c)):
            char.curl(s, t, v)
