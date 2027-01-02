#!/usr/bin/env python3
"""Musical Geography: assemble the scene and the project from look.py (art direction) and world.py (the land).

    python3 tests/fixtures/beat-terrain/build.py [--state day|sunset|night|dawn] [--interim]
                                                [--camera low|reveal|land|bay|topdown|overview] [--out DIR]

--state      the palette state: pins DayNight's phase there, and bakes that state's terrain colours into the tile
             program (until request 1972 makes them curves).
--interim    the pre-generator stand-in (world.interim_nodes) instead of the "tiles" rings.
--camera     a still camera for look development (the flight comes in Phase 5).

Writes <out>/musical-geography.scene.json and <out>/musical-geography.json (both gitignored). Pure Python.
"""
from __future__ import annotations

import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import look   # noqa: E402
import world  # noqa: E402
import arc    # noqa: E402

# Still cameras for look development (engine axes, y up, north = -z). The camera's y and the target's y are ABOVE THE
# GROUND there (terrain_mirror) when "ground" is set. The seed-3 world: a deep bay at the origin opening south, a
# ridge on its west shore, hills to the north-west and north-east (terrain_mirror.py --map).
CAMERAS = {
    "low": {"position": [60.0, 4.0, -300.0], "target": [40.0, -6.0, -700.0], "fov": 50.0},          # over the bay
    "reveal": {"position": [-900.0, 90.0, 300.0], "target": [-200.0, 0.0, -350.0], "fov": 36.0, "ground": True},
    "land": {"position": [-120.0, 7.0, -640.0], "target": [-420.0, 0.0, -880.0], "fov": 40.0, "ground": True},
    "bay": {"position": [60.0, 60.0, -250.0], "target": [-150.0, 0.0, -800.0], "fov": 40.0},
    "topdown": {"position": [-60.0, 150.0, -640.0], "target": [-60.0, 0.0, -641.0], "fov": 40.0, "ground": True},
    "overview": {"position": [0.0, 900.0, 0.5], "target": [0.0, 0.0, 0.0], "fov": 70.0},
    # CP-A composed candidates (frame_preview.py): less sky; the reveal frames coast, hills and path; the coast view
    # sets land against sea
    "revealC": {"position": [60.0, 120.0, -430.0], "target": [-118.0, 0.0, -668.0], "fov": 36.0},
    "coastC": {"position": [-380.0, 22.0, 120.0], "target": [-700.0, -40.0, -260.0], "fov": 40.0},
    "valleyC": {"position": [190.0, 95.0, -400.0], "target": [300.0, -40.0, -800.0], "fov": 36.0},
    "lowC": {"position": [-60.0, 25.0, -600.0], "target": [-330.0, -8.0, -860.0], "fov": 40.0, "ground": True},  # ~25 m up
    "nightC": {"position": [-60.0, 45.0, -560.0], "target": [-330.0, -30.0, -870.0], "fov": 40.0},
}


# Ambient-occlusion fade band per view, metres (engineering's suggestion): the reveal's near ground starts 200 m out.
AO_BANDS = {"revealC": (200.0, 420.0), "valleyC": (120.0, 300.0)}


def camera(name):
    c = dict(CAMERAS[name])
    if c.pop("ground", False):
        import numpy as np
        import terrain_mirror
        for key in ("position", "target"):
            x, y, z = c[key]
            h = float(terrain_mirror.tile_sample(world.TILES, np.array([x]), np.array([z]))["height"][0])
            c[key] = [x, round(h + y, 2), z]
    return c


TILE_SCALE = 4.0   # owner, 2026-11-09: 4 m tiles (--tile-scale overrides)


# ---- the CP-B flight (ADR-1956), in metres: bay -> low over the moving sea -> up the river valley -> climb to the reveal.
# The camera looks where it travels (lookAhead), never above the horizon (pitchMax 0), a little down (pitchBias), so the
# climb keeps the land in frame; banks only from the turns. Tile-scale independent.
FLIGHT = {
    "ground": "mgTiles1", "startTime": 30.0, "duration": 90.0, "speed": 22.0, "fov": 46.0,
    "route": [
        # CP-B r2 (owner): fly like a low plane -- forward horizon view, banked sweeping turns, smooth terrain-following
        # rises and falls, never looking straight down, a 40 m ceiling so the tiles always read (04- §13)
        {"position": [60, -250], "altitude": 12},                              # the bay
        {"position": [60, -430], "altitude": 6},                               # low over the moving sea
        {"snap": "shore", "position": [40, -600], "snapRadius": 40, "altitude": 9},    # cross the shore
        {"follow": "valeRiver", "from": 1.0, "to": 0.485, "offset": 0, "altitude": 10},   # cpd-r6: the vale river (was the lit path)
        {"position": [-330, -1020], "altitude": 22, "speed": 24},              # rise over the crowns (r3: 28 -> 22)
        {"position": [-180, -1180], "altitude": 17, "speed": 26},              # a banked sweep north-east (22 -> 17)
        {"position": [120, -1060], "altitude": 14, "speed": 26},               # sweep back down toward the river (18 -> 14)
        {"follow": "river", "from": 0.4294, "to": 0.7026, "offset": 0, "altitude": 10},   # up the valley on the river (cpd-r4: the same stretch; the river now runs on to the north sea)
        {"position": [300, -1560], "altitude": 35, "speed": 24},               # a last rise, under the ceiling
    ],
    "minClearance": 2.5, "clearanceRadius": 6, "amplitudeHeadroom": 2,   # cpd-r4b: 4 / 10 held the close passes 7-9 m over the aliens' feet
    "climbRate": 6, "fallRate": 10, "lookAhead": 3.5, "pitchBias": 0.08,
    "pitchMin": -14, "pitchMax": 0, "bankLimit": 16, "bankGain": 2.2, "loop": False,
}
FLY = False   # set by --flight
FULL = False  # set by --full
CLOUDS = False  # set by --clouds (CP-D r2) (CP-D: the whole song, the arc on the timeline)

