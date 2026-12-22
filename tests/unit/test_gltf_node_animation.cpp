// ADR-3159: plain glTF node animation (translation, rotation, scale on nodes, no skin) plays like a skinned clip.
//
// The importer makes one rig of the nodes an animation moves that carry a mesh, with the nodes above them; each mesh
// is bound wholly to its own joint. These tests hold what that promises:
//
//   - import: the clips, the joints, which meshes are bound and which stay plain;
//   - evaluation: LINEAR, STEP and CUBICSPLINE channels at several times, a child riding its parent, scale;
//   - the engine: the `animation` key and a sequence cue (once, loop, hold) play it, a seek lands on what play gave,
//     and a seek back to before the cue stands the part again;
//   - a limbs node does not take a node-animated model over.

#include "app/engine.hpp"
#include "assets/asset_inspect.hpp"
#include "assets/gltf_loader.hpp"
#include "core/log.hpp"
#include "scene/camera_route_scene.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/node_animation_fixture.hpp"
#include "support/project_round_trip.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace avgen;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

constexpr int kArm = 0;
constexpr int kTip = 1;
constexpr int kBlink = 2;
constexpr int kGlide = 3;

glm::vec3 origin(const scene::SkinnedRig& rig, int joint) {
    return glm::vec3(rig.palette.at(static_cast<std::size_t>(joint)) * glm::vec4(0, 0, 0, 1));
}

fs::path nodeAnimationGlb() {
    static const fs::path file = testsupport::writeNodeAnimationGlb(testsupport::processTempDir() / "node_anim/gate.glb");
    return file;
}

// The scene: the GLB as a gltf node "gate" in `state` at `speed`.
fs::path sceneFor(const std::string& state, float speed) {
    const fs::path dir = testsupport::processTempDir() / "node_anim";
    const fs::path path = dir / ("gate_" + state + "_" + std::to_string(speed) + ".scene.json");
    nodeAnimationGlb();
    std::ofstream(path) << nlohmann::json{
        {"format", "avgen-scene"},
        {"version", 1},
        {"name", "gate"},
        {"nodes", nlohmann::json::array({{{"name", "gate"},
                                          {"kind", "gltf"},
                                          {"asset", "gate.glb"},
                                          {"animation", {{"state", state}, {"speed", speed}}}}})}}
                           .dump();
    return path;
}

struct Cue {
    double at;
    std::string clip;
    seq::ClipPlayback playback;
};

// The node rig's palette at `t`: `play` steps 60 fps frames from 0, otherwise one frame at `t`.
std::vector<glm::mat4> paletteAt(const fs::path& scenePath, const std::vector<Cue>& cues, double t, bool play) {
    app::Engine engine(app::EngineMode::Offline);
    const auto loaded = engine.loadComposition(scenePath);
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded.has_value());
    if (!cues.empty()) {
        seq::Sequence piece = engine.sequence();
        seq::Actor actor;
        actor.id = "gate";
        actor.node = "gate";
        for (const Cue& c : cues) {
            actor.clips.push_back(seq::ClipCue{.timeSeconds = c.at, .clip = c.clip, .playback = c.playback});
        }
        piece.actors.push_back(actor);
        REQUIRE(engine.setSequence(piece).has_value());
    }
    if (play) {
        testsupport::stepFrames(engine, static_cast<int>(std::lround(t * 60.0)) + 1);
    } else {
        testsupport::stepFrames(engine, 1, t);
    }
    const scene::CompositionNode* node = engine.composition()->findNode("gate");
    REQUIRE(node != nullptr);
    REQUIRE_FALSE(node->rigs.empty());
    return engine.composition()->scene().rigs.at(node->rigs.front()).palette;
}

glm::vec3 at(const std::vector<glm::mat4>& palette, int joint, glm::vec3 p = {0, 0, 0}) {
    return glm::vec3(palette.at(static_cast<std::size_t>(joint)) * glm::vec4(p, 1.0f));
}

} // namespace

