"""Neon Dreams' navigated audience (115 Stage D): the crowd fills the stage's front from its catchment, in view.

Replaces crowd_plan.py, whose travellers could not arrive inside the song (at 1.3 m/s the stage-bound groups landed
at 92-351 s of a 70 s song). The camera sees each place for 3-15 s, so the crowd's story is local to the shots that
see it: the stage's catchment, the Garden and the foot of the Steps, 40-56 m out, seen from ~38 s to the end of the
band's dwell.

The story (the build writes the crowd block into the scene; build.py calls `apply`):

- **The front** (`aud_front`): the band spots that stand inside the front box are navigated and stay there, dancing.
  They are navigated so the arrivals avoid them rather than walk through them.
- **The arrivals** (`aud_arr0..3`): the Garden's and the Steps' own residents, plus band figures the lens cannot see
  at the stage, re-spawned on open ground in the Garden. Four distance bands, each its own group (so each has its own
  arrival clip) whose departure is timed to arrive at ~41.5 s, as the lens comes down the Steps.
- **The latecomers** (`aud_late`): twelve more of the unseen band figures run in from the Garden's east edge at 42 s.
- **The held breath** (45.5 s): every walking group holds where it is.
- **The release** (47.03 s crash): the arrivals and latecomers press 2.5 m toward the stage, into the back of the
  front box (an art choice: the crash should move the crowd, and a goto to where they already stand does not).

The stage is fenced: a wall ring 7 m round its centre (the deck is 6 m, the masts' feet 6.75 m), and every target box
keeps its nearest edge 7.5 m from the centre (the deck plus 1.5 m), so nobody is planned onto the deck.

"Choose by where the lens looks": the band figures freed to arrive are the ones with the least screen time while the
lens is at the stage (40-52 s), and the Garden spawn points are the ones with the most while the arrivals walk
(36-45 s). `check` reports both, from the baked camera, with straight-line kinematics.
"""
from __future__ import annotations

import math
import random

STAGE = (146.0, 38.0)            # the stage's centre (x, z): art/layout.json band.stage
FRONT = (-0.94, -0.342)          # the way the stage faces (x, z)
DECK_R = 6.0                     # the deck's radius
FENCE_R = 7.0                    # the wall ring round the deck (the masts' feet are at 6.75 m)
CLEAR = 1.5                      # every target box keeps this far off the deck
FENCE_BASE, FENCE_H = 121.6, 2.5
FRONT_BOX = (3.0, 6.5)           # half-extents (x, z) of the front box; the back box sits behind it
BACK_BOX = (3.5, 8.0)
BOX_GAP = 0.5
RELEASE_PRESS = 2.5              # metres the back rows press forward on the crash
ARRIVE = 41.5                    # the arrivals' target arrival (the lens is on the Steps 40-43.6 s)
STAGGER = 4.0
WALK = (1.2, 1.4)                # m/s
SPEED = sum(WALK) / 2
EARLIEST = 1.0                   # a resident further out than this departure allows stays where it is
DETOUR = 1.15                    # path length over straight-line distance
HOLD, RELEASE, LATE = 45.5, 47.03, 42.0
BANDS = 4
ARRIVALS = 48
LATECOMERS = 12
ARRIVAL_CLIPS = ["ND_Clap", "ND_Groove", "ND_Arms_up", "ND_Clap_b"]
SURFACE = {"backend": "navmesh", "bounds": 420.0, "cellSize": 0.3, "agentRadius": 0.3, "agentHeight": 1.8,
           "agentClimb": 0.45, "maxSlope": 40.0}
ASPECT = 16.0 / 9.0
SEE_DIST = 120.0


def _box_dist(c, h):
    return math.hypot(max(abs(STAGE[0] - c[0]) - h[0], 0.0), max(abs(STAGE[1] - c[1]) - h[1], 0.0))


def _place(h, clear):
    """The nearest centre along the stage's front at which an axis-aligned box keeps `clear` m off the centre."""
    d = 0.0
    while True:
        c = (STAGE[0] + FRONT[0] * d, STAGE[1] + FRONT[1] * d)
        if _box_dist(c, h) >= clear:
            return [round(c[0], 3), round(c[1], 3)]
        d += 0.05