# ---- CP-D: the whole song as ONE flight (owner approved CP-C r3 "for now"). The approved CP-B/C legs keep their
# shape and their song time (30 -> ~120 s); the crown leg flies at 14 m (it was 22: the aliens there were small) and the
# sweep at 15. New: an intro run north up the open bay (0-30 s, day), and after the river the night climax and the dawn
# outro: east along the north coast and across the inlet's moving sea (the lift into night), up onto the eastern ridge
# ... no: the ridge is 1.5 km past the river and out of the song's reach. The climax is the north coast's hills,
# the inlet's sea and the far shore under the night lines; the outro banks north down the low peninsula and out over
# the northern sea as the sun comes up. Song times from the scratch flight mirror (04- §13 CP-D).
FLIGHT_FULL = dict(FLIGHT, startTime=0.0, duration=210.5, route=[
    # draft2 (coordinator: 0-36 s was the same open sea in every frame): the bay opens the piece for ~10 s, then the
    # flight banks onto the bay's west shore and runs along its hills before swinging east to the approved route
    # cpd-r6 (owner: "adjust the camera path to be a little closer to coastlines"): the intro hugs the bay's shores,
    # about 15 m off the land (terrain_mirror), instead of crossing the open bay 40-170 m out
    {"position": [-201, 231], "altitude": 12, "speed": 24},               # the open bay, by its south shore: the intro
    {"position": [-445, 10], "altitude": 10, "speed": 26},                # onto the west shore by ~11 s
    {"position": [-477, -221], "altitude": 9, "speed": 28},               # along the west shore (r6d: ~7 m off it, was 16)
    {"position": [-418, -328], "altitude": 10},                            # r6e: nudged toward the north-arm shore (26 s alien ahead in frame)
    {"position": [-300, -381], "altitude": 9},                             # under the north arm's shore
    {"position": [-199, -367], "altitude": 8},
    {"position": [-110, -340], "altitude": 8},
    {"position": [-40, -362], "altitude": 7},                              # round the arm's tip
    {"position": [65, -430], "altitude": 6},                               # low past the island (close pass 1)
    {"snap": "shore", "position": [40, -600], "snapRadius": 40, "altitude": 9},    # cross the shore
    {"follow": "valeRiver", "from": 1.0, "to": 0.15, "offset": 0, "altitude": 5},   # cpd-r6: up the vale river from the bay to the pond (was the lit path)
    {"position": [-330, -1020], "altitude": 14, "speed": 24},              # over the crowns (CP-D: 22 -> 14)
    {"position": [-180, -1180], "altitude": 15, "speed": 26},              # the banked sweep north-east (17 -> 15)
    {"position": [-87, -1157], "altitude": 4},                             # cpd-r4 close pass 3 (on the curve, low)
    {"position": [6, -1112], "altitude": 4},
    {"position": [120, -1060], "altitude": 14, "speed": 26},               # sweep back down toward the river
    {"follow": "river", "from": 0.4294, "to": 0.7026, "offset": 0, "altitude": 10},   # up the valley on the river (cpd-r4: the same stretch; the river now runs on to the north sea)
    {"position": [300, -1560], "altitude": 30, "speed": 26},               # rise out of the valley at dusk
    {"position": [356, -1588], "altitude": 8},                             # cpd-r4 close pass 4: drop to the coast
    {"position": [456, -1620], "altitude": 4},
    {"position": [660, -1650], "altitude": 14, "speed": 27},               # east along the north coast
    {"position": [999, -1596], "altitude": 8, "speed": 27},   # cpd-r6: 15 m off the inlet's shore (was 78 m out)               # low across the inlet's moving sea: night
    {"position": [1141, -1650], "altitude": 8},                            # cpd-r6: along the inlet's north shore
    {"position": [1288, -1570], "altitude": 9},
    {"position": [1400, -1480], "altitude": 14, "speed": 27},              # the far shore's low hills, the peak
    {"position": [1534, -1635], "altitude": 4},                            # cpd-r4 close pass 5
    {"position": [1560, -1720], "altitude": 6, "speed": 26},               # bank north along the east shore: dawn (12 -> 6)
    {"position": [1500, -2020], "altitude": 10, "speed": 24},              # down the peninsula
    {"position": [1420, -2320], "altitude": 8, "speed": 22},               # out low over the northern sea; the fade
])

# ---- the inhabitants (Phase 6, ADR-1954/1955/1957/1958): Glowmere aliens on the hop behaviour, spread along the whole
# CP-B r2 route -- sea slabs, the shore and path, the crowns, the sweep, the river banks -- so every leg passes some.
# They are passed, never framed (the camera rule). Referenced from assets/aliens (commercial; never copied).
ALIENS_DIR = os.path.join(HERE, "..", "..", "..", "assets", "aliens")
RELATIVE_TO = None   # --release: asset paths relative to this directory (the scene's), so a checkout can open it


def asset_path(path, base=None):
    base = base or RELATIVE_TO
    return os.path.relpath(os.path.abspath(path), base) if base else os.path.abspath(path)
