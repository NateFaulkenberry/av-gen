// The character tools with the real Blender (hidden: `[.blender]`, needs AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP), on bodies the
// test makes itself: one drawn in metres with its limbs joined up, one the way many files come, in centimetres under a scaled armature
// and with its limb bones hung straight off the root. Through the lane and its sandbox, from the model to the published file.

#include "ai/art_lane.hpp"
#include "assets/gltf_loader.hpp"
#include "scene/skeleton.hpp"
#include "seq/sequence.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// make(names, scale, loose): a two-legged body of boxes with one clip, "Walk", two steps a second.
constexpr const char* kBody = R"PY(
import bpy, math
from mathutils import Vector
def make(out, names, size, loose, aside=0.0, hand=0.88, fingers=False):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.context.scene.render.fps = 30
    D = bpy.data.armatures.new("rig"); arm = bpy.data.objects.new("rig", D)
    bpy.context.scene.collection.objects.link(arm); bpy.context.view_layer.objects.active = arm
    k = 1.0 / size
    P = {"root": ((0, 0, 0.95), (0, 0, 1.1), None), "spine": ((0, 0, 1.1), (0, 0, 1.3), "root"), "chest": ((0, 0, 1.3), (0, 0, 1.5), "spine"),
         "head": ((0, 0, 1.55), (0, 0, 1.8), "chest")}
    for s, x in (("L", 1), ("R", -1)):
        P["arm" + s] = ((0.2 * x, 0, 1.45), (0.48 * x, 0.02, 1.45), "chest"); P["fore" + s] = ((0.48 * x, 0.02, 1.45), (0.74 * x, 0, 1.45), "arm" + s)
        P["hand" + s] = ((0.74 * x, 0, 1.45), (hand * x, 0, 1.45), "fore" + s)
        P["thigh" + s] = ((0.1 * x, 0, 0.92), (0.1 * x, -0.02, 0.5), "root"); P["shin" + s] = ((0.1 * x, -0.02, 0.5), (0.1 * x, 0, 0.09), "thigh" + s)
        P["foot" + s] = ((0.1 * x, 0, 0.09), (0.1 * x, -0.13, 0.03), "shin" + s); P["toe" + s] = ((0.1 * x, -0.13, 0.03), (0.1 * x, -0.2, 0.03), "foot" + s)
        if fingers:  # and a thumb that stands straight out of the palm
            P["hand" + s] = ((0.74 * x, 0, 1.45), (0.84 * x, 0, 1.45), "fore" + s)
            for n, y in (("index", -0.027), ("middle", 0.0), ("pinky", 0.027)):
                P[n + s] = ((0.84 * x, y, 1.438), (0.93 * x, y, 1.438), "hand" + s)
            P["thumb" + s] = ((0.79 * x, -0.02, 1.44), (0.80 * x, -0.02, 1.375), "hand" + s)
    bpy.ops.object.mode_set(mode="EDIT")
    for n, (h, t, p) in P.items():
        b = D.edit_bones.new(names[n]); b.head, b.tail = Vector(h) * k, Vector(t) * k
        if p:
            b.parent = D.edit_bones[names["root" if loose and p != "root" and n[:-1] in ("fore", "hand", "shin", "foot") else p]]
    bpy.ops.object.mode_set(mode="OBJECT")
    parts = []
    for n, (h, t, p) in P.items():
        a, b = Vector(h) * k, Vector(t) * k
        bpy.ops.mesh.primitive_cube_add(size=1, location=(a + b) / 2)
        o = bpy.context.active_object; d = b - a; w = (0.24 if n in ("root", "spine", "chest") else 0.05) * k
        if n[:-1] in ("index", "middle", "pinky", "thumb"): w = 0.026 * k
        o.scale = [max(abs(x), w if i != 1 else min(w, 0.14 * k)) for i, x in enumerate(d)]
        if n[:-1] in ("foot", "toe"): o.scale[2] = 0.05 * k; o.location.z = 0.03 * k
        bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)
        o.vertex_groups.new(name=names[n]).add(list(range(8)), 1.0, "REPLACE"); parts.append(o)
    for o in bpy.context.view_layer.objects: o.select_set(o in parts)
    bpy.context.view_layer.objects.active = parts[0]; bpy.ops.object.join()
    body = bpy.context.active_object; body.name = "Skin"
    if not loose:
        body.shape_key_add(name="Basis"); smile = body.shape_key_add(name="Smile"); g = body.vertex_groups[names["head"]].index
        for v in body.data.vertices:
            if any(x.group == g for x in v.groups): smile.data[v.index].co.x *= 1.2
    body.parent = arm; body.modifiers.new("Armature", "ARMATURE").object = arm
    arm.scale = (size,) * 3; arm.location.y = aside
    arm.animation_data_create()
    for name in ("Walk", "Go"):  # the same steps on the spot, and going 1.2 m
      arm.animation_data.action = bpy.data.actions.new(name)
      for f in range(0, 31, 3):
        root = arm.pose.bones[names["root"]]; root.location = (0, 0, 1.2 * k * f / 30 if name == "Go" else 0); root.keyframe_insert("location", frame=1 + f)
        a = 2 * math.pi * f / 30
        for s, o in (("L", 0), ("R", math.pi)):
            for n, v in (("thigh", 24 * math.sin(a + o)), ("shin", -max(0, 65 * math.cos(a + o))), ("foot", max(0, 30 * math.cos(a + o)))):
                if loose and n != "thigh": continue
                pb = arm.pose.bones[names[n + s]]; pb.rotation_mode = "XYZ"; pb.rotation_euler = (math.radians(-v), 0, 0)
                pb.keyframe_insert("rotation_euler", frame=1 + f)
    bpy.ops.export_scene.gltf(filepath=out, export_format="GLB", export_yup=True, export_animations=True, export_animation_mode="ACTIONS", export_force_sampling=True)
plain = {"root": "Hips", "spine": "Spine", "chest": "Chest", "head": "Head"}
odd = {"root": "c_pelvis", "spine": "c_spine_01", "chest": "c_spine_02", "head": "c_head"}
for s, w, l in (("L", "Left", "l"), ("R", "Right", "r")):
    for n, a, b in (("arm", "Arm", "upperarm"), ("fore", "ForeArm", "lowerarm"), ("hand", "Hand", "hand"), ("thigh", "UpLeg", "thigh"), ("shin", "Leg", "calf"),
                    ("foot", "Foot", "foot"), ("toe", "ToeBase", "ball"),
                    ("index", "HandIndex1", "index_01"), ("middle", "HandMiddle1", "middle_01"), ("pinky", "HandPinky1", "pinky_01"), ("thumb", "HandThumb1", "thumb_01")):
        plain[n + s] = w + a; odd[n + s] = b + "_" + l
make(AVGEN_OUT + "/plain.glb", plain, 1.0, False)
make(AVGEN_OUT + "/odd.glb", odd, 0.01, True)
make(AVGEN_OUT + "/aside.glb", plain, 1.0, False, 0.3)
make(AVGEN_OUT + "/long.glb", plain, 1.0, False, 0.0, 1.10)
make(AVGEN_OUT + "/handed.glb", plain, 1.0, False, fingers=True)
result = {}
)PY";

json handMade() {
    return json::parse(R"({"seconds": 3, "why": "It feels its stomach turn, and steps back to steady itself.",
      "poses": [{"at": 0, "weight": 0.3, "hands": {"L": {"on": "side"}, "R": {"on": "side"}}},
                {"at": 0.9, "weight": 0.6, "hips": [0, 0, -0.08], "spine": [22, 0, 0], "head": [10, 0, 6], "hands": {"L": {"on": "belly"}, "R": {"on": "side"}}},
                {"at": 1.8, "weight": -0.2, "hips": [0, -0.1, -0.12], "spine": [30, 5, 0], "head": [5, -10, 0], "feet": {"R": {"forward": -0.25}},
                 "hands": {"L": {"on": "belly"}, "R": {"on": "thigh"}}}],
      "layers": [{"breath": [0, 3]}]})");
}
json walked() {
    return json::parse(R"({"seconds": 3, "why": "It goes to see.", "clips": [{"clip": "step", "pace": "path"}],
      "path": [{"at": 0}, {"at": 3, "forward": 1.8, "turn": 60}]})");
}

