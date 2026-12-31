"""The body's part in what a hand does (ADR-3387). A pose that moves a hand and says nothing about the body used to leave the body dead: an arm on a
statue. Here the rest joins in, as much as the hand goes far and as it bore weight: the weight goes off the hand before the hand lets go, the shoulder
and the elbow lead it, the chest and the eyes go along, the arm that stays gives a little, the fingers close last and the chest settles after them.

It is added over the poses, and they win: what a pose says about a part is not touched. The same numbers as in the pose before say nothing.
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


def journeys(moves, at, least):
    """The moves of each hand, those that carry one way on in one: up in front of a shelf, over it and down on it is one reach. Each knows which `way` it
    is in: its first second and last, whether it ends on a thing, and whether a pose on the way speaks for the head. `least`: how much further from
    where it began a move takes the hand that goes on."""
    for s, _ in SIDES:
        way = start = None
        for p, mine in moves:
            for m in mine:
                if m["side"] != s:
                    continue
                far = lambda second: (at(second)["ik_hand." + s].translation - start).length
                on = way and m["from"] - way["to"] < 0.12 and not way["thing"]
                if not (on and (m["thing"] or m["stage"] or far(m["to"]) > far(way["to"]) + least)):
                    start = at(m["from"])["ik_hand." + s].translation
                    way = {"from": m["from"], "thing": None, "speaks": False}
                m["way"] = way
                way["to"], way["thing"] = m["to"], m["thing"]
                stays = (at(m["to"])["ik_hand." + s].translation - at(m["from"])["ik_hand." + s].translation).length < 0.5 * least
                way["speaks"] |= bool(p["_says"] & {"head", "look"}) or m["looks"]
                if stays and way["from"] == m["from"]:  # told to be where it is: the next move sets off anew
                    way = None


def tracks(char, spec, moves, walks):
    """What is added to the poses, as `acting.layer_action` takes it, or None. `moves`: the hands' moves as `acting.poses` keyed them, whose action is on
    the controls now; each {"side", "from", "to", "pose", "bore", "stays": what the other hand bears, "looks": it already looks at something, "thing": where
    the thing is that it comes to lie on, "stage": it goes to a place by a thing}. A pose's `_says`: the parts it gives other numbers than the pose before.

    Nothing starts or stops together. The eyes go first, then the weight, the chest and the shoulder, then the elbow and the hand; the eyes stay until the hand
    is there, and the chest comes to rest after it. How much is a matter of how far the hand goes, and for the trunk of where to: out to the front and the
    side it turns and leans after it, above the shoulder the ribs give way to the other side and the shoulder comes up."""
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
    names = ("pitch", "turn", "lean", "nod", "glance", "aside", "roll", "twist", "up.L", "up.R", "fwd.L", "fwd.R")
    lasts, passes = {k: zero() for k in names}, {k: zero() for k in names}
    level, reach, any_ = {}, {"L": 0.0, "R": 0.0}, False
    firsts = {s: at(0.0)["ik_hand." + s].translation.copy() for s, _ in SIDES}
    char.leads = {s: [] for s, _ in SIDES}
    eyes, on_it, onto = zero(), zero(), np.zeros((n, 2))  # how far the head is given to a thing, and to which: its turn and its nod
    journeys(moves, at, 0.1 * A)

    def go(channel, key, value, a, b):
        """One part of a channel that lasts goes over to a value."""
        was = level.get((channel, key), 0.0)
        if value != was:
            lasts[channel] += (value - was) * smooth(t, max(a, 0.0), b)
            level[(channel, key)] = value

    def bump(channel, value, a, top, b):
        w, o = value * swell(t, max(a, 0.0), max(top, 0.05), b), passes[channel]
        passes[channel] = np.where(np.sign(w) == np.sign(o), np.where(np.abs(w) > np.abs(o), w, o), w + o)
    for p, mine in moves:
        said = p["_says"]
        trunk, head = not said & set(TRUNK), not said & {"head", "look"}
        came = min([m["from"] for m in mine], default=p["at"] - p.get("takes", 0.7))
        # a part the pose speaks for goes back to what it says
        for (channel, key), v in list(level.items()):
            if (not trunk and channel in ("pitch", "turn", "lean", "aside", "roll", "twist")) or (not head and channel in ("nod", "glance")) or \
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
            much = max(float(smooth(np.array(far), 0.15, 0.8)), 0.9 * bore * float(smooth(np.array(far), 0.12, 0.4))) * want * (0.65 if len(mine) > 1 else 1.0)
            sh, eye = m1["upperarm." + s].translation, m1["head"].translation + Vector((0, 0, 0.12 * A))
            took = b - a
            early = min(1.0, took / 0.45)  # what is sudden has no time to get ready
            v = (H - sh) / A
            flat = min(1.0, (v.x * v.x + v.y * v.y) ** 0.5)
            high = float(smooth(np.array(v.z), -0.15, 0.35)) * (0.3 if m["stage"] else 1.0)  # on the way over a thing it is still a reach for that
            # what lasts while the hand is out there; none where it hangs, or lies on the body itself
            out_ = 0.0 if m["home"] or (H - firsts[s]).length < 0.05 * A else want * max(high, float(smooth(np.array(flat), 0.25, 0.7)))
            if much < 0.01 and abs(out_ - reach[s]) < 0.05:
                continue
            reach[s] = out_
            any_, m["much"] = True, much
            sets_off = much if a == m["way"]["from"] else 0.3 * much  # the weight is off it once, not at every place it passes
            t_ = H - m1[char.chest].translation
            side = max(-1.0, min(1.0, float(np.degrees(np.arctan2(t_.x, -t_.y))) / 60.0))
            wide, ahead, low = max(0.0, k * v.x), max(0.0, -v.y), 1 - high
            sits = float(smooth(np.array(char.J["hips"].z - m1["hips"].translation.z), 0.15, 0.3))
            torso = trunk and not lent(spec, "torso", a, b)
            if torso:
                go("turn", s, out_ * 24.0 * low * side * flat, a - 0.30 * early, a + 0.85 * took)
                go("pitch", s, out_ * (13.0 * ahead * flat * low - 3.0 * high), a - 0.18 * early, b + 0.05)
                go("lean", s, out_ * k * (9.0 * wide * flat * low - 9.0 * high), a - 0.24 * early, a + 0.95 * took)
                # off the hand: first a little onto it, then over to the other side, and back when it has let go
                rest = min(1.0, max(0.0, a - 0.25) / 0.6) * bore * early
                bump("lean", k * much * 3.0 * rest, a - 0.7, a - 0.45, a - 0.15)
                bump("lean", -k * sets_off * (3.0 + 10.0 * bore) * (1 - 0.6 * high), a - 0.42 * early, a + 0.35 * took, b + 0.35 + 0.6 * high)
                bump("turn", -k * sets_off * (1.0 + 1.5 * bore), a - 0.34 * early, a + 0.45 * took, b + 0.45)
                bump("pitch", 8.0 * sets_off * bore, a - 0.4 * early, a + 0.3 * took, b + 0.3)  # up from a hand it leaned on, a body comes forward
                bump("pitch", 5.0 * much * max(-1.0, min(1.0, (H0.z - H.z) / A)), a - 0.05 * early, b, b + 0.55)
                bump("pitch", 3.5 * much, b - 0.15, b + 0.2, b + 0.8)  # and it settles
            if trunk and not walks:
                go("aside", s, k * out_ * (0.032 * wide * flat * low - 0.018 * high) * (1 - 0.3 * sits), a - 0.36 * early, a + 0.7 * took)
                go("twist", s, out_ * 8.0 * side * flat * low * (1 - sits), a - 0.34 * early, a + 0.8 * took)
                bump("aside", -k * sets_off * (0.014 + 0.026 * bore), a - 0.5 * early, a + 0.2 * took, b + 0.3 + 0.6 * high)
                bump("roll", -k * sets_off * (0.8 + 2.2 * bore), a - 0.46 * early, a + 0.25 * took, b + 0.3)
            if "shoulders" not in said and not lent(spec, "arms", a, b):
                o = "R" if s == "L" else "L"
                go("up." + s, s, out_ * 14.0 * high, a - 0.1 * early, a + 0.8 * took)
                go("up." + o, s, -out_ * 5.0 * high, a - 0.1 * early, a + 0.9 * took)
                go("fwd." + s, s, out_ * 13.0 * ahead * flat * low, a - 0.08 * early, a + 0.9 * took)
                bump("up." + s, sets_off * (11.0 + 5.0 * bore), a - 0.2 * early, a + 0.35 * took, b if m["thing"] else b + 0.2)
                bump("up." + o, much * 5.0 * m["stays"], a - 0.3 * early, a + 0.4 * took, b + 0.3)  # the arm it leans on instead
            w = m["way"]
            if head and not lent(spec, "head", a, b) and not m["looks"] and not (w["thing"] and not w["speaks"]):
                to = H - eye
                if to.length > 0.6 * A:  # nobody looks at what is at their own face, nor for long at their own hand
                    R = m1["head"].to_3x3().normalized() @ char.rest["head"].to_3x3().normalized().inverted()
                    d = (R.inverted() @ to).normalized()
                    turn, nod = np.degrees(np.arctan2(d.x, -d.y)), -np.degrees(np.arcsin(max(-1.0, min(1.0, d.z))))
                    for c, x in (("glance", max(-18.0, min(18.0, 0.6 * turn))), ("nod", max(-10.0, min(10.0, 0.4 * nod)))):
                        bump(c, much * (0.4 + 0.6 * max(bore, 1 - high)) * x, a - 0.45 * early, a + 0.3 * took, b + 0.6)
            char.leads[s] += [(x, y, much) for x, y, *_ in m.get("parts", ((a, b),))]
    # The eyes are on a thing before the hand sets off for it, and leave it when the hand has it.
    for p, mine in moves:
        for m in mine:
            w, a, b = m["way"], m["way"]["from"], m["to"]
            want = min(1.0, share(spec, p))
            if not m["thing"] or w["speaks"] or want <= 0 or lent(spec, "head", a, b) or lent(spec, "arm." + m["side"], a, b) or lent(spec, "arms", a, b):
                continue
            far = (at(b)["ik_hand." + m["side"]].translation - at(a)["ik_hand." + m["side"]].translation).length / A
            want *= float(smooth(np.array(far), 0.15, 0.5))
            if want < 0.01:
                continue
            m1 = at(b)
            d = (m["thing"] - (m1["head"].translation + Vector((0, 0, 0.12 * A)))).normalized()
            turn, nod = float(np.degrees(np.arctan2(d.x, -d.y))), -float(np.degrees(np.arcsin(max(-1.0, min(1.0, d.z)))))
            # until another pose has the head do something
            until = min((q["at"] - q.get("takes", 0.7) for q, _ in moves if q["at"] > b and q["_says"] & {"head", "look"}), default=1e9)
            back = min(b + 0.4, max(until, b))
            e = want * smooth(t, a - 0.55, a - 0.05) * (1 - smooth(t, back, back + 0.75))
            onto += e[:, None] * np.array([max(-60.0, min(60.0, 0.9 * turn)), max(-30.0, min(35.0, 0.85 * nod))])
            on_it += e
            eyes = np.maximum(eyes, e)
            any_ = True
    if not any_:
        return None
    k = np.exp(-0.5 * (np.arange(-6, 7) / 2.0) ** 2)
    out = {c: np.convolve(np.pad(lasts[c] + passes[c], 6, mode="edge"), k / k.sum(), "valid") for c in names}
    z, tr, ns = zero(), {}, len(char.spine)
    for i, b in enumerate(char.spine):
        w = (i + 1) / (ns * (ns + 1) / 2)
        tr[b] = np.stack([out["pitch"], out["turn"], out["lean"]], 1) * w
    looks = np.zeros(n)
    for _, mine in moves:  # eyes that are on something stay there
        for m in mine:
            if m["looks"]:
                looks = np.maximum(looks, swell(t, m["from"] - 0.5, m["from"] - 0.2, sec + 9))
    keep = 0.55 * (1 - looks)  # `gaze` has seen to those
    face = np.stack([out["nod"] - keep * out["pitch"], out["glance"] - keep * (out["turn"] + out["twist"]), -0.5 * keep * (out["lean"] + out["roll"])], 1)
    # a head that is on a thing: from where the poses have it, less what the trunk has turned it already
    there, e = onto / np.maximum(on_it, 1e-6)[:, None], eyes[:, None]
    posed = np.zeros((n, 2))
    for f in np.nonzero(eyes > 1e-3)[0]:
        R = at(f / char.fps)["head"].to_3x3().normalized() @ char.rest["head"].to_3x3().normalized().inverted()
        d = R @ Vector((0, -1, 0))
        posed[f] = np.degrees(np.arctan2(d.x, -d.y)), -np.degrees(np.arcsin(max(-1.0, min(1.0, d.z))))
    face[:, :2] = (1 - e) * face[:, :2] + e * np.stack([there[:, 1] - posed[:, 1] - out["pitch"], there[:, 0] - posed[:, 0] - out["turn"] - out["twist"]], 1)
    tr["neck"], tr["head"] = 0.4 * face, 0.6 * face
    for s, k in SIDES:
        tr["shoulder." + s] = np.stack([z, -k * out["fwd." + s], -k * out["up." + s]], 1)
    tr["hips"] = np.stack([z, out["twist"], out["roll"]], 1)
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
                    keys.append((s, m, None if c is not None and c != now.get(s, 0.0) else now.get(s, 0.0)))
            now[s] = c if c is not None else now.get(s, 0.0)
    for i, (s, m, c) in enumerate(keys):
        much, a, b = m.get("much", 0.0), m["from"], m["to"]
        if c is None or c > 0.45 or much < 0.05:  # a pose says it, or it holds something
            continue
        until = min((o["from"] for q, o, _ in keys[i + 1:] if q == s), default=1e9)
        for t, v in ((a, c), (a + 0.4 * (b - a), c + 0.14 * much), (b - 0.05, max(0.0, c - 0.05 * much)), (min(b + 0.16, max(until, b + 0.03)), c)):
            char.curl(s, t, v)