KINDS = ["scout", "ranger", "elder", "pilot", "diver", "trooper"]
# (x, z, habitat): beside the flight line so they cross the lower frame. The sea and path legs (r2, approved): 8-16 m
# off. CP-C r3: the hills, sweep and river legs (clip +43..+79 s) fly higher, so those aliens sit 6 m off the line
# (11 m on the river, off the water) on the INSIDE of each turn -- the side the camera banks toward -- placed on a
# numpy mirror of the flight table (scratch track.py), and held near home (HOME_RADIUS) so they cannot hop away.
# cpd-r6c (owner: "cut the amount of aliens added by half and make sure more are present in the first 30 seconds"):
# 45 aliens -- r6b's 63 less 26 from the densest near band (100-160 s), plus 8 on the opening shore (0-27 s).
# cpd-r6b (owner: "aliens are still too far away from the camera most of the time"): was 63 aliens. A near band of
# loose groups and loners 5-14 m off the flown line all along the song, coast aliens on the shore beside the low bay
# and inlet legs (5-20 m), the four r4b close passes and 3 far ones (scratch r6/gen4.py seed 11, trimmed to 63 (seed 3) + coast seed 5, on
# the CPD-R6 trace of the flown camera). Homes are dry tile centres off the banks; each near or coast alien roams
# at most its distance off the line minus 4.5 m, but at least 4 m (one tile; r6b idle fix, checked on the trace),
# except alien16/38/46 (1 m: at 4 m they reached the lens), so it runs short loops but never under the lens:
# (x, z, habitat, home radius).
CAST = [
    # cpd-r6c (owner: "make sure more are present in the first 30 seconds or so"): the opening shore
    #(-206, 246, "coast", 9),   # 15.8 m off the line at 0 s
    #(-454, 18, "coast", 8),   # 12.4 m off the line at 13 s
    #(-482, -66, "coast", 6),   # 10.9 m off the line at 16 s
    #(-486, -86, "coast", 8),   # 12.3 m off the line at 17 s
    #(-430, -350, "coast", 9),   # 24.7 m off the line at 27 s
    (86, -177, "near", 6),   # island: the south knoll's crown, in frame 20-45 s (draft12); was (-342, 158) coast, seldom in frame
    (-454, 6, "coast", 1),   # r6d: 6.3 m off the line at 14 s
    (-470, -34, "coast", 7),   # 6.3 m off the line at 15 s
    (-482, -74, "coast", 1),   # r6d: 6.3 m off the line at 17 s
    (-474, -258, "coast", 1),   # r6d: 6.6 m off the line at 23 s
    (-474, -278, "coast", 7),   # 19.7 m off the line at 24 s
    (-466, -298, "coast", 7),   # 21.1 m off the line at 25 s
    (-446, -314, "coast", 1),   # r6d: 11 m off the line at 26 s
    (-34, -1126, "pass", 1),   # 5.5 m off the line at 104 s
    (422, -1606, "pass", 1),   # 5.4 m off the line at 150 s
    (1542, -1654, "pass", 1),   # 4.9 m off the line at 203 s
    (-94, -350, "near", 7),   # 8.3 m off the line at 42 s
    (78, -462, "near", 7),   # 10.5 m off the line at 52 s
    (-142, -1174, "near", 7),   # 9.7 m off the line at 98 s
    (-30, -1146, "near", 7),   # 14.1 m off the line at 104 s
    (58, -1098, "near", 7),   # 12.1 m off the line at 108 s
    (182, -1062, "near", 7),   # 12.5 m off the line at 113 s
    (214, -1058, "near", 7),   # 12.3 m off the line at 115 s
    (254, -1030, "near", 7),   # 11.8 m off the line at 116 s
    (302, -1134, "near", 7),   # 13.7 m off the line at 124 s
    (210, -1366, "near", 7),   # 14.2 m off the line at 136 s
    (-64, -684, "near", 7),   # 16.0 m off the line at 65.7 s (draft12, the middle); was (278, -1542) near, seldom in frame
    (-243, -1139, "near", 5),   # 9.9 m off the line at 93.1 s (draft12, the middle); was (310, -1582) near, seldom in frame
    (494, -1622, "near", 7),   # 6.8 m off the line at 154 s
    (678, -1658, "near", 7),   # 9.5 m off the line at 161 s
    (722, -1634, "near", 7),   # 8.7 m off the line at 163 s
    (1494, -1586, "near", 7),   # 5.8 m off the line at 199 s
    (1534, -1618, "near", 7),   # 9.4 m off the line at 201 s
    (101, -374, "near", 6),   # island: the bay island's near tail, 61 m off the line at 50 s (draft12); was (626, -1686) far, seldom in frame
    (131, -362, "near", 6),   # island: the bay island's tail, 92 m off the line at 50 s (draft12); was (1698, -1822) ridge, seldom in frame
    (-98, -1173, "near", 4.5),   # 9.0 m off the line at 99.4 s (draft12, the middle); was (54, -978) ridge, seldom in frame
    (-138, -366, "coast", 7),   # 18.7 m off the line at 40 s
    (70, -426, "coast", 7),   # 7.5 m off the line at 51 s
    (-238, -394, "coast", 7),   # 17.8 m off the line at 35 s
    (-78, -362, "coast", 7),   # 15.9 m off the line at 43 s
    (-206, -386, "coast", 7),   # 17.0 m off the line at 37 s
    (810, -1610, "coast", 7),   # 15.9 m off the line at 166 s
    (1314, -1558, "coast", 7),   # draft9: on the shore 8.1 m off the line at 188 s (owner: "more aliens needed along shorelines")
    (308, -1098, "near", 7),   # 13.2 m off the line at 121.3 s (draft12, the middle); was (-350, -998) coast, seldom in frame
    (1338, -1534, "coast", 7),   # draft9: on the shore 9.9 m off the line at 189 s (owner: "more aliens needed along shorelines")
    (-350, -930, "coast", 7),   # draft9: on the shore 15.0 m off the line at 83 s (owner: "more aliens needed along shorelines")
    (-350, -974, "coast", 7),   # draft9: on the shore 8.2 m off the line at 85 s (owner: "more aliens needed along shorelines")
    (1334, -1506, "coast", 7),   # draft9: on the shore 11.3 m off the line at 190 s (owner: "more aliens needed along shorelines")
    (234, -1319, "near", 7),   # 13.9 m off the line at 132.4 s (draft12, the middle); was (-354, -954) coast, seldom in frame
    (1318, -1530, "coast", 7),   # draft9: on the shore 7.9 m off the line at 189 s (owner: "more aliens needed along shorelines")
    (46, -626, "coast", 7),   # draft9: on the shore 11.5 m off the line at 60 s (owner: "more aliens needed along shorelines")
    (-310, -886, "coast", 7),   # draft9: on the shore 13.9 m off the line at 81 s (owner: "more aliens needed along shorelines")
    (-246, -814, "coast", 7),   # draft9: on the shore 17.7 m off the line at 76 s (owner: "more aliens needed along shorelines")
    (-122, -750, "coast", 7),   # draft9: on the shore 17.0 m off the line at 69 s (owner: "more aliens needed along shorelines")
    (-190, -786, "coast", 7),   # draft9: on the shore 18.8 m off the line at 73 s (owner: "more aliens needed along shorelines")
    (-290, -806, "coast", 7),   # draft9: on the shore 19.5 m off the line at 77 s (owner: "more aliens needed along shorelines")
    (239, -1364, "near", 7),   # 13.8 m off the line at 135.1 s (draft12, the middle); was (-26, -702) coast, seldom in frame
    (-46, -670, "coast", 7),   # draft9: on the shore 18.6 m off the line at 64 s (owner: "more aliens needed along shorelines")
]
CAST_FULL = []   # cpd-r4: one cast for every mode (was the route-side additions of the full piece)
HOME_RADIUS = {"pass": 1.0, "coast": 5.0, "near": 10.0, "far": 40.0, "ridge": 30.0}   # defaults; CAST carries each one's own
# night (CP-C r3): the aliens were dark silhouettes on the lit path. Each one carries a small shadowless point light in
# the night accent (the path pink) riding its node above the head -- a pink rim on head and shoulders and a faint pool
# on the slabs it stands on, so it reads off the path -- and its own emissive lamps are lifted a little.
TOSS_GAIN, TOSS_MAX, TOSS_THRESHOLD = 7.0, 10.8, 0.4   # CPD-R7: launches leave from the crest top now (ADR-2000); feet 1.7-6.0 m over the launch, median ~3 (trace); was 14 / 10
LAND_STRENGTH = 0.5   # cpd-r3 final: the landing spring (was 1.2): the springs, not the swell, moved a resting alien's tile
THROW_CROUCH_RATE = 0.75   # owner (lab r2): crouch "a little sooner ... a bit before the wave crest": 0.8 s before the top (was 0.6)
THROW_CLIP_LIFT = 1.5   # CPD-R7 (ADR-2000): the Jumping clip lifts the feet 1.52 m itself; the arc gives that up
RUN_CHANCE = 0.7   # cpd-r6 (owner: "need to see them running around more"); pauses 0.2-1 s (were 0.8-3)
HOP_CHANCE = 0.0     # cpd-r3 final: no random hops (was 0.05); the wave throws, and the walk still hops up steps
# CPD-R10 (ADR-2003): the flown route's x-z (every 0.5 s, from the CPD-R6 trace; avoid_line.json) as a keep-out line:
# no goal, path, rest or landing within 5 m of it, so the homes can be wide and the aliens run along the route
AVOID_LINE = json.load(open(os.path.join(HERE, "avoid_line.json"))) if os.path.exists(os.path.join(HERE, "avoid_line.json")) else []
AVOID_BANKS = 0.3     # ADR-1999: about a tile back from the inland water
NIGHT_GLOW = 2.0
NIGHT_HALO = {"color": "#FF4FA8", "intensity": 60.0, "range": 7.0, "height": 1.5}   # height in node units (x1.94 m)


