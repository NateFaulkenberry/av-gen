#!/usr/bin/env python3
"""The Lighting Lab's crowded-froxel fixture (R1, ADR-2219): what the 32-light cluster cap does to a real frame.

Edit this script, not the JSON beside it: crowded-froxels.json and crowded-froxels.scene.json are its output, and
`build.py --check` fails when the committed files differ from what it would write, byte for byte.

A night market seen from above its edge:
  * a 14 x 14 grid of stall lamps, 3 m apart, 3 m up, every one with a 4 m reach (196 point lights): the many-lights
    repro (RT lab case 04's 200 lights at 4 m). Each froxel near the ground sees a handful of them, so this is the
    density at which the cap should *not* bite, and the control for the next item;
  * a lantern rack: 40 coloured point lights inside a 1.5 m ball at (0, 4, -8), each reaching 6 m. Every froxel the
    rack's ball of reach covers carries 40 lights before the stall lamps are counted, so the cap bites there;
  * one key spot, the brightest light in the scene, straight down onto the rack from 10 m -- and *last* in the light
    buffer. The cap is resolved in buffer order, so in the froxels round the rack the key is the light that is
    dropped: the failure the frame shows is a dark hole in the brightest pool of light on the ground, not a missing
    lantern.
A dim directional moon is the control: directional lights never enter the grid.

Procedural geometry only; no assets. Stdlib only. Deterministic.
"""
import json
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
STEM = "crowded-froxels"


def box(name, position, size, color):
    return {
        "name": name,
        "kind": "procedural",
        "position": position,
        "procedural": {
            "source": {"kind": "box", "size": size, "subdivisions": 1},
            "distribution": {"kind": "single"},
            "castsShadow": True,
            "material": {"baseColor": color, "roughness": 0.85, "metallic": 0.0},
        },
    }


def r(v):
    return [round(x, 4) for x in v]


def scene():
    lights = [{"name": "moon", "type": "directional", "direction": [0.3, -0.8, -0.5], "color": [0.55, 0.65, 1.0],
               "intensity": 0.08, "castsShadow": False}]
    for i in range(14):
        for j in range(14):
            lights.append({"name": f"stall-{i:02d}-{j:02d}", "type": "point",
                           "position": r([-19.5 + 3.0 * i, 3.0, -27.5 + 3.0 * j]), "color": [1.0, 0.72, 0.42],
                           "intensity": 40.0, "range": 4.0, "castsShadow": False})
    # The rack: a golden-angle spiral on a 1.5 m ball, so 40 points are spread evenly and the order is fixed.
    palette = [[1.0, 0.2, 0.25], [1.0, 0.6, 0.1], [0.2, 0.9, 0.5], [0.3, 0.5, 1.0], [0.85, 0.3, 1.0]]
    golden = math.pi * (3.0 - math.sqrt(5.0))
    for k in range(40):
        y = 1.0 - 2.0 * (k + 0.5) / 40.0
        rad = math.sqrt(1.0 - y * y)
        a = golden * k
        p = [1.5 * rad * math.cos(a), 4.0 + 1.5 * y, -8.0 + 1.5 * rad * math.sin(a)]
        lights.append({"name": f"lantern-{k:02d}", "type": "point", "position": r(p), "color": palette[k % 5],
                       "intensity": 30.0, "range": 6.0, "castsShadow": False})
    lights.append({"name": "key", "type": "spot", "position": [0.0, 10.0, -8.0], "direction": [0.0, -1.0, 0.0],
                   "color": [1.0, 1.0, 1.0], "intensity": 6000.0, "range": 30.0, "innerCone": 20.0,
                   "outerCone": 32.0, "castsShadow": False})
    nodes = [box("ground", [0.0, -0.1, -10.0], [90.0, 0.2, 90.0], [0.42, 0.42, 0.43])]
    for i in range(7):  # stall counters every other lamp column, so the lamps have something to light
        for j in range(7):
            nodes.append(box(f"counter-{i}-{j}", [-18.0 + 6.0 * i, 0.5, -26.0 + 6.0 * j], [1.6, 1.0, 0.8],
                             [0.5, 0.46, 0.4]))
    return {
        "format": "avgen-scene",
        "version": 1,
        "name": "Lighting Lab: crowded froxels",
        "_note": __doc__.split("\n\n")[1].replace("\n", " ").strip(),
        "camera": {"mode": 1, "position": [0.0, 7.0, 16.0], "target": [0.0, 1.0, -9.0], "fov": 55.0,
                   "orbitSpeed": 0.0},
        "environment": {"background": [0.01, 0.012, 0.02], "skyIntensity": 0.0, "skybox": False,
                        "lightFromEnvironment": False, "intensity": 0.0, "fogHeightAmount": 0.0,
                        "fallbackAmbient": False},
        "lights": lights,
        "nodes": nodes,
    }


def project():
    return {
        "format": "avgen-project",
        "version": 4,
        "_note": "The Lighting Lab's crowded-froxel fixture; see build.py beside it.",
        "app": {"name": "avgen", "version": "0.1.0"},
        "assets": {"scene": {"kind": "composition", "path": STEM + ".scene.json"}},
        "parameters": {},
        "sources": [],
        "routes": [],
        "timeline": {"enabled": True, "tracks": [], "cues": []},
        "render": {"width": 1920, "height": 1080, "fps": 30, "output": "sequence", "path": "renders/" + STEM},
    }


def outputs():
    return {STEM + ".scene.json": json.dumps(scene(), indent=1) + "\n",
            STEM + ".json": json.dumps(project(), indent=1) + "\n"}


def main(argv):
    files = outputs()
    if "--check" in argv:
        stale = [n for n, t in files.items()
                 if not os.path.exists(os.path.join(HERE, n)) or open(os.path.join(HERE, n), encoding="utf-8").read() != t]
        if stale:
            print("stale (run tests/fixtures/labs/lighting/crowded/build.py): " + ", ".join(stale))
            return 1
        print(f"ok: {len(files)} files match")
        return 0
    for name, text in files.items():
        with open(os.path.join(HERE, name), "w", encoding="utf-8") as f:
            f.write(text)
    print(f"wrote {len(files)} files")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
