// Morph targets (glTF blend shapes): a bending shape -- a flag, cloth, a growth -- authored in Houdini or Blender
// reaches the engine as targets on a mesh and a `weights` clip. These hold the CPU half of the contract on GLBs built
// in memory the way Blender's exporter writes shape keys:
//
//   - the import: POSITION and NORMAL offsets, NORMAL offsets derived when the file has none, the target names, the
//     default weights (the mesh's), a rig that plays the weights (the skin's own, or a one-joint rig
//     for an unskinned mesh, which keeps its world transform);
//   - the weights over time, in glTF's three interpolations, and cross-fades between clips;
//   - seek = play: a frame sought to holds the weights the same frame played to does, and a seek reports no motion;
//   - refusals: too many targets, a malformed target, a weights channel of the wrong width or on a mesh with none;
//   - the cull box grows with the weights; the path tracer draws the morphed shape;
//   - a scene's `morph` key sets a weight by name, as a parameter a route can move.

#include "ai/art_lane.hpp"
#include "ai/art_morph.hpp"
#include "ai/houdini_lane.hpp"
#include "app/engine.hpp"
#include "assets/gltf_loader.hpp"
#include "pathtrace/snapshot.hpp"
#include "scene/asset_parts.hpp"
#include "scene/animation.hpp"
#include "scene/composition.hpp"
#include "scene/scene.hpp"
#include "support/morph_fixture.hpp"
#include "support/project_round_trip.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace avgen;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