def cast_lights(state):
    if state != "night" and not FULL:
        return []
    h = NIGHT_HALO
    return [{"id": "halo%02d" % i, "name": "halo%02d" % i, "type": "point", "node": "alien%02d" % i,
             "position": [0.0, h["height"], -0.3], "color": look.hexlin(h["color"]), "intensity": h["intensity"] if state == "night" else 0.0,
             "range": h["range"], "castsShadow": False}
            for i in range(len(cast()))]
PREFS = {  # where each habitat's aliens like to go (ADR-1997: nobody stands on water, so no preferWater)
    "pass": {"preferCrowns": 0.0, "preferPath": 0.0},
    "near": {"preferCrowns": 0.2, "preferPath": 0.0},
    "far": {"preferCrowns": 0.4, "preferPath": 0.0},
    "ridge": {"preferCrowns": 1.0, "preferPath": 0.0},
    "coast": {"preferCrowns": 0.0, "preferPath": 0.0},
}
# the landing spring, sized to read at cruise height on 4 m tiles (CP-C used depth 0.7 / ripple 5 m at 1 m)
# the landing spring: the original (owner, CP-D r2: eng's soft 0.7 Hz / 0.35 arm rejected -- "the other bounces look much
# better"). glowRadius (ADR-1960): the landing glow stays near the tile it lit.
SPRING = {"depth": 1.1, "frequency": 1.4, "damping": 0.16, "rippleSpeed": 16.0, "rippleRadius": 14.0, "glowRadius": 3.0}
CHARACTERS = False   # set by --characters


