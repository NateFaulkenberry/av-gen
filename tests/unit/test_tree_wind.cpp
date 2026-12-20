// Imported trees in the wind.
//
// Far trees: a model node (or a scatter of a model) sways with the scatter layer's species controls, the whole model
// bent about ONE frame so a GLB's bark and leaves stay joined, and two copies apart lean differently.

#include "assets/asset_registry.hpp"
#include "core/time.hpp"
#include "core/wind.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "scene/skeleton.hpp"
#include "scene/tree_rig.hpp"
#include "support/temp_dir.hpp"
#include "support/tree_wind_fixture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
using Catch::Matchers::WithinAbs;

namespace {

constexpr const char* kWind = R"("wind": { "enabled": true, "direction": 0.4, "speed": 1.0, "gustAmount": 0.8,
                                   "gustScale": 30.0, "gustSpeed": 6.0, "turbulence": 0.3 })";

struct Loaded {
    std::filesystem::path path;
    assets::AssetRegistry registry{testsupport::processTempDir()};
    std::unique_ptr<scene::Composition> comp;
    params::ParameterSet params;
    params::Modulator modulator;
    std::string error;

    Loaded(const std::string& name, const std::string& nodes, const std::string& wind = kWind) {
        const std::string text = R"({ "format": "avgen-scene", "version": 1, "name": ")" + name + R"(", )" + wind +
                                 R"(, "nodes": [ )" + nodes + " ] }";
        path = testsupport::processTempDir() / ("avgen_treewind_" + name + ".json");
        std::ofstream(path) << text;
        auto loaded = scene::Composition::loadFile(path.filename(), registry);
        if (!loaded) {
            error = loaded.error().message;
            return;
        }
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        frame(0.0);
    }
    ~Loaded() { std::filesystem::remove(path); }
    void frame(double seconds, double dt = 1.0 / 30.0) {
        params.resetFinals();
        FrameTime t{};
        t.renderTime = seconds;
        t.deltaTime = dt;
        comp->update(t);
    }
};

std::string gltfNode(const std::string& name, const std::filesystem::path& glb, const std::string& extra,
                     float x = 0.0f) {
    return R"({ "name": ")" + name + R"(", "kind": "gltf", "asset": ")" + glb.filename().string() +
           R"(", "position": [)" + std::to_string(x) + R"(, 0, 0])" + (extra.empty() ? "" : ", " + extra) + " }";
}

std::vector<const scene::Entity*> meshesOf(const scene::Composition& comp) {
    std::vector<const scene::Entity*> out;
    for (const scene::Entity& e : comp.scene().entities) {
        if (e.mesh != scene::kInvalidMesh) {
            out.push_back(&e);
        }
    }
    return out;
}

// The model's displacement at the top of its crown, by the CPU reference of the shader's arithmetic.
glm::vec3 crownOffset(const scene::Entity::Sway& s, const wind::WindParams& air, float t) {
    const wind::MotionResponse r = wind::motionResponse(air, s.motion);
    const wind::WindSample w = wind::sampleWind(wind::packWind(air), s.root, t - r.swayDelay);
    return wind::vegetationDisplacement(s.root.y + s.height, s.root.y, s.height, 1.0f, w, r, s.random, t);
}

} // namespace

// ---- far trees -------------------------------------------------------------------------------------------------

TEST_CASE("the tree preset is a slow lean of a few per cent of the tree's height", "[wind][tree-wind]") {
    const wind::VegetationMotion tree = wind::treeMotion();
    CHECK(tree.active());
    CHECK_FALSE(tree.simulate.enabled);
    const float hz = std::sqrt(tree.stiffness / tree.mass) / wind::kTau;
    CHECK(hz > 0.25f);
    CHECK(hz < 0.7f);
    wind::WindParams air;
    air.enabled = true;
    air.speed = 1.0f;
    const wind::MotionResponse r = wind::motionResponse(air, tree);
    CHECK(r.steadyGain > 0.02f);
    CHECK(r.steadyGain < 0.1f);
    CHECK(r.bendLimit <= 0.15f);
    // A preset is a starting point: the keys beside it win, and a block without one is the defaults as before.
    const wind::VegetationMotion over = wind::motionFromJson(nlohmann::json{{"preset", "tree"}, {"tipAmplitude", 0.1}});
    CHECK(over.tipAmplitude == 0.1f);
    CHECK(over.mass == tree.mass);
    CHECK_FALSE(wind::motionFromJson(nlohmann::json{{"stiffness", 2.0}}).active());
}

