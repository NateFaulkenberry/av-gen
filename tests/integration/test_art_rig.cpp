// Rigged models in the art lane: a supplied skinned model edited as a copy keeps its skeleton, its weights and every
// clip; FBX becomes GLB with its animation.
//
//   - always: the prelude carries the helpers, the art role and its skills say a copy of a supplied model may and
//     should be changed to fit the brief;
//   - hidden `[.blender]`: the real Blender and blender-mcp named by AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP, on a
//     rigged model the test makes itself (never a person's asset). Run under tools/gpu-lock.sh.

#include "ai/agent_roles.hpp"
#include "ai/art_apps.hpp"
#include "ai/art_lane.hpp"
#include "ai/studio_plugin.hpp"
#include "assets/gltf_loader.hpp"
#include "core/hash.hpp"
#include "scene/animation.hpp"
#include "scene/scene.hpp"
#include "scene/skeleton.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
using Catch::Approx;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_rig_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

fs::path pluginSkill(const std::string& name) {
    return fs::path(AVGEN_SOURCE_DIR) / "resources" / "studio-plugin" / "skills" / name / "SKILL.md";
}

bool has(const std::string& text, const std::string& what) { return text.find(what) != std::string::npos; }

// A small rigged creature of our own (eight bones, boxes skinned rigidly, one material) with one clip, "Walk": the legs
// swing over 24 frames. Defined in Python so each real-Blender case can make it, export it and hand it over as if a
// person had supplied it.
constexpr const char* kCreature = R"PY(
import bpy
from mathutils import Vector
def make_creature():
    arm_data = bpy.data.armatures.new("creature_rig")
    arm = bpy.data.objects.new("creature", arm_data)
    bpy.context.scene.collection.objects.link(arm)
    bpy.context.view_layer.objects.active = arm
    bpy.ops.object.mode_set(mode="EDIT")
    spec = [("Hips", None, (0, 0, 1.0), (0, 0, 1.2)), ("Spine", "Hips", (0, 0, 1.2), (0, 0, 1.6)),
            ("Neck", "Spine", (0, 0, 1.6), (0, 0, 1.75)), ("Head", "Neck", (0, 0, 1.75), (0, 0, 2.0)),
            ("LeftUpLeg", "Hips", (0.2, 0, 1.0), (0.2, 0, 0.05)), ("RightUpLeg", "Hips", (-0.2, 0, 1.0), (-0.2, 0, 0.05)),
            ("LeftArm", "Spine", (0.25, 0, 1.55), (0.8, 0, 1.55)), ("RightArm", "Spine", (-0.25, 0, 1.55), (-0.8, 0, 1.55))]
    for name, parent, h, t in spec:
        b = arm_data.edit_bones.new(name)
        b.head, b.tail = Vector(h), Vector(t)
        if parent:
            b.parent = arm_data.edit_bones[parent]
    bpy.ops.object.mode_set(mode="OBJECT")
    parts = []
    for name, parent, h, t in spec:
        d = Vector(t) - Vector(h)
        bpy.ops.mesh.primitive_cube_add(size=1, location=(Vector(h) + Vector(t)) / 2)
        o = bpy.context.active_object
        o.scale = (max(abs(d.x), 0.15), max(abs(d.y), 0.15), max(abs(d.z), 0.15))
        bpy.ops.object.transform_apply(scale=True)
        o.vertex_groups.new(name=name).add(list(range(len(o.data.vertices))), 1.0, "REPLACE")
        parts.append(o)
    bpy.ops.object.select_all(action="DESELECT")
    for o in parts:
        o.select_set(True)
    bpy.context.view_layer.objects.active = parts[0]
    bpy.ops.object.join()
    body = bpy.context.active_object
    body.name = "creature_body"
    body.data.materials.append(bpy.data.materials.new("fur"))
    body.parent = arm
    body.modifiers.new("Armature", "ARMATURE").object = arm
    act = bpy.data.actions.new("Walk")
    arm.animation_data_create().action = act
    for f, a in ((1, 25), (13, -25), (25, 25)):
        for leg, s in (("LeftUpLeg", 1), ("RightUpLeg", -1)):
            pb = arm.pose.bones[leg]
            pb.rotation_mode = "XYZ"
            pb.rotation_euler = (0.0174533 * a * s, 0, 0)
            pb.keyframe_insert("rotation_euler", frame=f)
    return arm
)PY";