# draft10 (CPD-R12, ADR-2007/2008; owner: "about 10 of these dispersed throughout the cameras path - they can act
# very light - take big bounces ... start with a reflective orb"): chrome orbs (metallic 1, roughness 0.04), homeRadius 4,
# no sideways launch, speed capped 10 m/s, slope 0.3; three in the first 30 s.
# draft11 (owner-approved plan: "Place the balls 40-80 m ahead of the camera along its path, instead of beside it"):
# each home is ahead of the flight where the camera comes at it head-on (often on the outside of a bend), picked by a
# grid search over the flown route (the ball in frame 20-120 m, the whole 18 m arc in frame 25-80 m, never nearer the
# line than 10 m), and each start (drop height above the ground, launch speed up) is picked from 16 traced variants so
# one impact lands in frame 45-75 m out. The trace is the proof: 4.1-7.4 s in frame each, closest 8.5 m to the lens.
# draft12 (owner: "add another half dozen balls across the journey, esp during the middle section"): six more at
# 72-165 s by the same method (16 in all); ball08 off its bend's corner; ball03 restarted after the alien moves.
# (x, z, ground y, song time, drop m, launch m/s up)
BALLS = [
    (-301.8, 133.0, 0.0, 6, 6.0, 2.0),   # nearest the flight at 5.7 s, 12 m from the lens; lands in frame at 3.5 s, 57 m out
    (-451.4, -37.0, 0.02, 15, 6.0, 6.0),   # nearest the flight at 14.9 s, 16 m from the lens; lands in frame at 12.2 s, 72 m out
    (-385.1, -334.2, 0.0, 24, 12.0, 8.0),   # nearest the flight at 28.5 s, 17 m from the lens; lands in frame at 25.8 s, 62 m out
    (-6.5, -647.3, 0.0, 64, 16.0, 8.0),   # nearest the flight at 62.6 s, 16 m from the lens; lands in frame at 59.4 s, 70 m out (draft12: restarted (drop 16) after the alien moves pushed its in-frame impact to 79 m)
    (61.5, -1094.1, 6.08, 104, 6.0, 2.0),   # nearest the flight at 107.4 s, 8 m from the lens; lands in frame at 105.3 s, 50 m out
    (303.7, -1094.1, 1.02, 121, 2.0, 8.0),   # nearest the flight at 121.1 s, 16 m from the lens; lands in frame at 118.6 s, 52 m out
    (361.2, -1578.3, 5.67, 151, 6.0, 0.0),   # nearest the flight at 146.4 s, 13 m from the lens; lands in frame at 144.1 s, 57 m out
    (1175.2, -1622.8, 0.0, 176, 2.0, 8.0),   # nearest the flight at 180.1 s, 13 m from the lens; lands in frame at 177.8 s, 48 m out
    (1415.7, -1515.2, 2.06, 197, 6.0, -3.0),   # nearest the flight at 194.1 s, 26 m from the lens; lands in frame at 191.7 s, 57 m out (draft12: moved off the bend's corner -- its impact had landed in the frame's bottom-left corner)
    (1548.3, -1703.2, 4.65, 205, 6.0, 2.0),   # nearest the flight at 204.4 s, 13 m from the lens; lands in frame at 202.1 s, 49 m out
    (-175.9, -769.9, 0.46, 72, 12.0, 8.0),   # nearest the flight at 72.1 s, 11 m from the lens; lands in frame at 69.0 s, 70 m out (draft12: new, the middle)
    (-310.0, -1011.3, 0.0, 87, 4.0, 8.0),   # nearest the flight at 87.3 s, 17 m from the lens; lands in frame at 84.7 s, 56 m out (draft12: new, the middle)
    (-124.6, -1157.3, 5.91, 95, 6.0, 4.0),   # nearest the flight at 98.6 s, 15 m from the lens; lands in frame at 96.3 s, 52 m out (draft12: new, the middle)
    (290.4, -1158.5, 0.38, 128, 6.0, 10.0),   # nearest the flight at 124.6 s, 19 m from the lens; lands in frame at 121.7 s, 60 m out (draft12: new, the middle)
    (246.0, -1383.5, 0.42, 136, 16.0, 8.0),   # nearest the flight at 135.9 s, 18 m from the lens; lands in frame at 133.0 s, 60 m out (draft12: new, the middle)
    (806.6, -1638.7, 4.69, 165, 6.0, 12.0),   # nearest the flight at 165.1 s, 9 m from the lens; lands in frame at 163.3 s, 52 m out (draft12: new, the middle)
]
# the impact: its own colours, apart from the aliens' warm landing glow. draft11: read from 40-80 m out -- the lit outline
# 0.12 -> 0.45 m wide (about 10 px at 50 m), the glow 5 m / 1.3 s, the sparks running 18 m/s out to 40 m over 1.4 s, 3 m
# wide. The glow went teal -> lime: teal vanished on the day's cyan tiles; lime holds against every state's tiles
# (none of them is green). Sparks a deeper magenta. Gains 4 / 3.5: hue holds on the sunset and night tiles (the spark
# core still pales for ~0.2 s by the ball); the day's bright tiles wash both out at any gain that keeps the night in hue.
BALL_IMPACT = {"glowColor": [0.3, 1.0, 0.0], "glowGain": 4.0, "glowRadius": 5.0, "glowLife": 1.3,
               "sparkColor": [1.0, 0.0, 0.5], "sparkGain": 3.5, "sparkSpeed": 18.0, "sparkReach": 40.0,
               "sparkLife": 1.4, "sparkWidth": 3.0, "edgeBand": 0.45}


def ball_nodes():
    nodes, ents = [], []
    for i, (x, z, gy, t, drop, vy) in enumerate(BALLS):
        name = "ball%02d" % i
        nodes.append({"name": name, "kind": "orb", "position": [x, gy + drop, z], "scale": [1.0, 1.0, 1.0],
                      "material": {"baseColor": [0.95, 0.95, 0.97], "metallic": 1.0, "roughness": 0.04}})
        ents.append({"name": name, "node": name, "seed": 9100 + i,
                     "behaviors": [{"kind": "ball", "radius": 1.0, "velocity": [0.0, vy, 0.0], "homeRadius": 4.0,
                                    # owner: "balls should bounce way higher": every bounce at least 12 m (was 3), lighter
                                    # (gravity x0.22, was 0.35) so they hang, livelier (restitution 0.95, waves kick x2)
                                    "minBounce": 12.0, "gravityScale": 0.22, "restitution": 0.95, "tileKick": 1.5,
                                    "maxSpeed": 10.0, "slope": 0.3}]})
    return nodes, ents


def cast():
    return CAST + (CAST_FULL if FULL else [])