fs::path tempDir(const std::string& name) {
    const fs::path dir = testsupport::processTempDir() / ("morph_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

struct Loaded {
    scene::Scene scene;
    assets::GltfLoadSummary summary;
};

Loaded load(const std::string& name, const testsupport::MorphSheet& sheet = {}) {
    const fs::path file = testsupport::writeMorphGlb(tempDir(name) / "sheet.glb", sheet);
    Loaded out;
    auto summary = assets::loadGltf(file, out.scene);
    INFO((summary ? std::string() : summary.error().message));
    REQUIRE(summary.has_value());
    out.summary = std::move(*summary);
    return out;
}

bool warned(const Loaded& loaded, const std::string& fragment) {
    return std::any_of(loaded.summary.warnings.begin(), loaded.summary.warnings.end(),
                       [&](const std::string& w) { return w.find(fragment) != std::string::npos; });
}

const scene::Entity& sheetEntity(const scene::Scene& s) {
    for (const scene::Entity& e : s.entities) {
        if (e.name == "sheet") {
            return e;
        }
    }
    FAIL("no entity named sheet");
    return s.entities.front();
}

std::vector<float> weightsAt(scene::SkinnedRig rig, double t) {
    rig.evaluate(t);
    return rig.pose.weights;
}

} // namespace

TEST_CASE("Morph targets import: offsets, names, defaults, and a rig that plays the weights",
          "[scene][gltf][morph]") {
    testsupport::MorphSheet sheet;
    sheet.defaults = {0.25f, 0.0f};
    sheet.translation = {3.0f, 1.0f, 0.0f};
    const Loaded loaded = load("import", sheet);
    const scene::Scene& s = loaded.scene;
    INFO("warnings: " << loaded.summary.warnings.size());
    CHECK(loaded.summary.warnings.empty());
    REQUIRE(s.meshes.size() == 1);
    const scene::MeshData& mesh = s.meshes[0];
    REQUIRE(mesh.morph.count == 2);
    CHECK(mesh.morph.valid(mesh.vertices.size()));
    CHECK(mesh.morph.names == std::vector<std::string>{"Wave", "Billow"});
    // An unskinned morphing mesh is bound wholly to its rig's one joint, which is the identity.
    REQUIRE(mesh.skinned());
    CHECK(mesh.skin.front().joints[0] == 0);
    CHECK(mesh.skin.front().weights.x == 1.0f);
    // The offsets are the file's, vertex for vertex.
    const std::size_t corner = static_cast<std::size_t>(sheet.cols); // (width, 0): the free edge
    const glm::vec3 rest = mesh.vertices[corner].position;
    CHECK(rest.x == Approx(2.0f));
    const glm::vec3 offset = mesh.morph.positions[1 * mesh.vertices.size() + corner];
    CHECK(offset.z == Approx(testsupport::morphOffset(sheet, 1, rest.x, rest.y).z));
    CHECK(mesh.morph.reach[1] >= std::abs(offset.z));

    const scene::Entity& e = sheetEntity(s);
    REQUIRE(e.rig < s.rigs.size());
    CHECK(e.morphFirst == 0);
    // The entity keeps the node's world transform: the rig is only the clip player.
    CHECK(e.transform.position.x == Approx(3.0f));
    const scene::SkinnedRig& rig = s.rigs[e.rig];
    CHECK(rig.skeleton.jointCount() == 1);
    CHECK(rig.skeleton.morphRest == std::vector<float>{0.25f, 0.0f});
    CHECK(rig.skeleton.morphNames == std::vector<std::string>{"Wave", "Billow"});
    REQUIRE(rig.skeleton.morphRuns.size() == 1);
    CHECK(rig.skeleton.morphRuns[0] == glm::uvec2(0, 2));
    CHECK(rig.pose.weights == std::vector<float>{0.25f, 0.0f});
    REQUIRE(rig.clips.size() == 1);
    CHECK(rig.clips[0].name == "Play");
    REQUIRE(rig.clips[0].morph.size() == 1);
    CHECK(rig.clips[0].channels.empty());
    CHECK(rig.clips[0].valid());
    CHECK(rig.clips[0].duration == Approx(2.0f));

    SECTION("a file with no NORMAL offsets gets them from each target's own shape") {
        testsupport::MorphSheet bare = sheet;
        bare.normals = false;
        const Loaded l = load("derived", bare);
        const scene::MeshData& m = l.scene.meshes.at(0);
        REQUIRE(m.morph.count == 2);
        // Against the file's exact normals: close, and far from zero on a bent vertex.
        const std::size_t v = m.vertices.size() / 2 + 1;
        const glm::vec3 exact = mesh.morph.normals[v];
        const glm::vec3 derived = m.morph.normals[v];
        INFO("exact " << exact.x << " " << exact.y << " " << exact.z << ", derived " << derived.x << " " << derived.y
                      << " " << derived.z);
        CHECK(glm::length(exact) > 0.05f);
        CHECK(glm::length(derived - exact) < 0.25f * glm::length(exact));
    }
    SECTION("a node's own weights win over its mesh's, and another node with the same mesh keeps the mesh's") {
        testsupport::MorphSheet own = sheet;
        own.nodeDefaults = {0.0f, 0.75f};
        own.twin = true;
        const Loaded l = load("node_weights", own);
        CHECK(l.summary.warnings.empty());
        const scene::Entity& first = sheetEntity(l.scene);
        const auto twin = std::find_if(l.scene.entities.begin(), l.scene.entities.end(),
                                       [](const scene::Entity& en) { return en.name == "twin"; });
        REQUIRE(twin != l.scene.entities.end());
        const auto restOf = [&](const scene::Entity& en) {
            const std::vector<float>& rest = l.scene.rigs.at(en.rig).pose.weights;
            REQUIRE(en.morphFirst + 2 <= rest.size());
            return std::vector<float>{rest[en.morphFirst], rest[en.morphFirst + 1]};
        };
        CHECK(restOf(first) == std::vector<float>{0.0f, 0.75f});
        CHECK(restOf(*twin) == std::vector<float>{0.25f, 0.0f});
    }
    SECTION("a node with weights and a mesh with none loads in the node's shape") {
        testsupport::MorphSheet own;
        own.clip = false;
        own.nodeDefaults = {0.5f, 1.0f};
        const Loaded l = load("node_weights_only", own);
        CHECK(l.scene.rigs.at(sheetEntity(l.scene).rig).pose.weights == std::vector<float>{0.5f, 1.0f});
    }
    SECTION("a model made into instances is cut in the shape its default weights give it") {
        testsupport::MorphSheet own;
        own.clip = false;
        own.nodeDefaults = {0.0f, 1.0f};
        assets::SceneAsset asset;
        asset.path = "sheet.glb";
        asset.scene = load("node_weights_parts", own).scene;
        const std::vector<scene::AssetPart> parts = scene::assetMaterialParts(asset);
        REQUIRE(parts.size() == 1);
        REQUIRE(parts[0].mesh->vertices.size() == asset.scene.meshes[0].vertices.size());
        const std::size_t edge = static_cast<std::size_t>(own.cols);
        const glm::vec3 bent = testsupport::morphOffset(own, 1, own.width, 0.0f);
        CHECK(std::abs(bent.z) > 0.5f);
        CHECK(parts[0].mesh->vertices[edge].position.z == Approx(bent.z));
    }
    SECTION("derived offsets leave alone what a target does not move, and turn normals made by hand with the surface (ADR-3290)") {
        testsupport::MorphSheet fur = sheet;
        fur.normals = false;
        fur.movesFrom = 1.0f;
        const Loaded plain = load("half", fur);
        fur.restNormal = {0.6f, 0.0f, 0.8f};
        const Loaded l = load("fur", fur);
        const scene::MeshData& m = l.scene.meshes.at(0);
        const scene::MeshData& p = plain.scene.meshes.at(0);
        REQUIRE(m.morph.count == 2);
        std::size_t still = 0;
        float furthest = 0.0f;
        for (std::size_t v = 0; v < m.vertices.size(); ++v) {
            if (m.vertices[v].position.x < 0.99f) { // no triangle here has a corner that moves
                CHECK(m.morph.normals[v] == glm::vec3(0.0f));
                ++still;
                continue;
            }
            const glm::vec3 now = m.vertices[v].normal + m.morph.normals[v];
            const glm::vec3 smooth = p.vertices[v].normal + p.morph.normals[v]; // the sheet's own way there
            CHECK(glm::length(now) == Approx(1.0f).margin(1e-4));
            // As far from the surface's own normal as it was at rest.
            CHECK(glm::dot(now, smooth) == Approx(0.8f).margin(1e-3));
            furthest = std::max(furthest, glm::length(m.morph.normals[v]));
        }
        CHECK(still == 20); // four columns of five
        CHECK(furthest > 0.1f);
    }
    SECTION("a mesh its node animation also moves morphs on the node rig, beside its joint") {
        testsupport::MorphSheet moving = sheet;
        moving.moveNode = true;
        const Loaded l = load("moving", moving);
        const scene::Entity& me = sheetEntity(l.scene);
        REQUIRE(l.scene.rigs.size() == 1);
        REQUIRE(me.rig == 0);
        const scene::SkinnedRig& r = l.scene.rigs[0];
        CHECK(r.nodeAnimation);
        CHECK(r.skeleton.morphRuns.size() == 1);
        CHECK(me.morphFirst == 0);
        REQUIRE(r.clips.size() == 1);
        CHECK(r.clips[0].channels.size() == 1);
        CHECK(r.clips[0].morph.size() == 1);
        scene::SkinnedRig posed = r;
        posed.evaluate(1.0); // half way: Wave fully on, the node half a metre along
        CHECK(posed.pose.weights[0] == Approx(1.0f));
        CHECK(glm::vec3(posed.palette.at(0)[3]).x == Approx(3.5f));
    }
    SECTION("a skinned mesh's weights play on its skin's rig, beside its joints") {
        testsupport::MorphSheet skinned = sheet;
        skinned.skinned = true;
        const Loaded l = load("skinned", skinned);
        const scene::Entity& se = sheetEntity(l.scene);
        REQUIRE(se.rig < l.scene.rigs.size());
        const scene::SkinnedRig& r = l.scene.rigs[se.rig];
        CHECK(l.scene.rigs.size() == 1);
        CHECK(r.skeleton.morphRuns.size() == 1);
        REQUIRE(r.clips.size() == 1);
        CHECK(r.clips[0].channels.size() == 1); // the joint's turn
        CHECK(r.clips[0].morph.size() == 1);    // and the sheet's weights
        CHECK(se.transform.position == glm::vec3(0.0f)); // a skin's node transform is the joints'
    }
}

TEST_CASE("Morph weights over time: glTF's three interpolations, and cross-fades", "[scene][gltf][morph]") {
    const Loaded linear = load("linear");
    const scene::SkinnedRig& rig = linear.scene.rigs.at(sheetEntity(linear.scene).rig);
    // Keys at 0, 1, 2 s: (0, 0), (1, 0), (0, 1).
    const auto at = [&](double t) { return weightsAt(rig, t); };
    CHECK(at(0.0) == std::vector<float>{0.0f, 0.0f});
    CHECK(at(0.5)[0] == Approx(0.5f));
    CHECK(at(1.0)[0] == Approx(1.0f));
    CHECK(at(1.5)[0] == Approx(0.5f));
    CHECK(at(1.5)[1] == Approx(0.5f));
    CHECK(at(1.999)[1] == Approx(1.0f).margin(2e-3));
    CHECK(at(2.0)[1] == 0.0f); // a looping clip: its end is its start

    testsupport::MorphSheet stepped;
    stepped.interpolation = "STEP";
    const Loaded step = load("step", stepped);
    const scene::SkinnedRig& stepRig = step.scene.rigs.at(sheetEntity(step.scene).rig);
    CHECK(weightsAt(stepRig, 0.9)[0] == 0.0f);
    CHECK(weightsAt(stepRig, 1.1)[0] == 1.0f);

    testsupport::MorphSheet cubic;
    cubic.interpolation = "CUBICSPLINE"; // zero tangents: the Hermite ease, 3u^2 - 2u^3
    const Loaded c = load("cubic", cubic);
    const scene::SkinnedRig& cubicRig = c.scene.rigs.at(sheetEntity(c.scene).rig);
    CHECK(weightsAt(cubicRig, 0.25)[0] == Approx(3 * 0.0625 - 2 * 0.015625));
    CHECK(weightsAt(cubicRig, 0.5)[0] == Approx(0.5f));

    // A cross-fade blends weights as it blends joints: linearly across the fade.
    scene::Pose a;
    scene::Pose b;
    a.weights = {1.0f, 0.0f};
    b.weights = {0.0f, 1.0f};
    scene::Pose out;
    scene::blendPose(a, b, 0.25f, out);
    CHECK(out.weights[0] == Approx(0.75f));
    CHECK(out.weights[1] == Approx(0.25f));
}

TEST_CASE("Morph targets: the targets a draw blends are the largest weights, at most eight", "[scene][morph]") {
    std::array<scene::ActiveMorph, scene::kMaxActiveMorphTargets> out{};
    const std::vector<float> weights = {0.1f, 0.0f, -0.9f, 0.5f, 0.5f, 0.2f, 0.3f, 0.05f, 0.4f, 0.6f, 0.7f};
    const std::uint32_t n = scene::activeMorphTargets(weights, out);
    REQUIRE(n == 8);
    CHECK(out[0].target == 2); // |-0.9|
    CHECK(out[0].weight == -0.9f);
    CHECK(out[1].target == 10);
    CHECK(out[2].target == 9);
    CHECK(out[3].target == 3); // a tie keeps the lower target first
    CHECK(out[4].target == 4);
    CHECK(out[5].target == 8);
    CHECK(out[6].target == 6);
    CHECK(out[7].target == 5);
    const std::vector<float> zeros = {0.0f, 0.0f};
    CHECK(scene::activeMorphTargets(zeros, out) == 0);
}

TEST_CASE("Morph targets: seek = play, and a seek reports no motion", "[scene][morph][seek]") {
    const fs::path dir = tempDir("seek");
    testsupport::writeMorphGlb(dir / "art/out/sheet.glb");
    const fs::path scenePath = dir / "sheet.scene.json";
    std::ofstream(scenePath) << R"({"format": "avgen-scene", "version": 1, "name": "flag",
        "nodes": [{"name": "flag", "kind": "gltf", "asset": "art/out/sheet.glb"}]})";
    const auto rigOf = [](app::Engine& engine) -> const scene::SkinnedRig& {
        const scene::CompositionNode* node = engine.composition()->findNode("flag");
        REQUIRE(node != nullptr);
        REQUIRE_FALSE(node->rigs.empty());
        return engine.composition()->scene().rigs.at(node->rigs.front());
    };
    app::Engine played(app::EngineMode::Offline);
    REQUIRE(played.loadComposition(scenePath).has_value());
    testsupport::stepFrames(played, 76); // to 1.25 s at 60 fps
    const std::vector<float> atPlay = rigOf(played).pose.weights;
    REQUIRE(atPlay.size() == 2);
    CHECK(atPlay[0] == Approx(0.75f));
    CHECK(atPlay[1] == Approx(0.25f));
    // Played: last frame's weights are last frame's.
    CHECK(rigOf(played).previousWeights != atPlay);

    app::Engine sought(app::EngineMode::Offline);
    REQUIRE(sought.loadComposition(scenePath).has_value());
    testsupport::stepFrames(sought, 1, 1.25);
    CHECK(rigOf(sought).pose.weights == atPlay);

    // A seek in the played engine lands on the same weights and reports no motion across the jump.
    played.seekSeconds(0.4);
    testsupport::stepFrames(played, 1, 0.4);
    CHECK(rigOf(played).pose.weights[0] == Approx(0.4f));
    CHECK(rigOf(played).previousWeights == rigOf(played).pose.weights);
}

