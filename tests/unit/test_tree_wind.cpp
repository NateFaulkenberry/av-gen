// Imported trees in the wind.
//
// Far trees: a model node (or a scatter of a model) sways with the scatter layer's species controls, the whole model
// bent about ONE frame so a GLB's bark and leaves stay joined, and two copies apart lean differently. Hero trees: a
// skinned tree GLB's bones are driven by the generated tree's spring physics, each joint's tier read from its name or
// the hierarchy, a bend applied in the bone's own rest frame so a child limb inherits its parent, and the pose a pure
// function of time -- a seek lands on the frame a play reaches.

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

TEST_CASE("motion and limbs refuse what they cannot do", "[wind][tree-wind][composition]") {
    const auto glb = testsupport::writeWindTreeGlb("treewind_refuse");
    CHECK_FALSE(Loaded("p1", gltfNode("t", glb, R"("motion": { "preset": "palm" })")).error.empty());
    CHECK_FALSE(Loaded("p2", gltfNode("t", glb, R"("motion": { "stiffness": 0 })")).error.empty());
    CHECK_FALSE(Loaded("p3", gltfNode("t", glb, R"("limbs": { "strenght": 1 })")).error.empty());
    CHECK_FALSE(Loaded("p4", R"({ "name": "g", "kind": "group", "limbs": {} })").error.empty());
    CHECK_FALSE(Loaded("p5", R"({ "name": "s", "kind": "particles", "motion": {} })").error.empty());
    CHECK(Loaded("p6", R"({ "name": "g", "kind": "group", "motion": { "preset": "tree" } })").error.empty());
}

// ---- hero trees: the joint mapping -------------------------------------------------------------------------------

namespace {

// trunk_0 -> trunk_1 -> trunk_2; limb_0 (off trunk_1, its bones along +X) -> limb_1 -> branch (off limb_1).
scene::Skeleton handSkeleton(bool named) {
    scene::Skeleton s;
    const glm::quat alongX = glm::angleAxis(glm::radians(-90.0f), glm::vec3(0.0f, 0.0f, 1.0f));
    const auto add = [&](const char* name, const char* plain, int parent, glm::vec3 t, glm::quat r) {
        scene::Joint j;
        j.name = named ? name : plain;
        j.parent = parent;
        j.rest.position = t;
        j.rest.rotation = r;
        s.joints.push_back(j);
    };
    const glm::quat id(1.0f, 0.0f, 0.0f, 0.0f);
    add("trunk_0", "Bone", -1, {0, 0, 0}, id);
    add("trunk_1", "Bone.001", 0, {0, 2, 0}, id);
    add("trunk_2", "Bone.002", 1, {0, 2, 0}, id);
    add("trunk_3", "Bone.003", 2, {0, 2, 0}, id);
    add("limb_0", "Bone.004", 1, {0.2f, 0.3f, 0}, alongX);
    add("limb_1", "Bone.005", 4, {0, 1.6f, 0}, id);
    add("branch_0", "Bone.006", 5, {0, 0.8f, 0}, glm::angleAxis(glm::radians(40.0f), glm::vec3(1, 0, 0)));
    for (std::uint32_t j = 0; j < s.joints.size(); ++j) {
        s.palette.push_back(j);
    }
    std::vector<glm::mat4> model;
    scene::poseToModel(s, scene::restPose(s), model);
    for (const glm::mat4& m : model) {
        s.inverseBind.push_back(glm::inverse(m));
    }
    return s;
}

glm::vec3 modelPosition(const scene::TreeRig& rig, const scene::TreeAnimator& animator, std::size_t joint) {
    scene::Pose pose;
    animator.pose(rig, pose);
    std::vector<glm::mat4> model;
    scene::poseToModel(rig.skeleton, pose, model);
    return glm::vec3(model[joint][3]);
}

} // namespace

