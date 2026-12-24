// The character tools with the real Blender (hidden: `[.blender]`, needs AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP), on bodies the
// test makes itself: one drawn in metres with its limbs joined up, one the way many files come, in centimetres under a scaled armature
// and with its limb bones hung straight off the root. Through the lane and its sandbox, from the model to the published file.

#include "ai/art_lane.hpp"
#include "seq/sequence.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// make(names, scale, loose): a two-legged body of boxes with one clip, "Walk", two steps a second.
constexpr const char* kBody = R"PY(
import bpy, math
from mathutils import Vector
def make(out, names, size, loose):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.context.scene.render.fps = 30
    D = bpy.data.armatures.new("rig"); arm = bpy.data.objects.new("rig", D)
    bpy.context.scene.collection.objects.link(arm); bpy.context.view_layer.objects.active = arm
    k = 1.0 / size
    P = {"root": ((0, 0, 0.95), (0, 0, 1.1), None), "spine": ((0, 0, 1.1), (0, 0, 1.3), "root"), "chest": ((0, 0, 1.3), (0, 0, 1.5), "spine"),
         "head": ((0, 0, 1.55), (0, 0, 1.8), "chest")}
    for s, x in (("L", 1), ("R", -1)):
        P["arm" + s] = ((0.2 * x, 0, 1.45), (0.48 * x, 0.02, 1.45), "chest"); P["fore" + s] = ((0.48 * x, 0.02, 1.45), (0.74 * x, 0, 1.45), "arm" + s)
        P["hand" + s] = ((0.74 * x, 0, 1.45), (0.88 * x, 0, 1.45), "fore" + s)
        P["thigh" + s] = ((0.1 * x, 0, 0.92), (0.1 * x, -0.02, 0.5), "root"); P["shin" + s] = ((0.1 * x, -0.02, 0.5), (0.1 * x, 0, 0.09), "thigh" + s)
        P["foot" + s] = ((0.1 * x, 0, 0.09), (0.1 * x, -0.13, 0.03), "shin" + s); P["toe" + s] = ((0.1 * x, -0.13, 0.03), (0.1 * x, -0.2, 0.03), "foot" + s)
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
        o.scale = [max(abs(x), w if i != 1 else min(w, 0.14 * k)) for i, x in enumerate(d)]
        if n[:-1] in ("foot", "toe"): o.scale[2] = 0.05 * k; o.location.z = 0.03 * k
        bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)
        o.vertex_groups.new(name=names[n]).add(list(range(8)), 1.0, "REPLACE"); parts.append(o)
    for o in bpy.context.view_layer.objects: o.select_set(o in parts)
    bpy.context.view_layer.objects.active = parts[0]; bpy.ops.object.join()
    body = bpy.context.active_object
    body.parent = arm; body.modifiers.new("Armature", "ARMATURE").object = arm
    arm.scale = (size,) * 3
    act = bpy.data.actions.new("Walk"); arm.animation_data_create().action = act
    for f in range(0, 31, 3):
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
                    ("foot", "Foot", "foot"), ("toe", "ToeBase", "ball")):
        plain[n + s] = w + a; odd[n + s] = b + "_" + l
make(AVGEN_OUT + "/plain.glb", plain, 1.0, False)
make(AVGEN_OUT + "/odd.glb", odd, 0.01, True)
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
    call("motion.add", {{"file", "references/plain.glb"}, {"name", "step"}, {"source", "made by this test"}, {"licence", "CC0 1.0"}, {"credit", "nobody"}});
    for (const std::string who : {"plain", "odd"}) {
        const json seen = call("character.inspect", {{"model", "references/" + who + ".glb"}, {"name", who}});
        CHECK(seen.at("lacks").empty());
        CHECK(seen.at("roles").at("joints").contains("toe.L"));
        CHECK(std::abs(seen.at("height").get<double>() - 1.8) < 0.1);
        CHECK(std::abs(seen.at("facing").get<double>()) < 1.0);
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
        const json actor = call("performance.actor", {{"character", who}, {"name", "goes"}, {"node", who}, {"start", 1}});
        CHECK(actor.at("actor").at("keys").size() > 2);
    }
    lane.stop();
    if (std::getenv("AVGEN_TEST_KEEP") == nullptr) {
        fs::remove_all(root);
    }
}