def boxes():
    front = _place(FRONT_BOX, DECK_R + CLEAR)
    back = [round(front[0] - FRONT_BOX[0] - BACK_BOX[0] - BOX_GAP, 3), front[1]]
    press = [round(back[0] + RELEASE_PRESS, 3), back[1]]
    for c, h in ((front, FRONT_BOX), (back, BACK_BOX), (press, BACK_BOX)):
        assert _box_dist(c, h) >= DECK_R + CLEAR - 1e-6, "a target box reaches the deck"
    return {"front": (front, FRONT_BOX), "back": (back, BACK_BOX), "press": (press, BACK_BOX)}


def _area(c, h):
    return {"center": [c[0], c[1]], "halfExtents": [h[0], h[1]]}


def _inside(p, c, h, margin=0.0):
    return abs(p[0] - c[0]) <= h[0] + margin and abs(p[2] - c[1]) <= h[1] + margin


def fence():
    n = 24
    pts = [[round(STAGE[0] + FENCE_R * math.cos(2 * math.pi * k / n), 3),
            round(STAGE[1] + FENCE_R * math.sin(2 * math.pi * k / n), 3)] for k in range(n + 1)]
    return {"points": pts, "thickness": 0.3, "height": FENCE_H, "base": FENCE_BASE}


def _seen(cam, p, t):
    eye, aim, _roll, fov = cam(t)
    v = [p[i] - eye[i] for i in range(3)]
    z = sum(v[i] * aim[i] for i in range(3))
    if z <= 0.5 or z > SEE_DIST:
        return False
    r = [aim[2], 0.0, -aim[0]]
    rl = math.hypot(r[0], r[2]) or 1.0
    r = [r[0] / rl, 0.0, r[2] / rl]
    u = [r[1] * aim[2] - r[2] * aim[1], r[2] * aim[0] - r[0] * aim[2], r[0] * aim[1] - r[1] * aim[0]]
    ty = math.tan(math.radians(fov) / 2)
    x = sum(v[i] * r[i] for i in range(3)) / z
    y = sum(v[i] * u[i] for i in range(3)) / z
    return abs(y) <= ty and abs(x) <= ty * ASPECT


def screen_time(cam, p, t0, t1, dt=0.1):
    q = [p[0], p[1] + 1.0, p[2]]
    n = int(round((t1 - t0) / dt))
    return round(sum(dt for k in range(n) if _seen(cam, q, t0 + k * dt)), 2)


def _walk_time(cam, a, b, t0, speed):
    """Seconds in frame of a straight walk a -> b leaving at t0."""
    d = math.hypot(b[0] - a[0], b[1] - a[1]) * DETOUR
    dur = d / speed
    n = max(1, int(dur / 0.1))
    s = 0.0
    for k in range(n):
        u = k / n
        p = [a[0] + (b[0] - a[0]) * u, 122.6, a[1] + (b[1] - a[1]) * u]
        s += 0.1 if _seen(cam, [p[0], p[1] + 1.0, p[2]], t0 + u * dur) else 0.0
    return round(s, 2)