TEST_CASE("an imported skeleton's joints get the tree's tiers, from names or from the hierarchy",
          "[tree][rig][tree-wind]") {
    using scene::BranchTier;
    for (const bool named : {true, false}) {
        INFO((named ? "named bones" : "Blender's default names"));
        const scene::Skeleton s = handSkeleton(named);
        auto rig = scene::buildImportedTreeRig(s, 7);
        REQUIRE(rig.has_value());
        REQUIRE(rig->size() == s.joints.size());
        // Without names a lone child continues its limb (nothing tells a third limb joint from a branch); the name
        // says which it is.
        const std::vector<BranchTier> want{BranchTier::Trunk,   BranchTier::Trunk,   BranchTier::Trunk,
                                           BranchTier::Trunk,   BranchTier::Primary, BranchTier::Primary,
                                           named ? BranchTier::Secondary : BranchTier::Primary};
        CHECK(rig->jointTier == want);
        // A chain is anchored at its first joint: the limb leaving the trunk, the branch leaving the limb.
        CHECK(rig->compliance[4] < rig->compliance[5]);
        if (named) {
            CHECK_THAT(rig->compliance[6], WithinAbs(0.25, 1e-6)); // a branch leaving its limb is anchored (1/4 of 1.0)
        }
        CHECK(rig->compliance[0] < rig->compliance[1]);
        CHECK(rig->restModelRotation.size() == s.joints.size());
        CHECK_THAT(rig->restWorld[5].x, WithinAbs(1.8, 1e-4));
        CHECK_THAT(rig->restWorld[5].y, WithinAbs(2.3, 1e-4));
        // Joints of one tree are out of step.
        CHECK(rig->phase[4] != rig->phase[5]);
    }
    // A name overrides the hierarchy where it says.
    scene::Skeleton s = handSkeleton(false);
    s.joints[3].name = "limb_top";
    auto rig = scene::buildImportedTreeRig(s, 7);
    REQUIRE(rig.has_value());
    CHECK(rig->jointTier[3] == scene::BranchTier::Primary);
}

TEST_CASE("a bend is applied in the bone's own frame, and a child limb inherits its parent's",
          "[tree][rig][tree-wind]") {
    const scene::Skeleton s = handSkeleton(true);
    auto built = scene::buildImportedTreeRig(s, 7);
    REQUIRE(built.has_value());
    const scene::TreeRig& rig = *built;
    scene::TreeAnimator still;
    still.reset(rig);
    const glm::vec3 limbTipRest = modelPosition(rig, still, 6);
    const glm::vec3 trunkTopRest = modelPosition(rig, still, 3);

    // Drive with the wind along +X for a while: everything bends downwind, the root stays where it is.
    scene::TreeMotionInputs in;
    in.windDirection = glm::vec3(1.0f, 0.0f, 0.0f);
    in.windSpeed = 0.6f;
    in.flutter = 0.0f;
    scene::TreeAnimator moved;
    moved.replay(rig, [&](double) { return in; }, 6.0, 6.0f, 1.0f / 30.0f, 0.06f);
    CHECK(modelPosition(rig, moved, 0) == modelPosition(rig, still, 0));
    const glm::vec3 trunkTop = modelPosition(rig, moved, 3);
    CHECK(trunkTop.x > trunkTopRest.x + 0.02f); // downwind
    // The limb's tip moves, and by more than its own joints' bends alone: it rides the trunk below it.
    const glm::vec3 limbTip = modelPosition(rig, moved, 6);
    CHECK(glm::distance(limbTip, limbTipRest) > 0.05f);

    // Each joint's bend is a MODEL-space rotation about the joint, composed onto its parent's: the change in a joint's
    // model rotation is its parent's change times its own bend, whatever frame the artist built the bone in (the limb's
    // bones are turned along +X, the branch's tipped 40 degrees about X).
    {
        scene::Pose bentPose;
        moved.pose(rig, bentPose);
        std::vector<glm::mat4> restModel;
        std::vector<glm::mat4> bentModel;
        scene::poseToModel(rig.skeleton, scene::restPose(rig.skeleton), restModel);
        scene::poseToModel(rig.skeleton, bentPose, bentModel);
        const auto rotationOf = [](const glm::mat4& m) { return glm::normalize(glm::quat_cast(glm::mat3(m))); };
        std::vector<glm::quat> delta(rig.size());
        for (std::size_t j = 0; j < rig.size(); ++j) {
            const glm::vec2 b = moved.bend()[j];
            glm::quat own(1.0f, 0.0f, 0.0f, 0.0f);
            if (glm::length(b) > 1e-5f) {
                const glm::vec3 axis = glm::cross(glm::vec3(0.0f, 1.0f, 0.0f), glm::normalize(glm::vec3(b.x, 0.0f, b.y)));
                own = glm::angleAxis(glm::length(b), glm::normalize(axis));
            }
            const int parent = rig.skeleton.joints[j].parent;
            const glm::quat expect = parent < 0 ? own : delta[static_cast<std::size_t>(parent)] * own;
            delta[j] = rotationOf(bentModel[j]) * glm::inverse(rotationOf(restModel[j]));
            INFO("joint " << j << " (" << rig.skeleton.joints[j].name << ")");
            CHECK(std::abs(glm::dot(delta[j], expect)) > 1.0f - 1e-5f);
        }
    }

    // Inheritance, exactly: with ONLY trunk_1 bent, every joint above it turns rigidly about trunk_1 (distances to it
    // are kept), and the joints below it do not move.
    scene::Pose pose;
    scene::setRestPose(rig.skeleton, pose);
    const glm::quat bend = glm::angleAxis(0.3f, glm::vec3(0.0f, 0.0f, -1.0f));
    const glm::quat q = rig.restModelRotation[1];
    pose.local[1].rotation = pose.local[1].rotation * (glm::inverse(q) * bend * q);
    std::vector<glm::mat4> rest;
    std::vector<glm::mat4> bent;
    scene::poseToModel(rig.skeleton, scene::restPose(rig.skeleton), rest);
    scene::poseToModel(rig.skeleton, pose, bent);
    const glm::vec3 pivot(bent[1][3]);
    CHECK(pivot == glm::vec3(rest[1][3]));
    CHECK(glm::vec3(bent[0][3]) == glm::vec3(rest[0][3]));
    for (const std::size_t j : {2u, 3u, 4u, 5u, 6u}) {
        INFO("joint " << j);
        CHECK_THAT(glm::distance(glm::vec3(bent[j][3]), pivot), WithinAbs(glm::distance(glm::vec3(rest[j][3]), pivot), 1e-4));
        // ...and it is the same model-space rotation for every one of them, whatever its own rest frame.
        const glm::vec3 expect = pivot + bend * (glm::vec3(rest[j][3]) - pivot);
        CHECK_THAT(glm::distance(glm::vec3(bent[j][3]), expect), WithinAbs(0.0, 1e-4));
    }
}

