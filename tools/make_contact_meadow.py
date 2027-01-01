#!/usr/bin/env python3
"""The contact lab's two places, each a GLB as a modelling program would export it with the scene and project that use it:
a meadow whose plants bend, and a moss floor at night that lights up underfoot, with a pool, mushrooms and a crowd. Everything else is in the repository already (Kenney and Quaternius, CC0).

    python3 tools/make_contact_meadow.py      writes assets/contact-lab/ and tests/fixtures/labs/contact/
"""
import json
import math
import random
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SIZE, STEP = 48.0, 1.0


def height(x, z):
    d = math.hypot(x, z)
    rim = max(0.0, (d - 13.0) / 11.0)
    return 2.6 * rim * rim * (1.0 + 0.35 * math.sin(3.0 * math.atan2(z, x) + 0.8)) if rim > 0 else 0.0


def ground():
    """Two sheets of one surface: moss, and a sandy clearing where the craft comes down."""
    n = int(SIZE / STEP)
    parts = {"Moss": ([], []), "Sand": ([], [])}
    seen = {"Moss": {}, "Sand": {}}
    for i in range(n):
        for j in range(n):
            x, z = -SIZE / 2 + i * STEP, -SIZE / 2 + j * STEP
            sand = math.hypot(x + STEP / 2 - 5.5, z + STEP / 2 + 5.0) < 2.8
            material = "Sand" if sand else "Moss"
            v, f = parts[material]
            at = seen[material]
            q = []
            for px, pz in ((x, z), (x, z + STEP), (x + STEP, z + STEP), (x + STEP, z)):
                if (px, pz) not in at:
                    at[px, pz] = len(v)
                    v.append((px, height(px, pz), pz))
                q.append(at[px, pz])
            f += [q[0], q[1], q[2], q[0], q[2], q[3]]
    return parts


def fern(at, seed):
    rng = random.Random(seed)
    v, f = [], []
    for k in range(11):
        turn = 2.0 * math.pi * k / 11 + rng.uniform(-0.2, 0.2)
        length, rise = rng.uniform(0.55, 0.8), rng.uniform(0.55, 0.8)
        out, side = (math.cos(turn), math.sin(turn)), (-math.sin(turn), math.cos(turn))
        for s in range(7):
            t = s / 6
            w = 0.10 * math.sin(math.pi * min(1.0, 0.12 + 0.88 * t)) * (0.55 if s % 2 else 1.0)
            r, y = length * t, rise * (1.6 * t - 0.9 * t * t)
            for sign in (-1, 1):
                v.append((at[0] + out[0] * r + side[0] * w * sign, y, at[1] + out[1] * r + side[1] * w * sign))
            if s:
                b = len(v) - 4
                f += [b, b + 1, b + 3, b, b + 3, b + 2, b, b + 3, b + 1, b, b + 2, b + 3]
    return v, f


def normals(v, f):
    n = [[0.0, 0.0, 0.0] for _ in v]
    for a, b, c in zip(f[::3], f[1::3], f[2::3]):
        p, q, r = v[a], v[b], v[c]
        u, w = [q[k] - p[k] for k in range(3)], [r[k] - p[k] for k in range(3)]
        cross = (u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0])
        up = 1.0 if cross[1] >= 0 else -1.0
        for i in (a, b, c):
            for k in range(3):
                n[i][k] += up * cross[k]
    return [tuple(c / (math.sqrt(sum(d * d for d in m)) or 1.0) for c in m) for m in n]