struct RealBlender {
    fs::path root;
    fs::path project;
    ai::ArtLane lane;
    bool ok = false;

    explicit RealBlender(const std::string& name) {
        const char* blenderEnv = std::getenv("AVGEN_TEST_BLENDER");
        const char* mcpEnv = std::getenv("AVGEN_TEST_BLENDER_MCP");
        if (blenderEnv == nullptr || mcpEnv == nullptr) {
            return;
        }
        const char* h = std::getenv("HOME");
        const fs::path home = h != nullptr ? fs::weakly_canonical(fs::path(h)) : fs::path{};
        root = freshDir(name);
        project = root / "proj";
        fs::create_directories(project / "references" / "assets");
        ai::ArtLaneConfig c;
        c.blender = ai::locateBlender(blenderEnv, "");
        c.blenderMcp = ai::locateBlenderMcp(mcpEnv, "", home);
        c.home = home;
        c.tempParent = root;
        lane.configure(c);
        lane.setProject(project);
        ok = true;
    }
    ~RealBlender() {
        lane.stop();
        std::error_code ec;
        if (!root.empty() && std::getenv("AVGEN_TEST_KEEP") == nullptr) {
            fs::remove_all(root, ec);
        }
    }
    api::CallResult run(const std::string& code, const std::string& asset = {}) {
        json args{{"code", code}};
        if (!asset.empty()) {
            args["asset"] = asset;
        }
        return lane.call("blender.run", args, [] { return false; });
    }
    // Makes the creature and leaves it where a person's model would be: references/assets/creature.<ext>.
    void supply(const std::string& extension) {
        const std::string exporter =
            extension == "glb" ? "bpy.ops.export_scene.gltf(filepath=AVGEN_OUT + \"/creature_supply.glb\", export_format=\"GLB\")"
                               : "bpy.ops.export_scene.fbx(filepath=AVGEN_OUT + \"/creature_supply.fbx\", bake_anim=True, "
                                 "add_leaf_bones=False)";
        const api::CallResult made = run(std::string(kCreature) + "make_creature()\n" + exporter + "\nresult = {}\n");
        INFO(made.toWire().dump());
        REQUIRE(made.success);
        fs::rename(project / "art" / "out" / ("creature_supply." + extension),
                   project / "references" / "assets" / ("creature." + extension));
    }
};

// The engine's view of a GLB: what asset.import loads.
struct Loaded {
    scene::Scene scene;
    assets::GltfLoadSummary summary;
};
Loaded load(const fs::path& file) {
    Loaded l;
    auto r = assets::loadGltf(file, l.scene, {});
    INFO(file.string());
    REQUIRE(r.has_value());
    l.summary = *r;
    return l;
}

