#!/usr/bin/env python3
"""The contact lab's field of prints: snow under a low sun, wet sand, mud, tall grass, and a plank bridge with a ramp at each
end. A visitor walks through all of it, two more cross over and under the bridge, a craft lands, and a crowd wears a path. Everything else is in
the repository already.

    python3 tools/make_contact_marks.py      writes assets/contact-lab/snowfield.glb and tests/fixtures/labs/contact/contact-snow.*
"""
import json
import math

from make_contact_meadow import ROOT, write_glb

WIDE, DEEP, STEP = 72.0, 44.0, 0.5
BRIDGE = (-20.0, 6.0, 1.9, 1.5)  # x of its middle, z, height, and half its width


def height(x, z):
    """Soft drifts, level where somebody walks."""
    drift = 0.16 * math.sin(0.33 * x + 0.6) * math.cos(0.41 * z) + 0.07 * math.sin(0.9 * x - 0.5 * z)
    level = min(1.0, max(0.0, (z + 9.0) / 5.0))
    # A script moves the visitor and the one below at one height, so their ways are level or they would hover over the snow.
    way = min(abs(z - 0.6), math.hypot(x + 20.0, max(abs(z - 6.0) - 6.5, 0.0)))
    beside = min(1.0, max(0.0, (way - 0.6) / 2.2))
    return drift * level * level * beside * beside * (3.0 - 2.0 * beside) * (1.0 if x < 7.0 else max(0.25, 1.0 - 0.25 * (x - 7.0)))


def ground():
    parts = {}
    for i in range(int(WIDE / STEP)):
        for j in range(int(DEEP / STEP)):
            x, z = -WIDE / 2 + i * STEP, -DEEP / 2 + j * STEP
            edge = x + 0.6 * math.sin(0.7 * z)
            material = "Snow" if edge < 7.0 or z < -7.0 else "Sand" if edge < 13.0 else "Mud" if edge < 19.0 else "Meadow"
            v, f, at = parts.setdefault(material, ([], [], {}))
            q = []
            for px, pz in ((x, z), (x, z + STEP), (x + STEP, z + STEP), (x + STEP, z)):
                if (px, pz) not in at:
                    at[px, pz] = len(v)
                    v.append((px, height(px, pz), pz))
                q.append(at[px, pz])
            f += [q[0], q[1], q[2], q[0], q[2], q[3]]
    return {k: (v, f) for k, (v, f, _) in parts.items()}


def bridge():
    """A deck along x with a ramp at each end: tops, undersides and sides."""
    x, z, h, w = BRIDGE
    top = [(x - 8.0, -0.05), (x - 3.0, h), (x + 3.0, h), (x + 8.0, -0.05)]
    v, f = [], []
    for (xa, ya), (xb, yb) in zip(top, top[1:]):
        b = len(v)
        for y in (0.0, -0.18):
            v += [(xa, ya + y, z - w), (xb, yb + y, z - w), (xb, yb + y, z + w), (xa, ya + y, z + w)]
        f += [b, b + 3, b + 2, b, b + 2, b + 1, b + 4, b + 5, b + 6, b + 4, b + 6, b + 7]
        for p, q in ((0, 1), (1, 2), (2, 3), (3, 0)):
            f += [b + p, b + q, b + q + 4, b + p, b + q + 4, b + p + 4]
    return v, f


def person(name, at, facing=90, **more):
    return {"name": name, "kind": "gltf", "asset": "../../../../assets/imported/alien.gltf", "position": at, "rotation": [0, facing, 0],
            "scale": [0.02, 0.02, 0.02], "animation": {"state": "Idle", "blend": 0.25, "cullDistance": 0.0, **more}}


GAIT = {"walkSpeed": 1.06, "runSpeed": 2.3, "accel": 2.0, "decel": 3.0, "matchRate": True, "rateMin": 0.5, "rateMax": 1.6, "blend": 0.25}
CLIPS = {"idle": "Idle", "walk": "Walk", "run": "Run", "turn": "Idle"}


def mind(name, segments):
    return {"name": name, "node": name, "seed": 7, "clips": CLIPS, "gait": GAIT, "behaviors": [{"kind": "motionScript", "segments": segments}]}


