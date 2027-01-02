#!/usr/bin/env python3
"""Generates tests/fixtures/rooms/all-you-got-pass2{,.scene,.rig}.json: the art pass 2 music video for the owner's
song *All You Got* (docs/prototypes/liminal-space/02-art-pass-2.md governs; the plan is PASS2-PLAN.md).

A primitive simulation boots up out of black and builds a home out of light; we wander its small furnished
rooms; it breaks; it grows into a tree of rooms; we sit with its objects; it dances; it opens onto a line-drawn
landscape, crashes in colour, and dissolves at dawn into the point it came from.

    python3 tools/liminal/make_all_you_got_pass2.py            # the film
    python3 tools/liminal/make_all_you_got_pass2.py --kit      # a stills project of every world (kit preview)

Times are the owner's bar numbering through tools/liminal/pass2_grid.py (`t(bar, beat)`).
"""

from __future__ import annotations

import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))

import kit as K  # noqa: E402
import pass2_grid as G  # noqa: E402
import rooms2 as RM  # noqa: E402
from film2 import Film, mix, mul, srgb  # noqa: E402

OUT = os.path.join(ROOT, "tests/fixtures", "liminal")
END = 258.0
t = G.t

GRID = {"origin": G.BAR1, "beatsPerBar": 4, "tempo": [{"bar": 1, "bpm": 109}, {"bar": 75, "bpm": 111}],
        "sections": {"intro": 1, "release": 17, "verse1": 25, "pause": 41, "letgo": 42, "verse2": 50,
                     "bridgein": 66, "bridge1": 67, "bridge2": 75, "bridge3": 83, "chorus": 91, "ending": 115}}

# ---- palettes (PASS2-PLAN.md §3): sRGB hex -> linear; roles bound below -----------------------------------
ROLES = ["wall", "furn", "furn2", "figure", "fog", "fill", "glow", "screen", "canvas", "canvas2", "glass", "word",
         "accent", "jewel1", "jewel2", "jewel3", "jewel4", "jewel5", "jewel6"]
JEWELS = {"P9jewels": ["#FF3355", "#3D7BFF", "#FFB33D", "#FFFFFF", "#FF7AB8", "#5CF0FF"]}
SKY = {  # zenith, horizon, sun
    "P8growth": ("#06051C", "#3A1A4A", "#FFD27A"),
    "P11open": ("#02040E", "#30206E", "#FFC86B"),
    "P12summit": ("#04020C", "#6A1A6A", "#FFFFFF"),
    "P13dawn": ("#0A1038", "#FF8A5C", "#FFE8C0"),
}


def P(name, wall, furn, furn2, figure, fog, glow, screen, canvas, canvas2, glass, word, accent, fill="#050507"):
    roles = {"wall": srgb(wall), "furn": srgb(furn), "furn2": srgb(furn2), "figure": srgb(figure),
             "fog": srgb(fog), "fill": srgb(fill), "glow": srgb(glow), "screen": srgb(screen),
             "canvas": srgb(canvas), "canvas2": srgb(canvas2), "glass": srgb(glass), "word": srgb(word),
             "accent": srgb(accent)}
    jewels = JEWELS.get(name, [furn, furn2, wall, accent, canvas, screen])
    for i, h in enumerate(jewels):
        roles[f"jewel{i + 1}"] = srgb(h)
    zen, hor, sun = SKY.get(name, (fog, fog, glow))
    roles["zenith"], roles["horizon"], roles["sun"] = srgb(zen), srgb(hor), srgb(sun)
    return name, roles


