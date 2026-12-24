"""What has to be said about each body, once: which of its bones is which part. Names only; no asset is in the repository."""
from mathutils import Vector


def two(d):
    """{"hand": "hand_{s}"} -> hand.L / hand.R with l / r (or L / R when the pattern has {S})."""
    out = {}
    for r, p in d.items():
        for s in "LR":
            out[r + "." + s] = p.replace("{s}", s.lower()).replace("{S}", s)
    return out


ASTRONAUT = {
    "joints": {"hips": "pelvis", "neck": "neck_01", "head": "head", **two({"shoulder": "clavicle_{s}", "upperarm": "upperarm_{s}", "forearm": "lowerarm_{s}", "hand": "hand_{s}", "thigh": "thigh_{s}", "shin": "calf_{s}", "foot": "foot_{s}", "toe": "ball_{s}"})},
    "spine": ["spine_01", "spine_02", "spine_03"],
    "fingers": {f: ["%s_0%d_{s}" % (f, i) for i in (1, 2, 3)] for f in ("thumb", "index", "middle", "ring", "pinky")},
}
ALIEN = {
    "joints": {"hips": "root.x", "neck": "neck.x", "head": "head.x", **two({"shoulder": "shoulder.{s}", "upperarm": "c_arm_twist_offset.{s}", "forearm": "forearm_stretch.{s}", "hand": "hand.{s}", "thigh": "thigh_twist.{s}", "shin": "leg_stretch.{s}", "foot": "foot.{s}", "toe": "toes_01.{s}"})},
    "spine": ["spine_0%d.x" % i for i in range(1, 6)],
    "fingers": {**{f: [f + "1.{s}", "c_" + f + "2.{s}", "c_" + f + "3.{s}"] for f in ("thumb", "index", "middle", "ring", "pinky")}},
    "follow": {**{b: "head" for b in ("Antenna", "Antenna.001", "Antenna.002", "Antenna.003", "Eye_L", "Eye_R", "Eye_ball_L", "Eye_ball_R", "Mouth")}, "Backpack": "spine5", "subneck_twist_1.x": "spine5",
               **{b + "." + s: r + "." + s.upper() for s in "lr" for b, r in (("arm_stretch", "upperarm"), ("arm_twist_2", "upperarm"), ("forearm_twist", "forearm"), ("forearm_twist_2", "forearm"), ("thigh_stretch", "thigh"), ("thigh_twist_2", "thigh"), ("leg_twist", "shin"), ("leg_twist_2", "shin"),
                                                                                  *((f, "hand") for f in ("c_index1_base", "c_middle1_base", "c_pinky1_base", "c_ring1_base")))}},
}
HUMAN = {**ASTRONAUT, "joints": {**ASTRONAUT["joints"], "head": "Head"}}  # the CC0 mannequin used as a stand-in actor for the video test
SASQUATCH = {
    "joints": {"hips": "hips", "neck": "neck", "head": "head", **two({r: r + ".{S}" for r in ("shoulder", "upperarm", "forearm", "hand", "thigh", "shin", "foot", "toe")})},
    "spine": ["spine", "chest"], "fingers": {}, "skin": "Mesh_0_Material_0_0", "palm": {"L": (-1, 0, 0), "R": (1, 0, 0)},
}
UAL = {"hips": "pelvis", "spine": ["spine_01", "spine_02", "spine_03"], "neck": "neck_01", "head": "Head",
       **two({"shoulder": "clavicle_{s}", "upperarm": "upperarm_{s}", "forearm": "lowerarm_{s}", "hand": "hand_{s}", "thigh": "thigh_{s}", "shin": "calf_{s}", "foot": "foot_{s}", "toe": "ball_{s}"}),
       **{"%s%d.%s" % (f, i, s): "%s_0%d_%s" % (f, i, s.lower()) for s in "LR" for f in ("thumb", "index", "middle", "ring", "pinky") for i in (1, 2, 3)}}
STYLE100 = {"hips": "Hips", "spine": ["Chest", "Chest2", "Chest3", "Chest4"], "neck": "Neck", "head": "Head",
            **{r + "." + s: S + b for s, S in (("L", "Left"), ("R", "Right")) for r, b in (("shoulder", "Collar"), ("upperarm", "Shoulder"), ("forearm", "Elbow"), ("hand", "Wrist"), ("thigh", "Hip"), ("shin", "Knee"), ("foot", "Ankle"), ("toe", "Toe"))}}


def find_palms(arm, cfg):
    """The palm's direction at rest, from where the index and little fingers leave the hand."""
    if "palm" in cfg:
        return cfg
    b, mw, out = arm.data.bones, arm.matrix_world, {}
    for s in "LR":
        n = lambda f: mw @ b[cfg["fingers"][f][0].replace("{s}", s.lower())].head_local
        f = (n("middle") - mw @ b[cfg["joints"]["hand." + s]].head_local).normalized()
        i = (n("index") - n("pinky")).normalized()
        out[s] = tuple((f.cross(i) if s == "L" else i.cross(f)).normalized())
    ends = {"hand." + s: tuple(mw @ b[cfg["fingers"]["middle"][0].replace("{s}", s.lower())].head_local) for s in "LR"}
    return {**cfg, "palm": out, "ends": {**ends, **cfg.get("ends", {})}}
