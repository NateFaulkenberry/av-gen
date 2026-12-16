"""Neon Dreams iteration 17 (owner msg 258: "use our UFO asset and shoot some UFOs across the sky at various points in the
video", arrows at 11.58 s sweeping left to right across the upper sky).

The craft is AV Gen's own `assets/imported/ufo.gltf` (flexunit, CC0 1.0; assets/imported/ATTRIBUTION.md) -- referenced
from the repository, not copied. Its root carries a x100 scale and the Z-up to Y-up turn, so a node scale of 0.1 is a
46 m saucer.

Five fly-bys (FLYBYS), each a fast, smooth arc across the upper sky: a straight chord through the frame at the middle
second, bowed up in its middle, crossed in 2-3 s (300-550 m/s). Each is placed where the lens looks at its middle
second; the chord's height in the picture and its distance are searched (like the fireworks' sites, nd_fireworks) for
the line of sight clear of cloud (CloudModel) and the town's boxes over the whole crossing, and the craft at least
CLEAR_ABOVE m over the local cloud tops. Three are timed to the music: the Moog's phrases at 19.32 and 25.98 s, and
the pair over the Condensery after the 58.97 s shell has fallen. (The Quay, 30-44 s, and the band and the plug, 44-58 s,
were searched too: a street's slit of sky and a turning lens kept a crossing in the picture under half its time.)

Each craft: the saucer (banked into its turn), a point light under it that lights the cloud tops it skims, a halo of
soft additive light round its underside and, for the ones with `trail`, a trail of sparks drawn over the clouds
(ADR-2127). A particle system spawns where its emitter is at each step, so a craft crossing 15 m a frame would leave
dots: the trail's sparks leave along the travel at 0..v and stop within ~3 steps (drag 10 at 30 fps: the velocity keeps
two thirds a step), filling each step's gap.
Everything is a timeline track keyed every frame: deterministic, a seek draws what a play draws.

it19 (owner msg 283): "remove UFO trail" -- no trails; "the glowing underneath the UFOs looks a little CG" -- the halo
sprites are gone and the asset's flat light-grey belly disc (lit by a 9000 point light 8 m under it, it read as a
white plate) is covered by a modelled belly (meshes/vehicles/ufo_belly_<colour>.glb, blender/nd_ufo_belly.py): a
gunmetal plate, a ring of small emissive panels, a dim frosted lens and a thin rim strip, so the light comes from
fittings in the hull; the point light (BELLY_LIGHT) sits well under the craft, a quarter as strong, lighting the cloud
tops it skims, not the hull. "this UFO disappears before it's fully off screen" (63.4 s) -- the chord is extended at
both ends, frame by frame against the lens at that second, until the whole saucer is out of the picture (extend()).

2026-12-16 (owner: "add the same gravity wave effect to the UFOs as is in glowmere valley ... visual warp of the
geometry around the craft to make it look like its bending physical space around it", and "the UFO animations should
roughly match the timings of the cloud diving synth track"): the fly-bys are no longer placed by hand. There is one
per Cloud Diving note (CLOUD_NOTES, measured on the stem), entering the picture on the note and crossing for about
as long as it sounds: the three-second chords over the pier, a glimpse over the Quay, none on the legato note under
the band, the shorter notes of the climb, and a fast dash on each of the last four chord stabs. A note whose craft
the town or the cloud would hide is left without one (SKIP_BELOW). Each craft carries Glowmere Valley's spacetime
warp (WARP, the engine's Space Warp, breathing with the stem) and releases a ripple on its note (RIPPLE, the
engine's Shockwave, as the band's kick fronts), left where the craft was. A craft is hidden outside its crossing.

2026-12-16 round 2 (owner's notes on the first clips): the warp "too strong, subtle is fine" -- it hugs the craft
now (about 1.4 saucers wide, a saucer high; WARP_SHAPE) and bends about an eighth as far; the per-note ripple is gone
(it could only be left behind the craft, a ring bigger than the warp). No craft in the Quay ("too busy"). The pier's
crossings span the whole note and enter the picture a beat after it starts (DELAY); the stabs stay on their notes.
"""
from __future__ import annotations