PALETTES = [
    P("P0boot", "#FFFFFF", "#FF2BD6", "#22E6FF", "#FFFFFF", "#000000", "#FFFFFF", "#22E6FF", "#FF2BD6", "#3B5BFF",
      "#101030", "#FFFFFF", "#3B5BFF", fill="#000000"),
    P("P1compile", "#22E6FF", "#8A5CFF", "#FFC23D", "#FFFFFF", "#05030C", "#FFC23D", "#22E6FF", "#FF2BD6", "#8A5CFF",
      "#141040", "#FFFFFF", "#FF2BD6"),
    P("P2allyougot", "#7FF3FF", "#FF3FA4", "#FFB347", "#E8E8FF", "#04061A", "#FFB347", "#9FE8FF", "#FF3FA4", "#7F5BFF",
      "#1A2A6A", "#FFFFFF", "#FF3FA4", fill="#04050C"),
    P("P3night", "#9CC8FF", "#C8E2FF", "#7FB0FF", "#E8EEFF", "#020512", "#FFB15C", "#8FD0FF", "#3A5BC0", "#FFB15C",
      "#12264E", "#DDEBFF", "#FFB15C", fill="#03040A"),
    P("P4ember", "#FF3B3B", "#FF8A3D", "#FFE08A", "#FFE6D0", "#0E0204", "#FFE08A", "#FF6A3D", "#FF3B3B", "#FFE08A",
      "#3A0A0A", "#FFE08A", "#FFE08A", fill="#090203"),
    P("P5void", "#FFFFFF", "#FFFFFF", "#FF4FD8", "#FFFFFF", "#000000", "#FFFFFF", "#FFFFFF", "#FF4FD8", "#FF4FD8",
      "#000000", "#FFFFFF", "#FF4FD8", fill="#000000"),
    P("P6violet", "#B07CFF", "#D9C2FF", "#8A5CFF", "#F0E6FF", "#07020F", "#FF8FE6", "#C9A8FF", "#FF4FD8", "#8A5CFF",
      "#1E0E3A", "#FF4FD8", "#FF4FD8", fill="#06030B"),
    P("P7tension", "#22F0D0", "#FF2E9A", "#22F0D0", "#FFFFFF", "#010406", "#FFB347", "#22F0D0", "#FF2E9A", "#FFB347",
      "#05302A", "#FFFFFF", "#E8FF3A", fill="#030305"),
    P("P8growth", "#FFD27A", "#FFFFFF", "#FFB08A", "#FFF0D8", "#0A0830", "#FFD27A", "#FFE6B0", "#FFB08A", "#FFD27A",
      "#2A1C50", "#FFF2D0", "#FFB08A", fill="#060418"),
    P("P9jewels", "#BFB8D8", "#FF3355", "#3D7BFF", "#FFFFFF", "#05020A", "#FFB33D", "#5CF0FF", "#FF3355", "#3D7BFF",
      "#14082A", "#FFFFFF", "#FF7AB8", fill="#040209"),
    P("P10dance", "#FF7A2E", "#FF4F8B", "#FFC94A", "#FFE8D0", "#140406", "#FFC94A", "#2EE6D6", "#FF4F8B", "#2EE6D6",
      "#3A0E10", "#FFF0D8", "#2EE6D6", fill="#0C0304"),
    P("P11open", "#5CC8FF", "#FF5FA2", "#FFC86B", "#FFFFFF", "#030820", "#FFC86B", "#7FE7FF", "#FF5FA2", "#FFC86B",
      "#0A1A4A", "#FFFFFF", "#FFC86B", fill="#02040E"),
    P("P12summit", "#FFFFFF", "#FF5FD0", "#5CFFE0", "#FFFFFF", "#08041A", "#FFFFFF", "#FFFFFF", "#FF5FD0", "#5CFFE0",
      "#1A0A3A", "#FFFFFF", "#FFE35C", fill="#05030E"),
    P("P13dawn", "#FFE3C0", "#FFD0B0", "#FFB89A", "#FFF4E8", "#5A2236", "#FFE3B0", "#FFE3B0", "#FFB89A", "#FFE3B0",
      "#FFD0B0", "#FFFFFF", "#FFE3B0", fill="#0E0810"),
]
PALETTE_INDEX = {name: i for i, (name, _) in enumerate(PALETTES)}

LINE_ROLE = {"wall": "wall", "furn": "furn", "furn2": "furn2", "figure": "figure",
             **{f"jewel{i}": f"jewel{i}" for i in range(1, 7)}}
SURFACE_ROLE = {K.GLOW: "glow", K.SCREEN: "screen", K.CANVAS: "canvas", K.CANVAS2: "canvas2", K.GLASS: "glass"}


def add_world(film: Film, room: dict, edge_width=0.011, edge_intensity=4.0, max_distance=30.0):
    names = []
    for obj in room["objects"]:
        name, tree, role, bmin, bmax = obj[:5]
        opts = dict(edge_width=edge_width, edge_intensity=edge_intensity, max_distance=max_distance)
        if len(obj) > 5:
            opts.update(obj[5])
        own_line = opts.pop("own_line", False)
        film.sdf(name, tree, bmin=bmin, bmax=bmax, **opts)
        if not own_line:
            film.bind(LINE_ROLE[role], f"sdf/{name}/look/edge/color")
        film.bind("fill", f"sdf/{name}/surface/{K.FILL}/color")
        film.bind("fill", f"sdf/{name}/surface/{K.FLOOR}/color")
        film.bind("fill", f"sdf/{name}/surface/{K.ACCENT}/color")
        for k, r in SURFACE_ROLE.items():
            film.bind(r, f"sdf/{name}/surface/{k}/emission", "multiply")
        names.append(name)
    lights = []
    for lname, pos, kind in room.get("lights", []):
        color = [1.0, 0.72, 0.42] if kind == "lamp" else [0.5, 0.8, 1.0]
        film.point_light(lname, pos, color, 2.5 if kind == "lamp" else 1.2, 3.5 if kind == "lamp" else 2.2)
        film.bind("glow" if kind == "lamp" else "screen", f"lights/{lname}/color")
        lights.append(lname)
    return names, lights