// The two of them, face to face, one hand of each on the same point; the one with a face smiles as they touch.
json clapping() {
    return json::parse(R"({"name": "clap", "place": {"plain": {"at": [0, 0]}, "odd": {"at": [0, 0.85], "heading": 180}},
      "meets": {"clap": {"from": 1.0, "to": 1.2, "hands": ["plain.R", "odd.L"], "point": [-0.2, 1.6, 0.42], "normal": [0, 0, 1], "push": [0, 0, 0.03]}},
      "cast": {"plain": {"seconds": 2, "why": "It has been waiting for this.", "poses": [
                 {"at": 0, "look": "odd"}, {"at": 0.6, "hands": {"R": {"meet": "clap", "back": 0.4}}},
                 {"at": 1.0, "look": "odd.hand.L", "face": {"Smile": 1}, "hands": {"R": {"meet": "clap"}}}, {"at": 1.2, "hands": {"R": {"meet": "clap"}}},
                 {"at": 1.8, "hands": {"R": {"on": "side"}}, "face": {"Smile": 0.4}}]},
               "odd": {"seconds": 2, "why": "It is not sure, and then it is.", "poses": [
                 {"at": 0, "look": "plain"}, {"at": 0.8, "hands": {"L": {"meet": "clap", "back": 0.3}}},
                 {"at": 1.0, "hands": {"L": {"meet": "clap"}}}, {"at": 1.2, "hands": {"L": {"meet": "clap"}}}, {"at": 1.9, "hands": {"L": {"on": "side"}}}]}}})");
}

// Both feet off the ground, up and forward, a hand held to the belly all the way.
json leapt() {
    return json::parse(R"({"seconds": 2.6, "why": "There is a puddle, and it had a large lunch.", "path": [{"at": 0}, {"at": 0.9}, {"at": 1.3, "forward": 0.9}, {"at": 2.6, "forward": 0.9}],
      "poses": [{"at": 0, "hands": {"L": {"on": "belly"}}},
                {"at": 0.9, "takes": 0.4, "hips": [0, 0, -0.2], "spine": [18, 0, 0], "hands": {"L": {"on": "belly"}}},
                {"at": 1.1, "takes": 0.2, "strike": true, "hips": [0, 0, 0.12], "spine": [0, 0, 0], "feet": {"L": {"up": 0.2}, "R": {"up": 0.2}}, "hands": {"L": {"on": "belly"}}},
                {"at": 1.3, "takes": 0.2, "strike": true, "hips": [0, 0, -0.1], "spine": [10, 0, 0], "feet": {"L": {}, "R": {}}, "hands": {"L": {"on": "belly"}}},
                {"at": 1.5, "takes": 0.2, "hips": [0, 0, -0.22], "spine": [20, 0, 0], "hands": {"L": {"on": "belly"}}},
                {"at": 2.3, "hips": [0, 0, 0], "spine": [0, 0, 0], "hands": {"L": {"on": "belly"}}}]})");
}
// Both palms turned over, front to back: which way is the short one is chance, and an arm has only one. Then a hand goes from the hip to over the shoulder.
json turnedOver() {
    return json::parse(R"({"character": "plain", "name": "turned", "performance": {"seconds": 3.2, "why": "It shows that its hands are empty.", "poses": [
        {"at": 0, "hands": {"L": {"at": "shoulder", "place": [0.2, 0.1, -0.93], "fingers": [0, 0.1, -1], "palm": [-1, 0, 0]}, "R": {"at": "shoulder", "place": [0.2, 0.1, -0.93], "fingers": [0, 0.1, -1], "palm": [-1, 0, 0]}}},
        {"at": 0.8, "takes": 0.6, "hands": {"L": {"at": "shoulder", "place": [0.02, 0.6, -0.12], "fingers": [0, 0.25, 1], "palm": [0, 1, 0]}, "R": {"at": "shoulder", "place": [0.02, 0.6, -0.12], "fingers": [0, 0.25, 1], "palm": [0, 1, 0]}}},
        {"at": 1.6, "takes": 0.6, "hands": {"L": {"at": "shoulder", "place": [0.02, 0.6, -0.12], "fingers": [0, 0.25, 1], "palm": [0, -1, 0]}, "R": {"at": "shoulder", "place": [0.02, 0.6, -0.12], "fingers": [0, 0.25, 1], "palm": [0, -1, 0]}}},
        {"at": 2.2, "takes": 0.5, "hands": {"L": {"at": "shoulder", "place": [0.2, 0.1, -0.93], "fingers": [0, 0.1, -1], "palm": [-1, 0, 0]}, "R": {"at": "shoulder", "place": [0.2, 0.1, -0.93], "fingers": [0, 0.1, -1], "palm": [-1, 0, 0]}}},
        {"at": 2.8, "takes": 0.5, "hands": {"R": {"at": "shoulder", "place": [0.42, -0.32, 0.42], "fingers": [0.1, -0.45, 1], "palm": [-0.1, 1, 0.3]}}}]}})");
}

// Nods with quick stamps, first to one side and then to the other: some poses say where it looks, and those between them say nothing (ADR-3292).
json nodding() {
    json poses = json::array({{{"at", 0}, {"look", {1.3, 1.6, 1.3}}}});
    for (int i = 0; i < 5; ++i) {
        const double way = i % 2 == 0 ? 1.0 : -1.0;
        poses.push_back({{"at", 0.8 + (0.45 * i)}, {"takes", 0.2}, {"strike", true}, {"hips", {0.05 * way, 0, -0.03}}, {"head", {-12, 0, 10 * way}}, {"look", {i < 2 ? 1.3 : -1.3, 1.6, 1.3}}});
        poses.push_back({{"at", 1.02 + (0.45 * i)}, {"takes", 0.2}, {"hips", {0, 0, 0}}, {"head", {-6, 0, 4 * way}}});
    }
    return {{"character", "plain"}, {"name", "nods"}, {"performance", {{"seconds", 3.2}, {"why", "Its song is on."}, {"poses", poses}}}};
}

// A hand flat on a wall in front of it, while the body is carried past by its path.
json leaning() {
    return json::parse(R"({"name": "lean", "place": {"plain": {"at": [0, 0]}}, "things": {"wall": {"at": [0, 0.56], "size": [3, 2.4, 0.1]}},
      "meets": {"flat": {"from": 0.8, "to": 1.8, "hands": ["plain.R", "wall"], "point": [-0.2, 1.4, 0.51], "normal": [0, 0, 1]}},
      "cast": {"plain": {"seconds": 2.6, "why": "It listens along the wall.", "path": [{"at": 0}, {"at": 0.8}, {"at": 1.8, "left": 0.16}, {"at": 2.6, "left": 0.16}],
        "poses": [{"at": 0}, {"at": 0.8, "hands": {"R": {"meet": "flat"}}}, {"at": 1.8, "hands": {"R": {"meet": "flat"}}}, {"at": 2.5, "hands": {"R": {"on": "side"}}}]}}})");
}

// Turned well away from where it starts, its hands before its chest; for a while a clip has its arms, and gives them back.
json givenBack(bool clip) {
    json out = json::parse(R"({"seconds": 3, "why": "It was called, and goes back to what it held.", "path": [{"at": 0}, {"at": 0.4, "turn": 120}, {"at": 3, "turn": 120}], "poses": [{"at": 0, "hands": {
        "L": {"at": "shoulder", "place": [0.0, 0.5, -0.35], "fingers": [-0.3, 1, 0.2], "palm": [-1, 0, 0]}, "R": {"at": "shoulder", "place": [0.0, 0.5, -0.35], "fingers": [-0.3, 1, 0.2], "palm": [-1, 0, 0]}}}]})");
    if (clip) {
        out["clips"] = json::parse(R"([{"clip": "step", "at": 0.8, "until": 2.1, "parts": ["arms"], "influence": [[0.8, 0], [1.2, 1], [1.4, 1], [2.0, 0]]}])");
    }
    return out;
}

// It offers something, lets its hands down, and a clip takes its arms.
json lentOut() {
    return json::parse(R"({"seconds": 3, "why": "Nobody wants it.", "poses": [
        {"at": 0, "hands": {"L": {"at": "shoulder", "place": [0.1, 0.6, -0.4], "fingers": [0.1, 0.9, 0.2], "palm": [0, 0.3, 1]}, "R": {"at": "shoulder", "place": [0.1, 0.6, -0.4], "fingers": [0.1, 0.9, 0.2], "palm": [0, 0.3, 1]}}},
        {"at": 0.5, "takes": 0.4, "hands": {"L": {"on": "side"}, "R": {"on": "side"}}}],
      "clips": [{"clip": "step", "at": 1, "until": 3, "parts": ["arms"], "influence": [[1, 0], [1.6, 1], [3, 1]]}]})");
}