import math

import numpy as np

import nd_fireworks as NFW

UFO_ASSET = "../../../assets/imported/ufo.gltf"   # from the scene folder
RADIUS = 2.3 * 100.0                               # m at node scale 1 (the glTF root's x100)
CLEAR_ABOVE = 40.0

# The Cloud Diving stem's notes (owner, 2026-12-16: "the UFO animations should roughly match the timings of the
# cloud diving synth track ... the UFO animation represents this part of the music"). Measured on the stem
# (assets/audio/stems/sabertooth/Cloud Diving.wav, the owner's bounce): the RMS in 10 ms frames, each onset the
# frame of steepest rise (20 ms) in the silence before the note, the release where the level falls 15 dB under the
# note's peak. Every note swells for ~0.55 s to its peak.
#   (onset s, release s, section)
CLOUD_NOTES = [
    (2.79, 5.69, "pier"), (8.41, 11.37, "pier"), (14.01, 16.97, "pier"), (19.61, 22.66, "pier"),
    (25.25, 28.14, "pier"),
    (30.83, 33.76, "quay"), (36.50, 39.48, "quay"), (42.08, 45.16, "quay"),
    (47.70, 53.45, "band"),                        # the legato note under the band: no craft (owner: ignore it)
    (54.09, 55.47, "rise"), (58.91, 60.50, "rise"),
    (63.15, 63.82, "stab"), (64.14, 64.74, "stab"), (65.26, 66.06, "stab"), (67.61, 68.29, "stab"),
]
# A craft per note in the sections that have one (round 2, owner: "no UFO in the quay", and none on the band's legato
# note). Each is in the picture for the whole note (round 2: "make each crossing last the whole Cloud Diving note"):
# from its onset plus DELAY[section] to its release. A crossing is in the picture for about IN_FRAME of its time
# (the chord runs 1.25 half-widths past either edge), so it lasts the window over IN_FRAME and is centred on it.
# The pier's sustained chords enter a beat late (one quarter at 85.49 BPM; the chord has swelled to its peak by
# then); the four closing stabs stay on their onsets. The climb's craft (owner, round 2: "feels early ... enter about
# a beat later ... and cross the sky a little faster") enters a beat late too and crosses in CROSS["rise"] s (the
# round-2 crossing was 2.0 s), so it is in the picture for about IN_FRAME of that from its entry, past the release.
SECTIONS = ("pier", "rise", "stab")
BEAT = 0.7018
DELAY = {"pier": BEAT, "rise": BEAT}
CROSS = {"rise": 1.6}
IN_FRAME = 0.8
# The four closing stabs are the film's fast fly-bys: near enough to read as a dash past the lens, not a speck
NEAR = {"stab": (200.0, 260.0, 340.0)}
STYLE = [   # (direction, saucer diameter m, glow colour), in turn
    (1, 46.0, [0.35, 0.85, 1.0]), (-1, 34.0, [1.0, 0.45, 0.9]), (1, 30.0, [0.6, 1.0, 0.7]),
    (-1, 40.0, [1.0, 0.7, 0.35]), (1, 38.0, [1.0, 0.45, 0.9]), (-1, 44.0, [0.35, 0.85, 1.0]),
]


def flybys(notes=CLOUD_NOTES):
    out = []
    for onset, release, sec in notes:
        if sec not in SECTIONS:
            continue
        d, diam, glow = STYLE[len(out) % len(STYLE)]
        enter = onset + DELAY.get(sec, 0.0)
        dur = CROSS.get(sec, round((release - enter) / IN_FRAME, 3))
        out.append({"t": round(enter + 0.5 * IN_FRAME * dur, 3), "dur": dur, "dir": d, "diam": diam, "glow": glow,
                    "n": 1, "note": onset, "enter": round(enter, 3), "release": release, "section": sec})
    return out