TEST_CASE("Node animation imports as one rig: the moved mesh nodes are joints, the rest stay plain entities",
          "[assets][gltf][node-animation][adr3159]") {
    scene::Scene into;
    const auto summary = assets::loadGltf(nodeAnimationGlb(), into);
    REQUIRE(summary.has_value());
    CHECK(summary->warnings.empty());
    REQUIRE(into.rigs.size() == 1);
    const scene::SkinnedRig& rig = into.rigs[0];
    CHECK(rig.nodeAnimation);
    CHECK(rig.skeleton.paletteSize() == 4); // arm, tip, blink, glide
    CHECK(rig.skeleton.jointCount() == 4);  // their ancestors are themselves roots or already joints
    REQUIRE(rig.clips.size() == 3);
    CHECK(rig.clips[0].name == "Swing");
    CHECK(rig.clips[1].name == "Blink");
    CHECK(rig.clips[2].name == "Glide");
    CHECK(rig.clips[0].length() == Approx(1.0f));
    CHECK(rig.player.states().size() == 3);

    REQUIRE(into.entities.size() == 5);
    int bound = 0;
    for (const scene::Entity& e : into.entities) {
        if (e.name == "post") {
            CHECK(e.rig == scene::kInvalidRig);
            CHECK_FALSE(into.meshes[e.mesh].skinned());
            CHECK(e.transform.position.x == Approx(5.0f));
        } else {
            CHECK(e.rig == 0);
            CHECK(into.meshes[e.mesh].skinned());
            CHECK(e.transform.position == glm::vec3(0.0f)); // the joint carries the node's whole chain
            ++bound;
        }
    }
    CHECK(bound == 4);
    // At rest the joints are where the file puts the nodes.
    CHECK(origin(rig, kArm) == glm::vec3(0, 0, 0));
    CHECK(origin(rig, kTip).x == Approx(2.0f));
    CHECK(origin(rig, kBlink).z == Approx(-3.0f));
    CHECK(origin(rig, kGlide).z == Approx(3.0f));
}

TEST_CASE("Node animation evaluates LINEAR, STEP and CUBICSPLINE channels, a child riding its parent, and scale",
          "[assets][gltf][node-animation][adr3159]") {
    scene::Scene into;
    REQUIRE(assets::loadGltf(nodeAnimationGlb(), into).has_value());
    const scene::SkinnedRig fresh = into.rigs.at(0);
    const float r2 = std::sqrt(2.0f);

    // Swing, entered at 0: the arm turns 90 degrees about Z over 1 s and the tip, 2 m out on it, goes round with it.
    for (const auto& [t, degrees] : {std::pair{0.0, 0.0f}, {0.25, 22.5f}, {0.5, 45.0f}, {1.0, 90.0f}, {7.0, 90.0f}}) {
        scene::SkinnedRig rig = fresh;
        rig.player.play("Swing", 0.0, 0.0f);
        rig.player.setLooping(false);
        rig.evaluate(t);
        const float a = glm::radians(degrees);
        INFO("t " << t);
        CHECK(origin(rig, kTip).x == Approx(2.0f * std::cos(a)).margin(1e-4));
        CHECK(origin(rig, kTip).y == Approx(2.0f * std::sin(a)).margin(1e-4));
        CHECK(origin(rig, kArm) == glm::vec3(0.0f));
        // The arm's own box turns: its +X face centre goes round the origin.
        CHECK(at(rig.palette, kArm, {0.5f, 0, 0}).y == Approx(0.5f * std::sin(a)).margin(1e-4));
        // A joint the clip does not touch stays where the file put it.
        CHECK(origin(rig, kBlink).z == Approx(-3.0f));
    }
    {
        scene::SkinnedRig rig = fresh;
        rig.player.play("Swing", 0.0, 0.0f);
        rig.evaluate(0.5);
        CHECK(origin(rig, kTip).x == Approx(r2).margin(1e-4));
        CHECK(origin(rig, kTip).y == Approx(r2).margin(1e-4));
    }

    // Blink, STEP: the value holds until the next key.
    for (const auto& [t, y] : {std::pair{0.0, 0.0f}, {0.25, 0.0f}, {0.49, 0.0f}, {0.5, 1.0f}, {0.75, 1.0f}, {0.99, 1.0f}}) {
        scene::SkinnedRig rig = fresh;
        rig.player.play("Blink", 0.0, 0.0f);
        rig.evaluate(t);
        INFO("t " << t);
        CHECK(origin(rig, kBlink).y == Approx(y).margin(1e-5));
        CHECK(origin(rig, kBlink).z == Approx(-3.0f));
    }

    // Glide: CUBICSPLINE with zero tangents is the smoothstep between the keys (0.5 half way, 0.15625 a quarter of the
    // way: 3x^2 - 2x^3 at 0.25 is 0.15625); the scale is LINEAR, 1 to 2.
    for (const auto& [t, ease] : {std::pair{0.0, 0.0f}, {0.25, 0.15625f}, {0.5, 0.5f}, {1.0, 1.0f}}) {
        scene::SkinnedRig rig = fresh;
        rig.player.play("Glide", 0.0, 0.0f);
        rig.player.setLooping(false);
        rig.evaluate(t);
        INFO("t " << t);
        CHECK(origin(rig, kGlide).y == Approx(2.0f * ease).margin(1e-4));
        const float scale = 1.0f + static_cast<float>(t);
        CHECK(at(rig.palette, kGlide, {0.5f, 0, 0}).x == Approx(0.5f * scale).margin(1e-4));
    }
}

