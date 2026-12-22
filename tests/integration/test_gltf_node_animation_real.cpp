// Plain glTF node animation (ADR-3159) with the real Blender. Hidden: run it under tools/gpu-lock.sh with
// AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP set. Blender keys a cube's rotation (no armature, no skin), exports a GLB
// with animations on, and the engine plays it: the cube is turned a quarter after the cue, half way a half-second into
// it, and a seek lands on what play reached.

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/project_round_trip.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_nodeanim_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

bool blenderSet() {
    const char* b = std::getenv("AVGEN_TEST_BLENDER");
    const char* m = std::getenv("AVGEN_TEST_BLENDER_MCP");
    return b != nullptr && *b != '\0' && m != nullptr && *m != '\0';
}

glm::mat4 paletteAt(const fs::path& project, const std::string& clip, double cue, double t, bool play) {
    const fs::path scenePath = project / "door.scene.json";
    std::ofstream(scenePath) << json{{"format", "avgen-scene"},
                                     {"version", 1},
                                     {"name", "door"},
                                     {"nodes", json::array({{{"name", "door"},
                                                              {"kind", "gltf"},
                                                              {"asset", "art/out/door.glb"},
                                                              {"animation", {{"state", clip}, {"speed", 0}}}}})}}
                                    .dump();
    app::Engine engine(app::EngineMode::Offline);
    const auto loaded = engine.loadComposition(scenePath);
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded.has_value());
    seq::Sequence piece = engine.sequence();
    seq::Actor actor;
    actor.id = "door";
    actor.node = "door";
    actor.clips.push_back(seq::ClipCue{.timeSeconds = cue, .clip = clip, .playback = seq::ClipPlayback::Once});
    piece.actors.push_back(actor);
    REQUIRE(engine.setSequence(piece).has_value());
    if (play) {
        testsupport::stepFrames(engine, static_cast<int>(std::lround(t * 60.0)) + 1);
    } else {
        testsupport::stepFrames(engine, 1, t);
    }
    const scene::CompositionNode* node = engine.composition()->findNode("door");
    REQUIRE(node != nullptr);
    REQUIRE_FALSE(node->rigs.empty());
    const scene::SkinnedRig& rig = engine.composition()->scene().rigs.at(node->rigs.front());
    REQUIRE(rig.nodeAnimation);
    REQUIRE_FALSE(rig.palette.empty());
    return rig.palette.front();
}

} // namespace

TEST_CASE("Real Blender: a cube with keyed rotation exports as node animation that the engine plays",
          "[.blender][ai][art][node-animation][adr3159]") {
    if (!blenderSet()) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const fs::path root = freshDir("blender");
    const fs::path project = root / "proj";
    fs::create_directories(project / "art" / "out");
    const char* h = std::getenv("HOME");
    const fs::path home = h != nullptr ? fs::weakly_canonical(fs::path(h)) : fs::path{};
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.blender = ai::locateBlender(std::getenv("AVGEN_TEST_BLENDER"), "");
    c.blenderMcp = ai::locateBlenderMcp(std::getenv("AVGEN_TEST_BLENDER_MCP"), "", home);
    c.home = home;
    c.tempParent = root;
    lane.configure(c);
    lane.setProject(project);
    INFO(lane.status().reason);
    REQUIRE(lane.status().available);
    // A cube turned a quarter about Blender's Z over frames 1..25 at 24 fps: one second. No armature.
    const std::string script =
        "import bpy, math\n"
        "for o in list(bpy.data.objects):\n    bpy.data.objects.remove(o, do_unlink=True)\n"
        "bpy.ops.mesh.primitive_cube_add(size=1.0, location=(0, 0, 0))\n"
        "cube = bpy.context.active_object\ncube.name = 'door'\n"
        "scn = bpy.context.scene\nscn.render.fps = 24\nscn.frame_start = 1\nscn.frame_end = 25\n"
        "cube.rotation_euler = (0, 0, 0)\ncube.keyframe_insert('rotation_euler', frame=1)\n"
        "cube.rotation_euler = (0, 0, math.radians(90))\ncube.keyframe_insert('rotation_euler', frame=25)\n"
        "for o in bpy.context.view_layer.objects:\n    o.select_set(o == cube)\n"
        "bpy.ops.export_scene.gltf(filepath=AVGEN_OUT + '/door.glb', export_format='GLB', use_selection=True,\n"
        "                          export_animations=True, export_yup=True, export_apply=False)\n"
        "result = avgen_glb_summary('art/out/door.glb')\n";
    const api::CallResult b = lane.call("blender.run", json{{"code", script}, {"asset", "door"}}, [] { return false; });
    lane.stop();
    INFO(b.toWire().dump().substr(0, 4000));
    REQUIRE(b.success);
    const json out = b.result.at("output");
    CHECK(out.at("skins") == 0);
    REQUIRE(out.at("clips").size() >= 1);
    const std::string clip = out.at("clips").at(0).get<std::string>();
    REQUIRE(fs::exists(project / "art" / "out" / "door.glb"));

    // Cued once at 0.5 s: standing before, a quarter turn the second after, held. A corner on Blender's +X turns to +Y,
    // which glTF's Y-up axes write as -Z.
    const glm::vec3 corner(0.5f, 0.0f, 0.0f);
    const auto place = [&](double t, bool play) {
        return glm::vec3(paletteAt(project, clip, 0.5, t, play) * glm::vec4(corner, 1.0f));
    };
    const glm::vec3 before = place(0.25, true);
    CHECK(before.x == Approx(0.5f).margin(1e-3));
    CHECK(before.z == Approx(0.0f).margin(1e-3));
    const glm::vec3 half = place(1.0, true);
    CHECK(half.x == Approx(0.5f * std::cos(0.785398f)).margin(0.02));
    CHECK(half.z == Approx(-0.5f * std::sin(0.785398f)).margin(0.02));
    const glm::vec3 end = place(3.0, true);
    CHECK(end.x == Approx(0.0f).margin(0.01));
    CHECK(end.z == Approx(-0.5f).margin(0.01));
    for (const double t : {1.0, 3.0}) {
        const glm::vec3 played = place(t, true);
        const glm::vec3 sought = place(t, false);
        CHECK(glm::length(played - sought) < 1e-4f);
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}