// A capture of one second as a .bvh, in centimetres: a body that raises its right arm to the side. Its one motion is called after the file.
struct Fault {
    double wild = 0.0;   // degrees every joint is off by, another amount each frame
    double rises = 0.0;  // centimetres the capture's idea of the floor goes up over the second
    double inward = 0.0; // degrees the left arm hangs past straight down, into the body
    double shuffle = 0.0; // degrees the left leg goes forward from 0.33 s to 0.73 s, straight: a step that hardly lifts
    double hand = 0.0;    // degrees the right hand is bent on its forearm, all the time, and the elbow with it
    double flick = 0.0;   // degrees the left arm goes out and back within a quarter of a second, once
    double leap = 0.0;    // degrees the left arm is higher from one frame to the next, and stays
    double heel = 0.0;    // degrees the left foot is tipped back on its heel, all the time
    int shuffles = 10;    // the frame the shuffle begins
    double back = 0.0;    // degrees the left arm hangs backwards, all the time
};
std::string captured(const Fault& fault = {}) {
    struct Joint {
        const char* name;
        int depth;
        const char* offset;
    };
    constexpr std::array kJoints{
        Joint{"Hips", 0, "0 0 0"},          Joint{"Spine", 1, "0 20 0"},       Joint{"Neck", 2, "0 30 0"},        Joint{"Head", 3, "0 10 0"},
        Joint{"LeftArm", 2, "18 26 0"},     Joint{"LeftForeArm", 3, "28 0 0"}, Joint{"LeftHand", 4, "25 0 0"},    Joint{"RightArm", 2, "-18 26 0"},
        Joint{"RightForeArm", 3, "-28 0 0"}, Joint{"RightHand", 4, "-25 0 0"}, Joint{"LeftUpLeg", 1, "10 0 0"},   Joint{"LeftLeg", 2, "0 -42 0"},
        Joint{"LeftFoot", 3, "0 -42 0"},    Joint{"RightUpLeg", 1, "-10 0 0"}, Joint{"RightLeg", 2, "0 -42 0"},   Joint{"RightFoot", 3, "0 -42 0"}};
    std::string out = "HIERARCHY\n";
    int open = 0;
    const auto close = [&](int to) {
        for (; open > to; --open) {
            out += "}\n";
        }
    };
    for (std::size_t i = 0; i < kJoints.size(); ++i) {
        const Joint& j = kJoints[i];
        close(j.depth);
        out += fmt::format("{} {}\n{{\nOFFSET {}\nCHANNELS {}Zrotation Xrotation Yrotation\n", i == 0 ? "ROOT" : "JOINT", j.name, j.offset,
                           i == 0 ? "6 Xposition Yposition Zposition " : "3 ");
        ++open;
        if (i + 1 == kJoints.size() || kJoints[i + 1].depth <= j.depth) {
            out += "End Site\n{\nOFFSET 0 5 5\n}\n";
        }
    }
    close(0);
    out += "MOTION\nFrames: 31\nFrame Time: 0.0333333\n";
    for (int f = 0; f <= 30; ++f) {
        out += fmt::format("0 {:.3f} 0 0 0 0", 90.0 + (fault.rises * f / 30.0));
        for (std::size_t i = 1; i < kJoints.size(); ++i) {
            const std::string_view name = kJoints[i].name;
            const double flick = fault.flick * std::pow(std::cos(std::clamp((f - 15) / 4.0, -1.0, 1.0) * 1.5707963), 2.0);
            const double turn = name == "RightHand" ? fault.hand : name == "RightForeArm" && fault.hand > 0.0 ? 50.0 : name == "LeftArm" ? -80.0 - fault.inward + flick + (f < 15 ? 0.0 : fault.leap) : name == "RightArm" ? 80.0 - (3.0 * f) : 0.0;
            const double gone = std::clamp((f - fault.shuffles) / 12.0, 0.0, 1.0);
            const double leg = name == "LeftUpLeg" ? -fault.shuffle * gone * gone * (3.0 - (2.0 * gone)) : 0.0;
            const double tip = name == "LeftFoot" ? -fault.heel : 0.0;
            const double off = fault.wild * ((f % 2 == 0 ? 1.0 : -1.0) + (0.5 * std::sin((13.0 * f) + static_cast<double>(i))));
            out += fmt::format(" {:.3f} {:.3f} {:.3f}", turn + off, leg + tip, name == "LeftArm" ? fault.back : 0.0);
        }
        out += "\n";
    }
    return out;
}

} // namespace