TEST_CASE("Node animation through the engine: the animation key, a cue once, a loop, a hold, and a seek that lands on play",
          "[scene][gltf][node-animation][adr3159]") {
    const float r2 = std::sqrt(2.0f);
    using seq::ClipPlayback;

    // Held on the first frame by `speed: 0`, a cue plays Swing once: before it the arm stands, the clip then runs to
    // 90 degrees and holds.
    const fs::path held = sceneFor("Swing", 0.0f);
    const std::vector<Cue> once{{1.0, "Swing", ClipPlayback::Once}};
    CHECK(at(paletteAt(held, once, 0.5, true), kTip).x == Approx(2.0f).margin(1e-4));
    const auto mid = paletteAt(held, once, 1.5, true);
    CHECK(at(mid, kTip).x == Approx(r2).margin(1e-3));
    CHECK(at(mid, kTip).y == Approx(r2).margin(1e-3));
    const auto end = paletteAt(held, once, 5.0, true);
    CHECK(at(end, kTip).x == Approx(0.0f).margin(1e-3));
    CHECK(at(end, kTip).y == Approx(2.0f).margin(1e-3));

    // A fresh engine sought straight to a time holds the matrices play reached; so does a seek back before the cue.
    for (const double t : {0.5, 1.0, 1.25, 1.5, 1.9, 2.0, 5.0}) {
        const auto played = paletteAt(held, once, t, true);
        const auto sought = paletteAt(held, once, t, false);
        REQUIRE(played.size() == sought.size());
        for (std::size_t j = 0; j < played.size(); ++j) {
            for (int c = 0; c < 4; ++c) {
                INFO("t " << t << " joint " << j << " column " << c);
                CHECK(glm::length(played[j][c] - sought[j][c]) < 1e-5f);
            }
        }
    }
    {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadComposition(held).has_value());
        seq::Sequence piece = engine.sequence();
        seq::Actor actor;
        actor.id = "gate";
        actor.node = "gate";
        actor.clips.push_back(seq::ClipCue{.timeSeconds = 1.0, .clip = "Swing", .playback = ClipPlayback::Once});
        piece.actors.push_back(actor);
        REQUIRE(engine.setSequence(piece).has_value());
        testsupport::stepFrames(engine, 301); // to 5 s: the clip is over
        engine.seekSeconds(0.5);
        testsupport::stepFrames(engine, 1, 0.5);
        const auto& rig = engine.composition()->scene().rigs.at(engine.composition()->findNode("gate")->rigs.front());
        CHECK(origin(rig, kTip).x == Approx(2.0f).margin(1e-4));
        CHECK(origin(rig, kTip).y == Approx(0.0f).margin(1e-4));
    }

    // The node's own key loops the clip, as it does a skinned one: 1.25 s in is 0.25 s into the second pass.
    const fs::path looping = sceneFor("Swing", 1.0f);
    const auto wrapped = paletteAt(looping, {}, 1.25, true);
    CHECK(at(wrapped, kTip).x == Approx(2.0f * std::cos(glm::radians(22.5f))).margin(1e-3));
    CHECK(at(wrapped, kTip).y == Approx(2.0f * std::sin(glm::radians(22.5f))).margin(1e-3));
    // A cue that says loop does the same from its own time.
    const std::vector<Cue> loopCue{{1.0, "Swing", ClipPlayback::Loop}};
    const auto cueWrapped = paletteAt(held, loopCue, 2.5, true);
    CHECK(at(cueWrapped, kTip).y == Approx(2.0f * std::sin(glm::radians(45.0f))).margin(1e-3));
    for (const double t : {1.0, 1.7, 2.5, 3.9}) {
        const auto played = paletteAt(held, loopCue, t, true);
        const auto sought = paletteAt(held, loopCue, t, false);
        for (std::size_t j = 0; j < played.size(); ++j) {
            for (int c = 0; c < 4; ++c) {
                CHECK(glm::length(played[j][c] - sought[j][c]) < 1e-5f);
            }
        }
    }
    // Auto reads the clip: a turn that ends where it did not begin is a one-shot, so it holds the last frame.
    const std::vector<Cue> autoCue{{1.0, "Swing", ClipPlayback::Auto}};
    CHECK(at(paletteAt(held, autoCue, 4.0, true), kTip).y == Approx(2.0f).margin(1e-3));

    // STEP and CUBICSPLINE through the same path, on their own nodes.
    const fs::path blink = sceneFor("Blink", 1.0f);
    CHECK(at(paletteAt(blink, {}, 0.25, true), kBlink).y == Approx(0.0f).margin(1e-5));
    CHECK(at(paletteAt(blink, {}, 0.75, true), kBlink).y == Approx(1.0f).margin(1e-5));
    CHECK(at(paletteAt(blink, {}, 1.25, true), kBlink).y == Approx(0.0f).margin(1e-5));
    const fs::path glide = sceneFor("Glide", 1.0f);
    CHECK(at(paletteAt(glide, {}, 0.5, true), kGlide).y == Approx(1.0f).margin(1e-3));
    CHECK(at(paletteAt(glide, {}, 0.5, false), kGlide).y == Approx(1.0f).margin(1e-3));
}