def write_glb(path, meshes):
    """meshes: (node name, material name, colour, positions, indices)"""
    blob, views, accessors, out = b"", [], [], []
    materials = []
    for name, material, colour, v, f in meshes:
        attrs = {}
        for key, rows in (("POSITION", v), ("NORMAL", normals(v, f))):
            data = b"".join(struct.pack("<3f", *r) for r in rows)
            views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(data), "target": 34962})
            acc = {"bufferView": len(views) - 1, "componentType": 5126, "count": len(rows), "type": "VEC3"}
            if key == "POSITION":
                acc["min"] = [min(struct.unpack("<f", struct.pack("<f", r[k]))[0] for r in rows) for k in range(3)]
                acc["max"] = [max(struct.unpack("<f", struct.pack("<f", r[k]))[0] for r in rows) for k in range(3)]
            accessors.append(acc)
            attrs[key] = len(accessors) - 1
            blob += data
        data = struct.pack(f"<{len(f)}I", *f)
        views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(data), "target": 34963})
        accessors.append({"bufferView": len(views) - 1, "componentType": 5125, "count": len(f), "type": "SCALAR"})
        blob += data
        materials.append({"name": material, "doubleSided": True,
                          "pbrMetallicRoughness": {"baseColorFactor": [*colour, 1.0], "metallicFactor": 0.0, "roughnessFactor": 0.9}})
        out.append((name, {"primitives": [{"attributes": attrs, "indices": len(accessors) - 1, "material": len(materials) - 1}]}))
    doc = {"asset": {"version": "2.0", "generator": "tools/make_contact_meadow.py"}, "scene": 0,
           "scenes": [{"nodes": list(range(len(out)))}],
           "nodes": [{"name": name, "mesh": i} for i, (name, _) in enumerate(out)],
           "meshes": [{"name": name, **m} for name, m in out], "materials": materials, "accessors": accessors,
           "bufferViews": views, "buffers": [{"byteLength": len(blob)}]}
    text = json.dumps(doc, separators=(",", ":")).encode()
    text += b" " * (-len(text) % 4)
    path.write_bytes(struct.pack("<4sII", b"glTF", 2, 28 + len(text) + len(blob)) + struct.pack("<I4s", len(text), b"JSON") + text +
                     struct.pack("<I4s", len(blob), b"BIN\0") + blob)


def scene():
    a = "../../../../assets/"
    nodes = [
        {"name": "ground", "kind": "gltf", "asset": a + "contact-lab/meadow.glb"},
        {"name": "grass", "kind": "procedural",
         "procedural": {"source": {"kind": "mesh", "asset": a + "kenney/grass_large.glb"},
                        "distribution": {"kind": "grid", "gridCount": [72, 1, 44], "gridSpacing": [0.27, 1.0, 0.27]},
                        "variation": {"seed": 5, "position": [0.13, 0.0, 0.13], "rotation": [0.0, 3.14, 0.0], "uniformScale": 0.35},
                        "sourceTransform": {"scale": [2.0, 2.0, 2.0]},
                        "motion": {"windSensitivity": 0.5, "tipAmplitude": 0.12}},
         "position": [-3.5, 0.0, -0.4]},
    ]
    for i, (model, x, z, s) in enumerate([("plant_bushLarge", -1.2, 1.1, 2.4), ("plant_bushDetailed", 2.6, 2.7, 2.2), ("plant_bushLarge", -6.5, 3.2, 2.8),
                                          ("plant_bushSmall", 4.9, 1.0, 2.4), ("plant_bushDetailed", -4.2, -1.6, 2.4)]):
        nodes.append({"name": f"bush {i + 1}", "kind": "gltf", "asset": f"{a}kenney/{model}.glb", "position": [x, 0.0, z], "scale": [s, s, s]})
    for i, (model, x, z, s) in enumerate([("rock_largeA", -11.0, -7.0, 4.0), ("rock_tallB", 11.5, 5.0, 4.0), ("rock_largeC", 1.5, -13.0, 5.0)]):
        nodes.append({"name": f"rock {i + 1}", "kind": "gltf", "asset": f"{a}kenney/{model}.glb", "position": [x, height(x, z) - 0.1, z], "scale": [s, s, s]})
    nodes.append({"name": "visitor", "kind": "gltf", "asset": a + "imported/alien.gltf", "position": [-9.0, 0.0, 1.9], "rotation": [0, 90, 0],
                  "scale": [0.02, 0.02, 0.02], "animation": {"state": "Idle", "blend": 0.25, "cullDistance": 0.0}})
    nodes.append({"name": "craft", "kind": "gltf", "asset": a + "imported/ufo.gltf", "position": [5.5, 9.0, -5.0], "scale": [0.009, 0.009, 0.009]})
    return {
        "format": "avgen-scene", "version": 1, "name": "contact-meadow",
        "camera": {"mode": 1, "position": [-2.6, 4.4, 6.9], "target": [-2.1, 0.1, 1.5], "fov": 44.0, "orbitSpeed": 0.0},
        "environment": {"intensity": 1.0, "skyIntensity": 1.0,
                        "sky": {"enabled": True, "background": True, "zenithColor": [0.10, 0.22, 0.42], "horizonColor": [0.55, 0.62, 0.62],
                                "groundColor": [0.05, 0.07, 0.05], "haze": 0.4, "sunColor": [1.0, 0.86, 0.66], "sunIntensity": 12.0,
                                "sunDirection": [-0.6, 0.42, -0.68]}},
        "lights": [{"name": "sun", "type": "directional", "direction": [0.6, -0.42, 0.68], "color": [1.0, 0.84, 0.62], "intensity": 3.4, "castsShadow": True}],
        "wind": {"enabled": True, "speed": 0.35},
        "nodes": nodes,
        "entities": [{"name": "visitor", "node": "visitor", "seed": 7,
                      "clips": {"idle": "Idle", "walk": "Walk", "run": "Run", "turn": "Idle"},
                      "gait": {"walkSpeed": 1.06, "runSpeed": 2.3, "accel": 2.0, "decel": 3.0, "matchRate": True, "rateMin": 0.5, "rateMax": 1.6, "blend": 0.25},
                      "behaviors": [{"kind": "motionScript", "segments": [{"seconds": 1.0}, {"seconds": 11.0, "speed": 1.1}, {"seconds": 1.5, "turn": 1.0},
                                                                          {"seconds": 4.0, "speed": 1.1}]}]}],
    }