def cast_nodes(state="day"):
    nodes, ents = [], []
    for i, (x, z, hab, *rest) in enumerate(cast()):
        home = rest[0] if rest else HOME_RADIUS[hab]
        name = "alien%02d" % i
        nodes.append({"name": name, "kind": "gltf",
                      "asset": asset_path(os.path.join(ALIENS_DIR, "alien-%s.glb" % KINDS[i % len(KINDS)])),
                      "position": [float(x), 0.0, float(z)], "rotation": [0.0, (i * 47) % 360 * 1.0, 0.0],
                      "scale": [1.94, 1.94, 1.94], "emissiveBoost": NIGHT_GLOW if state == "night" else 1.0,
                      "animation": {"state": "Idle", "blend": 0.25, "speed": 1.0, "updateHz": 30,
                                    "nearDistance": 40.0, "farHz": 20.0, "cullDistance": 600.0}})
        ents.append({"name": name, "node": name, "seed": 7001 + 97 * i, "tags": ["alien"],
                     "clips": {"idle": "Idle", "walk": "Walking", "run": "Running", "turn": "Idle_turn",
                               "observe": "Idle", "react": "Fight_idle", "jump": "Jumping", "fall": "Floating",
                               "land": "Landing"},
                     "gait": {"walkSpeed": 1.7, "runSpeed": 3.6},
                     # cpd-r3 (ADR-1997): the cast walks (and sometimes runs) between goals, and the swell's crests
                     # THROW them (owner: "throw the aliens into the air"): launch speed = tossGain x the crest's rise,
                     # capped by tossMax; gain 30 / cap 11 m/s throws 2.4-6.2 m (p10-p90, median 3.9; eng's 16 / 9 measured 0.6-2.5, median 1.0)
                     "behaviors": [dict({"kind": "hop", "hopChance": HOP_CHANCE, "tossThreshold": TOSS_THRESHOLD, "tossGain": TOSS_GAIN,
                                         "tossMax": TOSS_MAX, "tossCooldown": 2.0, "throwClipLift": THROW_CLIP_LIFT, "throwCrouchRate": THROW_CROUCH_RATE, "homeRadius": home,
                                         "goalMin": 1, "goalMax": 3,   # r6b: short runs (idle 0.33 -> 0.26)
                                         "pauseMin": 0.2, "pauseMax": 1.0, "runChance": RUN_CHANCE,
                                         "stepHeight": 3.0, "jumpTiles": 0,   # no step hops: walk up steps, never hop (r6 audit)
                                         "airTime": 1.3, "apex": 3.0, "strength": LAND_STRENGTH,
                                         "avoidBanks": AVOID_BANKS, "avoidLine": AVOID_LINE, "avoidDistance": 5.0}, **PREFS[hab])],
                     "reactions": [dict(r) for r in look.ALIEN_REACTIONS]})   # Phase 7: hop on the beat
    return nodes, ents


def scene_doc(state, interim, camera_name):
    camera_pose = camera(camera_name)
    s = look.STATES[state]
    env = {
        "intensity": s["amb_int"],
        "background": look.hexlin(s["sky_hor"]),
        "proceduralSkyBackground": True,
        "skybox": True,
        "shadowRange": 480.0,   # the low suns' long shadows reach the reveal's middle ground (+0.7 ms; 220 changed no pixel there)
        "depthPrepass": True,
        "horizonFill": 1.0,   # ADR-1962: below the horizon the sky is the fog at infinity -- no band past the tiles
        "aoRadius": 1.0,   # 4 m tiles (engineering: the gaps are 0.34 m; 0.6 at 1 m); Phase 5: the automatic radius (5% of the look-ahead distance) welled every tile gap
        # GTAO, faded out with distance (ADR-1951): it darkened every far step riser into dark dashes (97fe0568).
        # The band is per view (AO_BANDS): near ground only.
        "ambientOcclusion": True,
        # the remaining dark dashes were screen-space contact shadows marching across far risers (engineering, CP-A r7,
        # canaried): off. The sun's shadow map still shades the hills. Saves about 7.4 ms.
        "contactShadows": False,
        "aoFadeStart": AO_BANDS.get(camera_name, (40.0, 120.0))[0],
        "aoFadeEnd": AO_BANDS.get(camera_name, (40.0, 120.0))[1],
        "sky": look.sky(state),
        "dayNight": look.day_night(phase=s["phase"]),
        "tileDynamics": look.tile_dynamics(state),
    }
    env.update(look.fog_medium(state))
    if interim:
        nodes, programs = world.interim_nodes(), [look.tile_program(state, 1.0, "mgTile")]
    elif FULL:
        # one program per ring for the whole song: every optional op kept, its constants keyed through the arc
        nodes = world.ring_nodes(lambda cell: arc_program_name(cell), look.hexlin(s["under"]), arc_program_name(0),
                                 ARC_SIDE_PX, TILE_SCALE, look.hexlin(s["land"][1]))
        programs = arc_programs(arc.full_state(state))
    else:
        prog = lambda cell: "mgTile%dx_%s" % (int(cell), state)   # noqa: E731
        under = "mgUnder_%s" % state
        nodes = world.ring_nodes(prog, look.hexlin(s["under"]), under, s.get("side_px", 0.0), TILE_SCALE,
                                 look.hexlin(s["land"][1]))
        programs = [look.tile_program(state, c, scale=TILE_SCALE) for c in (1.0, 2.0, 4.0)]
        programs.append(look.tile_program(state, 4.0, under, far=True, shade=look.UNDER_SHADE, border=1.0,
                                          scale=TILE_SCALE, contour=False, ramp_offset=look.UNDER_RAMP * TILE_SCALE))
    doc = {
        "format": "avgen-scene", "version": 1, "name": "musical-geography",
        "camera": dict({"mode": 1, "orbitSpeed": 0.0}, **camera_pose),
        "environment": env,
        "nodes": nodes,
        "lights": [look.sun_light(state), look.moon_light(state)] + ([look.fill_light(state)] if look.STATES[state].get("fill_int", 0) > 0 or FULL else []),
        "materialPrograms": programs,
    }
    doc["camera"]["far"] = 200000.0   # the 64 m far ring reaches 4.5 km
    if CLOUDS:
        cn, cp = look.cloud_nodes(arc.full_state(state) if FULL else state)
        doc["nodes"] += cn
        if not FULL:   # the full build's programs come from arc_programs (keyed through the arc)
            doc["materialPrograms"] += cp
    if FULL:
        doc["lights"][1]["castsShadow"] = True   # the moon's shadows at night (a light's shadow is not keyable)
        doc["flight"] = FLIGHT_FULL
    elif FLY:
        doc["flight"] = FLIGHT
    if CHARACTERS:
        n, e = cast_nodes(state)
        doc["nodes"] += n
        doc["entities"] = e
        doc["lights"] += cast_lights(state)
        env["tileDynamics"]["spring"] = SPRING
        bn, be = ball_nodes()
        doc["nodes"] += bn
        doc["entities"] += be
        env["tileDynamics"]["balls"] = BALL_IMPACT
    return doc