def environment(fog_hex="#04061A", stem="all-you-got-pass2"):
    fog = srgb(fog_hex)
    return {"intensity": 0.0, "background": fog, "fogColor": fog, "lightRig": f"{stem}.rig.json",
            "volumeDensity": 0.022, "volumeAbsorption": 1.0, "volumeEmission": 0.0, "volumeScattering": 0.0,
            "volumeMaxDistance": 0.0, "volumeLocalLights": 0.0,
            "sky": {"enabled": True, "background": True, "useKeyLight": False, "zenithColor": fog,
                    "horizonColor": fog, "groundColor": fog, "sunColor": [1.0, 0.9, 0.8],
                    "sunDirection": [0.0, 0.05, -1.0], "sunIntensity": 0.0, "sunSize": 0.03, "sunGlow": 0.08,
                    "intensity": 1.0}}


PARAMS = {"temporal/mosh/enabled": True, "temporal/mosh/amount": 0.0, "temporal/mosh/shift": 0.0,
          "temporal/mosh/block": 40.0, "temporal/mosh/smear": 30.0, "temporal/mosh/frames": 10.0, "temporal/mosh/rate": 12.0,
          "camera/exposure/mode": 0, "camera/exposure/compensation": 0.0, "post/tonemap/operator": 1,
          "post/bloom/enabled": True, "post/bloom/intensity": 0.35, "post/bloom/threshold": 0.9,
          "post/grade/contrast": 1.08, "post/grade/saturation": 1.1, "post/output/vignette": 0.25,
          "post/output/grain": 0.0, "post/motionBlur/amount": 0.35}


def palettes(film: Film):
    for name, roles in PALETTES:
        film.palette(name, **roles)
    film.bind("fog", "scene/fogColor")
    film.bind("zenith", "env/sky/zenithColor")
    film.bind("horizon", "env/sky/horizonColor")
    film.bind("fog", "env/sky/groundColor")
    film.bind("sun", "env/sky/sunColor")


# =============================================================================================================
# KIT PREVIEW: every world, a few framings each, one second a shot (render as stills at fps 1).
# =============================================================================================================

