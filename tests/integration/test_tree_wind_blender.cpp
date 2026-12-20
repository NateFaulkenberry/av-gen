// The tree-wind helpers in Blender's prelude: the art agent builds a tree, gives it a wind skeleton with
// `avgen_add_wind_rig`, exports it with `avgen_export_wind_tree`, and the engine moves its limbs.
//
//   - always: the prelude carries both helpers, before the agent's script;
//   - hidden `[.blender]`: real headless Blender and blender-mcp (AVGEN_TEST_BLENDER, AVGEN_TEST_BLENDER_MCP), on the
//     art lane: a small tree is built, rigged and exported; a composition loads it with `limbs` and its bones move.
//     Run it under tools/gpu-lock.sh.

#include "ai/art_lane.hpp"
#include "ai/art_tree_wind.hpp"
#include "assets/asset_registry.hpp"
#include "core/time.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

TEST_CASE("The Blender prelude defines the tree-wind helpers before the agent's script", "[ai][art][tree-wind]") {
    const std::string prelude = ai::artPrelude("/p/art");
    const auto rig = prelude.find("def avgen_add_wind_rig(");
    const auto exportAt = prelude.find("def avgen_export_wind_tree(");
    const auto script = prelude.find("# ---- the art agent's script ----");
    REQUIRE(rig != std::string::npos);
    REQUIRE(exportAt != std::string::npos);
    CHECK(rig < script);
    CHECK(exportAt < script);
    CHECK(prelude.ends_with("# ---- the art agent's script ----\n"));
    // It writes only through AVGEN_OUT, and names nothing outside the project.
    const std::string& helpers = ai::treeWindBlenderHelpers();
    CHECK(helpers.find("AVGEN_OUT") != std::string::npos);
    CHECK(helpers.find("/Users/") == std::string::npos);
    CHECK(helpers.find("subprocess") == std::string::npos);
}

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_treewind_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

// A small tree the way an art agent builds one: a trunk, three branches as separate pieces of the same wood object,
// and leaf cards. Then the helpers.
constexpr const char* kBuildTree = R"PY(
import bpy, math, random
for o in list(bpy.data.objects):
    bpy.data.objects.remove(o, do_unlink=True)
bpy.ops.mesh.primitive_cylinder_add(vertices=8, radius=0.22, depth=6.0, location=(0, 0, 3.0))
trunk = bpy.context.active_object
limbs = [(2.2, 0.0), (3.4, 2.1), (4.5, 4.2)]
for i, (z, ang) in enumerate(limbs):
    L = 2.2 - 0.3 * i
    bpy.ops.mesh.primitive_cylinder_add(vertices=6, radius=0.08, depth=L,
        location=(math.cos(ang) * (0.2 + L / 2), math.sin(ang) * (0.2 + L / 2), z), rotation=(0, math.pi / 2, ang))
bpy.ops.object.select_all(action="SELECT")
bpy.context.view_layer.objects.active = trunk
bpy.ops.object.join()
wood = bpy.context.active_object
wood.name = "Tree_Wood"
wood.data.materials.append(bpy.data.materials.new("tree_bark"))
random.seed(3)
cards = []
for i, (z, ang) in enumerate(limbs):
    L = 2.2 - 0.3 * i
    for c in range(12):
        r = 0.4 + L * random.random()
        bpy.ops.mesh.primitive_plane_add(size=0.35, location=(math.cos(ang) * r, math.sin(ang) * r, z + 0.2),
                                         rotation=(random.random(), random.random(), random.random()))
        cards.append(bpy.context.active_object)
bpy.ops.object.select_all(action="DESELECT")
for c in cards:
    c.select_set(True)
bpy.context.view_layer.objects.active = cards[0]
bpy.ops.object.join()
leaves = bpy.context.active_object
leaves.name = "Tree_Leaves"
leaves.data.materials.append(bpy.data.materials.new("tree_leaves"))
info = avgen_add_wind_rig()
info["glb"] = avgen_export_wind_tree("wind_tree")
result = info
)PY";

} // namespace