std::vector<std::string> clipNames(const scene::SkinnedRig& rig) {
    std::vector<std::string> out;
    for (const scene::AnimationClip& c : rig.clips) {
        out.push_back(c.name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace

TEST_CASE("The Blender prelude carries the rigged-model helpers: import every clip, skin a part to a bone, export every "
          "clip to a copy",
          "[ai][art][rig]") {
    const std::string prelude = ai::artPrelude("/p/art");
    for (const char* fn : {"def avgen_import_model(", "def avgen_attach_to_bone(", "def avgen_export_rigged(",
                           "def avgen_glb_summary(", "def avgen_bone_names("}) {
        INFO(fn);
        CHECK(has(prelude, fn));
    }
    // The export keeps the skin and every action, and only the rig goes out (not a preview camera or a stray armature).
    CHECK(has(prelude, "export_animation_mode=\"ACTIONS\""));
    CHECK(has(prelude, "export_skins=True"));
    CHECK(has(prelude, "use_selection=True"));
    // The glTF importer's bone shapes would otherwise come back as an extra mesh.
    CHECK(has(prelude, "disable_bone_shape=True"));
    // FBX comes in with its animation.
    CHECK(has(prelude, "import_scene.fbx("));
    CHECK(has(prelude, "use_anim=True"));
    // An export never replaces the model it was made from.
    CHECK(has(prelude, "variant name"));
    // The prelude's rules still come first and the agent's script still last.
    CHECK(prelude.find("_avgen_cpu_small()") < prelude.find("def avgen_import_model("));
    CHECK(prelude.ends_with("# ---- the art agent's script ----\n"));
    // Nothing in the helpers names a machine or a person.
    CHECK_FALSE(has(prelude, "/Users/"));
}

TEST_CASE("The art role and its skills: a copy of a supplied model may be changed to fit the brief", "[ai][art][rig][skills]") {
    const auto roles = ai::agentRoles(ai::ArtApps::blenderOnly(true), {}, true);
    REQUIRE(roles.size() == 2);
    const ai::AgentRole& art = roles[1];
    CHECK(has(art.prompt, "copy"));
    CHECK(has(art.prompt, "rigged-models"));
    CHECK(std::find(art.skills.begin(), art.skills.end(), "avgen-studio:rigged-models") != art.skills.end());
    CHECK(std::find(roles[0].skills.begin(), roles[0].skills.end(), "avgen-studio:rigged-models") == roles[0].skills.end());
    // Without Blender the skill is not preloaded and the text does not offer it.
    const auto none = ai::agentRoles(ai::ArtApps{}, {}, true);
    CHECK(std::find(none[1].skills.begin(), none[1].skills.end(), "avgen-studio:rigged-models") == none[1].skills.end());
    CHECK_FALSE(has(none[1].prompt, "rigged-models"));

    // The chooser no longer says a supplied model takes no application whatever the brief needs.
    const std::string apps = slurp(pluginSkill("art-apps"));
    CHECK_FALSE(has(apps, "| The person supplied a model | no application: `asset.import` | |"));
    CHECK(has(apps, "copy"));
    CHECK(has(apps, "rigged-models"));
    const std::string rig = slurp(pluginSkill("rigged-models"));
    for (const char* fn : {"avgen_import_model", "avgen_attach_to_bone", "avgen_export_rigged", ".fbx"}) {
        INFO(fn);
        CHECK(has(rig, fn));
    }
    CHECK(has(slurp(pluginSkill("art-handoff")), "rigged-models"));
}

// The owner's case, on a model the test makes: a supplied skinned GLB gets a horn skinned to the head and a new
// material colour, is exported as a copy, and the copy has the same skeleton, the same weights and every clip.
TEST_CASE("Real headless Blender: a supplied rigged GLB edited as a copy keeps its skeleton, weights and every clip",
          "[.blender][ai][art][rig]") {
    RealBlender b("edit");
    if (!b.ok) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    INFO(b.lane.status().reason);
    REQUIRE(b.lane.status().available);
    b.supply("glb");
    const fs::path supplied = b.project / "references" / "assets" / "creature.glb";
    const std::string suppliedHash = sha256Hex(slurp(supplied));

    const std::string edit = R"PY(
import bpy
info = avgen_import_model("references/assets/creature.glb")
bpy.ops.mesh.primitive_cone_add(radius1=0.06, depth=0.35, location=(0, -0.12, 2.05))
horn = bpy.context.active_object
horn.name = "horn"
horn.data.materials.append(bpy.data.materials.new("horn_pearl"))
attached = avgen_attach_to_bone(horn, "Head")
fur = bpy.data.materials["fur"]
fur.use_nodes = True
fur.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (0.9, 0.9, 1.0, 1.0)
try:
    avgen_export_rigged("creature")
    refused = None
except ValueError as e:
    refused = str(e)
out = avgen_export_rigged("creature", "unicorn")
result = {"info": info, "attached": attached, "refused": refused, "out": out}
)PY";
    const api::CallResult edited = b.run(edit, "creature_unicorn");
    INFO(edited.toWire().dump());
    REQUIRE(edited.success);
    const json out = edited.result.at("output");
    CHECK(out.at("info").at("clips") == json::array({"Walk"}));
    CHECK(out.at("info").at("meshes") == json::array({"creature_body"})); // no bone-shape mesh came in
    CHECK(has(out.at("refused").get<std::string>(), "variant name"));
    CHECK(out.at("out").at("path") == "art/out/creature_unicorn.glb");
    CHECK(out.at("out").at("clips") == json::array({"Walk"}));
    CHECK(out.at("out").at("skins") == 1);
    // The original is untouched and nothing was written over it; the copy keeps its source.
    CHECK(sha256Hex(slurp(supplied)) == suppliedHash);
    CHECK_FALSE(fs::exists(b.project / "art" / "out" / "creature.glb"));
    CHECK(fs::is_regular_file(b.project / "art" / "src" / "blender" / "creature_unicorn.blend"));
    CHECK(edited.result.at("source") == "art/src/blender/creature_unicorn.blend");

    // What the engine loads: the same skeleton, the same clip, and the horn in the one skin.
    Loaded before = load(supplied);
    Loaded after = load(b.project / "art" / "out" / "creature_unicorn.glb");
    INFO("warnings: " << json(after.summary.warnings).dump());
    CHECK(after.summary.warnings.empty());
    REQUIRE(before.scene.rigs.size() == 1);
    REQUIRE(after.scene.rigs.size() == 1);
    const scene::SkinnedRig& r0 = before.scene.rigs.front();
    const scene::SkinnedRig& r1 = after.scene.rigs.front();
    CHECK(r1.skeleton.paletteSize() == r0.skeleton.paletteSize());
    CHECK(r1.skeleton.jointCount() == r0.skeleton.jointCount());
    for (const scene::Joint& j : r0.skeleton.joints) {
        INFO(j.name);
        CHECK(r1.skeleton.find(j.name) >= 0);
    }
    CHECK(clipNames(r1) == clipNames(r0));
    const int w0 = r0.findClip("Walk");
    const int w1 = r1.findClip("Walk");
    REQUIRE(w0 >= 0);
    REQUIRE(w1 >= 0);
    CHECK(r1.clips[std::size_t(w1)].length() == Approx(r0.clips[std::size_t(w0)].length()).margin(1e-3));
    CHECK(r1.clips[std::size_t(w1)].channels.size() >= 2);
    // Every mesh is skinned, the horn among them, with every influence inside the palette and summing to one.
    std::size_t skinned = 0;
    for (const scene::MeshData& m : after.scene.meshes) {
        if (!m.skinned()) {
            continue;
        }
        ++skinned;
        for (const scene::SkinInfluence& inf : m.skin) {
            REQUIRE(inf.weights.x + inf.weights.y + inf.weights.z + inf.weights.w == Approx(1.0f).margin(1e-3));
            for (const std::uint16_t joint : inf.joints) {
                REQUIRE(joint < r1.skeleton.paletteSize());
            }
        }
    }
    CHECK(skinned == 2);
    CHECK(after.summary.materials == before.summary.materials + 1); // the horn's own
    // The supplied model's body is weighted exactly as before.
    REQUIRE(before.scene.meshes.size() == 1);
    std::size_t bodyVertices = 0;
    for (const scene::MeshData& m : after.scene.meshes) {
        bodyVertices = std::max(bodyVertices, m.vertices.size());
    }
    CHECK(bodyVertices == before.scene.meshes.front().vertices.size());
}

// The unicorn the person supplied is an FBX: Blender converts it to a GLB with its skeleton and its animation.
TEST_CASE("Real headless Blender: a supplied FBX becomes a GLB with its skeleton and its clip", "[.blender][ai][art][rig]") {
    RealBlender b("fbx");
    if (!b.ok) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    REQUIRE(b.lane.status().available);
    b.supply("fbx");
    const api::CallResult made = b.run(R"PY(
info = avgen_import_model("references/assets/creature.fbx")
out = avgen_export_rigged("creature", "glb")
result = {"info": info, "out": out}
)PY",
                                       "creature_glb");
    INFO(made.toWire().dump());
    REQUIRE(made.success);
    const json out = made.result.at("output");
    CHECK(out.at("info").at("clips") == json::array({"Walk"})); // the take's name, without FBX's "<armature>|" prefix
    CHECK(out.at("out").at("clips") == json::array({"Walk"}));
    Loaded after = load(b.project / "art" / "out" / "creature_glb.glb");
    REQUIRE(after.scene.rigs.size() == 1);
    const scene::SkinnedRig& rig = after.scene.rigs.front();
    CHECK(rig.skeleton.paletteSize() == 8);
    const int walk = rig.findClip("Walk");
    REQUIRE(walk >= 0);
    CHECK(rig.clips[std::size_t(walk)].length() == Approx(1.0f).margin(0.05)); // 24 frames at 24 fps
    std::size_t moving = 0;
    for (const scene::AnimationChannel& ch : rig.clips[std::size_t(walk)].channels) {
        moving += ch.keyCount() >= 2 ? 1 : 0;
    }
    CHECK(moving >= 2); // both legs swing
}