TEST_CASE("Real headless Blender: a made-up body is inspected, performs, is measured and published", "[.blender][ai][art][character][adr3283]") {
    const char* blender = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcp = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blender == nullptr || mcp == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const fs::path root = fs::weakly_canonical(fs::temp_directory_path()) / fmt::format("avgen_character_{}", ::getpid());
    const fs::path project = root / "proj";
    fs::create_directories(project / "references");
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.home = fs::weakly_canonical(std::getenv("HOME"));
    c.blender = ai::locateBlender(blender, "");
    c.blenderMcp = ai::locateBlenderMcp(mcp, "", c.home);
    c.tempParent = root;
    lane.configure(c);
    lane.setProject(project);
    INFO(lane.status().reason);
    REQUIRE(lane.status().available);
    const auto call = [&](const std::string& tool, const json& args) {
        const api::CallResult r = lane.call(tool, args, [] { return false; });
        INFO(tool << " " << args.dump().substr(0, 300) << "\n" << r.toWire().dump(1).substr(0, 5000));
        REQUIRE(r.success);
        return r.result;
    };
    call("blender.run", {{"code", kBody}});
    fs::rename(project / "art/out/plain.glb", project / "references/plain.glb");
    fs::rename(project / "art/out/odd.glb", project / "references/odd.glb");
    std::ofstream(project / "references/take 3.bvh") << captured();
    call("motion.add", {{"file", "references/plain.glb"}, {"clip", "Walk"}, {"name", "step"}, {"source", "made by this test"}, {"licence", "CC0 1.0"}, {"credit", "nobody"}});
    // A hand on the hip: a short one lies along it, forwards; one with long fingers would reach round to the front, so it points down the outside (ADR-3299).
    fs::copy_file(project / "references/plain.glb", project / "references/short.glb");
    fs::rename(project / "art/out/long.glb", project / "references/long.glb");
    std::map<std::string, std::array<double, 2>> wrist; // from its hip joint: up, forward
    for (const std::string who : {"short", "long"}) {
        const json joints = call("character.inspect", {{"model", "references/" + who + ".glb"}, {"name", who}, {"skin", {"Skin"}}}).at("roles").at("joints");
        call("performance.build", {{"character", who}, {"name", "hip"}, {"performance", json{{"seconds", 1.0}, {"why", "It waits."}, {"poses", {{{"at", 0}, {"hands", {{"L", {{"on", "hip"}}}}}}}}}}});
        const json at = json::parse(std::ifstream(project / "art/performances" / who / "hip/take-001/made.json")).at("joints");
        const json& hand = at.at(joints.at("hand.L").get<std::string>()).at(10);
        const json& hip = at.at(joints.at("thigh.L").get<std::string>()).at(10);
        wrist[who] = {hand[1].get<double>() - hip[1].get<double>(), hand[2].get<double>() - hip[2].get<double>()};
    }
    INFO("short " << wrist["short"][0] << " " << wrist["short"][1] << ", long " << wrist["long"][0] << " " << wrist["long"][1]);
    CHECK(wrist["short"][1] < -0.05);
    CHECK(wrist["long"][1] > -0.10); // the wrist over the hip, not behind it by the length of the hand
    CHECK(wrist["long"][0] > wrist["short"][0] + 0.05);
    for (const std::string who : {"plain", "odd"}) {
        const json seen = call("character.inspect", {{"model", "references/" + who + ".glb"}, {"name", who}, {"skin", {"Skin"}}});
        CHECK(seen.at("lacks").empty());
        CHECK(seen.at("roles").at("joints").contains("toe.L"));
        CHECK(std::abs(seen.at("height").get<double>() - 1.8) < 0.1);
        CHECK(std::abs(seen.at("facing").get<double>()) < 1.0);
        // The motion's file has a mesh of the same name as the character's `skin`: its own is still found.
        const json known = call("motion.add", {{"file", "references/plain.glb"}, {"clip", "Walk"}, {"name", "step-" + who}, {"source", "made by this test"}, {"licence", "CC0 1.0"},
                                               {"credit", "nobody"}, {"character", who}});
        CHECK(known.at("paceMetresPerSecond").get<double>() > 0.3);
        // A .bvh's motion is called after its file, and the project keeps the file under another name.
        call("motion.add", {{"file", "references/take 3.bvh"}, {"name", "raise-" + who}, {"source", "made by this test"}, {"licence", "CC0 1.0"}, {"credit", "nobody"}, {"character", who}});
        call("performance.build", {{"character", who}, {"name", "raise"}, {"performance", json{{"seconds", 1.0}, {"why", "It is asked who did it."}, {"poses", {{{"at", 0}}}},
                                   {"clips", {{{"clip", "raise-" + who}, {"at", 0}, {"until", 1.0}}}}}}});
        const json raised = json::parse(std::ifstream(project / "art/performances" / who / "raise/take-001/made.json"));
        const std::string hand = seen.at("roles").at("joints").at("hand.R");
        CHECK(raised.at("joints").at(hand).back().at(1).get<double>() - raised.at("joints").at(hand).front().at(1).get<double>() > 0.3); // up by more than 30 cm
        // The same capture with every joint wild: found, taken off by `smooth`, and the arm still arrives when it did (ADR-3289).
        std::ofstream(project / ("references/wild-" + who + ".bvh")) << captured({.wild = 1.5});
        call("motion.add", {{"file", "references/wild-" + who + ".bvh"}, {"name", "wild-" + who}, {"source", "made by this test"}, {"licence", "CC0 1.0"}, {"credit", "nobody"}});
        const auto raise = [&](const json& clip) {
            const json take = call("performance.build", {{"character", who}, {"name", "wild"}, {"performance", json{{"seconds", 1.0}, {"why", "It is asked who did it."}, {"poses", {{{"at", 0}}}}, {"clips", {clip}}}}});
            const json made = json::parse(std::ifstream(project / "art/performances" / who / "wild" / fmt::format("take-{:03d}", take.at("take").get<int>()) / "made.json"));
            double off = 0.0; // from the clean capture's hand
            for (std::size_t f = 3; f < 28; ++f) {
                for (std::size_t k = 0; k < 3; ++k) {
                    off = std::max(off, std::abs(made.at("joints").at(hand)[f][k].get<double>() - raised.at("joints").at(hand)[f][k].get<double>()));
                }
            }
            const json& found = take.at("check").at("findings");
            return std::pair{std::ranges::any_of(found, [](const json& f) { return f.at("code") == "shake"; }), off};
        };
        const auto rough = raise({{"clip", "wild-" + who}, {"at", 0}, {"until", 1.0}});
        const auto calm = raise({{"clip", "wild-" + who}, {"at", 0}, {"until", 1.0}, {"smooth", 6}});
        INFO(who << " off by " << rough.second << " and smoothed " << calm.second);
        CHECK(rough.first);
        CHECK(!calm.first);
        CHECK(calm.second < 0.02);
        // A capture's floor that rises, an arm that hangs through the body and a step that hardly lifts (ADR-3289).
        const auto clipped = [&](const std::string& name, const Fault& fault, const json& options) {
            const std::string motion = name + "-" + who;
            if (!fs::exists(project / ("references/" + motion + ".bvh"))) {
                std::ofstream(project / ("references/" + motion + ".bvh")) << captured(fault);
                call("motion.add", {{"file", "references/" + motion + ".bvh"}, {"name", motion}, {"source", "made by this test"}, {"licence", "CC0 1.0"}, {"credit", "nobody"}});
            }
            json clip{{"clip", motion}, {"at", 0}, {"until", 1.0}};
            clip.update(options);
            const json take = call("performance.build", {{"character", who}, {"name", name}, {"performance", json{{"seconds", 1.0}, {"why", "It waits."}, {"poses", {{{"at", 0}}}}, {"clips", {clip}}}}});
            return std::pair{take.at("check"), json::parse(std::ifstream(project / "art/performances" / who / name / fmt::format("take-{:03d}", take.at("take").get<int>()) / "made.json")).at("joints")};
        };
        const auto joint = [&](const char* role) { return seen.at("roles").at("joints").at(role).get<std::string>(); };
        const auto has = [](const json& check, const char* code) { return std::ranges::any_of(check.at("findings"), [&](const json& f) { return f.at("code") == code; }); };
        const auto along = [](const json& at, std::size_t a, std::size_t b, std::size_t axis) { return at[b][axis].get<double>() - at[a][axis].get<double>(); };
        const Fault rising{.rises = 6.0};
        const auto afloat = clipped("rises", rising, json::object());
        const auto grounded = clipped("rises", rising, {{"ground", true}});
        INFO(who << " floats " << along(afloat.second.at(joint("foot.L")), 0, 30, 1) << " and grounded " << along(grounded.second.at(joint("foot.L")), 0, 30, 1));
        CHECK(along(afloat.second.at(joint("foot.L")), 0, 30, 1) > 0.02);
        CHECK(std::abs(along(grounded.second.at(joint("foot.L")), 0, 30, 1)) < 0.005);
        const Fault through{.inward = 45.0};
        const auto inside = clipped("through", through, json::object());
        const auto outside = clipped("through", through, {{"clear", true}});
        INFO(inside.first.dump(1) << outside.first.dump(1));
        CHECK(has(inside.first, "inside"));
        CHECK(!has(outside.first, "inside"));
        CHECK(!has(outside.first, "jump"));
        const auto stepped = clipped("shuffle", {.shuffle = 9.0}, json::object());
        double quickest = 0.0;
        for (std::size_t f = 1; f <= 30; ++f) {
            quickest = std::max(quickest, std::abs(along(stepped.second.at(joint("foot.L")), f - 1, f, 2)));
        }
        INFO(who << " shuffles, at most " << quickest << " in a frame\n" << stepped.first.dump(1));
        CHECK(std::abs(along(stepped.second.at(joint("foot.L")), 0, 30, 2)) > 0.08);
        CHECK(quickest < 0.035);
        CHECK(!has(stepped.first, "foot_slide"));
        // A hand that hangs behind the thigh of a body with thicker ones: found, and as filmed it hangs beside it (ADR-3299).
        const Fault hidden{.inward = 22.0, .back = 20.0};
        const auto behind = clipped("behind", hidden, json::object());
        const auto beside = clipped("behind", hidden, {{"filmed", true}});
        INFO(who << behind.first.dump(1) << beside.first.dump(1));
        CHECK(has(behind.first, "behind"));
        CHECK(!has(beside.first, "behind"));
        CHECK(!has(beside.first, "jump"));
        // A hand bent back further than one goes, and a quick gesture that a filmed clip's smoothing leaves its size (ADR-3297).
        const auto wrist = [](const json& check) { return check.at("measured").at("arms").at("R").at("wristDegrees").get<double>(); };
        const auto bent = clipped("bent", {.hand = 110.0}, json::object());
        const auto unbent = clipped("bent", {.hand = 110.0}, {{"filmed", true}});
        INFO(who << " bends its hand " << wrist(bent.first) << " and as filmed " << wrist(unbent.first));
        CHECK(has(bent.first, "wrist"));
        CHECK(!has(unbent.first, "wrist"));
        CHECK(wrist(unbent.first) < 70.0); // 65 asked for; the arm is eased once more after it
        CHECK(std::abs(along(unbent.second.at(hand), 0, 30, 1) - along(bent.second.at(hand), 0, 30, 1)) < 0.03); // the arm is where it was
        const auto swing = [&](const json& at) {
            double most = 0.0;
            for (std::size_t f = 1; f <= 30; ++f) {
                most = std::max(most, along(at.at(joint("hand.L")), 0, f, 1));
            }
            return most;
        };
        const Fault quick{.flick = 50.0};
        const double as = swing(clipped("flick", quick, json::object()).second);
        const double flat = swing(clipped("flick", quick, {{"smooth", 5.5}}).second);
        const double kept = swing(clipped("flick", quick, {{"filmed", true}}).second);
        INFO(who << " flicks " << as << ", smoothed " << flat << " and as filmed " << kept);
        CHECK(flat < 0.92 * as);
        CHECK(as - kept < 0.5 * (as - flat)); // less than half of what plain smoothing takes away
        // One picture in which the reader puts the arm somewhere else: led there, and it still arrives.
        const auto leapt = clipped("sprung", {.leap = 45.0}, json::object());
        const auto led = clipped("sprung", {.leap = 45.0}, {{"filmed", true}});
        INFO(who << " leaps " << leapt.first.at("measured").at("jumpMm") << " mm, led " << led.first.at("measured").at("jumpMm"));
        CHECK(has(leapt.first, "jump"));
        CHECK(!has(led.first, "jump"));
        CHECK(std::abs(led.second.at(joint("hand.L"))[29][1].get<double>() - leapt.second.at(joint("hand.L"))[29][1].get<double>()) < 0.02);
        // A foot that seems to stand on its heel is laid down; one with the toes well up is meant.
        const auto ball = [&](double tipped, const json& options) {
            return clipped(fmt::format("heel{:.0f}", tipped), {.heel = tipped}, options).second.at(joint("toe.L"))[15][1].template get<double>();
        };
        const double flat0 = ball(0.0, json::object());
        INFO(who << " ball at " << flat0 << ", tipped " << ball(8.0, json::object()) << ", laid " << ball(8.0, {{"filmed", true}}) << "; well up " << ball(35.0, {{"filmed", true}}));
        CHECK(ball(8.0, json::object()) - flat0 > 0.008);
        CHECK(ball(8.0, {{"filmed", true}}) - flat0 < 0.004);
        CHECK(ball(35.0, {{"filmed", true}}) - flat0 > 0.04);
        // Cut while a foot shuffles off: too late for a step, so it stays.
        const auto cut = clipped("cut", {.shuffle = 14.0, .shuffles = 22}, {{"filmed", true}});
        INFO(who << " is cut in a shuffle " << cut.first.dump(1));
        CHECK(!has(cut.first, "foot_slide"));
        // A jump one camera read as standing: off the ground for as long as it is told, and down where it was.
        const auto jumped = clipped("one", {}, {{"filmed", true}, {"air", {{0.3, 0.7, 0.25}}}});
        INFO(who << " jumps " << jumped.first.dump(1));
        for (const char* foot : {"foot.L", "foot.R"}) {
            CHECK(along(jumped.second.at(joint(foot)), 0, 15, 1) > 0.2);
            CHECK(std::abs(along(jumped.second.at(joint(foot)), 0, 24, 1)) < 0.01);
        }
        CHECK(jumped.first.at("measured").at("footSlideMm").get<double>() < 20.0);
        // An arm going up, made to repeat: the last frame is the first again.
        const auto round = [&](bool closed) {
            json clip{{"clip", "raise-" + who}, {"at", 0}, {"until", 0.6}, {"from", 0.3}};
            if (closed) {
                clip["loop"] = 0.3;
            }
            const json take = call("performance.build", {{"character", who}, {"name", "round"}, {"performance", json{{"seconds", 0.6}, {"loop", true}, {"why", "Again and again."}, {"poses", {{{"at", 0}}}}, {"clips", {clip}}}}});
            const json at = json::parse(std::ifstream(project / "art/performances" / who / "round" / fmt::format("take-{:03d}", take.at("take").get<int>()) / "made.json")).at("joints").at(hand);
            return std::pair{has(take.at("check"), "loop"), std::abs(at.back()[1].get<double>() - at.front()[1].get<double>())};
        };
        const auto open = round(false);
        const auto closed = round(true);
        INFO(who << " ends " << open.second << " from where it began, and closed " << closed.second);
        CHECK(open.first);
        CHECK(!closed.first);
        CHECK(closed.second < 0.005);
        // One arm of a clip: the other keeps to the poses.
        const auto left = clipped("one", {}, {{"parts", {"arm.L"}}});
        const auto right = clipped("one", {}, {{"parts", {"arm.R"}}});
        CHECK(std::abs(along(left.second.at(hand), 0, 30, 1)) < 0.02);
        CHECK(along(right.second.at(hand), 0, 30, 1) > 0.3);
        for (const auto& [name, spec] : {std::pair{"ill", handMade()}, std::pair{"goes", walked()}}) {
            const json take = call("performance.build", {{"character", who}, {"name", name}, {"performance", spec}});
            INFO(who << " " << name << " " << take.at("check").dump(1));
            for (const json& f : take.at("check").at("findings")) { // this walk's toes are one stiff box with the foot: its tip dips as the heel lifts
                CHECK((std::string(name) == "goes" && f.at("code") == "floor"));
            }
            CHECK(take.at("check").at("measured").at("belowFloorMm").get<double>() < 20.0);
            CHECK(take.at("check").at("measured").at("footSlideMm").get<double>() < 20.0); // a foot rolls; the clip's pace is its own, whatever the path does under it
            CHECK(take.at("check").at("measured").at("engineMm").get<double>() < 0.1);
            CHECK(fs::exists(project / call("performance.look", {{"character", who}, {"name", name}, {"kind", "outline"}}).at("picture").get<std::string>()));
            const json out = call("performance.publish", {{"character", who}, {"name", name}, {"accept", {"foot_slide", "foot_moves", "floor", "reach", "turn"}}});
            CHECK(out.at("travels") == (std::string(name) == "goes"));
        }
        // A clip that goes somewhere goes on from where it is each time round, and the clip after it goes on from there.
        const json far = call("performance.build", {{"character", who}, {"name", "far"}, {"performance", json::parse(R"({"seconds": 4, "why": "It keeps going.",
            "poses": [{"at": 0}], "clips": [{"clip": "own:Go", "at": 0, "until": 3}, {"clip": "own:Walk", "at": 2.7, "until": 4}]})")}});
        INFO(who << " far " << far.dump(1));
        CHECK(std::abs(far.at("travels").get<double>() - 2.7 * 1.2) < 0.25);
        const json actor = call("performance.actor", {{"character", who}, {"name", "goes"}, {"node", who}, {"start", 1}});
        CHECK(actor.at("actor").at("keys").size() > 2);
    }
    // A body whose file has its origin beside the feet: they stay where they stand as it turns (ADR-3293).
    fs::rename(project / "art/out/aside.glb", project / "references/aside.glb");
    call("character.inspect", {{"model", "references/aside.glb"}, {"name", "aside"}, {"skin", {"Skin"}}});
    const json aside = call("performance.build", {{"character", "aside"}, {"name", "goes"}, {"performance", walked()}});
    INFO(aside.at("check").dump(1));
    CHECK(aside.at("check").at("measured").at("footSlideMm").get<double>() < 20.0);
    // A leap is one for a body on a path, and a hand on the belly stays on it as it bends.
    const json leap = call("performance.build", {{"character", "plain"}, {"name", "leap"}, {"performance", leapt()}});
    INFO(leap.at("check").dump(1));
    const json flight = json::parse(std::ifstream(project / "art/performances/plain/leap/take-001/made.json"));
    double lowest = 9.0;
    for (const char* foot : {"LeftFoot", "RightFoot"}) {
        const json& at = flight.at("joints").at(foot);
        lowest = std::min(lowest, at[33][1].get<double>() - at[0][1].get<double>());
    }
    CHECK(lowest > 0.12); // both are up at 1.1 s
    CHECK(leap.at("check").at("measured").at("footSlideMm").get<double>() < 20.0);
    const auto belly = [&](std::size_t f) { // the hand in the lower trunk's own space
        glm::vec3 p[3];
        const char* names[3] = {"LeftHand", "Spine", "Chest"};
        for (int i = 0; i < 3; ++i) {
            const json& v = flight.at("joints").at(names[i])[f];
            p[i] = {v[0].get<float>(), v[1].get<float>(), v[2].get<float>()};
        }
        const glm::vec3 up = glm::normalize(p[2] - p[1]);
        const glm::vec3 to = p[0] - p[1];
        return glm::vec2(glm::dot(to, up), glm::length(to - up * glm::dot(to, up)));
    };
    for (const std::size_t f : {27U, 33U, 39U, 45U}) {
        CHECK(glm::length(belly(f) - belly(3)) < 0.02f);
    }
    // A hand on a wall stays where it lies while the path carries the body past it.
    const json lean = call("performance.build", leaning());
    const json& wall = (lean.contains("takes") ? lean.at("takes")[0] : lean).at("check").at("measured").at("meets")[0];
    INFO(wall.dump(1));
    CHECK(wall.at("movedMm").get<double>() < 5.0);
    for (const json& m : wall.at("moments")) {
        CHECK(m.at("apartMm").get<double>() < 5.0);
        CHECK(m.at("insideMm").get<double>() < 5.0);
    }
    // What it catches goes on with the hand, and the hand stays on it (ADR-3257): most of the way in the first frames, and no stop at the touch.
    json catching = leaning();
    catching["name"] = "caught";
    catching["things"]["wall"]["gives"] = json::parse(R"({"from": 0.8, "to": 1.1, "by": [0, -0.06, -0.1]})");
    const json caught = call("performance.build", catching);
    const json& on = (caught.contains("takes") ? caught.at("takes")[0] : caught).at("check").at("measured").at("meets")[0];
    INFO(on.dump(1));
    CHECK(on.at("movedMm").get<double>() < 8.0); // on the thing
    for (const json& m : on.at("moments")) {
        CHECK(m.at("apartMm").get<double>() < 8.0);
        CHECK(m.at("insideMm").get<double>() < 8.0);
    }
    // Two arms go alike between two poses they share, and neither does what an arm cannot (ADR-3291).
    const json turned = call("performance.build", turnedOver());
    INFO(turned.at("check").dump(1));
    CHECK(turned.at("check").at("findings").empty());
    const json& arms = turned.at("check").at("measured").at("arms");
    CHECK(arms.at("partDegrees").get<double>() < 5.0);
    for (const char* side : {"L", "R"}) {
        CHECK(arms.at(side).at("turnDegrees").at(0).get<double>() < -60.0); // it did turn over
        CHECK(arms.at(side).at("turnDegrees").at(1).get<double>() > 60.0);
    }
    // An arm a clip gives back to the poses is where they have it, elbow and all, and gets there without a jump (ADR-3294).
    json held[2];
    for (const bool clip : {false, true}) {
        const json take = call("performance.build", {{"character", "plain"}, {"name", clip ? "back" : "holds"}, {"performance", givenBack(clip)}});
        INFO(take.at("check").dump(1));
        CHECK(std::ranges::none_of(take.at("check").at("findings"), [](const json& f) { return f.at("code") == "jump"; }));
        held[clip ? 1 : 0] = json::parse(std::ifstream(project / (clip ? "art/performances/plain/back/take-001/made.json" : "art/performances/plain/holds/take-001/made.json"))).at("joints");
    }
    for (const char* elbow : {"LeftForeArm", "RightForeArm"}) {
        const auto place = [&](const json& of, std::size_t f) { return glm::vec3(of.at(elbow)[f][0].get<float>(), of.at(elbow)[f][1].get<float>(), of.at(elbow)[f][2].get<float>()); };
        INFO(elbow);
        CHECK(glm::length(place(held[1], 80) - place(held[0], 80)) < 0.005F);
        CHECK(glm::length(place(held[1], 80) - place(held[1], 40)) > 0.1F); // the clip did have it somewhere else
    }
    // Two ways of writing one turn: a hand that a clip takes over goes there the short way (ADR-3295).
    const json lent = call("performance.build", {{"character", "plain"}, {"name", "lent"}, {"performance", lentOut()}});
    INFO(lent.at("check").dump(1));
    CHECK(lent.at("check").at("findings").empty());
    for (const char* side : {"L", "R"}) {
        CHECK(lent.at("check").at("measured").at("arms").at(side).at("wristDegrees").get<double>() < 60.0); // 119 the long way
    }
    const json nods = call("performance.build", nodding());
    INFO(nods.at("check").dump(1));
    CHECK(nods.at("check").at("measured").at("headStepDegrees").get<double>() < 12.0);
    CHECK(nods.at("check").at("measured").at("headStepDegrees").get<double>() > 0.5); // it does nod
    const json both = call("performance.build", clapping());
    for (const json& one : both.at("takes")) {
        INFO(one.dump(1));
        for (const json& f : one.at("check").at("findings")) {
            CHECK((f.at("code") == "turn" || f.at("code") == "reach")); // boxes with a T for a rest pose; not what is tested here
        }
        const json& measured = one.at("check").at("measured");
        CHECK(measured.at("gazeOffDegrees").get<double>() < 25.0);
        REQUIRE(measured.at("meets").size() == 1);
        for (const json& m : measured.at("meets")[0].at("moments")) {
            CHECK(m.at("apartMm").get<double>() < 5.0);
            CHECK(m.at("insideMm").get<double>() < 5.0);
        }
        if (one.at("character") == "plain") {
            CHECK(measured.at("faceOff").get<double>() < 0.01);
        }
        const json accept{"turn", "reach"};
        call("performance.publish", {{"character", one.at("character")}, {"name", "clap"}, {"accept", accept}});
    }
    CHECK(fs::exists(project / call("performance.look", {{"character", "plain"}, {"name", "clap"}, {"together", true}, {"angle", 90}}).at("picture").get<std::string>()));
    const json clap = call("performance.actor", {{"character", "plain"}, {"name", "clap"}, {"node", "plain"}});
    CHECK(clap.at("actor").at("clips")[0].at("contacts").size() == 1);
    lane.stop();
    if (std::getenv("AVGEN_TEST_KEEP") == nullptr) {
        fs::remove_all(root);
    }
}

namespace {

// The lane with the real Blender on the plain body, in a project of its own.
struct Stage {
    fs::path root;
    fs::path project;
    ai::ArtLane lane;
    int built = 0;
    explicit Stage(const char* blender, const char* mcp, const std::string& body = "plain") : root(fs::weakly_canonical(fs::temp_directory_path()) / fmt::format("avgen_character_hands_{}", ::getpid())), project(root / "proj") {
        fs::create_directories(project / "references");
        ai::ArtLaneConfig c;
        c.home = fs::weakly_canonical(std::getenv("HOME"));
        c.blender = ai::locateBlender(blender, "");
        c.blenderMcp = ai::locateBlenderMcp(mcp, "", c.home);
        c.tempParent = root;
        lane.configure(c);
        lane.setProject(project);
        INFO(lane.status().reason);
        REQUIRE(lane.status().available);
        call("blender.run", {{"code", kBody}});
        fs::rename(project / "art/out" / (body + ".glb"), project / "references/plain.glb");
        call("character.inspect", {{"model", "references/plain.glb"}, {"name", "plain"}, {"skin", {"Skin"}}});
    }
    ~Stage() {
        lane.stop();
        if (std::getenv("AVGEN_TEST_KEEP") == nullptr) {
            fs::remove_all(root);
        }
    }
    json call(const std::string& tool, const json& args) {
        const api::CallResult r = lane.call(tool, args, [] { return false; });
        INFO(tool << " " << args.dump().substr(0, 300) << "\n" << r.toWire().dump(1).substr(0, 5000));
        REQUIRE(r.success);
        return r.result;
    }
    struct Take {
        json check;
        std::map<std::string, std::vector<glm::vec3>> joints;
        std::map<std::string, std::vector<glm::vec3>> drawn; // every joint of the clip, the fingers too
        std::map<std::string, std::vector<float>> yaws; // how far each has turned to its left since the start, in degrees
        [[nodiscard]] float yaw(const char* joint, double second) const { return yaws.at(joint).at(static_cast<std::size_t>(std::lround(second * 30.0))); }
        [[nodiscard]] const glm::vec3& at(const char* joint, double second) const { return joints.at(joint).at(static_cast<std::size_t>(std::lround(second * 30.0))); }
        [[nodiscard]] float went(const char* joint, double a, double b) const { return glm::length(at(joint, b) - at(joint, a)); }
        [[nodiscard]] float most(const char* joint, double a, double b) const { // from where it is at `a`
            float out = 0.0f;
            for (double t = a; t <= b + 1e-6; t += 1.0 / 30.0) {
                out = std::max(out, went(joint, a, t));
            }
            return out;
        }
    };
    Take build(const json& performance, const json& set = json::object()) {
        const std::string name = fmt::format("act{}", ++built);
        Take out;
        json args{{"name", name}};
        if (set.empty()) {
            args.update({{"character", "plain"}, {"performance", performance}});
        } else {
            args.update(set);
            args.update({{"cast", {{"plain", performance}}}, {"place", {{"plain", {{"at", {0, 0}}}}}}});
        }
        const json built_ = call("performance.build", args);
        out.check = built_.contains("check") ? built_.at("check") : built_.at("takes").at(0).at("check");
        const json made = json::parse(std::ifstream(project / "art/performances/plain" / name / "take-001/made.json"));
        for (const auto& [joint, places] : made.at("joints").items()) {
            for (const json& v : places) {
                out.joints[joint].emplace_back(v[0].get<float>(), v[1].get<float>(), v[2].get<float>());
            }
        }
        scene::Scene file;
        REQUIRE(assets::loadGltf(project / "art/performances/plain" / name / "take-001/take.glb", file, {}).has_value());
        const scene::SkinnedRig& rig = file.rigs.front();
        const auto clip = std::ranges::find(rig.clips, name, &scene::AnimationClip::name);
        REQUIRE(clip != rig.clips.end());
        scene::Pose pose = scene::restPose(rig.skeleton);
        std::vector<glm::mat4> model;
        std::vector<glm::mat3> first;
        for (std::size_t f = 0; f < out.joints.at("Head").size(); ++f) {
            scene::setRestPose(rig.skeleton, pose);
            scene::sampleClip(*clip, clip->start + static_cast<float>(f) / 30.0f, pose);
            scene::poseToModel(rig.skeleton, pose, model);
            for (std::size_t j = 0; j < model.size(); ++j) {
                const glm::mat3 now(model[j]);
                if (f == 0) {
                    first.push_back(glm::inverse(now));
                }
                const glm::vec3 ahead = now * first[j] * glm::vec3(0.0f, 0.0f, 1.0f);
                out.drawn[rig.skeleton.joints[j].name].emplace_back(model[j][3]);
                out.yaws[rig.skeleton.joints[j].name].push_back(glm::degrees(std::atan2(ahead.x, ahead.z)));
            }
        }
        return out;
    }
};

// It sits. The right hand goes from beside it up to over the lap and, a moment later, down on the thigh: three keys, and the last goes with another thing.
json letDown() {
    return json::parse(R"({"seconds": 2.2, "why": "It has sat down.", "poses": [
        {"at": 0, "hips": [0, -0.44, -0.427], "spine": [26, 0, 0], "hands": {"L": {"on": "thigh"}, "R": {"anchor": "root", "at": "root", "place": [0.72, -0.55, 1.0]}}},
        {"at": 0.4, "takes": 0.1, "hands": {"R": {"anchor": "root", "at": "root", "place": [0.72, -0.55, 1.0]}}},
        {"at": 1.0, "takes": 0.6, "hands": {"R": {"anchor": "root", "at": "root", "place": [0.574, -0.3, 1.45]}}},
        {"at": 1.23, "takes": 0.23, "hands": {"R": {"anchor": "thigh", "at": "knee", "place": [-0.1, 0.3, 0.13]}}}]})");
}
// It sits with a hand on its thigh and puts that foot further out, hardly lifting it: the rig lifts it more, since a foot does not slide.
json footOut() {
    return json::parse(R"({"seconds": 2, "why": "It makes itself comfortable.", "poses": [
        {"at": 0, "hips": [0, -0.44, -0.427], "spine": [26, 0, 0], "hands": {"L": {"on": "side"}, "R": {"on": "thigh"}}},
        {"at": 0.6, "feet": {"R": {}}}, {"at": 0.9, "takes": 0.3, "feet": {"R": {"forward": 0.1, "up": 0.012}}}, {"at": 1.2, "takes": 0.3, "feet": {"R": {"forward": 0.2}}}]})");
}

} // namespace