POOL = (1.7, 1.9, 2.3, 1.5)  # x, z, and half its width each way


def moss_floor():
    """A flat floor with a pool in it: the moss round it, the bed under it, and the water as a sheet of its own."""
    step = 0.25
    parts = {"Moss": ([], []), "Mud": ([], [])}
    seen = {"Moss": {}, "Mud": {}}

    def bed(x, z):
        d = math.hypot((x - POOL[0]) / POOL[2], (z - POOL[1]) / POOL[3])
        return -0.35 * max(0.0, 1.0 - d * d)

    def quads(x0, x1, z0, z1, size, keep, y):
        for i in range(round((x1 - x0) / size)):
            for j in range(round((z1 - z0) / size)):
                x, z = x0 + i * size, z0 + j * size
                material = keep(x + size / 2, z + size / 2)
                if material is None:
                    continue
                v, f = parts[material]
                at = seen[material]
                q = []
                for px, pz in ((x, z), (x, z + size), (x + size, z + size), (x + size, z)):
                    if (px, pz) not in at:
                        at[px, pz] = len(v)
                        v.append((px, y(px, pz), pz))
                    q.append(at[px, pz])
                f += [q[0], q[1], q[2], q[0], q[2], q[3]]

    inside = lambda x, z: math.hypot((x - POOL[0]) / POOL[2], (z - POOL[1]) / POOL[3]) < 1.0
    near = lambda x, z: -2.0 <= x <= 6.0 and -1.0 <= z <= 5.0
    quads(-2.0, 6.0, -1.0, 5.0, step, lambda x, z: "Mud" if inside(x, z) else "Moss", bed)
    quads(-28.0, 28.0, -28.0, 28.0, 1.0, lambda x, z: None if near(x, z) else "Moss", lambda x, z: 0.0)
    v, f = [(POOL[0], -0.03, POOL[1])], []
    for k in range(48):
        a = 2.0 * math.pi * k / 48
        v.append((POOL[0] + POOL[2] * 0.97 * math.cos(a), -0.03, POOL[1] + POOL[3] * 0.97 * math.sin(a)))
        f += [0, 1 + (k + 1) % 48, 1 + k]
    parts["Pool"] = (v, f)
    return parts