TEST_CASE("Morph targets: what the importer refuses", "[scene][gltf][morph]") {
    SECTION("more targets than a mesh may carry: drawn without them") {
        testsupport::MorphSheet many;
        many.targets = static_cast<int>(scene::kMaxMorphTargets) + 1;
        many.keys = {std::vector<float>(many.targets, 0.0f)};
        many.times = {0.0f};
        const Loaded l = load("too_many", many);
        CHECK(warned(l, "morph targets, more than the 256"));
        CHECK(l.scene.meshes.at(0).morph.empty());
        CHECK(sheetEntity(l.scene).morphFirst == scene::Entity::kNoMorph);
    }
    SECTION("a target whose offsets are not one per vertex: drawn without its targets") {
        testsupport::MorphSheet bad;
        bad.positionCountOverride = 3;
        const Loaded l = load("bad_count", bad);
        CHECK(warned(l, "is not one vec3 per vertex"));
        CHECK(l.scene.meshes.at(0).morph.empty());
        CHECK(sheetEntity(l.scene).morphFirst == scene::Entity::kNoMorph);
    }
    SECTION("a weights channel of the wrong width is dropped") {
        testsupport::MorphSheet wide;
        wide.weightsWidthOverride = 3;
        const Loaded l = load("wide", wide);
        CHECK(warned(l, "weights sampler has 9 values for 3 keys of 2 targets"));
    }
    SECTION("a weights channel on a mesh with no targets is dropped") {
        testsupport::MorphSheet plain;
        plain.weightsOnPlainNode = true;
        const Loaded l = load("plain", plain);
        CHECK(warned(l, "a weights channel moves a node with no morph targets"));
    }
}