TEST_CASE("Real headless Blender: a hand does not dart to another thing, and stays on a leg that is lifted", "[.blender][ai][art][character][adr3387]") {
    const char* blender = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcp = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blender == nullptr || mcp == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    Stage stage(blender, mcp);
    const Stage::Take down = stage.build(letDown());
    float fastest = 0.0f;
    float before = 0.0f; // on the way up
    std::string steps;
    for (int f = 14; f <= 42; ++f) {
        const float v = 30.0f * glm::length(down.joints.at("RightHand")[static_cast<std::size_t>(f)] - down.joints.at("RightHand")[static_cast<std::size_t>(f - 1)]);
        (f <= 31 ? before : fastest) = std::max(f <= 31 ? before : fastest, v);
        steps += fmt::format("{:.2f} ", v);
    }
    const float way = down.went("RightHand", 1.0333, 1.3);
    INFO("metres a second: " << steps << "; " << way << " m in 0.23 s, before it at most " << before);
    CHECK(fastest < 1.7f * way / 0.2333f); // an even start and a soft end are 1.5 times the mean

    const Stage::Take step = stage.build(footOut());
    float most = 0.0f; // the wrist from the knee and from the hip: a hand that lies on a thigh keeps both
    for (const char* end : {"RightLeg", "RightUpLeg"}) {
        const auto far = [&](std::size_t f) { return glm::length(step.joints.at("RightHand")[f] - step.joints.at(end)[f]); };
        for (std::size_t f = 15; f < 60; ++f) {
            most = std::max(most, std::abs(far(f) - far(10)));
        }
    }
    INFO("the knee went " << step.most("RightLeg", 0.5, 1.9) << " m, the hand on the thigh " << most << " m");
    CHECK(step.most("RightLeg", 0.5, 1.9) > 0.03f);
    CHECK(most < 0.003f);
}