TEST_CASE("Real Blender: a tree rigged with the helper, exported and loaded with limbs, moves its limbs",
          "[.blender][ai][art][tree-wind]") {
    const char* blenderEnv = std::getenv("AVGEN_TEST_BLENDER");
    const char* mcpEnv = std::getenv("AVGEN_TEST_BLENDER_MCP");
    if (blenderEnv == nullptr || mcpEnv == nullptr) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const char* h = std::getenv("HOME");
    const fs::path home = h != nullptr ? fs::weakly_canonical(fs::path(h)) : fs::path{};
    const fs::path root = freshDir("real");
    const fs::path project = root / "proj";
    fs::create_directories(project);
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.blender = ai::locateBlender(blenderEnv, "");
    c.blenderMcp = ai::locateBlenderMcp(mcpEnv, "", home);
    c.home = home;
    c.tempParent = root;
    lane.configure(c);
    lane.setProject(project);
    INFO(lane.status().reason);
    REQUIRE(lane.status().available);

    const api::CallResult made = lane.call("blender.run", json{{"code", kBuildTree}, {"asset", "wind_tree"}}, [] { return false; });
    INFO(made.toWire().dump());
    REQUIRE(made.success);
    const json out = made.result.at("output");
    CHECK(out.at("trunk").get<int>() >= 2);
    CHECK(out.at("limbs").get<int>() == 3);
    CHECK(out.at("foliagePieces").get<int>() == 36);
    const fs::path glb = project / "art" / "out" / "wind_tree.glb";
    REQUIRE(fs::exists(glb));
    lane.stop();

    // The engine side: the GLB as a hero tree in a breeze. Its bones are the helper's, and the wind moves them.
    const fs::path scenePath = project / "scene.json";
    std::ofstream(scenePath) << R"({ "format": "avgen-scene", "version": 1, "name": "wind-tree",
        "wind": { "enabled": true, "speed": 1.2, "gustAmount": 0.8, "turbulence": 0.3 },
        "nodes": [ { "name": "hero", "kind": "gltf", "asset": "art/out/wind_tree.glb", "limbs": {} } ] })";
    assets::AssetRegistry registry{project};
    auto loaded = scene::Composition::loadFile("scene.json", registry);
    REQUIRE(loaded.has_value());
    auto comp = std::move(*loaded);
    params::ParameterSet params;
    params::Modulator modulator;
    comp->attach(params, modulator);
    const auto frame = [&](double t) {
        params.resetFinals();
        FrameTime ft{};
        ft.renderTime = t;
        ft.deltaTime = 1.0 / 30.0;
        comp->update(ft);
    };
    frame(0.0);
    REQUIRE(comp->limbTreeCount() == 1);
    REQUIRE(comp->scene().rigs.size() == 1);
    const scene::SkinnedRig& rig = comp->scene().rigs[0];
    // The helper's bones, plus the armature itself, which the exporter writes as the skeleton's root node.
    CHECK(rig.skeleton.joints.size() == static_cast<std::size_t>(out.at("bones").get<int>()) + 1);
    std::size_t limbJoints = 0;
    for (const scene::Joint& j : rig.skeleton.joints) {
        limbJoints += j.name.rfind("limb_", 0) == 0 ? 1 : 0;
    }
    CHECK(limbJoints == 6);
    const std::vector<glm::mat4> a = comp->scene().rigs[0].palette;
    frame(2.7);
    const std::vector<glm::mat4> b = comp->scene().rigs[0].palette;
    REQUIRE(a.size() == b.size());
    float moved = 0.0f;
    for (std::size_t j = 0; j < a.size(); ++j) {
        for (int col = 0; col < 4; ++col) {
            moved = std::max(moved, glm::length(a[j][col] - b[j][col]));
        }
    }
    INFO("largest palette change between 0 s and 2.7 s: " << moved);
    CHECK(moved > 1e-3f);
    std::error_code ec;
    fs::remove_all(root, ec);
}