TEST_CASE("A part moved by node animation is not bounded by where it started; the bound follows the pose",
          "[scene][gltf][node-animation][adr3159]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadComposition(sceneFor("Swing", 0.0f)).has_value());
    seq::Sequence piece = engine.sequence();
    seq::Actor actor;
    actor.id = "gate";
    actor.node = "gate";
    actor.clips.push_back(seq::ClipCue{.timeSeconds = 1.0, .clip = "Swing", .playback = seq::ClipPlayback::Once});
    piece.actors.push_back(actor);
    REQUIRE(engine.setSequence(piece).has_value());
    const auto tipBox = [&](double t) {
        testsupport::stepFrames(engine, 1, t);
        const scene::Scene& s = engine.composition()->scene();
        for (const scene::Entity& e : s.entities) {
            if (e.name.find("tip") != std::string::npos) {
                const auto box = s.posedMeshBounds(e.mesh, e.rig);
                REQUIRE(box.has_value());
                return *box;
            }
        }
        FAIL("no tip entity");
        return scene::Scene::PosedBox{};
    };
    const auto before = tipBox(0.5);
    CHECK(before.min.x == Approx(1.5f).margin(1e-3));
    CHECK(before.max.x == Approx(2.5f).margin(1e-3));
    const auto after = tipBox(3.0);
    CHECK(after.min.y == Approx(1.5f).margin(1e-3)); // turned a quarter: the tip box is now 2 m up
    CHECK(after.max.y == Approx(2.5f).margin(1e-3));
    CHECK(after.max.x < 0.6f);
}