TEST_CASE("Real headless Blender: the body has a part in what a hand does unless the pose speaks for it", "[.blender][ai][art][character][adr3387]") {
    const char* blender = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcp = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blender == nullptr || mcp == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    Stage stage(blender, mcp);
    // It stands, and the right hand goes from beside it to `place` between 0.9 s and 1.6 s.
    const auto reach = [&](const json& place, const json& more, const json& style = json::object()) {
        json p{{"seconds", 3.0}, {"why", "It wants what is there."}, {"style", style},
               {"poses", {{{"at", 0}, {"hands", {{"L", {{"on", "side"}}}, {"R", {{"on", "side"}}}}}}, {{"at", 1.6}, {"takes", 0.7}, {"hands", {{"R", {{"at", "shoulder"}, {"anchor", "root"}, {"place", place}, {"fingers", place}, {"palm", {-1, 0, 0}}}}}}}}}};
        p["poses"][1].update(more);
        return stage.build(p);
    };
    const json far{0.25, 0.7, 0.35};
    const char* const body[] = {"Hips", "Chest", "Head"};
    const auto notes = [](const Stage::Take& t) { return t.check.dump().find("nothing else did") != std::string::npos; };

    const Stage::Take joins = reach(far, json::object());
    CHECK(joins.most("Head", 0.4, 2.9) > 0.07f); // plain to see ...
    CHECK(joins.most("Head", 0.4, 2.9) < 0.22f); // ... and not theatrical
    CHECK(joins.most("Hips", 0.4, 2.9) > 0.01f);
    CHECK(joins.most("Hips", 0.4, 0.95) > 0.004f); // the weight goes before the hand does
    CHECK(joins.most("RightHand", 0.4, 0.8) < 0.04f);
    for (const char* foot : {"LeftFoot", "RightFoot"}) {
        CHECK(joins.most(foot, 0.4, 2.9) < 0.003f);
    }
    CHECK_FALSE(notes(joins));
    INFO(joins.check.at("findings").dump());
    CHECK(joins.check.at("findings").empty());

    for (const Stage::Take& still : {reach(far, {{"body", 0}}), reach(far, json::object(), {{"body", 0}})}) {
        for (const char* joint : body) {
            INFO(joint);
            CHECK(still.most(joint, 0.4, 2.9) < 0.002f);
        }
        CHECK_FALSE(notes(still)); // it was asked for
        CHECK(glm::length(still.at("RightHand", 2.5) - joins.at("RightHand", 2.5)) < 0.03f); // the hand gets there with it and without
    }
    // The numbers of the pose before, written again, say nothing.
    const Stage::Take again = reach(far, {{"spine", {0, 0, 0}}, {"head", {0, 0, 0}}, {"weight", 0}});
    CHECK(glm::length(again.at("Head", 2.0) - joins.at("Head", 2.0)) < 0.001f);
    // Other numbers do, and then the part is as the pose has it.
    const json said{{"spine", {6, 0, 0}}, {"head", {0, 8, 0}}};
    const Stage::Take stated = reach(far, said);
    json saidStill = said;
    saidStill["body"] = 0;
    const Stage::Take still = reach(far, saidStill);
    for (const char* joint : body) {
        INFO(joint);
        CHECK(stated.most(joint, 0.4, 2.9) < still.most(joint, 0.4, 2.9) + 0.002f);
        CHECK(glm::length(stated.at(joint, 2.5) - still.at(joint, 2.5)) < 0.002f);
    }
    // The hands hang about 0.9 of an arm under the shoulder: a little way from there asks for next to nothing.
    const Stage::Take small = reach({0.3, 0.2, -0.87}, json::object());
    CHECK(small.most("Head", 0.4, 2.9) < 0.006f);

    // A hand that goes to a thing: the head is on the thing before the hand sets off, stays until it is there, and comes back.
    const auto touches = [&](const json& more) {
        json p{{"seconds", 4.0}, {"why", "It wants to know what this is."},
               {"poses", {{{"at", 0}, {"hands", {{"L", {{"on", "side"}}}, {"R", {{"on", "side"}}}}}}, {{"at", 1.7}, {"takes", 0.8}, {"hands", {{"R", {{"meet", "on"}}}}}}, {{"at", 3.9}, {"hands", {{"R", {{"meet", "on"}}}}}}}}};
        p["poses"][1].update(more);
        return stage.build(p, {{"things", {{"block", {{"at", {-0.55, 0.45}}, {"size", {0.3, 1.1, 0.3}}}}}},
                               {"meets", {{"on", {{"from", 1.7}, {"to", 3.9}, {"hands", {"plain.R", "block"}}, {"point", {-0.48, 1.1, 0.36}}, {"normal", {0, -1, 0}}, {"fingers", {0, 0, 1}}}}}}});
    };
    const Stage::Take looks = touches(json::object());
    CHECK(looks.yaw("Head", 0.85) < -15.0f); // to its right
    CHECK(looks.most("RightHand", 0.2, 0.85) < 0.04f);
    CHECK(looks.yaw("Head", 1.7) < -30.0f);
    CHECK(looks.yaw("Head", 3.5) > looks.yaw("Head", 1.7) + 12.0f);
    CHECK(looks.yaw("Chest", 1.7) < -8.0f); // the chest turns too
    const Stage::Take ahead = touches({{"look", "ahead"}});
    CHECK(std::abs(ahead.yaw("Head", 1.7)) < std::abs(looks.yaw("Head", 1.7)) - 15.0f);
}

