#!/usr/bin/env python3
"""Fix the astronaut's backpack in a GLB: the pack belongs to the chest, and its hose bends.

    python3 tools/astronaut_backpack.py in.glb out.glb

The rig as supplied holds the whole pack with one blend of weights that is 45 % right thigh and only 13 % chest. So
the pack swings with the right leg, stands off the back and shrinks whenever the astronaut leans or sits. This:

- gives every point of the pack to `spine_03` alone, so it is rigid and stays on the upper back;
- eases the hose's weights from the pack to the waist, where it still joins the suit, and adds rings along its one
  straight run so that it can bend;
- sets the pack 40 mm lower with a lid 20 mm flatter, so that the helmet can tip back over it;
- turns the shading normals of the pack's face towards the back straight down. That narrow gap is nearly
  always in shade, but light that slipped between the arm's contact shadow and its shadow map landed there as a ragged
  white patch. Facing down, it keeps the suit's colour and takes no light from above;
- brings one point at the front of the pelvis 23 mm forward, level with the suit beside it. The step there cast a dark
  scratch, and the file's own normals already shade it as level.

Nothing else changes: nodes, skin, clips and every other point keep their own bytes. The new attributes are appended to
the file. `tools/make_astronaut_musicians.py` runs this on each astronaut it exports.
"""
import json
import struct
import sys

import numpy as np

CHEST = "spine_03"
ON_PACK = (-0.211, 1.381, -0.204)  # a point on the pack's side; its weights are the pack's weights
DOWN, TRIM, LID = 0.04, 0.02, 1.4955  # metres: how far the pack drops, how much its lid loses, where the lid starts
EASE = (0.20, 0.56)  # metres down the hose: held by the pack up to the first, by the waist from the second
FRONT = ((-0.215, 1.03, -0.0965), (0.215, 1.513, -0.0785))  # the pack's face towards the back, once it is lowered
STEP, LEVEL = (0.0, 1.0, 0.066), 0.023  # the point at the front of the pelvis, and how far it comes forward
RINGS = 14  # pieces the hose's straight run is cut into

TYPES = {5121: "u1", 5123: "u2", 5125: "u4", 5126: "f4"}
WIDTH = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}


def smooth(a, b, x):
    u = np.clip((x - a) / (b - a), 0, 1)
    return u * u * (3 - 2 * u)


def read(path):
    raw = open(path, "rb").read()
    size = struct.unpack("<I", raw[12:16])[0]
    return json.loads(raw[20:20 + size]), raw[28 + size:]


def accessor(doc, blob, index):
    acc = doc["accessors"][index]
    view = doc["bufferViews"][acc["bufferView"]]
    kind, width = np.dtype("<" + TYPES[acc["componentType"]]), WIDTH[acc["type"]]
    offset = view.get("byteOffset", 0) + acc.get("byteOffset", 0)
    stride = view.get("byteStride", 0) or kind.itemsize * width
    data = np.ndarray((acc["count"], width), kind, blob, offset, (stride, kind.itemsize)).copy()
    return data / np.iinfo(kind).max if acc.get("normalized") else data


def along_hose(points):
    """How far down the hose a point is, in metres, from the top of its upright run to where it meets the suit."""
    x, y, z = points.T
    s = np.clip(1.32 - y, 0, None) * (z < -0.1)  # the upright run
    s = np.where((y < 1.19) & (z < -0.1), np.maximum(s, 0.14 + np.clip(z + 0.24, 0, 0.06)), s)  # the elbow under it
    s = np.where(z >= -0.186, np.maximum(s, 0.20 + (z + 0.183)), s)  # forward, beside the waist
    return np.where(z > 0.05, 0.452 + np.clip(x + 0.262, 0, None) * 0.95, s)  # the front elbow, then in to the belly