def scene():
    a = "../../../../assets/"
    x, z, _, _ = BRIDGE
    nodes = [{"name": "field", "kind": "gltf", "asset": a + "contact-lab/snowfield.glb"},
             {"name": "tall grass", "kind": "procedural",
              "procedural": {"source": {"kind": "mesh", "asset": a + "kenney/grass_large.glb"},
                             "distribution": {"kind": "grid", "gridCount": [40, 1, 36], "gridSpacing": [0.27, 1.0, 0.27]},
                             "variation": {"seed": 5, "position": [0.13, 0.0, 0.13], "rotation": [0.0, 3.14, 0.0], "uniformScale": 0.35},
                             "sourceTransform": {"scale": [2.0, 2.0, 2.0]}, "motion": {"windSensitivity": 0.5, "tipAmplitude": 0.1}},
              "position": [25.5, 0.0, 0.5]}]
    for i, (model, rx, rz, s) in enumerate([("rock_largeA", -6.0, -5.2, 3.4), ("rock_tallB", 3.6, 6.6, 3.4), ("rock_largeC", -13.0, -4.6, 3.0)]):
        nodes.append({"name": f"rock {i + 1}", "kind": "gltf", "asset": f"{a}kenney/{model}.glb", "position": [rx, round(height(rx, rz) - 0.08, 3), rz],
                      "scale": [s, s, s]})
    nodes += [person("visitor", [-9.0, 0.0, 0.6]), *[person(f"climber {i + 1}", [x - 7.2 + 1.5 * i, round(0.29 + 0.585 * i, 3), z - 0.3 + 0.6 * i], crowd="climbers") for i in range(2)],
              person("below", [x, 0.0, z - 6.0], 0)]
    nodes.append({"name": "craft", "kind": "gltf", "asset": a + "imported/ufo.gltf", "position": [-2.0, 9.0, -3.4], "scale": [0.006, 0.006, 0.006]})
    for i in range(200):
        n = person(f"walker {i + 1:03d}", [round(-33.0 + 0.75 * (i // 10), 2), 0.0, round(-18.6 + 0.9 * (i % 10), 2)], blend=0.2, crowd="walkers")
        nodes.append(n)
    ground_foot = {"kind": "foot", "with": "ground"}
    return {
        "format": "avgen-scene", "version": 1, "name": "contact-snow",
        "camera": {"mode": 1, "position": [-5.2, 1.5, 4.6], "target": [-3.4, 0.2, 0.4], "fov": 44.0, "orbitSpeed": 0.0},
        "environment": {"intensity": 0.55, "skyIntensity": 0.8,
                        "sky": {"enabled": True, "background": True, "zenithColor": [0.12, 0.22, 0.42], "horizonColor": [0.62, 0.52, 0.48],
                                "groundColor": [0.3, 0.32, 0.38], "haze": 0.4, "sunColor": [1.0, 0.78, 0.55], "sunIntensity": 10.0,
                                "sunDirection": [0.72, 0.22, -0.66]}},
        "lights": [{"name": "sun", "type": "directional", "direction": [-0.72, -0.22, 0.66], "color": [1.0, 0.8, 0.6], "intensity": 3.0, "castsShadow": True}],
        "nodes": nodes,
        "entities": [mind("visitor", [{"seconds": 1.0}, {"seconds": 36.0, "speed": 1.1}]),
                     mind("below", [{"seconds": 1.0}, {"seconds": 11.0, "speed": 1.1}])],
        "crowd": {"surface": {"backend": "navmesh", "bounds": 35.0, "cellSize": 0.15, "cellHeight": 0.05},
                  "groups": [{"name": n, "radius": 0.3, "speed": [0.95, 1.15], "speedBuckets": 3, "maxSpeed": 1.6, "neighbourDist": 3.0,
                              "maxNeighbours": 10, "timeHorizon": 2.0, "turnRate": 6.0, "seed": 301,
                              "gait": {**GAIT, "walkSpeed": 1.0624, "runSpeed": 2.2854, "blend": 0.2}, "clips": {k: CLIPS[k] for k in ("idle", "walk", "run")}}
                             for n in ("walkers", "climbers")],
                  "schedule": [{"at": 0.5, "group": "walkers", "command": "goto", "area": {"center": [18.0, -14.5], "halfExtents": [9.0, 3.5]}, "stagger": 6.0},
                               {"at": 1.0, "group": "climbers", "command": "goto", "area": {"center": [x + 9.0, z], "halfExtents": [0.6, 0.8]}}]},
        "contacts": {"rules": [
            {"name": "snow prints", "when": {**ground_foot, "surface": "snow"}, "do": [{"mark": {"depth": 0.06, "rim": 0.01}}]},
            {"name": "sand prints", "when": {**ground_foot, "surface": "sand"}, "do": [{"mark": {"depth": 0.018, "rim": 0.004, "wet": 0.8, "dries": 40}}]},
            {"name": "mud prints", "when": {**ground_foot, "surface": "mud"}, "do": [{"mark": {"depth": 0.035, "rim": 0.012, "wet": 1, "dries": 240}}]},
            {"name": "snowy boots", "when": {**ground_foot, "surface": "wood"}, "do": [{"mark": {"depth": 0, "stain": 0.7, "color": [0.8, 0.85, 0.92]}}]},
            {"name": "trodden grass", "when": {"entity": "visitor", "surface": "meadow"}, "do": [{"mark": {"shape": "trail", "depth": 0, "flatten": 0.8}}]},
            {"name": "landing", "when": {"kind": ["landing", "object"], "entity": "craft"}, "do": [{"mark": {"depth": 0.12, "rim": 0.03}}]}]},
    }


def main():
    parts = ground()
    colours = {"Snow": (0.80, 0.84, 0.90), "Sand": (0.52, 0.42, 0.28), "Mud": (0.20, 0.14, 0.09), "Meadow": (0.10, 0.17, 0.05)}
    write_glb(ROOT / "assets/contact-lab/snowfield.glb",
              [(f"{k}_Ground", k, colours[k], *parts[k]) for k in colours] + [("Footbridge", "Planks", (0.24, 0.15, 0.08), *bridge())])
    lab = ROOT / "tests/fixtures/labs/contact"
    (lab / "contact-snow.scene.json").write_text(json.dumps(scene(), indent=1) + "\n")
    keys = [(0.0, 9.0), (3.0, 9.0), (8.0, 0.2), (11.0, 0.2), (15.0, 9.0), (60.0, 9.0)]  # down, and away again
    (lab / "contact-snow.json").write_text(json.dumps({
        "format": "avgen-project", "version": 4, "app": {"name": "avgen", "version": "0.1.0"},
        "assets": {"scene": {"kind": "composition", "path": {"path": "contact-snow.scene.json"}}}, "parameters": {},
        "timeline": {"tracks": [{"target": "nodes/craft/position", "component": -1, "enabled": True, "mode": "replace", "timeBase": "seconds",
                                 "loopLength": 0.0, "keys": [{"interp": "easeInOut", "time": t, "value": [-2.0, y, -3.4]} for t, y in keys]}]},
    }, indent=1) + "\n")


if __name__ == "__main__":
    main()