TEST_CASE("Real headless Blender: a hand that rests lies on its palm, on a bench and in the lap", "[.blender][ai][art][character][adr3422]") {
    const char* blender = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcp = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blender == nullptr || mcp == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    Stage stage(blender, mcp, "handed");
    const auto of = [](const Stage::Take& take) {
        std::set<std::string> out;
        for (const json& f : take.check.at("findings")) {
            if (const auto code = f.at("code").get<std::string>(); code.starts_with("hand_")) {
                out.insert(code);
            }
        }
        return out;
    };
    // It sits all along, with the right hand on the bench and the left on its leg as `left` says.
    const auto sits = [&](const json& left, const json& more = json::object(), const json& right = {{"meet", "prop"}}) {
        json p{{"seconds", 2.0}, {"why", "It has sat down."},
               {"poses", {{{"at", 0}, {"hips", {0, -0.44, -0.427}}, {"hands", {{"L", left}, {"R", right}}}}, {{"at", 1.9}, {"hands", {{"L", left}, {"R", right}}}}}}};
        p["poses"][0].update(more);
        return stage.build(p, {{"things", {{"bench", {{"at", {0, -0.7}}, {"size", {1.5, 0.52, 1.0}}}}}},
                               {"meets", {{"prop", {{"from", 0.0}, {"to", 1.9}, {"hands", {"plain.R", "bench"}}, {"point", {-0.38, 0.52, -0.3}}, {"normal", {0, -1, 0}}, {"fingers", {-0.4, 0, 1}}}}}}});
    };
    for (const char* spot : {"thigh", "knee"}) {
        const Stage::Take lies = sits({{"on", spot}});
        INFO(spot << " " << lies.check.dump(1));
        CHECK(of(lies).empty());
        int seen = 0;
        for (const json& one : lies.check.at("measured").at("handsAtRest")) {
            seen += one.at("on") == "the left leg" || one.at("on") == "'bench'" ? 1 : 0;
            CHECK(one.at("tiltDegrees").get<double>() < 25.0);
            CHECK(one.at("palmMm").get<double>() < 15.0);
            CHECK(one.at("fingersMm").get<double>() < 15.0);
            if (one.contains("fingersOutDegrees")) {
                CHECK(one.at("fingersOutDegrees").get<double>() < 10.0);
                CHECK(one.at("fingersOutDegrees").get<double>() > -40.0);
            }
        }
        CHECK(seen >= 2);
        CHECK(lies.most("LeftHand", 0.1, 1.9) < 0.003f);
    }
    // It slides from the knee up the thigh while that foot steps forward, and the leg lifts under it: the hand is turned as the leg is.
    json slides{{"seconds", 2.4}, {"why", "It leans back."},
                {"poses", {{{"at", 0}, {"hips", {0, -0.44, -0.427}}, {"hands", {{"L", {{"on", "knee"}}}, {"R", {{"on", "thigh"}}}}}},
                           {{"at", 1.6}, {"takes", 0.8}, {"feet", {{"L", {{"forward", 0.22}}}}}, {"hands", {{"L", {{"on", "thigh"}}}}}}}}};
    const Stage::Take goes = stage.build(slides);
    CHECK(goes.most("LeftLeg", 0.8, 1.6) > 0.03f);
    float least = 180.0f; // between the hand and the thigh, in degrees
    float most = 0.0f;
    for (std::size_t f = 24; f <= 54; ++f) {
        const auto way = [&](const char* from, const char* to) { return glm::normalize(goes.drawn.at(to)[f] - goes.drawn.at(from)[f]); };
        const float apart = glm::degrees(std::acos(glm::dot(way("LeftHand", "LeftHandMiddle1"), way("LeftUpLeg", "LeftLeg"))));
        least = std::min(least, apart);
        most = std::max(most, apart);
    }
    INFO("from " << least << " to " << most << " degrees");
    CHECK(most - least < 0.5f); // 2.5 when it follows the forearm
    // A palm of its own is set down by what of it is lowest, as before: on the thumb, and the check says so.
    const json own{{"on", "thigh"}, {"palm", {0, -1, 0}}, {"fingers", {0.55, 0, -0.84}}};
    const Stage::Take stands = sits(own);
    INFO(stands.check.dump(1));
    CHECK(of(stands).contains("hand_rest"));
    CHECK(of(stands).contains("hand_out"));
    // Unless it is meant: said so, or a fist.
    json meant = own;
    meant["flat"] = false;
    CHECK(of(sits(meant)).empty());
    CHECK(of(sits(own, {{"curl", {{"L", 0.9}, {"R", 0.9}}}})).empty());
    CHECK(of(sits({{"on", "hip"}}, json::object(), {{"meet", "prop"}, {"flat", false}})).empty());
}