TEST_CASE("an imported tree's pose is a pure function of time", "[tree][rig][tree-wind][determinism]") {
    const scene::Skeleton s = handSkeleton(true);
    auto built = scene::buildImportedTreeRig(s, 11);
    REQUIRE(built.has_value());
    const scene::TreeRig& rig = *built;
    const auto inputsAt = [](double t) {
        scene::TreeMotionInputs in;
        in.windDirection = glm::vec3(std::cos(0.1 * t), 0.0, std::sin(0.1 * t));
        in.windSpeed = static_cast<float>(0.5 + 0.3 * std::sin(0.7 * t));
        in.gust = static_cast<float>(0.4 + 0.4 * std::sin(1.3 * t));
        in.flutter = 1.0f;
        return in;
    };
    const auto bendAt = [&](scene::TreeAnimator& a, double t) {
        a.replay(rig, inputsAt, t, scene::kReplayWindowSeconds, scene::kReplayStepSeconds, 0.07f);
        return std::vector<glm::vec2>(a.bend().begin(), a.bend().end());
    };
    scene::TreeAnimator direct;
    const auto at = bendAt(direct, 12.345);
    // The same second, reached after other seconds (a play at 24 fps, then a scrub backwards): the same bits.
    scene::TreeAnimator played;
    for (int f = 0; f < 300; ++f) {
        static_cast<void>(bendAt(played, 12.345 - 0.5 + f / 24.0));
    }
    CHECK(bendAt(played, 12.345) == at);
    static_cast<void>(bendAt(played, 40.0));
    CHECK(bendAt(played, 12.345) == at);
    // It moves, and it moves smoothly: a frame apart is a small step, a second apart is not the same pose.
    float frameStep = 0.0f;
    float secondStep = 0.0f;
    const auto later = bendAt(played, 12.345 + 1.0 / 60.0);
    const auto muchLater = bendAt(played, 13.345);
    for (std::size_t j = 0; j < at.size(); ++j) {
        frameStep = std::max(frameStep, glm::length(later[j] - at[j]));
        secondStep = std::max(secondStep, glm::length(muchLater[j] - at[j]));
    }
    INFO("largest joint change over a frame " << frameStep << " rad, over a second " << secondStep);
    CHECK(secondStep > 1e-3f);
    CHECK(frameStep < 0.25f * secondStep);
}

// ---- hero trees: through the composition --------------------------------------------------------------------------