FLYBYS = flybys()
# The bend round each craft: Glowmere Valley's "Spacetime warp" (tools/gv3/cast.py CRAFT_WARP), the engine's Space
# Warp -- a lens pull, a bow wave along the flight and a slow curl, the saucer itself crisp. Its strength breathes with
# the Cloud Diving stem's level (the analysis's 30 fps envelope): WARP_FLOOR of it while the craft is in the sky, the
# rest on the note. No edge glow: Glowmere's faint halo read here as a teal smudge trailing each craft.
# Round 2 (owner: "too strong, subtle is fine", a field about 1.4 saucers wide hugging the craft). On the saucer itself
# the field's radius is a multiple of its bounding box's half-diagonal, at least that half-diagonal, and dead inside
# it -- 0.72 to 0.95 diameters as the craft yaws, so the bend always began outside a 1.4-saucer ellipse. The warp's
# owner is now a lens node (a group with nothing drawn, so the radius is WARP_SHAPE's metres): `radius` x the diameter
# across the flight, x (1 + velocityStretch) along it -- 0.48 x 0.72 diameters from the centre, the bend peaking near
# the hull's rim (falloff) and gone at the field's edge. The lens node rides the camera's line through the hull's
# middle, WARP_SHAPE["behind"] diameters past it: the same place in the picture, and the hull nearer the lens than the
# field's lens plane, so the hull is never bent. The peak bend is about an eighth of round 1's.
WARP = {"strength": 0.7, "radius": 1.0, "radialWeight": 0.5, "bowWeight": 0.6,
        "swirl": 0.08, "turbulence": 0.12, "chroma": 0.04, "rimColor": [0.55, 0.85, 1.0], "rimIntensity": 0.0,
        "falloff": 0.6, "edgeSoftness": 0.45, "velocityStretch": 0.5, "speedForFull": 18.0,
        "turbulenceScale": 2.0, "turbulenceSpeed": 0.35, "rimWidth": 0.4,
        "offsetX": 0.0, "offsetY": 0.0, "offsetZ": 0.0}
WARP_SHAPE = {"radius": 0.48, "middle": 0.13, "behind": 0.5}   # x diameter; middle: the hull's centre over its origin
WARP_FLOOR = 0.55
LOW_SKY = 0.25      # the placement's pull toward fy 0.4 (see place)
SKIP_BELOW = 0.15   # a craft seen under this share of its crossing is left out (its note has no craft)
# The warp fades out as its craft comes near the lens (none within WARP_NEAR[0] field radii of it, full from
# WARP_NEAR[1]): a field round the lens bends the whole frame.
WARP_NEAR = (1.2, 2.5)
BELLY = {(0.35, 0.85, 1.0): "cyan", (1.0, 0.45, 0.9): "pink", (0.6, 1.0, 0.7): "green", (1.0, 0.7, 0.35): "amber"}
BELLY_ASSET = "../meshes/vehicles/ufo_belly_%s.glb"
BELLY_LIGHT = {"intensity": 2200.0, "range": 120.0, "below": 0.7}   # x 9000 / 0.25 diam before
EXTEND_MAX = 8.0   # s added at most at either end


def _track(target, keys):
    return {"target": target, "component": -1, "enabled": True, "timeBase": "seconds", "mode": "replace",
            "loopLength": 0.0, "keys": keys}


def _frame(cam_at, t):
    eye, d, _roll, fov = cam_at(t)
    rgt = np.array([-d[2], 0.0, d[0]])
    rgt /= np.linalg.norm(rgt) or 1.0
    d = np.array(d, float)
    up = np.cross(rgt, d)
    tv = math.tan(math.radians(fov) * 0.5)
    return np.array(eye, float), d, rgt, up, tv


def path(cam_at, f, fy, dist, lane=0.0):
    """The chord's points (every frame of the crossing) for a height fy in the picture (of the half-height) at the
    middle second and a distance dist: from 1.25 half-widths off one side to 1.25 off the other, bowed up 0.08 of
    the half-height's span in the middle; `lane` shifts a wingman back and down."""
    t0 = f["t"] - 0.5 * f["dur"]
    eye, d, rgt, up, tv = _frame(cam_at, f["t"])
    th = tv * 16.0 / 9.0
    centre = eye + dist * (d + fy * tv * up)
    half = 1.25 * th * dist
    bow = 0.08 * tv * dist
    pts, n = [], int(round(f["dur"] * 30.0))
    for i in range(n + 1):
        u = i / n
        s = f["dir"] * (2.0 * u - 1.0)
        p = centre + rgt * (half * s - f["dir"] * lane * 1.6) + up * (bow * (1.0 - (2.0 * u - 1.0) ** 2) - lane * 0.5)
        pts.append((round(t0 + f["dur"] * u, 4), p))
    return pts