def build_kit(palette_name="P2allyougot"):
    import outdoor2 as OD
    film = Film(end=40.0)
    palettes(film)
    shots = []

    def room_views(room, views):
        names, lights = add_world(film, room)
        for nm_, eye, look in views:
            shots.append((nm_, eye, look, names, lights))
    liv = RM.living_room()
    room_views(liv, [("liv-impact", (-0.6, 1.5, 1.95), (-0.6, 0.95, -1.6)), ("liv-couch", (1.9, 1.55, 1.75), (-1.9, 0.75, -0.35)),
                     ("liv-tv", (-1.3, 1.35, 1.8), (2.2, 0.85, -0.3))])
    bed = RM.bedroom()
    room_views(bed, [("bed-a", (1.3, 1.55, 1.55), (-0.6, 0.9, -1.4)), ("bed-b", (-1.6, 1.6, 1.5), (1.4, 1.1, -1.3))])
    kit_ = RM.kitchen()
    room_views(kit_, [("kit-a", (1.6, 1.55, 1.6), (-0.6, 0.9, -1.2)), ("kit-b", (-1.7, 1.5, 1.4), (1.2, 1.0, -1.0))])
    hall = RM.hallway()
    room_views(hall, [("hall-a", (0.0, 1.55, 0.7), (0.0, 1.2, -4.0))])
    stu = RM.study()
    room_views(stu, [("stu-a", (-1.2, 1.55, 1.4), (0.6, 0.95, -1.3))])
    bath = RM.bathroom()
    room_views(bath, [("bath-a", (1.0, 1.6, 1.2), (-0.8, 0.8, -0.6))])
    gal = RM.gallery()
    room_views(gal, [("gal-a", (0.0, 1.7, 3.1), (0.0, 0.9, 0.0)), ("gal-b", (2.6, 1.3, 2.4), (0.0, 1.0, 0.0))])
    # the open
    far = {"max_distance": 220.0}
    land = {"objects": [("landGround", OD.terrain(), "wall", (-170, -12, -170), (170, 6, 170), far),
                        ("landMtn", OD.mountains(), "furn2", (-130, -10, -175), (130, 50, -90), far),
                        ("landTrees", OD.grove([("pine", -6, -10, 3.2), ("pine", -9, -14, 4.0), ("round", 7, -12, 3.6),
                                                ("pine", 12, -20, 4.4), ("round", -15, -24, 4.0), ("pine", 3, -26, 3.8)]),
                         "furn", (-30, -6, -40), (30, 12, 2), far),
                        ("landStones", U_(OD.stones([(-3, -6, 0.7), (4, -8, 0.5), (9, -5, 0.9)]),
                                          OD.tufts([(-1.5, -4), (1.2, -5), (2.6, -3.5), (-2.8, -7)])),
                         "furn2", (-12, -6, -12), (12, 4, 0), far),
                        ("landRing", OD.lantern_ring(14.0, 7, 9.0, "ring"), "furn2", (-20, 3, -20), (20, 16, 20), far)],
            "lights": []}
    room_views(land, [("land-a", (0.0, OD.ground(0, 6) + 1.7, 6.0), (0.0, 3.0, -30.0)),
                      ("land-b", (0.0, OD.ground(0, 25) + 6.0, 25.0), (0.0, 6.0, -10.0))])
    tree = {"objects": [("treeTrunk", OD.tree_trunk(), "wall", (-1, -2.5, -1), (1, 35, 1), far),
                        ("treeA", OD.tree_branch_group(range(0, 5)), "furn", (-6, -1, -6), (6, 13, 6), far),
                        ("treeB", OD.tree_branch_group(range(5, 10)), "furn2", (-6, 9, -6), (6, 24, 6), far),
                        ("treeC", OD.tree_branch_group(range(10, 14)), "furn", (-6, 20, -6), (6, 34, 6), far)],
            "lights": []}
    room_views(tree, [("tree-a", (9.0, 8.0, 9.0), (0.0, 12.0, 0.0)), ("tree-b", (22.0, 14.0, 22.0), (0.0, 15.0, 0.0))])
    for i, (nm_, eye, look, names, lights) in enumerate(shots):
        e = list(eye)
        film.shot(nm_, i * 1.0, (i + 1) * 1.0, [e, [e[0] + 0.01, e[1], e[2] - 0.01]], look, nodes=names, lights=lights, fov=62)
    film.end = float(len(shots))
    film.track("palette/position", [(0.0, float(PALETTE_INDEX[palette_name])), (film.end, float(PALETTE_INDEX[palette_name]))])
    path = film.write(OUT, "all-you-got-pass2-kit", GRID, environment(stem="all-you-got-pass2-kit"),
                      dict(PARAMS, **{"post/motionBlur/amount": 0.0}))
    print("\n".join(film.report))
    print("wrote", path, len(shots), "views")


def U_(*parts):
    return K.U(*parts)


def check_clearance(film, step=0.1, warn=0.08):
    """The eye's distance to every SDF object of its shot (rest geometry, CPU), sampled through each shot: the
    closest approach per shot, and every shot that comes within `warn` metres of a surface. A CSG difference is
    only a bound near its cuts, so passing through a doorway reads about 0.09 m here although the jambs are
    0.4 m away; below 0.08 m is real."""
    import sdf_eval
    trees = {n["name"]: n["sdf"]["tree"]["root"] for n in film.nodes if n.get("kind") == "sdf"}
    print("clearance (closest approach of the eye to a surface, per shot):")
    for s in film.shots:
        worst = (1e9, None, None)
        tt = s["t0"] + 0.01
        while tt < s["t1"] - 0.01:
            cam = film.camera_at(tt)
            if cam:
                eye = cam[0]
                for nm_ in s["nodes"]:
                    if nm_ in trees and nm_ not in ("landGround", "stars"):
                        d = sdf_eval.evaluate(trees[nm_], eye)
                        if d < worst[0]:
                            worst = (d, nm_, round(tt, 2))
            tt += step
        flag = "  <-- TOO CLOSE" if worst[0] < warn else ""
        print(f"  {s['name']:<12} {worst[0]:7.3f} m  ({worst[1]} at {worst[2]} s){flag}")


