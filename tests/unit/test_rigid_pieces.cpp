// Houdini animated geometry, milestone 1: rigid pieces (a fracture, debris, tumbling blocks) reach the engine as a
// skinned model, one joint per piece, each piece skinned wholly to its joint, and the movement as one clip. Houdini
// writes the pieces and their movement (avgen_export_pieces); Blender makes the GLB (avgen_import_pieces). The engine
// plays it as any rigged model, so these tests hold that contract on a model built here the way Blender writes one:
//
//   - a sequence cue plays the clip once and holds the last frame: the rubble stays down;
//   - the pose is a pure function of the clock: played at 60 fps or sought straight there, the joint matrices agree;
//   - a piece moves rigidly with its joint and the other piece does not move with it;
//   - both helpers are in the art lane's preludes, before the agent's script.

#include "ai/art_lane.hpp"
#include "ai/art_pieces.hpp"
#include "ai/houdini_lane.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/project_round_trip.hpp"
#include "support/rigid_pieces_fixture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// Where a rest vertex at `p`, skinned to palette joint `j`, is drawn.
glm::vec3 skinned(const scene::SkinnedRig& rig, std::size_t j, glm::vec3 p) {
    return glm::vec3(rig.palette.at(j) * glm::vec4(p, 1.0f));
}

} // namespace

TEST_CASE("Rigid pieces as a skinned model: a cue plays the clip once, the pose is the clock's, each piece rigid",
          "[scene][rigid-pieces][adr3149]") {
    const fs::path dir = testsupport::processTempDir() / "rigid_pieces";
    fs::remove_all(dir);
    testsupport::writePiecesGlb(dir / "art/out/rubble.glb");
    const fs::path scenePath = dir / "rubble.scene.json";
    std::ofstream(scenePath) << R"({"format": "avgen-scene", "version": 1, "name": "rubble",
        "nodes": [{"name": "rubble", "kind": "gltf", "asset": "art/out/rubble.glb",
                   "animation": {"state": "Play", "speed": 0}}]})";
    auto setUp = [&](app::Engine& engine) {
        REQUIRE(engine.loadComposition(scenePath).has_value());
        seq::Sequence piece = engine.sequence();
        seq::Actor actor;
        actor.id = "rubble";
        actor.node = "rubble";
        actor.clips.push_back(seq::ClipCue{.timeSeconds = 1.0, .clip = "Play", .playback = seq::ClipPlayback::Once});
        piece.actors.push_back(actor);
        REQUIRE(engine.setSequence(piece).has_value());
    };
    const auto rigOf = [](app::Engine& engine) -> const scene::SkinnedRig& {
        const scene::CompositionNode* node = engine.composition()->findNode("rubble");
        REQUIRE(node != nullptr);
        REQUIRE_FALSE(node->rigs.empty());
        return engine.composition()->scene().rigs.at(node->rigs.front());
    };

    // Before the cue the pieces stand at rest: the node opens on the clip's first frame, held (speed 0).
    {
        app::Engine early(app::EngineMode::Offline);
        setUp(early);
        testsupport::stepFrames(early, 31); // to 0.5 s
        const glm::vec3 standing = skinned(rigOf(early), 1, {1.0f, 0.0f, 0.0f});
        CHECK(standing.y == Approx(0.0f).margin(1e-4));
        CHECK(standing.x == Approx(1.0f).margin(1e-4));
    }
    // Played at 60 fps to 1.5 s: half way through the clip (an eighth turn; the keys are linear between samples).
    app::Engine played(app::EngineMode::Offline);
    setUp(played);
    testsupport::stepFrames(played, 91);
    const scene::SkinnedRig& rig = rigOf(played);
    REQUIRE(rig.palette.size() == 2);
    const glm::vec3 still = skinned(rig, 0, {-1.5f, 0.5f, 0.0f});
    CHECK(still.x == Approx(-1.5f).margin(1e-4));
    CHECK(still.y == Approx(0.5f).margin(1e-4));
    // piece_1's pivot falls; a corner keeps its distance from the pivot (rigid) and has turned.
    const glm::vec3 pivot = skinned(rig, 1, {1.0f, 0.0f, 0.0f});
    const glm::vec3 corner = skinned(rig, 1, {1.5f, 0.5f, 0.0f});
    CHECK(pivot.y == Approx(-5.0f / 9.0f).margin(1e-3)); // half way between the keys at 1/3 (-2/9) and 2/3 (-8/9)
    CHECK(glm::length(corner - pivot) == Approx(std::sqrt(0.5f)).margin(1e-4));
    CHECK(corner.x < 1.5f - 0.01f);
    const std::vector<glm::mat4> atPlay = rig.palette;

    // A fresh engine sought straight to 1.5 s holds the same matrices.
    app::Engine sought(app::EngineMode::Offline);
    setUp(sought);
    testsupport::stepFrames(sought, 1, 1.5);
    const std::vector<glm::mat4> atSeek = rigOf(sought).palette;
    REQUIRE(atSeek.size() == atPlay.size());
    for (std::size_t j = 0; j < atPlay.size(); ++j) {
        for (int c = 0; c < 4; ++c) {
            INFO("joint " << j << " column " << c);
            CHECK(glm::length(atSeek[j][c] - atPlay[j][c]) < 1e-5f);
        }
    }

    // Sought back to before the cue, the played engine shows the pieces standing again.
    {
        app::Engine back(app::EngineMode::Offline);
        setUp(back);
        testsupport::stepFrames(back, 151); // to 2.5 s, past the fall
        back.seekSeconds(0.5);
        testsupport::stepFrames(back, 1, 0.5);
        const glm::vec3 again = skinned(rigOf(back), 1, {1.0f, 0.0f, 0.0f});
        CHECK(again.y == Approx(0.0f).margin(1e-4));
    }
    // Long after the clip ends (once: it holds the last frame), the piece is down 2 m and a quarter turn round.
    testsupport::stepFrames(played, 1, 5.0);
    const glm::vec3 down = skinned(rigOf(played), 1, {1.0f, 0.0f, 0.0f});
    CHECK(down.y == Approx(-2.0f).margin(0.02));
    const glm::vec3 turned = skinned(rigOf(played), 1, {1.5f, 0.0f, 0.0f}) - down;
    CHECK(turned.y == Approx(0.5f).margin(0.02)); // +x turned a quarter about Z is +y
}

TEST_CASE("The art lanes carry the pieces helpers before the agent's script", "[ai][art][rigid-pieces][adr3149]") {
    const std::string blender = ai::artPrelude("/p/art");
    const auto import = blender.find("def avgen_import_pieces(");
    const auto script = blender.find("# ---- the art agent's script ----");
    REQUIRE(import != std::string::npos);
    CHECK(import < script);
    // Houdini's runner defines avgen_export_pieces with the other exporters, in the globals the agent's script sees.
    const std::string& houdini = ai::houdiniRunnerSource();
    CHECK(houdini.find("def avgen_export_pieces(") != std::string::npos);
    CHECK(houdini.find("\"avgen_export_pieces\": avgen_export_pieces") != std::string::npos);
    const std::string& helpers = ai::piecesBlenderHelpers();
    CHECK(helpers.find("avgen_export_rigged(") != std::string::npos);
    CHECK(helpers.find("/Users/") == std::string::npos);
    CHECK(helpers.find("subprocess") == std::string::npos);
}