def score(cam_at, pts, clouds, boxes, diam, tau_max=0.3, top=0.8):
    """(seen frames / frames, haze): a frame counts when the craft is in the picture, the sight line clear of cloud
    (tau <= tau_max) and of the town's boxes; haze sums what is in the way."""
    seen, haze, inframe = 0, 0.0, 0
    for k, (t, p) in enumerate(pts[::3]):
        eye, fx, fy = NFW._view(cam_at, t, list(p))
        if fx > 0.95 or fy > top:   # the whole saucer in the picture, not its belly under the top edge
            continue
        inframe += 1
        tau = clouds.tau(eye, list(p)) if clouds else 0.0
        cut = False
        if boxes is not None and len(boxes[0]):
            le = NFW._local(boxes, eye)   # a box round the lens is the street it flies down, not a wall
            out = ~((boxes[3] <= le).all(1) & (le <= boxes[4]).all(1))
            cut = NFW._hits_boxes(eye, list(p), boxes, out)
        haze += min(tau, 5.0) + (2.0 if cut else 0.0)
        if tau <= tau_max and not cut:
            seen += 1
    n = max(len(pts[::3]), 1)
    return seen / n, haze / n, inframe / n


def place(cam_at, f, clouds, boxes):
    """The chord's height in the picture and distance with the most of the crossing seen, the least haze, and the
    craft CLEAR_ABOVE m over the cloud tops under its path."""
    best = None
    for fy in (0.25, 0.32, 0.4, 0.48, 0.56, 0.64, 0.72):   # the whole saucer in the picture
        for dist in NEAR.get(f["section"], (260.0, 340.0, 420.0, 520.0, 650.0, 800.0)):
            pts = path(cam_at, f, fy, dist)
            mid = pts[len(pts) // 2][1]
            over = min(p[1] - clouds.top_near(p[0], p[2], 40.0) for _, p in pts[::6]) if clouds else 1e9
            s, haze, inf = score(cam_at, pts, clouds, boxes, f["diam"])
            # 2026-12-16: low in the sky, where the warp has the skyline, the cloud tops and the shells behind the
            # craft to bend (over the empty starfield at the top of the frame there is nothing for it to move)
            val = (s - 0.3 * haze - (1.0 if over < CLEAR_ABOVE else 0.0) - 0.0004 * dist
                   - LOW_SKY * abs(fy - 0.4))
            if best is None or val > best[0]:
                best = (val, fy, dist, s, haze, over, inf, mid)
    return best


def _in_picture(cam_at, t, p, diam):
    """Any of the saucer (its disc's reach, diam / 2 round the centre) inside the frame at t."""
    s = NFW._screen(cam_at, t, list(p))
    if s is None:
        return False
    x, y, z, tv = s
    r = 0.75 * diam / (z * tv)   # half-heights, half again over the half-diameter (the bank, the dome, motion blur)
    if diam / (z * tv) * 540.0 < 5.0:   # under 5 px across at 1080: gone into the distance
        return False
    return abs(x) - r < 16.0 / 9.0 and abs(y) - r < 1.0


def extend(cam_at, pts, diam):
    """it19 (msg 283: "this UFO disappears before it's fully off screen"): the crossing carried on along its end
    tangents, a frame at a time, until the whole saucer is out of the picture at that second (at most EXTEND_MAX s
    either side)."""
    step = 1.0 / 30.0
    (ta, pa), (ta2, pa2) = pts[0], pts[1]
    (tb, pb), (tb2, pb2) = pts[-1], pts[-2]
    va = (pa2 - pa) / (ta2 - ta)   # forward, as vb
    vb = (pb - pb2) / (tb - tb2)
    head, tail = [], []
    for out, (t, p, v, sgn) in ((head, (ta, pa, va, -1.0)), (tail, (tb, pb, vb, 1.0))):
        clear = 0   # it19 render check: out of the picture for six frames running (a sliver showed at the edge)
        while clear < 6 and abs(t - (ta if sgn < 0 else tb)) < EXTEND_MAX:
            t, p = t + sgn * step, p + sgn * v * step
            out.append((round(t, 4), p))
            clear = 0 if _in_picture(cam_at, t, p, diam) else clear + 1
    return head[::-1] + pts + tail


def _cloud_level():
    """The Cloud Diving stem's level, 30 a second, 0..1 (audio/sabertooth_events.json, the analysis every other
    system reads)."""
    import json
    import os
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "audio", "sabertooth_events.json")
    with open(path) as f:
        return json.load(f)["stems"]["cloud"]["level30"]