TEST_CASE("A limbs node does not take a node-animated model over: it keeps playing its clips",
          "[scene][gltf][node-animation][adr3159]") {
    const fs::path dir = testsupport::processTempDir() / "node_anim";
    nodeAnimationGlb();
    const fs::path path = dir / "gate_limbs.scene.json";
    std::ofstream(path) << R"({"format": "avgen-scene", "version": 1, "name": "gate",
        "nodes": [{"name": "gate", "kind": "gltf", "asset": "gate.glb",
                   "animation": {"state": "Swing", "speed": 1}, "limbs": {"strength": 1, "maxBend": 10}}]})";
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadComposition(path).has_value());
    testsupport::stepFrames(engine, 1, 0.5);
    REQUIRE_FALSE(engine.composition()->findNode("gate")->rigs.empty());
    const scene::SkinnedRig& rig =
        engine.composition()->scene().rigs.at(engine.composition()->findNode("gate")->rigs.front());
    CHECK(rig.enabled);
    CHECK(origin(rig, kTip).y == Approx(2.0f * std::sin(glm::radians(45.0f))).margin(1e-3));
}

TEST_CASE("The route check tests a node-animated part as the box its clips sweep it through, and says so",
          "[scene][gltf][node-animation][camera][adr3159]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadComposition(sceneFor("Swing", 0.0f)).has_value());
    testsupport::stepFrames(engine, 1); // the clip's first frame: the tip at rest
    const scene::route::ObstacleSet set = scene::collectRouteObstacles(*engine.composition(), {});
    const scene::route::Obstacle* tip = nullptr;
    const scene::route::Obstacle* post = nullptr;
    for (const scene::route::Obstacle& o : set.items) {
        if (o.part != scene::route::kNoPart && set.parts[o.part] == "tip") {
            tip = &o;
        }
        if (o.part != scene::route::kNoPart && set.parts[o.part] == "post") {
            post = &o;
        }
    }
    REQUIRE(tip != nullptr);
    REQUIRE(post != nullptr);
    // Where the tip is at rest, half way and at the end of the turn: all inside the one box, though it stands at the first now.
    for (const glm::vec3 p : {glm::vec3(2, 0, 0), glm::vec3(std::sqrt(2.0f), std::sqrt(2.0f), 0), glm::vec3(0, 2, 0)}) {
        CHECK(scene::route::distanceToBox(*tip, p) < 0.0f);
    }
    // A part no animation moves is still tested by its triangles, not as a box.
    CHECK(post->mesh >= 0);
    CHECK(tip->mesh < 0);
    bool noted = false;
    for (const std::string& s : set.skipped) {
        noted = noted || s.find("node animation") != std::string::npos;
    }
    CHECK(noted);
}

TEST_CASE("asset.inspect counts the channels that move a node carrying a mesh as imported, and the rest as other",
          "[assets][gltf][node-animation][adr3159]") {
    const nlohmann::json doc = nlohmann::json::parse(R"({
      "asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,2]}],
      "nodes":[{"name":"arm","children":[1]},{"name":"tip","mesh":0},{"name":"lamp"}],
      "meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],
      "accessors":[{"count":2,"type":"SCALAR","componentType":5126,"min":[0],"max":[1.0]},
                   {"count":2,"type":"VEC3","componentType":5126}],
      "animations":[{"name":"Move","samplers":[{"input":0,"output":1}],
                     "channels":[{"sampler":0,"target":{"node":0,"path":"translation"}},
                                 {"sampler":0,"target":{"node":2,"path":"translation"}},
                                 {"sampler":0,"target":{"node":1,"path":"weights"}}]}]})");
    const nlohmann::json out = assets::describeGltfStructure(doc, testsupport::processTempDir(), 50);
    const nlohmann::json& move = out.at("animations")[0];
    CHECK(move.at("targets").at("nodes") == 1);  // arm: the mesh below it moves with it
    CHECK(move.at("targets").at("other") == 2);  // lamp carries no mesh; weights are not a transform
    CHECK(move.at("imported") == true);
}