AUDIO_DIR = os.path.abspath(os.path.join(HERE, "..", "..", "..", "assets", "audio"))
AUDIO = os.path.join(HERE, "..", "..", "..", "assets", "audio", "feline-footwear.wav")

# ---- CP-D: the arc on the timeline (arc.py) ----------------------------------------------------------------------
ARC_SIDE_PX = 12   # slabSidePixels is structural (not keyable): the night's 12 for the whole song (day 0, sunset 26)


def arc_program_name(cell):
    return "mgUnder_arc" if cell == 0 else "mgTile%dx_arc" % int(cell)


def arc_programs(S):  # noqa: C901
    progs = [look.tile_program(S, c, name=arc_program_name(c), scale=TILE_SCALE, always=True) for c in (1.0, 2.0, 4.0)]
    progs.append(look.tile_program(S, 4.0, arc_program_name(0), far=True, shade=look.UNDER_SHADE, border=1.0,
                                   scale=TILE_SCALE, contour=False, always=True,
                                   ramp_offset=look.UNDER_RAMP * TILE_SCALE))
    if CLOUDS:
        progs += look.cloud_nodes(S)[1]
    return progs


# The live release (ADR-2010): a live scene's transport never ends (ADR-1342), so the flight loops (its route comes
# round to the bay, the second lap repeating for ever) and the arc loops on its own: day to night over the song's
# 210.5 s as the film has it, then back to day by LIVE_LOOP, from the night's last values to the first keys.
LIVE_LOOP = 240.0


def loop_tracks(tracks, period):
    """Each track holds its value at arc.SONG, then runs linearly to its first key's value at `period`, and loops."""
    out = []
    for tr in tracks:
        keys = [k for k in tr["keys"] if k["time"] <= arc.SONG + 1e-6]
        last = keys[-1]
        if last["time"] < arc.SONG - 1e-6:
            keys.append({"time": arc.SONG, "value": last["value"], "interp": "linear"})
        else:
            keys[-1] = dict(last, interp="linear")
        keys.append({"time": period, "value": tr["keys"][0]["value"], "interp": "linear"})
        out.append(dict(tr, keys=keys, loopLength=period))
    return out


def arc_timeline(loop=0.0):
    """Every parameter the arc moves, sampled through each transition (arc.sample_times) and keyed linearly. `loop` > 0:
    the live release's looped arc (loop_tracks)."""
    times = arc.sample_times(1.0)
    samples = {}

    def put(target, t, v):
        samples.setdefault(target, []).append((t, v))

    structure = None
    for t in times:
        _, S = arc.at(t)
        progs = arc_programs(S)
        shape = [[op["kind"] for op in p["ops"]] for p in progs]
        if structure is None:
            structure = shape
        assert shape == structure, "the arc's programs changed structure at %.1f s" % t
        for p in progs:
            assert len(p["ops"]) <= 96, (p["name"], len(p["ops"]))   # kMaxMaterialOps (ADR-1863)
            for i, op in enumerate(p["ops"], 1):
                for field in ("constant", "constant2", "constant3", "constant4", "value"):
                    if field in op:
                        v = op[field]
                        v = [round(x, 6) for x in v] if isinstance(v, list) else round(float(v), 6)
                        put("material/%s/op/%d/%s/%s" % (p["name"], i, op["kind"], field), t, v)
        for k, v in look.post(S).items():
            if isinstance(v, (int, float)) and not isinstance(v, bool) and k != "camera/exposure/mode":
                put(k, t, round(float(v), 6))
        put("env/intensity", t, round(S["amb_int"], 6))
        if CLOUDS:   # ADR-1966: the night's cores-only cut, per cell, keyed through the arc
            for name, cell, thick, alt, view, cover in look.CLOUD_LAYERS:
                put("procedural/%s/distribution/generator/omitBelow" % name, t,
                    round(look.cloud_omit_below(S, thick, cover["hillHeight"]), 4))
                put("procedural/%s/material/refraction/opacity" % name, t, look.cloud_gate(S))
        lg, lc = look.landing_glow(S)
        put("env/tiles/glow/landing", t, round(lg, 6))
        put("env/tiles/glow/landingColor", t, [round(v, 6) for v in lc])
        put("lights/fill/intensity", t, round(S["fill_int"], 6))
        put("lights/fill/color", t, look.hexlin(S["fill_col"]))
        put("procedural/mgTiles64/material/baseColor", t, look.hexlin(S["land"][1]))
        for i in range(len(cast())):
            put("nodes/alien%02d/emissiveBoost" % i, t, round(1.0 + (NIGHT_GLOW - 1.0) * S["glow"], 6))
            put("lights/halo%02d/intensity" % i, t, round(NIGHT_HALO["intensity"] * S["glow"], 6))
    tracks = [arc.track("env/dayNight/dayPhase", arc.phase_track())]
    tracks += [arc.keyed(k, v) for k, v in sorted(samples.items()) if not arc.is_static(v)]
    if loop > 0.0:
        tracks = loop_tracks(tracks, loop)
    return {"enabled": True, "cues": [], "tracks": tracks}