TEST_CASE("a skinned tree node with limbs has its bones driven by the wind, and a seek lands on the played frame",
          "[tree-wind][composition][determinism]") {
    const auto glb = testsupport::writeSkinnedWindTreeGlb("treewind_skinned");
    const std::string node = gltfNode("hero", glb, R"("limbs": { "strength": 1.2, "maxBend": 5 })");
    Loaded played("hero", node);
    REQUIRE(played.error.empty());
    REQUIRE(played.comp->limbTreeCount() == 1);
    const scene::Scene& scene = played.comp->scene();
    REQUIRE(scene.rigs.size() == 1);
    CHECK_FALSE(scene.rigs[0].enabled); // no clip player: the physics owns the palette
    REQUIRE(played.params.findAs<float>("nodes/hero/limbs/strength") != nullptr);
    REQUIRE(played.params.findAs<float>("nodes/hero/limbs/maxBend") != nullptr);
    std::vector<glm::mat4> restPalette;
    {
        std::vector<glm::mat4> scratch;
        scene::skinningPalette(scene.rigs[0].skeleton, scene::restPose(scene.rigs[0].skeleton), scratch, restPalette);
    }

    // Play to 3.0 s at 30 fps.
    for (int f = 1; f <= 90; ++f) {
        played.frame(f / 30.0);
    }
    const std::vector<glm::mat4> atThree = played.comp->scene().rigs[0].palette;
    const std::vector<glm::mat4> beforeThree = played.comp->scene().rigs[0].previousPalette;
    REQUIRE(atThree.size() == restPalette.size());
    // The limbs moved, and not as one piece with the trunk: the limb's joints changed by more than the trunk's base.
    const auto change = [&](std::size_t j) {
        float d = 0.0f;
        for (int c = 0; c < 4; ++c) {
            d = std::max(d, glm::length(atThree[j][c] - restPalette[j][c]));
        }
        return d;
    };
    CHECK(change(0) < change(4)); // the trunk's foot barely turns: its compliance is a quarter of the trunk's
    CHECK(change(4) > change(1));
    CHECK(change(4) > 1e-3f);

    // A fresh composition asked for 3.0 s directly -- a render range starting there, a seek -- gives the same bits.
    Loaded seeked("hero_seek", node);
    REQUIRE(seeked.error.empty());
    seeked.frame(3.0);
    CHECK(seeked.comp->scene().rigs[0].palette == atThree);
    CHECK(seeked.comp->scene().rigs[0].previousPalette == beforeThree);

    // Strength 0 is the rest pose.
    played.params.findAs<float>("nodes/hero/limbs/strength")->setBase(0.0f);
    played.frame(3.0);
    CHECK(played.comp->scene().rigs[0].palette == restPalette);
    // ...and a save keeps the block.
    const nlohmann::json doc = played.comp->toJson();
    CHECK(doc.at("nodes").at(0).at("limbs").at("maxBend").get<float>() == 5.0f);
}

// What a hero tree costs per pose: a skeleton the size the Blender helper gave the real hero tree it was tried on (4
// trunk bones and 60 limbs of 2), one full replay. A frame poses twice when the last frame's palette cannot be reused.
TEST_CASE("tree-wind probe: the CPU cost of one hero tree's pose", "[.perf][tree-wind]") {
    scene::Skeleton s;
    const glm::quat id(1.0f, 0.0f, 0.0f, 0.0f);
    for (int i = 0; i < 4; ++i) {
        s.joints.push_back({"trunk_" + std::to_string(i), i - 1, {glm::vec3(0, i == 0 ? 0.0f : 2.2f, 0), id, glm::vec3(1.0f)}});
    }
    for (int l = 0; l < 60; ++l) {
        const float a = 0.7f * static_cast<float>(l);
        const glm::quat out = glm::angleAxis(1.2f, glm::normalize(glm::vec3(std::sin(a), 0.0f, -std::cos(a))));
        s.joints.push_back({"limb_" + std::to_string(l) + "_0", 1 + l % 3, {glm::vec3(0, 0.5f, 0), out, glm::vec3(1.0f)}});
        s.joints.push_back({"limb_" + std::to_string(l) + "_1", static_cast<int>(s.joints.size()) - 1,
                            {glm::vec3(0, 1.0f, 0), id, glm::vec3(1.0f)}});
    }
    for (std::uint32_t j = 0; j < s.joints.size(); ++j) {
        s.palette.push_back(j);
        s.inverseBind.emplace_back(1.0f);
    }
    auto rig = scene::buildImportedTreeRig(s, 3);
    REQUIRE(rig.has_value());
    scene::TreeAnimator a;
    wind::WindParams air;
    air.enabled = true;
    air.speed = 1.0f;
    const wind::WindUniforms packed = wind::packWind(air);
    const auto inputsAt = [&](double t) {
        const wind::WindSample w = wind::sampleWind(packed, glm::vec3(0.0f), static_cast<float>(t));
        scene::TreeMotionInputs in;
        in.windDirection = glm::vec3(w.direction.x, 0.0f, w.direction.y);
        in.windSpeed = 0.6f * w.strength;
        in.gust = w.strength * w.gust;
        in.flutter = 1.0f;
        return in;
    };
    constexpr int kPoses = 50;
    const auto begin = std::chrono::steady_clock::now();
    for (int k = 0; k < kPoses; ++k) {
        a.replay(*rig, inputsAt, 10.0 + k / 30.0, scene::kReplayWindowSeconds, scene::kReplayStepSeconds, 0.07f);
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count() / kPoses;
    WARN(rig->size() << " joints: " << ms << " ms per pose");
    CHECK(ms > 0.0);
}