def night_scene():
    a = "../../../../assets/"
    nodes = [{"name": "floor", "kind": "gltf", "asset": a + "contact-lab/moss-floor.glb",
              "waterMaterials": {"Pool": {"shallowColor": [0.03, 0.08, 0.10], "deepColor": [0.005, 0.015, 0.03], "clarity": 0.8,
                                          "ripple": 0.2, "foam": 0.0}}},
             {"name": "young grass", "kind": "procedural",
              "procedural": {"source": {"kind": "mesh", "asset": a + "kenney/grass.glb"},
                             "distribution": {"kind": "grid", "gridCount": [44, 1, 22], "gridSpacing": [0.2, 1.0, 0.2]},
                             "variation": {"seed": 9, "position": [0.1, 0.0, 0.1], "rotation": [0.0, 3.14, 0.0], "uniformScale": 0.45},
                             "sourceTransform": {"scale": [0.8, 0.8, 0.8]}},
              "position": [-5.0, 0.0, 2.0]}]
    for i, (model, x, z, s) in enumerate([("mushroom_redGroup", -6.6, 2.35, 3.0), ("mushroom_tanTall", -4.6, 1.5, 3.2), ("mushroom_tanGroup", -3.0, 2.3, 3.0),
                                          ("mushroom_redTall", -1.7, 1.5, 3.0), ("mushroom_tanGroup", -5.4, 4.3, 3.4), ("mushroom_red", 5.0, 3.9, 3.6)]):
        nodes.append({"name": f"mushroom {i + 1}", "kind": "gltf", "asset": f"{a}kenney/{model}.glb", "position": [x, 0.0, z], "scale": [s, s, s],
                      "tags": ["plant"]})
    for i, (model, x, z, s) in enumerate([("rock_largeA", 6.8, -1.2, 3.0), ("rock_tallB", -8.4, -2.6, 3.0), ("log_large", 4.6, 6.0, 2.4)]):
        nodes.append({"name": f"rock {i + 1}", "kind": "gltf", "asset": f"{a}kenney/{model}.glb", "position": [x, 0.0, z], "scale": [s, s, s]})
    person = {"kind": "gltf", "asset": a + "imported/alien.gltf", "rotation": [0, 90, 0], "scale": [0.02, 0.02, 0.02]}
    nodes.append({"name": "visitor", **person, "position": [-9.0, 0.0, 1.9], "animation": {"state": "Idle", "blend": 0.25, "cullDistance": 0.0}})
    for i in range(200):
        nodes.append({"name": f"walker {i + 1:03d}", **person, "position": [round(-22.0 + 0.8 * (i // 10), 2), 0.0, round(-13.6 + 0.9 * (i % 10), 2)],
                      "animation": {"state": "Idle", "blend": 0.2, "cullDistance": 0.0, "crowd": "walkers"}})
    foot = {"kind": "foot", "with": "ground"}
    return {
        "format": "avgen-scene", "version": 1, "name": "contact-moss",
        "camera": {"mode": 1, "position": [-1.6, 2.6, 7.6], "target": [-1.0, 0.3, 0.0], "fov": 46.0, "orbitSpeed": 0.0},
        "environment": {"intensity": 0.5, "skyIntensity": 0.35,
                        "sky": {"enabled": True, "background": True, "zenithColor": [0.02, 0.04, 0.10], "horizonColor": [0.08, 0.12, 0.20],
                                "groundColor": [0.01, 0.015, 0.02], "haze": 0.4, "sunColor": [0.6, 0.75, 1.0], "sunIntensity": 0.6,
                                "sunDirection": [-0.6, 0.5, -0.6]}},
        "lights": [{"name": "moon", "type": "directional", "direction": [0.6, -0.5, 0.6], "color": [0.55, 0.7, 1.0], "intensity": 0.7, "castsShadow": True}],
        "nodes": nodes,
        "entities": [{"name": "visitor", "node": "visitor", "seed": 7,
                      "clips": {"idle": "Idle", "walk": "Walk", "run": "Run", "turn": "Idle"},
                      "gait": {"walkSpeed": 1.06, "runSpeed": 2.3, "accel": 2.0, "decel": 3.0, "matchRate": True, "rateMin": 0.5, "rateMax": 1.6, "blend": 0.25},
                      "behaviors": [{"kind": "motionScript", "segments": [{"seconds": 1.0}, {"seconds": 14.0, "speed": 1.1}]}]}],
        "crowd": {"surface": {"backend": "navmesh", "bounds": 27.0},
                  "groups": [{"name": "walkers", "radius": 0.3, "speed": [0.95, 1.15], "speedBuckets": 3, "maxSpeed": 1.6, "neighbourDist": 3.0,
                              "maxNeighbours": 10, "timeHorizon": 2.0, "turnRate": 6.0, "seed": 301,
                              "gait": {"walkSpeed": 1.0624, "runSpeed": 2.2854, "matchRate": True, "rateMin": 0.5, "rateMax": 1.6, "blend": 0.2},
                              "clips": {"idle": "Idle", "walk": "Walk", "run": "Run"}}],
                  "schedule": [{"at": 0.5, "group": "walkers", "command": "goto", "area": {"center": [18.0, -9.5], "halfExtents": [7.0, 4.5]}, "stagger": 1.5}]},
        "contacts": {"rules": [
            {"name": "footlights", "when": {**foot, "surface": "moss", "entity": "visitor"},
             "do": [{"glow": {"color": [0.15, 1.0, 0.65], "intensity": 1.6, "radius": 0.55, "fade": 5.0}},
                    {"burst": {"look": "spores", "count": 12, "size": 0.012}}]},
            {"name": "crowd lights", "when": {**foot, "entity": "walkers"},
             "do": [{"glow": {"color": [0.2, 0.55, 1.0], "intensity": 0.9, "radius": 0.4, "fade": 2.5}}]},
            {"name": "spores", "when": {"kind": "body", "with": "plant", "other": "mushroom*"},
             "do": [{"burst": {"look": "spores", "color": [1.0, 0.7, 0.32], "count": 130, "speed": 0.9, "life": 5.0}}]},
            {"name": "wading", "when": {"kind": "foot", "with": "water"},
             "do": [{"ripple": {"radius": 2.0, "strength": 1.0}}, {"burst": {"look": "splash"}}]},
        ]},
    }


def main():
    parts = ground()
    ferns = [fern(p, 11 + i) for i, p in enumerate([(-3.4, 2.3), (0.9, 1.5), (3.6, -0.6)])]
    (ROOT / "assets/contact-lab").mkdir(parents=True, exist_ok=True)
    write_glb(ROOT / "assets/contact-lab/meadow.glb",
              [("Meadow_Ground", "Moss", (0.09, 0.17, 0.05), *parts["Moss"]), ("Meadow_Clearing", "Sand", (0.45, 0.36, 0.22), *parts["Sand"])] +
              [(f"Fern_{i + 1:02d}", "Leaf", (0.12, 0.34, 0.08), *f) for i, f in enumerate(ferns)])
    floor = moss_floor()
    write_glb(ROOT / "assets/contact-lab/moss-floor.glb",
              [("Moss_Floor", "Moss", (0.06, 0.12, 0.05), *floor["Moss"]), ("Pool_Bed", "Mud", (0.06, 0.12, 0.05), *floor["Mud"]),
               ("Pool_Surface", "Pool", (0.02, 0.05, 0.06), *floor["Pool"])])
    lab = ROOT / "tests/fixtures/labs/contact"
    lab.mkdir(parents=True, exist_ok=True)
    (lab / "contact-meadow.scene.json").write_text(json.dumps(scene(), indent=1) + "\n")
    (lab / "contact-moss.scene.json").write_text(json.dumps(night_scene(), indent=1) + "\n")
    (lab / "contact-moss.json").write_text(json.dumps({
        "format": "avgen-project", "version": 4, "app": {"name": "avgen", "version": "0.1.0"},
        "assets": {"scene": {"kind": "composition", "path": {"path": "contact-moss.scene.json"}}}, "parameters": {}, "timeline": {"tracks": []},
    }, indent=1) + "\n")
    keys = [(0.0, 9.0), (6.0, 9.0), (11.0, 0.32), (30.0, 0.32)]
    (lab / "contact-meadow.json").write_text(json.dumps({
        "format": "avgen-project", "version": 4, "app": {"name": "avgen", "version": "0.1.0"},
        "assets": {"scene": {"kind": "composition", "path": {"path": "contact-meadow.scene.json"}}}, "parameters": {},
        "timeline": {"tracks": [{"target": "nodes/craft/position", "component": -1, "enabled": True, "mode": "replace", "timeBase": "seconds",
                                 "loopLength": 0.0, "keys": [{"interp": "easeInOut", "time": t, "value": [5.5, y, -5.0]} for t, y in keys]}]},
    }, indent=1) + "\n")


if __name__ == "__main__":
    main()