def project_doc(scene_rel, state, proj_dir=None, live=None):
    """live None: the look-development project (Feline, sonic.live as before); False: the release's offline Feline
    project; True: the release's live project (live input, no file, the arc looped)."""
    if live:
        assets = {"scene": {"kind": "composition", "path": scene_rel}}
    else:
        assets = {"scene": {"kind": "composition", "path": scene_rel},
                  "audio": asset_path(AUDIO, proj_dir),
                  "stems": [dict(st, file=asset_path(os.path.join(AUDIO_DIR, st["file"]), proj_dir))
                            for st in look.FELINE_STEMS]}
    doc = {
        "format": "avgen-project", "version": 4,
        **({"app": {"name": "Musical Geography" + ("" if live else " (offline)")}} if live is not None else {}),
        "assets": assets,
        "parameters": dict(look.post(state), **{"post/output/dither": 1.0, "env/tiles/rings/ahead": 150.0}),
        "routes": look.audio_routes(),
        # the response bus (response.low/mid/high/onset/level) publishes only with a sonic block: without it four of the
        # seven terrain routes and the loudness hops were dead in draft3 (eng, 10-audio-reactivity-now.md).
        # sonic.live turns live input on when the project opens (ADR-1025): the live release only. (The look-development
        # project had it on, so a live run of it heard the microphone, not Feline; and any sonic.live project under
        # examples/ must be listed as live in the index.)
        "sonic": {"live": bool(live)},
        # Phase 7: Feline's stems as feeds (the beat clock follows the drums, the levels the bass); live input has no
        # stems, so the live release reads the mix (or a multichannel input's mapped stems)
        **({} if live else {"feeds": dict(look.FELINE_FEEDS)}),
        **({"timeline": arc_timeline(LIVE_LOOP if live else 0.0)} if FULL else {}),
        "render": {"width": 1920, "height": 1080, "fps": 30, "output": "video",
                   "path": "renders/musical-geography.mp4"},
    }
    return doc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--state", default="day", choices=sorted(look.STATES))
    ap.add_argument("--interim", action="store_true")
    ap.add_argument("--camera", default="low", choices=sorted(CAMERAS))
    ap.add_argument("--out", default=os.path.join(HERE, "scene"))
    ap.add_argument("--tile-scale", type=float, default=4.0)
    ap.add_argument("--flight", action="store_true")
    ap.add_argument("--characters", action="store_true")
    ap.add_argument("--full", action="store_true", help="CP-D: the whole song, one flight, the arc on the timeline")
    ap.add_argument("--clouds", action="store_true", help="CP-D r2: the slab clouds (look.CLOUD_LAYERS)")
    ap.add_argument("--tiltshift", action="store_true", help="cpd-r3: the ADR-079 tilt-shift band (look.TILT)")
    ap.add_argument("--tiles", default=None, help="CP-D r2: JSON overrides for world.TILES (terrain variants)")
    ap.add_argument("--release", action="store_true",
                    help="the app's pair (examples/index.json, Worlds): the full scene with characters, clouds and "
                         "tilt-shift, as musical-geography.json (offline, Feline) and musical-geography-live.json "
                         "(live input, the flight and the arc looped), their scenes in scene/; paths relative")
    a = ap.parse_args()
    if a.release:
        a.full = a.characters = a.clouds = a.tiltshift = True
    global CLOUDS
    CLOUDS = a.clouds
    look.TILT_SHIFT = a.tiltshift
    if a.tiles:
        world.TILES.update(json.loads(a.tiles))
    global FULL
    FULL = a.full
    if FULL:
        a.state = arc.ARC[0][1]
    global TILE_SCALE
    TILE_SCALE = a.tile_scale
    global FLY
    FLY = a.flight
    global CHARACTERS
    CHARACTERS = a.characters
    if a.release:
        release()
        return
    os.makedirs(a.out, exist_ok=True)
    scene_path = os.path.join(a.out, "musical-geography.scene.json")
    with open(scene_path, "w") as f:
        json.dump(scene_doc(a.state, a.interim, a.camera), f, indent=1)
    proj_dir = a.out   # look-development projects live beside the scene (gitignored) until the scene is approved
    proj_path = os.path.join(proj_dir, "musical-geography.json")
    with open(proj_path, "w") as f:
        json.dump(project_doc(os.path.relpath(scene_path, proj_dir), a.state), f, indent=1)
    print("wrote", scene_path, "and", proj_path)


def release():
    """The app's two projects (committed) and their scenes (generated, gitignored), with relative paths."""
    global RELATIVE_TO
    scene_dir = os.path.join(HERE, "scene")
    os.makedirs(scene_dir, exist_ok=True)
    RELATIVE_TO = scene_dir
    state = arc.ARC[0][1]
    for live, stem, scene_stem in ((False, "musical-geography", "release-offline"),
                                   (True, "musical-geography-live", "release-live")):
        doc = scene_doc(state, False, "low")
        if live:
            doc["flight"] = dict(doc["flight"], loop=True)   # ADR-2010: round to the bay and on, for ever
        scene_path = os.path.join(scene_dir, scene_stem + ".scene.json")   # apart from the look-development scene
        with open(scene_path, "w") as f:
            json.dump(doc, f, indent=1)
        proj_path = os.path.join(HERE, stem + ".json")
        with open(proj_path, "w") as f:
            # compact: the arc's keyed tracks are most of it (committed; regenerate after a look change)
            json.dump(project_doc(os.path.relpath(scene_path, HERE), state, HERE, live), f, separators=(",", ":"))
            f.write("\n")
        print("wrote", scene_path, "and", proj_path)


if __name__ == "__main__":
    main()