def fix(source, target):
    doc, binary = read(source)
    if not doc.get("skins"):
        raise SystemExit(f"{source}: no skinned character in this file")
    blob, skin = bytearray(binary), doc["skins"][0]
    chest_slot = [doc["nodes"][j]["name"] for j in skin["joints"]].index(CHEST)
    prims = [p for m in doc["meshes"] for p in m["primitives"] if "JOINTS_0" in p["attributes"]]
    prim = max(prims, key=lambda p: doc["accessors"][p["attributes"]["POSITION"]]["count"])
    attrs = prim["attributes"]
    data = {name: accessor(doc, binary, i).astype(float) for name, i in attrs.items()}
    faces = accessor(doc, binary, prim["indices"]).reshape(-1, 3).astype(int)
    points, count = data["POSITION"], len(data["POSITION"])
    weights = np.zeros((count, len(skin["joints"])))
    np.add.at(weights, (np.arange(count)[:, None], data["JOINTS_0"].astype(int)), data["WEIGHTS_0"])
    weights /= weights.sum(1, keepdims=True)
    before = weights.copy()

    # --- the parts: the pack with its hose is every point that carries the pack's one blend of weights
    held = weights[np.argmin(np.abs(points - np.array(ON_PACK)).sum(1))]
    if held[chest_slot] > 0.99:
        raise SystemExit(f"{source}: the pack is already held by {CHEST}; nothing to fix")
    pack = np.abs(weights - held).max(1) < 4e-3
    if not 700 < pack.sum() < 850:
        raise SystemExit(f"{source}: {pack.sum()} points look like the pack; this is not the astronaut this tool knows")
    waist = held / held.sum()
    chest = np.zeros_like(waist)
    chest[chest_slot] = 1
    x, y, z = points.T
    hose = pack & (x < -0.2115) & ((z < -0.1) | (z > 0)) | pack & (z > 0)
    solid = pack & ~hose
    stub = (~pack & (np.abs(weights - held).max(1) < 0.05) & (x < -0.147) & (x > -0.23) & (y > 1.115) & (y < 1.176)
            & (z > 0.07) & (z < 0.14))  # where the hose joins the suit
    share = 1 - smooth(*EASE, along_hose(points))
    weights[solid] = chest
    weights[hose] = share[hose, None] * chest + (1 - share[hose, None]) * waist
    weights[stub] = share[stub, None] * chest + (1 - share[stub, None]) * before[stub]

    # --- rings: every triangle that spans the hose's straight run is cut into RINGS pieces
    rear, front = hose & (z < -0.1), hose & (z > 0)
    span = np.nonzero(rear[faces].any(1) & front[faces].any(1))[0]
    added, added_weights, triangles, made = {name: [] for name in data}, [], [], {}

    def between(i, j, step):
        """The point `step` pieces of the way from rear point i to front point j."""
        if step == 0:
            return i
        if step == RINGS:
            return j
        if (i, j, step) not in made:
            u = step / RINGS
            made[i, j, step] = count + len(added_weights)
            for name, values in data.items():
                added[name].append(values[i] * (1 - u) + values[j] * u)
            part = 1 - smooth(*EASE, along_hose(added["POSITION"][-1][None])[0])
            added_weights.append(part * chest + (1 - part) * waist)
        return made[i, j, step]

    for face in span:
        corners = list(faces[face])
        lone_rear = sum(rear[i] for i in corners) == 1
        while not (rear[corners[0]] if lone_rear else front[corners[0]]):  # the lone corner first, the winding kept
            corners = corners[1:] + corners[:1]
        tip, left, right = corners

        def step_from_tip(other, step):
            return between(tip, other, step) if lone_rear else between(other, tip, RINGS - step)

        for step in range(RINGS):
            a0, a1 = step_from_tip(left, step), step_from_tip(left, step + 1)
            b0, b1 = step_from_tip(right, step), step_from_tip(right, step + 1)
            triangles += [[tip, a1, b1]] if step == 0 else [[a0, a1, b1], [a0, b1, b0]]
    faces = np.concatenate([np.delete(faces, span, 0), np.array(triangles)])
    weights = np.concatenate([weights, np.array(added_weights)])
    data = {name: np.concatenate([values, np.array(added[name])]) for name, values in data.items()}

    # --- lower the pack; the hose follows it as far as the pack holds it
    carried = np.zeros(len(weights))
    carried[:count] = np.where(solid, 1, np.where(hose | stub, share, 0))
    carried[count:] = (weights[count:, chest_slot] - waist[chest_slot]) / (1 - waist[chest_slot])
    height = data["POSITION"][:, 1]
    lid = np.zeros(len(weights), bool)
    lid[:count] = solid
    lid &= height > LID
    height[lid] = LID + (height[lid] - LID) * (1 - TRIM / (1.5862 - LID))
    height -= DOWN * carried
    data["NORMAL"][count:] /= np.linalg.norm(data["NORMAL"][count:], axis=1, keepdims=True)

    # --- the step at the front of the pelvis, and the pack's face towards the back
    place = data["POSITION"]
    step = np.abs(place - np.array(STEP)).max(1) < 0.0015
    place[step, 2] += LEVEL
    corners = place[faces]
    across = np.cross(corners[:, 1] - corners[:, 0], corners[:, 2] - corners[:, 0])
    facing = ((corners > FRONT[0]) & (corners < FRONT[1])).all((1, 2))
    facing &= across[:, 2] > 0.2 * np.linalg.norm(across, axis=1)
    if step.sum() != 4 or facing.sum() != 32:
        raise SystemExit(f"{source}: {step.sum()} points at the pelvis step (4 expected), "
                         f"{facing.sum()} faces on the pack's front (32 expected)")
    corners = faces[facing].ravel()  # these faces get corners of their own, so that no neighbour's shading changes
    faces[facing] = np.arange(corners.size).reshape(-1, 3) + len(place)
    data = {name: np.concatenate([values, values[corners]]) for name, values in data.items()}
    data["NORMAL"][-corners.size:] = 0, -1, 0
    weights = np.concatenate([weights, weights[corners]])

    # --- four weights a point, and the untouched points' own numbers put back exactly
    joints = np.argsort(-weights, 1)[:, :4]
    values = np.take_along_axis(weights, joints, 1)
    values /= values.sum(1, keepdims=True)
    joints = np.where(values > 0, joints, 0)
    own = np.nonzero(~(solid | hose | stub))[0]
    joints[own] = accessor(doc, binary, attrs["JOINTS_0"])[own]
    values[own] = accessor(doc, binary, attrs["WEIGHTS_0"])[own]
    data["JOINTS_0"], data["WEIGHTS_0"] = joints, values

    def append(array, component, kind, use):
        while len(blob) % 4:
            blob.append(0)
        doc["bufferViews"].append({"buffer": 0, "byteOffset": len(blob), "byteLength": array.nbytes, "target": use})
        blob.extend(array.tobytes())
        entry = {"bufferView": len(doc["bufferViews"]) - 1, "componentType": component,
                 "count": array.size // WIDTH[kind], "type": kind}
        if kind == "VEC3":
            entry["min"], entry["max"] = array.min(0).tolist(), array.max(0).tolist()
        doc["accessors"].append(entry)
        return len(doc["accessors"]) - 1

    for name, array in data.items():
        joint = name == "JOINTS_0"
        kind = {2: "VEC2", 3: "VEC3", 4: "VEC4"}[array.shape[1]]
        attrs[name] = append(array.astype("<u2" if joint else "<f4"), 5123 if joint else 5126, kind, 34962)
    prim["indices"] = append(faces.astype("<u4").ravel(), 5125, "SCALAR", 34963)
    while len(blob) % 4:
        blob.append(0)
    doc["buffers"][0]["byteLength"] = len(blob)
    text = json.dumps(doc, separators=(",", ":")).encode()
    text += b" " * (-len(text) % 4)
    with open(target, "wb") as out:
        out.write(b"glTF" + struct.pack("<II", 2, 28 + len(text) + len(blob)))
        out.write(struct.pack("<I", len(text)) + b"JSON" + text + struct.pack("<I", len(blob)) + b"BIN\0" + bytes(blob))
    return {"pack_points": int(solid.sum()), "hose_points": int((hose | stub).sum()), "added_points": len(added_weights),
            "shaded_faces": int(facing.sum())}


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    print(fix(sys.argv[1], sys.argv[2]))