TEST_CASE("Morph targets: the cull box grows with the weights, and the path tracer draws the shape",
          "[scene][morph][pathtrace]") {
    Loaded l = load("bounds");
    scene::Scene& s = l.scene;
    const scene::Entity& e = sheetEntity(s);
    REQUIRE(s.meshes.at(0).morph.count == 2);
    REQUIRE(e.rig < s.rigs.size());
    scene::SkinnedRig& rig = s.rigs.at(e.rig);
    rig.evaluate(0.0);
    const scene::CullBounds atRest = scene::entityCullBounds(s, e, 0.0f, 0.0f);
    rig.pose.weights = {0.0f, 1.0f}; // Billow fully on: the free edge 1 m out of the plane
    const scene::CullBounds billowed = scene::entityCullBounds(s, e, 0.0f, 0.0f);
    CHECK(billowed.max.z - atRest.max.z >= s.meshes[0].morph.reach[1] - 1e-4f);
    // Every morphed vertex is inside the box.
    const scene::MeshData& mesh = s.meshes[0];
    std::array<scene::ActiveMorph, scene::kMaxActiveMorphTargets> active{};
    const std::uint32_t n = scene::activeMorphTargets(rig.pose.weights, active);
    REQUIRE(n == 1);
    for (std::size_t v = 0; v < mesh.vertices.size(); ++v) {
        glm::vec3 p = mesh.vertices[v].position;
        glm::vec3 nrm = mesh.vertices[v].normal;
        scene::morphVertex(mesh, std::span<const scene::ActiveMorph>(active.data(), n), v, p, nrm);
        CHECK(glm::all(glm::lessThanEqual(billowed.min, p + e.transform.position)));
        CHECK(glm::all(glm::lessThanEqual(p + e.transform.position, billowed.max)));
    }

    // The path tracer's snapshot holds the morphed vertices, and last frame's for the motion vectors.
    scene::Scene previous = s;
    previous.rigs.at(e.rig).pose.weights = {1.0f, 0.0f}; // Wave fully on
    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s, &previous);
    REQUIRE(snap.meshes.size() == 1);
    const pathtrace::TriangleMesh& traced = snap.meshes[0];
    CHECK(traced.deforming);
    const std::size_t corner = 8; // (width, 0)
    const float billow = testsupport::morphOffset({}, 1, 2.0f, 0.0f).z;
    const float wave = testsupport::morphOffset({}, 0, 2.0f, 0.0f).z;
    CHECK(traced.positions.at(corner).z == Approx(billow).margin(1e-5));
    REQUIRE(traced.previousPositions.size() == traced.positions.size());
    CHECK(traced.previousPositions.at(corner).z == Approx(wave).margin(1e-5));
}