def plan(pop, cam):
    """Who is navigated, where they start and when they leave. Deterministic (seeded)."""
    rnd = random.Random(2152)
    bx = boxes()
    spots = pop["spots"]
    band = sorted([s for s in spots if s["district"] == "band"], key=lambda s: s["id"])
    fc, fh = bx["front"]
    bc, bh = bx["back"]
    front = [s["id"] for s in band if _inside(s["pos"], fc, fh, 1.0)]
    in_back = [s["id"] for s in band if s["id"] not in front and _inside(s["pos"], bc, bh, 1.0)]
    # the band figures the lens sees least while it is at the stage are freed to arrive
    rest = [s for s in band if s["id"] not in front and s["id"] not in in_back]
    seen = {s["id"]: screen_time(cam, s["pos"], 40.0, 52.0) for s in rest + [s for s in band if s["id"] in in_back]}
    # the Garden's and the Steps' own figures walk too, when they are near enough to arrive in time
    near = lambda p: ARRIVE - math.hypot(p[0] - bx["back"][0][0], p[2] - bx["back"][0][1]) * DETOUR / SPEED \
        - STAGGER >= EARLIEST
    residents = [s for s in spots if s["district"] in ("garden", "steps") and near(s["pos"])]
    stay = [s for s in spots if s["district"] in ("garden", "steps") and not near(s["pos"])]
    n_free = in_back + [s["id"] for s in sorted(rest, key=lambda s: (seen[s["id"]], s["id"]))]
    n_spawn = max(0, ARRIVALS - len(residents))
    freed = n_free[:n_spawn + LATECOMERS]
    # spawn points: open ground round the Garden's and the Steps' own spots (x < 125: west of the stage), at least
    # 1.2 m from every figure that stands still, ranked by how long the lens sees the walk from them
    taken = [s["pos"] for s in spots if s["district"] not in ("garden", "steps") and s["id"] not in front
             and s["id"] not in freed]
    taken += [s["pos"] for s in residents + stay]
    cands = []
    for s in residents:
        q = s["pos"]
        if q[0] >= 125.0 or not near(q):
            continue
        for ring in (1.6, 2.6, 3.6):
            for k in range(8):
                a = 2 * math.pi * k / 8 + rnd.uniform(-0.3, 0.3)
                cands.append([q[0] + ring * math.cos(a), q[1], q[2] + ring * math.sin(a)])
    target = bc
    ranked = []
    for p in cands:
        d = math.hypot(p[0] - target[0], p[2] - target[1])
        t0 = ARRIVE - d * DETOUR / SPEED - STAGGER / 2
        ranked.append((-_walk_time(cam, (p[0], p[2]), target, t0, SPEED), round(d, 2), p))
    ranked.sort(key=lambda x: (x[0], x[1]))
    spawns = []
    for _, _, p in ranked:
        if len(spawns) >= n_spawn:
            break
        if all(math.hypot(p[0] - q[0], p[2] - q[2]) >= 1.2 for q in taken + spawns):
            spawns.append(p)
    late = []
    gx, gz = 115.0, 27.0   # the Garden's east edge
    tries = 0
    while len(late) < LATECOMERS and tries < 2000:
        tries += 1
        p = [gx + rnd.uniform(-3.0, 3.0), 122.6, gz + rnd.uniform(-5.0, 5.0)]
        if all(math.hypot(p[0] - q[0], p[2] - q[2]) >= 1.2 for q in taken + spawns + late):
            late.append(p)
    walkers = [("alien_" + s["id"], s["pos"], s["id"]) for s in residents]
    walkers += [("alien_" + sid, p, sid) for sid, p in zip(freed[:n_spawn], spawns)]
    walkers.sort(key=lambda w: math.hypot(w[1][0] - bc[0], w[1][2] - bc[1]))
    per = max(1, len(walkers) // BANDS)
    bands = []
    for b in range(BANDS):
        mem = walkers[b * per:(b + 1) * per] if b < BANDS - 1 else walkers[b * per:]
        dmean = sum(math.hypot(w[1][0] - bc[0], w[1][2] - bc[1]) for w in mem) / max(1, len(mem))
        at = round(ARRIVE - dmean * DETOUR / SPEED - STAGGER / 2, 2)
        bands.append({"members": mem, "distance": round(dmean, 1), "at": max(0.0, at)})
    return {
        "boxes": bx, "front": ["alien_" + sid for sid in front], "bands": bands,
        "late": [("alien_" + sid, p, sid) for sid, p in zip(freed[n_spawn:n_spawn + LATECOMERS], late)],
        "seen_at_stage": {sid: seen.get(sid) for sid in freed},
    }


def apply(doc, tracks, actors, pop, cam):
    """Write the crowd block into the scene; the navigated nodes lose their tracks and sequence cues. Returns
    (tracks, report)."""
    pl = plan(pop, cam)
    nodes = {n["name"]: n for n in doc["nodes"]}
    face = [STAGE[0], STAGE[1]]
    fc, fh = pl["boxes"]["front"]
    bc, bh = pl["boxes"]["back"]
    pc, ph = pl["boxes"]["press"]
    groups, schedule, members = [], [], {}

    def group(name, idle, speed=WALK, seed=1):
        groups.append({"name": name, "radius": 0.32, "speed": [speed[0], speed[1]], "speedBuckets": 3,
                       "maxSpeed": max(1.8, speed[1] + 0.4), "neighbourDist": 3.0, "maxNeighbours": 10,
                       "timeHorizon": 2.0, "turnRate": 5.0, "seed": seed,
                       "clips": {"idle": idle, "walk": "Walking", "run": "Running"}})
        members[name] = []

    def enlist(name, node, pos=None):
        n = nodes.get(node)
        if n is None:
            return
        n.setdefault("animation", {})["crowd"] = name
        if pos is not None:
            n["position"] = [round(pos[0], 3), round(pos[1], 3), round(pos[2], 3)]
        members[name].append(node)

    group("aud_front", "ND_Sway", seed=31)
    for node in pl["front"]:
        enlist("aud_front", node)
    schedule.append({"at": 0.0, "group": "aud_front", "command": "goto", "area": _area(fc, fh), "policy": "spread",
                     "arriveRadius": 0.4, "face": face})
    walking = []
    for b, band in enumerate(pl["bands"]):
        name = "aud_arr%d" % b
        group(name, ARRIVAL_CLIPS[b % len(ARRIVAL_CLIPS)], seed=40 + b)
        for node, pos, sid in band["members"]:
            enlist(name, node, pos if sid.startswith("band") else None)   # residents start where they stand
        schedule.append({"at": band["at"], "group": name, "command": "goto", "area": _area(bc, bh),
                         "policy": "spread", "arriveRadius": 0.4, "face": face, "stagger": STAGGER})
        walking.append(name)
    group("aud_late", "ND_Cheer", speed=(3.0, 3.4), seed=49)
    for node, pos, _ in pl["late"]:
        enlist("aud_late", node, pos)
    schedule.append({"at": LATE, "group": "aud_late", "command": "goto", "area": _area(bc, bh), "policy": "spread",
                     "arriveRadius": 0.5, "face": face, "stagger": 2.0})
    walking.append("aud_late")
    for g in walking:
        schedule.append({"at": HOLD, "group": g, "command": "hold"})
        schedule.append({"at": RELEASE, "group": g, "command": "goto", "area": _area(pc, ph), "policy": "spread",
                         "arriveRadius": 0.5, "face": face, "stagger": 0.6})
    schedule.sort(key=lambda s: (s["at"], s["group"]))
    navigated = {m for v in members.values() for m in v}
    tracks = [t for t in tracks if not (t["target"].startswith("nodes/") and t["target"].split("/")[1] in navigated)]
    actors[:] = [a for a in actors if a.get("node") not in navigated]
    for name in navigated:
        nodes[name]["animation"].pop("state", None)
    doc["crowd"] = {"surface": dict(SURFACE), "walls": [fence()], "pathsPerStep": 8, "threads": 4,
                    "groups": groups, "schedule": schedule}
    report = {
        "members": {k: len(v) for k, v in members.items()},
        "departures": {("aud_arr%d" % b): {"at": band["at"], "distance_m": band["distance"]}
                       for b, band in enumerate(pl["bands"])},
        "boxes": {k: {"center": c, "halfExtents": list(h), "clear_of_deck_m": round(_box_dist(c, h) - DECK_R, 2)}
                  for k, (c, h) in pl["boxes"].items()},
        "freed_band_figures_seen_at_stage_s": pl["seen_at_stage"],
        "arrivals_seen_walking_s": {
            node: _walk_time(cam, (pos[0], pos[2]), bc, band["at"], SPEED)
            for band in pl["bands"] for node, pos, _ in band["members"]},
    }
    return tracks, report