def build_film(end=END, stem="all-you-got-pass2", clearance=False):
    import film_build as FB
    from liminal_text import place_words
    film = Film(end=end)
    palettes(film)
    # base tracks FIRST: a replace track overwrites everything before it in the list, so the constant bases
    # must come before the builder's add-mode tracks (hue sweeps, exposure washes, mosh breakdowns)
    base = [("post/bloom/intensity", 0.35), ("camera/exposure/compensation", 0.0), ("post/grade/hueShift", 0.0),
            ("post/lens/chromaticAberration", 0.0), ("post/lens/distortion", 0.0), ("temporal/mosh/amount", 0.0),
            ("temporal/mosh/shift", 0.0), ("post/sweep/intensity", 0.0), ("post/sweep/wash", 0.0), ("palette/saturation", 1.0)]
    for target, v in base:
        film.track(target, [(0.0, v), (end, v)])
    b = FB.build(film, add_world, PALETTE_INDEX, GRID)
    # the slow voices
    film.track("palette/position", b.pal + [(end, b.pal[-1][1], "step")])
    film.track("camera/breath/amount", sorted(b.breath) + [(end, b.breath[-1][1])])
    film.track("palette/value", sorted(b.val, key=lambda k: k[0]) + [(end, 1.0)])
    # cuts: no motion blur on the first frame of a shot (its previous frame is another camera)
    mb = [(0.0, 0.35, "step")]
    for tc in sorted(set(b.cuts)):
        if tc <= 0.0:
            continue
        mb += [(tc - 0.002, 0.35, "step"), (tc - 0.001, 0.0, "step"), (tc + 0.045, 0.35, "step")]
    film.track("post/motionBlur/amount", mb)
    # the words: each section's lettering has its own voice
    style_fonts(b.words)
    bad = film.check_words(b.words)
    print(f"words placed without a clear wall and line of sight: {getattr(b, 'unplaced', [])}")
    print(f"words not seen when they appear: {len(bad)} of {len(b.words)}")
    for row in bad:
        print("  ", row)
    out = place_words(b.words, grid="song")
    film.nodes += out["nodes"]
    film.events += out["events"]
    film.routes += out["routes"]
    film.bindings += out["bindings"]
    if clearance:
        check_clearance(film)
    path = film.write(OUT, stem, GRID, environment(stem=stem), PARAMS)
    print(f"wrote {path}: {len(film.shots)} shots, {len(film.nodes)} nodes, {len(film.routes)} routes, "
          f"{len(film.events)} grid events, {len(b.words)} words")
    return path


def style_fonts(words):
    """A typeface per section (the brief's 'the text itself can have personality'): Menlo on screens, Didot on
    the lonely verse 1 walls, LET / IT / GO hand-set in three faces, DIN Condensed for verse 2's tension,
    American Typewriter for bridge 2's question, Marker Felt for the dance, Futura and Rockwell outside."""
    def F(family, weight=0.6, italic=False):
        return {"family": family, "weight": weight, "italic": italic}
    for w in words:
        t0, text, role = w["t0"], w["text"], w.get("role", "word")
        if role == "screen":
            w["font"] = F("Menlo", 0.7)
        elif t0 < 37.4:
            w["font"] = F("Futura", 0.7)
        elif t0 < 87.4:
            w["font"] = F("Didot", 0.5, role != "word") if role == "word" else F("Futura", 0.6)
        elif t0 < 92.48:
            w["font"] = F("Futura", 0.8)
        elif t0 < 110.0:
            w["font"] = {"LET": F("Futura", 0.85), "IT": F("Didot", 0.5, True), "GO": F("Impact", 0.7)}.get(text, F("Futura", 0.7))
        elif t0 < 145.3:
            w["font"] = F("DIN Condensed", 0.8) if role == "word" else F("American Typewriter", 0.6)
        elif t0 < 165.1:
            w["font"] = F("Avenir Next", 0.85)
        elif t0 < 182.4:
            w["font"] = F("Impact", 0.7) if text.startswith("GOT") else F("American Typewriter", 0.6)
        elif t0 < 199.7:
            w["font"] = F("Marker Felt", 0.7)
        elif text in ("IT'S", "JUST", "STEPS", "IN", "A", "PROCESS"):
            w["font"] = F("Rockwell", 0.7)
        elif text == "FOR YOUR LIFE":
            w["font"] = F("Didot", 0.7)
        else:
            w["font"] = F("Futura", 0.85)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kit", action="store_true")
    ap.add_argument("--palette", default="P2allyougot")
    ap.add_argument("--end", type=float, default=END)
    ap.add_argument("--clearance", action="store_true", help="check every shot's eye against its SDF objects (CPU)")
    a = ap.parse_args()
    if a.kit:
        build_kit(a.palette)
    else:
        build_film(a.end, clearance=a.clearance)


if __name__ == "__main__":
    main()