def _level_at(level, t):
    x = max(0.0, t * 30.0)
    i = min(int(x), len(level) - 2)
    u = min(x - i, 1.0)
    return level[i] * (1.0 - u) + level[i + 1] * u


def build(cam_at, clouds_doc=None, layout=None, kit=None):
    """(nodes, lights, tracks, info); info["effects"] are the scene's effects (a warp per craft)."""
    clouds = NFW.CloudModel(clouds_doc) if clouds_doc else None
    boxes = NFW.occluders(layout, kit) if (layout and kit) else None
    level = _cloud_level()
    nodes, lights, tracks, info, effects = [], [], [], [], []
    for k, f in enumerate(FLYBYS):
        val, fy, dist, s, haze, over, inf, _mid = place(cam_at, f, clouds, boxes)
        row = {"note": f["note"], "enter": f["enter"], "release": f["release"], "section": f["section"],
               "t": f["t"], "dur": f["dur"], "fy": fy,
               "dist": dist, "seen": round(s, 2), "haze": round(haze, 3),
               "over_cloud": round(float(min(over, 9999.0)), 1), "in_frame": round(inf, 2), "life": []}
        if row["seen"] < SKIP_BELOW:   # nothing of it would be seen: no craft for this note
            row["skipped"] = True
            info.append(row)
            continue
        info.append(row)
        for j in range(f["n"]):
            name = "ufo%d%s" % (k, "abc"[j])
            core = path(cam_at, f, fy, dist, lane=j * f["diam"] * 1.4)
            pts = extend(cam_at, core, f["diam"])
            t0, t1 = pts[0][0], pts[-1][0]
            row["life"].append([t0, t1, _in_picture(cam_at, t0, pts[0][1], f["diam"]),
                                _in_picture(cam_at, t1, pts[-1][1], f["diam"])])
            vel = (core[-1][1] - core[0][1]) / (core[-1][0] - core[0][0])
            fwd = vel / float(np.linalg.norm(vel))
            yaw = math.degrees(math.atan2(-fwd[2], fwd[0]))
            bank = -10.0 * f["dir"]
            scale = f["diam"] / (2.0 * RADIUS)
            # Hidden outside its crossing, held at the crossing's ends: the warp and the ripple draw nothing round a
            # hidden owner (ADR-983), and the first frame shown reads no jump as flight (a craft parked 3 km down,
            # as before, read as a 90 km/s climb on that frame and stretched its warp upright)
            first = [round(v, 2) for v in pts[0][1]]
            last = [round(v, 2) for v in pts[-1][1]]
            pk = [{"time": 0.0, "value": first, "interp": "step"}]
            pk += [{"time": t, "value": [round(v, 2) for v in p], "interp": "linear"} for t, p in pts]
            pk += [{"time": round(t1 + 0.002, 4), "value": last, "interp": "step"}]
            vis = [{"time": 0.0, "value": [0.0], "interp": "step"},
                   {"time": round(t0, 4), "value": [1.0], "interp": "step"},
                   {"time": round(t1 + 0.002, 4), "value": [0.0], "interp": "step"}]
            # a spin about its axis while it crosses (a saucer turns), at the it17 rate over the longer life
            spin = 140.0 * f["dir"] * (t1 - t0) / f["dur"]
            rot = [{"time": round(t0, 4), "value": [0.0, round(yaw, 2), round(bank, 2)], "interp": "linear"},
                   {"time": round(t1, 4), "value": [0.0, round(yaw + spin, 2), round(bank, 2)], "interp": "linear"}]
            belly = name + "_belly"   # it19 (msg 283): the lit fittings under the hull (the asset's own disc covered)
            for nm, asset in ((name, UFO_ASSET), (belly, BELLY_ASSET % BELLY[tuple(f["glow"])])):
                nodes.append({"name": nm, "kind": "gltf", "asset": asset, "position": first, "visible": False,
                              "rotation": [0.0, round(yaw, 2), round(bank, 2)], "scale": [round(scale, 4)] * 3})
                tracks.append(_track("nodes/%s/position" % nm, pk))
                tracks.append(_track("nodes/%s/rotation" % nm, rot))
                tracks.append(_track("nodes/%s/visible" % nm, vis))
            drop = BELLY_LIGHT["below"] * f["diam"]
            under = [{"time": k2["time"], "value": [k2["value"][0], round(k2["value"][1] - drop, 2),
                                                    k2["value"][2]], "interp": k2["interp"]} for k2 in pk]
            light = name + "_glow"
            lights.append({"name": light, "type": "point", "position": first, "color": f["glow"], "intensity": 0.0,
                           "range": BELLY_LIGHT["range"], "castsShadow": False, "volumetric": 0.0})
            tracks.append(_track("lights/%s/position" % light, under))
            tracks.append(_track("lights/%s/intensity" % light, [
                {"time": 0.0, "value": 0.0, "interp": "step"},
                {"time": round(t0, 4), "value": BELLY_LIGHT["intensity"], "interp": "step"},
                {"time": round(t1, 4), "value": 0.0, "interp": "step"}]))
            # the warp round the saucer (Glowmere's), breathing with the note, owned by its lens node (WARP_SHAPE)
            lens = name + "_lens"
            field = WARP_SHAPE["radius"] * f["diam"]
            lk, wk = [], []
            for t, p in pts:
                eye = np.array(cam_at(t)[0], float)
                mid = p + np.array([0.0, WARP_SHAPE["middle"] * f["diam"], 0.0])
                ray = mid - eye
                dist_lens = float(np.linalg.norm(ray))
                at = mid + ray / (dist_lens or 1.0) * WARP_SHAPE["behind"] * f["diam"]
                lk.append({"time": t, "value": [round(v, 2) for v in at], "interp": "linear"})
                near = (dist_lens / field - WARP_NEAR[0]) / (WARP_NEAR[1] - WARP_NEAR[0])
                near = min(max(near, 0.0), 1.0)
                gate = near * near * (3.0 - 2.0 * near)
                wk.append({"time": round(t, 4), "value": round(WARP["strength"] * gate * (
                    WARP_FLOOR + (1.0 - WARP_FLOOR) * _level_at(level, t)), 4), "interp": "linear"})
            lk = ([{"time": 0.0, "value": lk[0]["value"], "interp": "step"}] + lk
                  + [{"time": round(t1 + 0.002, 4), "value": lk[-1]["value"], "interp": "step"}])
            nodes.append({"name": lens, "kind": "group", "position": lk[0]["value"], "visible": False,
                          "rotation": [0.0, 0.0, 0.0], "scale": [1.0, 1.0, 1.0]})
            tracks.append(_track("nodes/%s/position" % lens, lk))
            tracks.append(_track("nodes/%s/visible" % lens, vis))
            wid = name + "_warp"
            effects.append({"id": wid, "name": "spacetime warp %s" % name, "type": "spaceWarp",
                            "owner": {"kind": "entity", "name": lens}, "enabled": True, "order": 30 + k,
                            "activation": "always", "timing": {"fadeIn": 0.0, "fadeOut": 0.0},
                            "parameters": dict(WARP, radius=round(field, 2))})
            tracks.append(_track("fx/%s/strength" % wid, wk[::2] + [wk[-1]]))
    return nodes, lights, tracks, {"flybys": info, "effects": effects}