TEST_CASE("Morph targets: a scene's morph key sets a weight by name, as a parameter", "[scene][morph][composition]") {
    const fs::path dir = tempDir("key");
    testsupport::MorphSheet held;
    held.clip = false;
    testsupport::writeMorphGlb(dir / "art/out/sheet.glb", held);
    const fs::path scenePath = dir / "sheet.scene.json";
    std::ofstream(scenePath) << R"({"format": "avgen-scene", "version": 1, "name": "flag",
        "nodes": [{"name": "flag", "kind": "gltf", "asset": "art/out/sheet.glb", "morph": {"Billow": 0.5}}]})";
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadComposition(scenePath).has_value());
    testsupport::stepFrames(engine, 1);
    const scene::CompositionNode* node = engine.composition()->findNode("flag");
    REQUIRE(node != nullptr);
    REQUIRE_FALSE(node->rigs.empty());
    const auto weights = [&] { return engine.composition()->scene().rigs.at(node->rigs.front()).pose.weights; };
    CHECK(weights() == std::vector<float>{0.0f, 0.5f});
    // A parameter: what a route or a slider moves. The clock standing still does not hold the old weight.
    params::IParameter* p = engine.params().find("nodes/flag/morph/Billow");
    REQUIRE(p != nullptr);
    p->setBaseComponent(0, 0.8f);
    testsupport::stepFrames(engine, 1);
    CHECK(weights()[1] == Approx(0.8f));
    // Saved with the parameter's base.
    const nlohmann::json doc = engine.composition()->toJson();
    CHECK(doc["nodes"][0]["morph"]["Billow"].get<float>() == Approx(0.8f));

    SECTION("refused on a node that is not a model, and when not a number") {
        std::ofstream(dir / "bad.scene.json") << R"({"format": "avgen-scene", "version": 1, "name": "bad",
            "nodes": [{"name": "g", "kind": "group", "morph": {"Billow": 0.5}}]})";
        app::Engine bad(app::EngineMode::Offline);
        CHECK_FALSE(bad.loadComposition(dir / "bad.scene.json").has_value());
        std::ofstream(dir / "bad2.scene.json") << R"({"format": "avgen-scene", "version": 1, "name": "bad",
            "nodes": [{"name": "flag", "kind": "gltf", "asset": "art/out/sheet.glb", "morph": {"Billow": "lots"}}]})";
        app::Engine bad2(app::EngineMode::Offline);
        CHECK_FALSE(bad2.loadComposition(dir / "bad2.scene.json").has_value());
    }
}

TEST_CASE("The art lanes carry the morph target helpers before the agent's script", "[ai][art][morph]") {
    const std::string blender = ai::artPrelude("/p/art");
    const auto script = blender.find("# ---- the art agent's script ----");
    for (const char* helper : {"def avgen_import_point_cache(", "def avgen_export_morph(", "def avgen_morph_summary("}) {
        INFO(helper);
        const auto at = blender.find(helper);
        REQUIRE(at != std::string::npos);
        CHECK(at < script);
    }
    const std::string& houdini = ai::houdiniRunnerSource();
    CHECK(houdini.find("def avgen_export_point_cache(") != std::string::npos);
    CHECK(houdini.find("\"avgen_export_point_cache\": avgen_export_point_cache") != std::string::npos);
    const std::string& helpers = ai::morphBlenderHelpers();
    CHECK(helpers.find("export_morph=True") != std::string::npos);
    CHECK(helpers.find(std::string("/") + "Users/") == std::string::npos); // no home path
    CHECK(helpers.find("subprocess") == std::string::npos);
}