TEST_CASE("a model node sways about one frame shared by every mesh it holds", "[wind][tree-wind][composition]") {
    const auto glb = testsupport::writeWindTreeGlb("treewind_static");
    Loaded s("frame", gltfNode("oak", glb, R"("motion": { "preset": "tree" })", 3.0f));
    REQUIRE(s.error.empty());
    const auto meshes = meshesOf(*s.comp);
    REQUIRE(meshes.size() == 2); // bark and leaves
    for (const scene::Entity* e : meshes) {
        INFO(e->name);
        REQUIRE(e->sway.active);
        // The root is the bottom centre of the WHOLE model, the height the whole model's: the leaves do not bend
        // about the bottom of the leaves.
        CHECK_THAT(e->sway.root.y, WithinAbs(0.0, 1e-4));
        CHECK_THAT(e->sway.height, WithinAbs(6.6, 1e-3));
        CHECK(e->sway.root == meshes.front()->sway.root);
        CHECK(e->sway.random == meshes.front()->sway.random);
    }
    CHECK_THAT(meshes.front()->sway.root.x, WithinAbs(3.0 + 0.5 * (-1.1 + 3.9), 1e-3));
    // The controls are the scatter layer's, live: a slider moves what the renderer reads.
    auto* tip = s.params.findAs<float>("nodes/oak/sway/tipAmplitude");
    REQUIRE(tip != nullptr);
    CHECK(tip->value() == wind::treeMotion().tipAmplitude);
    tip->setBase(0.2f);
    s.frame(1.0);
    CHECK(meshesOf(*s.comp).front()->sway.motion.tipAmplitude == 0.2f);
    // ...and a save writes the numbers back (not the preset name).
    const nlohmann::json doc = s.comp->toJson();
    const nlohmann::json& node = doc.at("nodes").at(0);
    REQUIRE(node.contains("motion"));
    CHECK(node.at("motion").at("tipAmplitude").get<float>() == 0.2f);
    CHECK_FALSE(node.at("motion").contains("preset"));
    CHECK_FALSE(node.at("motion").contains("simulate"));
}

TEST_CASE("two copies of a model apart lean differently at the same moment", "[wind][tree-wind][composition]") {
    const auto glb = testsupport::writeWindTreeGlb("treewind_pair");
    Loaded s("pair", gltfNode("a", glb, R"("motion": { "preset": "tree" })", -9.0f) + ", " +
                         gltfNode("b", glb, R"("motion": { "preset": "tree" })", 9.0f));
    REQUIRE(s.error.empty());
    const auto meshes = meshesOf(*s.comp);
    REQUIRE(meshes.size() == 4);
    const scene::Entity::Sway a = meshes.front()->sway;
    const scene::Entity::Sway b = meshes.back()->sway;
    REQUIRE(a.root != b.root);
    const wind::WindParams& air = s.comp->scene().environment.wind;
    REQUIRE(air.active());
    int differ = 0;
    float travel = 0.0f;
    for (int k = 0; k < 20; ++k) {
        const float t = 1.0f + 0.37f * static_cast<float>(k);
        const glm::vec3 da = crownOffset(a, air, t);
        const glm::vec3 db = crownOffset(b, air, t);
        travel = std::max(travel, glm::length(da));
        differ += glm::length(da - db) > 0.01f ? 1 : 0;
        // Anchored: the root does not move.
        CHECK(glm::length(wind::vegetationDisplacement(a.root.y, a.root.y, a.height, 1.0f,
                                                       wind::sampleWind(wind::packWind(air), a.root, t),
                                                       wind::motionResponse(air, a.motion), a.random, t)) == 0.0f);
    }
    INFO("crown travel up to " << travel << " m");
    CHECK(travel > 0.05f);
    CHECK(travel < 0.15f * 6.6f);
    CHECK(differ >= 18);
}

TEST_CASE("a scatter of a two-material model bends both parts about the whole model", "[wind][tree-wind][composition]") {
    const auto glb = testsupport::writeWindTreeGlb("treewind_scatter");
    const std::string node = R"({ "name": "grove", "kind": "procedural", "procedural": {
        "source": { "kind": "mesh", "asset": ")" + glb.filename().string() + R"(" },
        "distribution": { "kind": "points", "points": [[-6, 0, 0, 0, 0, 0, 1, 1, 1, 1], [6, 0, 0, 0, 0, 0, 1, 1, 1, 1]] },
        "motion": { "preset": "tree" } } })";
    Loaded s("scatter", node);
    REQUIRE(s.error.empty());
    std::vector<const scene::ProceduralGeometry*> parts;
    for (const scene::ProceduralGeometry& g : s.comp->scene().procedurals) {
        parts.push_back(&g);
    }
    REQUIRE(parts.size() == 2);
    for (const scene::ProceduralGeometry* g : parts) {
        INFO(g->name);
        CHECK(g->motion.active());
        REQUIRE(g->windFrame.has_value());
        CHECK_THAT(g->windFrame->first.y, WithinAbs(0.0, 1e-4));
        CHECK_THAT(g->windFrame->second.y, WithinAbs(6.6, 1e-4));
    }
    CHECK(parts[0]->windFrame == parts[1]->windFrame);
}

TEST_CASE("motion refuses what it cannot do", "[wind][tree-wind][composition]") {
    const auto glb = testsupport::writeWindTreeGlb("treewind_refuse");
    CHECK_FALSE(Loaded("p1", gltfNode("t", glb, R"("motion": { "preset": "palm" })")).error.empty());
    CHECK_FALSE(Loaded("p2", gltfNode("t", glb, R"("motion": { "stiffness": 0 })")).error.empty());
    CHECK_FALSE(Loaded("p5", R"({ "name": "s", "kind": "particles", "motion": {} })").error.empty());
    CHECK(Loaded("p6", R"({ "name": "g", "kind": "group", "motion": { "preset": "tree" } })").error.empty());
}