TEST_CASE("Real headless Blender: a hand goes round its own leg, and a reach over a thing is one movement", "[.blender][ai][art][character][adr3441]") {
    const char* blender = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcp = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blender == nullptr || mcp == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    Stage stage(blender, mcp, "handed");
    // It sits with a hand low beside its thigh, and that hand goes to the thigh.
    const json low = {{"at", "shoulder"}, {"place", {0.12, 0.3, -0.85}}, {"fingers", {0, 0.3, -1}}, {"palm", {-1, 0, 0}}};
    const Stage::Take goes = stage.build({{"seconds", 2.4}, {"why", "It rests."},
                                          {"poses", {{{"at", 0}, {"hips", {0, -0.44, -0.427}}, {"hands", {{"L", low}}}}, {{"at", 0.8}, {"hands", {{"L", low}}}},
                                                     {{"at", 1.6}, {"takes", 0.8}, {"hands", {{"L", {{"on", "thigh"}}}}}}}}});
    INFO(goes.check.dump(1));
    for (const json& f : goes.check.at("findings")) {
        CHECK(f.at("code") != "inside");
        CHECK(f.at("code") != "behind");
    }
    CHECK(goes.most("LeftHand", 0.0, 0.8) < 0.004f); // it stays where it is until its second
    // No part of the hand comes nearer to the middle of the thigh on the way than where it lies in the end.
    const auto fromThigh = [&](std::size_t f) {
        const glm::vec3 hip = goes.drawn.at("LeftUpLeg")[f];
        const glm::vec3 down = goes.drawn.at("LeftLeg")[f] - hip;
        float least = 9.0f;
        for (const char* part : {"LeftHand", "LeftHandIndex1", "LeftHandMiddle1", "LeftHandPinky1", "LeftHandThumb1"}) {
            const glm::vec3 p = goes.drawn.at(part)[f] - hip;
            least = std::min(least, glm::length(p - (down * std::clamp(glm::dot(p, down) / glm::dot(down, down), 0.0f, 1.0f))));
        }
        return least;
    };
    const std::size_t last = goes.drawn.at("LeftHand").size() - 1;
    float nearest = 9.0f;
    for (std::size_t f = 24; f <= last; ++f) {
        nearest = std::min(nearest, fromThigh(f));
    }
    CHECK(nearest > fromThigh(last) - 0.004f);
    // A place before the shelf, one over it, and on it: one way, that has no stop in it.
    json reaches{{"seconds", 2.6}, {"why", "It feels what is there."},
                 {"poses", {{{"at", 0}, {"hands", {{"R", {{"on", "side"}}}}}},
                            {{"at", 1.1}, {"takes", 0.6}, {"hands", {{"R", {{"at", "shoulder"}, {"place", {0.14, 0.42, -0.1}}, {"fingers", {0, 1, -0.1}}, {"palm", {0, 0, -1}}}}}}},
                            {{"at", 1.5}, {"takes", 0.4}, {"hands", {{"R", {{"meet", "on"}, {"back", 0.3}}}}}},
                            {{"at", 1.9}, {"takes", 0.4}, {"hands", {{"R", {{"meet", "on"}}}}}}, {{"at", 2.5}, {"hands", {{"R", {{"meet", "on"}}}}}}}}};
    const Stage::Take puts = stage.build(reaches, {{"things", {{"shelf", {{"at", {-0.71, 0.46}}, {"size", {0.8, 0.04, 0.3}}, {"up", 1.2}}}}},
                                                   {"meets", {{"on", {{"from", 1.9}, {"to", 2.5}, {"hands", {"plain.R", "shelf"}}, {"point", {-0.45, 1.24, 0.36}}, {"normal", {0, -1, 0}},
                                                                      {"fingers", {0, 0, 1}}}}}}});
    INFO(puts.check.dump(1));
    const std::vector<glm::vec3>& hand = puts.drawn.at("RightHand");
    const auto speed = [&](std::size_t f) { return glm::distance(hand[f], hand[f + 1]) * 30.0f; };
    float top = 0.0f;
    std::size_t when = 0;
    for (std::size_t f = 15; f < 57; ++f) {
        if (speed(f) > top) {
            top = speed(f);
            when = f;
        }
    }
    // Where it is slowest before it goes faster again: over the shelf, where strokes one after another all but stop.
    float slowest = top;
    for (std::size_t f = when; f < 50; ++f) {
        slowest = std::min(slowest, speed(f));
    }
    INFO("top speed " << top << " m/s at frame " << when << ", slowest on the way " << slowest);
    CHECK(slowest > 0.2f * top);
    CHECK(puts.most("RightHand", 1.94, 2.5) < 0.004f); // and then it lies there
}
