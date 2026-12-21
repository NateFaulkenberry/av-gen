// ADR-2200: the Draft view on a live renderer. Every heavy feature declares a treatment (A7b), Full is exactly the
// renderer that never heard of Draft (A6a), and Draft's ceilings only ever lower what was asked for.

#include "app/engine.hpp"
#include "app/render_job.hpp"
#include "core/log.hpp"
#include "assets/image.hpp"
#include "params/timeline.hpp"
#include "gpu/blank_frame.hpp"
#include "gpu/context.hpp"
#include "gpu/pipeline_compile.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "rendering/volumetric_light_renderer.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

std::unique_ptr<gpu::Context> makeContext() {
    log::init(log::Level::Warn);
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    return std::move(*ctx);
}

// a sea of cloud under a low sun (the march and the composite in play)
scene::Scene cloudScene() {
    scene::Scene s;
    s.camera.position = {0.0f, 300.0f, 0.0f};
    s.camera.target = {0.0f, 150.0f, -2000.0f};
    s.camera.fovYRadians = 0.87f;
    s.camera.nearPlane = 0.5f;
    s.camera.farPlane = 60000.0f;
    s.clouds.sea.enabled = true;
    s.clouds.sea.base = -300.0f;
    s.clouds.sea.top = 0.0f;
    s.clouds.sea.coverage = 0.6f;
    s.clouds.sea.density = 2.0f;
    s.clouds.extinction = 0.02f;
    s.clouds.lightIntensity = 0.5f;
    s.clouds.resolution = 0.5f;
    s.clouds.steps = 64;
    s.clouds.lightSteps = 4;
    s.clouds.temporal = 0.0f;
    return s;
}

} // namespace

TEST_CASE("every heavy feature on a live renderer declares a valid Draft treatment", "[gpu][renderer][draft][adr2200]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    const auto decls = r.draftDeclarations();
    // the Environments first (one each: a new one cannot compile without its declaration), then the ten others (volume, volumetricLight, shadows, motionBlurDof, crowd, city, particles, water, heightMaps (ADR-3150), atmospherics)
    REQUIRE(decls.size() == r.environments().size() + 10);
    std::set<std::string> ids;
    for (std::size_t i = 0; i < decls.size(); ++i) {
        INFO("declaration " << i << ": " << std::string(decls[i].feature));
        CHECK(decls[i].valid());
        ids.insert(std::string(decls[i].feature));
        if (i < r.environments().size()) {
            CHECK(decls[i].feature == r.environments()[i]->name());
        }
    }
    CHECK(ids.size() == decls.size()); // ids are unique
    // ADR-2203: the engine's list for checking a project's editor.draft block is exactly the declared ids
    const std::set<std::string> listed(std::begin(rendering::kDraftFeatureIds), std::end(rendering::kDraftFeatureIds));
    CHECK(listed == ids);
    for (const char* id : {"clouds", "volume", "volumetricLight", "shadows", "motionBlurDof", "crowd", "city", "particles", "water", "heightMaps", "atmospherics"}) {
        CHECK(ids.count(id) == 1);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Draft ceilings lower only what was asked for, and Full gives back the request exactly",
          "[gpu][renderer][draft][adr2200]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    const rendering::QualitySettings asked = rendering::QualitySettings::forTier(rendering::QualityTier::High);
    r.setQualitySettings(asked);
    CHECK(r.viewMode() == rendering::ViewMode::Full);
    CHECK(r.effectiveQualitySettings().cascadeCount == asked.cascadeCount);

    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    CHECK(r.setDraft(draft).empty());
    const rendering::QualitySettings& eff = r.effectiveQualitySettings();
    CHECK(r.qualitySettings().cascadeCount == asked.cascadeCount); // the request is kept as asked
    CHECK(eff.cascadeCount == 1u);
    CHECK(eff.shadowResolution <= 1024u);
    CHECK_FALSE(eff.softShadows);
    CHECK_FALSE(eff.motionBlur);
    CHECK_FALSE(eff.depthOfField);
    CHECK(eff.volumeResolutionScale <= 0.25f);
    CHECK(r.draftTreatment("shadows") == rendering::DraftTreatment::Reduced);
    CHECK(r.draftTreatment("nosuchfeature") == rendering::DraftTreatment::Full);

    // an override of a feature nobody declares, and one a feature does not implement: both reported, both ignored
    draft.overrides = {{"nosuchfeature", rendering::DraftTreatment::Hidden}, {"crowd", rendering::DraftTreatment::Hidden}};
    CHECK(r.setDraft(draft).size() == 2);
    CHECK(r.draftTreatment("volume") == rendering::DraftTreatment::Reduced);

    // a request already at or below a ceiling is left where it is
    rendering::QualitySettings low = asked;
    low.volumeResolutionScale = 0.1f;
    r.setQualitySettings(low);
    CHECK(r.effectiveQualitySettings().volumeResolutionScale == 0.1f);

    r.setDraft({});
    CHECK(r.viewMode() == rendering::ViewMode::Full);
    const rendering::QualitySettings& back = r.effectiveQualitySettings();
    CHECK(back.cascadeCount == low.cascadeCount);
    CHECK(back.shadowResolution == low.shadowResolution);
    CHECK(back.motionBlur == low.motionBlur);
    CHECK(back.volumeResolutionScale == low.volumeResolutionScale);
    CHECK(r.draftState(scene::Scene{}).empty()); // nothing to report in Full
}

TEST_CASE("a renderer back in Full draws the frame a renderer that never entered Draft draws",
          "[gpu][renderer][draft][adr2200]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 192, H = 108;
    const scene::Scene s = cloudScene();
    FrameTime t{};
    t.renderTime = 1.0;
    t.frameIndex = 30;
    std::uint64_t never = 0;
    {
        rendering::SceneRenderer r(*ctx, shaders);
        REQUIRE(r.init().has_value());
        auto img = r.renderToImage(s, t, W, H);
        REQUIRE(img.has_value());
        never = gpu::hashImage(*img);
    }
    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    r.setDraft(draft);
    auto inDraft = r.renderToImage(s, t, W, H);
    REQUIRE(inDraft.has_value());
    r.setDraft({});
    auto back = r.renderToImage(s, t, W, H);
    REQUIRE(back.has_value());
    CHECK(gpu::hashImage(*back) == never);
    CHECK(ctx->errorCount() == 0);
}

namespace {
scene::MeshData unitBox() {
    scene::MeshData m;
    const glm::vec3 n[6] = {{0, 0, 1}, {0, 0, -1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
    for (const glm::vec3& normal : n) {
        const glm::vec3 u = std::abs(normal.y) > 0.5f ? glm::vec3(1, 0, 0) : glm::cross(glm::vec3(0, 1, 0), normal);
        const glm::vec3 v = glm::cross(normal, u);
        const auto base = static_cast<std::uint32_t>(m.vertices.size());
        m.vertices.push_back({normal - u - v, normal, {0, 0}});
        m.vertices.push_back({normal + u - v, normal, {1, 0}});
        m.vertices.push_back({normal + u + v, normal, {1, 1}});
        m.vertices.push_back({normal - u + v, normal, {0, 1}});
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    return m;
}

// a ground, a static caster and two "crowd" members on a rig under a shadowing key light
scene::Scene crowdScene() {
    scene::Scene s;
    s.environment.showSkybox = false;
    s.environment.sky.enabled = false;
    const auto mesh = s.addMesh(unitBox());
    auto& g = s.addEntity("ground", mesh);
    g.transform.scale = {30.0f, 0.1f, 30.0f};
    auto& post = s.addEntity("post", mesh);
    post.transform.position = {-2.0f, 1.0f, 0.0f};
    for (int k = 0; k < 2; ++k) {
        auto& a = s.addEntity("alien" + std::to_string(k), mesh);
        a.transform.position = {1.0f + 2.0f * static_cast<float>(k), 1.0f, 0.0f};
        a.transform.scale = glm::vec3(0.5f, 1.0f, 0.5f);
        a.rig = static_cast<scene::RigId>(k); // on a rig (no rig is posed here: only the caster choice is under test)
    }
    s.camera.position = {0.0f, 3.0f, 8.0f};
    s.camera.target = {0.0f, 1.0f, 0.0f};
    scene::PunctualLight key;
    key.direction = glm::normalize(glm::vec3(-0.4f, -1.0f, -0.6f));
    key.intensity = 3.0f;
    key.castsShadow = true;
    s.addLight(key);
    return s;
}
} // namespace

TEST_CASE("in Draft the crowd casts no shadow, a hero still does, and Full is untouched",
          "[gpu][renderer][draft][adr2201]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    auto s = crowdScene();
    FrameTime t{};
    auto full = r.renderToImage(s, t, 160, 96);
    REQUIRE(full.has_value());
    const std::uint32_t all = r.stats().shadowCasters;
    REQUIRE(all >= 4);

    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    draft.overrides = {{"shadows", rendering::DraftTreatment::Full}}; // the crowd's treatment alone
    r.setDraft(draft);
    CHECK(r.draftTreatment("crowd") == rendering::DraftTreatment::Reduced);
    auto inDraft = r.renderToImage(s, t, 160, 96);
    REQUIRE(inDraft.has_value());
    CHECK(r.stats().shadowCasters == all - 2);
    CHECK(gpu::hashImage(*inDraft) != gpu::hashImage(*full)); // the badge's claim is true of the picture

    s.entities[2].importance = scene::Importance::Hero; // a hero keeps its shadow
    REQUIRE(r.renderToImage(s, t, 160, 96).has_value());
    CHECK(r.stats().shadowCasters == all - 1);
    s.entities[2].importance = scene::Importance::Normal;

    draft.overrides.push_back({"crowd", rendering::DraftTreatment::Full});
    r.setDraft(draft);
    REQUIRE(r.renderToImage(s, t, 160, 96).has_value());
    CHECK(r.stats().shadowCasters == all);

    r.setDraft({});
    auto back = r.renderToImage(s, t, 160, 96);
    REQUIRE(back.has_value());
    CHECK(gpu::hashImage(*back) == gpu::hashImage(*full));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("the clouds' Draft treatments: Reduced (the default) is the cheap ladder, StandIn and Hidden on request, "
          "a switch compiles nothing, and Full is the march",
          "[gpu][renderer][draft][clouds][adr2202]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 192, H = 108;
    const scene::Scene s = cloudScene();
    FrameTime t{};
    t.renderTime = 1.0;
    t.frameIndex = 30;
    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    auto full = r.renderToImage(s, t, W, H);
    REQUIRE(full.has_value());
    // the frame without clouds at all, for what Hidden must look like
    scene::Scene none = s;
    none.clouds.sea.enabled = false;
    auto bare = r.renderToImage(none, t, W, H);
    REQUIRE(bare.has_value());
    const auto rowOf = [&](const scene::Scene& sc) {
        const auto state = r.draftState(sc);
        const auto it = std::find_if(state.begin(), state.end(), [](const auto& f) { return f.feature == "clouds"; });
        return it == state.end() ? std::optional<rendering::DraftFeatureState>{} : std::optional(*it);
    };

    const std::uint64_t compiledBefore = gpu::pipelineCompileProgress().started;
    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    // the other features at Full, so the frame differs by the clouds' treatment alone
    const std::vector<std::pair<std::string, rendering::DraftTreatment>> others = {
        {"shadows", rendering::DraftTreatment::Full}, {"volume", rendering::DraftTreatment::Full},
        {"motionBlurDof", rendering::DraftTreatment::Full}, {"volumetricLight", rendering::DraftTreatment::Full}};
    draft.overrides = others;
    CHECK(r.setDraft(draft).empty());
    // Reduced, the default: the real march on the cheap cloud ladder
    CHECK(r.draftTreatment("clouds") == rendering::DraftTreatment::Reduced);
    const rendering::QualitySettings& eff = r.effectiveQualitySettings();
    CHECK(eff.cloudResolutionScale <= 0.6f);
    CHECK(eff.cloudStepScale <= 0.5f);
    CHECK(eff.cloudLightStepScale <= 0.5f);
    CHECK(eff.cloudErosionOctaves <= 2u);
    auto reduced = r.renderToImage(s, t, W, H);
    REQUIRE(reduced.has_value());
    CHECK(gpu::hashImage(*reduced) != gpu::hashImage(*full)); // features[] says "clouds: reduced", and it is
    CHECK(gpu::hashImage(*reduced) != gpu::hashImage(*bare));
    auto row = rowOf(s);
    REQUIRE(row.has_value());
    CHECK(row->treatment == rendering::DraftTreatment::Reduced);
    CHECK(row->standIn.empty());

    // StandIn, on request: the flat layer, and its badge says what it does not do
    draft.overrides = others;
    draft.overrides.push_back({"clouds", rendering::DraftTreatment::StandIn});
    CHECK(r.setDraft(draft).empty());
    auto standIn = r.renderToImage(s, t, W, H);
    REQUIRE(standIn.has_value());
    row = rowOf(s);
    REQUIRE(row.has_value());
    CHECK(row->treatment == rendering::DraftTreatment::StandIn);
    CHECK(row->standIn == "stand-in, does not hide geometry below the deck; brightness approximate");
    CHECK(gpu::hashImage(*standIn) != gpu::hashImage(*full));
    CHECK(gpu::hashImage(*standIn) != gpu::hashImage(*bare));
    CHECK(gpu::hashImage(*standIn) != gpu::hashImage(*reduced));

    draft.overrides = others;
    draft.overrides.push_back({"clouds", rendering::DraftTreatment::Hidden});
    r.setDraft(draft);
    auto hidden = r.renderToImage(s, t, W, H);
    REQUIRE(hidden.has_value());
    CHECK(gpu::hashImage(*hidden) != gpu::hashImage(*standIn));
    CHECK(gpu::hashImage(*hidden) != gpu::hashImage(*full));
    // the stand-in was compiled at load and the ladder is uniforms: switching treatments created no pipeline
    CHECK(gpu::pipelineCompileProgress().started == compiledBefore);

    r.setDraft({});
    auto back = r.renderToImage(s, t, W, H);
    REQUIRE(back.has_value());
    CHECK(gpu::hashImage(*back) == gpu::hashImage(*full));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Layers: a hidden layer is not drawn in the Full view, the scene reports what it has, and clearing it gives the "
          "frame back exactly",
          "[gpu][renderer][draft][clouds][layers][adr2941]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 192, H = 108;
    const scene::Scene s = cloudScene();
    FrameTime t{};
    t.renderTime = 1.0;
    t.frameIndex = 30;
    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    auto full = r.renderToImage(s, t, W, H);
    REQUIRE(full.has_value());
    const std::vector<std::string> present = r.draftPresent(s);
    CHECK(std::find(present.begin(), present.end(), "clouds") != present.end());
    CHECK(std::find(present.begin(), present.end(), "water") == present.end()); // the scene has no water

    rendering::DraftRequest draft; // the Full view, with the clouds turned off
    draft.hidden = {"clouds"};
    CHECK(r.setDraft(draft).empty());
    CHECK(r.viewMode() == rendering::ViewMode::Full);
    CHECK(r.draftTreatment("clouds") == rendering::DraftTreatment::Hidden);
    CHECK(r.hiddenLayers() == std::vector<std::string>{"clouds"});
    auto without = r.renderToImage(s, t, W, H);
    REQUIRE(without.has_value());
    CHECK(gpu::hashImage(*without) != gpu::hashImage(*full));

    // a feature that cannot be hidden is reported and left drawn
    draft.hidden = {"crowd"};
    CHECK(r.setDraft(draft).size() == 1);
    CHECK(r.draftTreatment("crowd") == rendering::DraftTreatment::Full);

    r.setDraft({});
    auto back = r.renderToImage(s, t, W, H);
    REQUIRE(back.has_value());
    CHECK(gpu::hashImage(*back) == gpu::hashImage(*full));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Draft's clouds Reduced amortise the march: a quarter of the pixels, and a parked frame composites the cached "
          "result, re-marching one frame in eight; a moving clock always marches and Full never skips",
          "[gpu][renderer][draft][clouds][adr2380]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 192, H = 108;
    const scene::Scene s = cloudScene();
    FrameTime t{};
    t.renderTime = 1.0;
    t.frameIndex = 30;
    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());

    // Full: the same parked frame a dozen times marches every time
    for (int i = 0; i < 12; ++i) {
        REQUIRE(r.renderToImage(s, t, W, H).has_value());
        CHECK_FALSE(r.clouds().lastMarchSkipped());
    }
    CHECK_FALSE(r.effectiveQualitySettings().cloudAmortize);

    const std::uint64_t compiledBefore = gpu::pipelineCompileProgress().started;
    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    CHECK(r.setDraft(draft).empty());
    REQUIRE(r.draftTreatment("clouds") == rendering::DraftTreatment::Reduced);
    CHECK(r.effectiveQualitySettings().cloudAmortize);
    CHECK_FALSE(r.qualitySettings().cloudAmortize); // the request is kept as asked

    // parked: the first frame and eight more settle the march, then seven composite the cache, then one refreshes
    std::vector<bool> skipped;
    std::vector<std::uint64_t> hashes;
    for (int i = 0; i < 26; ++i) {
        auto img = r.renderToImage(s, t, W, H);
        REQUIRE(img.has_value());
        skipped.push_back(r.clouds().lastMarchSkipped());
        hashes.push_back(gpu::hashImage(*img));
    }
    for (int i = 0; i < 26; ++i) {
        const bool expected = i >= 9 && (i - 9) % 8 != 7;
        CHECK(skipped[static_cast<std::size_t>(i)] == expected);
    }
    // a composited cache is the frame it was cached from
    CHECK(hashes[9] == hashes[8]);
    CHECK(hashes[15] == hashes[8]);

    // a moving clock marches every frame
    for (int i = 0; i < 12; ++i) {
        t.renderTime += 1.0 / 30.0;
        ++t.frameIndex;
        REQUIRE(r.renderToImage(s, t, W, H).has_value());
        CHECK_FALSE(r.clouds().lastMarchSkipped());
    }
    // a cloud edit while parked is in the key: the next frame marches
    for (int i = 0; i < 10; ++i) {
        REQUIRE(r.renderToImage(s, t, W, H).has_value());
    }
    REQUIRE(r.clouds().lastMarchSkipped());
    scene::Scene edited = s;
    edited.clouds.sea.coverage = 0.4f;
    REQUIRE(r.renderToImage(edited, t, W, H).has_value());
    CHECK_FALSE(r.clouds().lastMarchSkipped());
    // the half-resolution targets and the skip are sizes and branches: nothing was compiled
    CHECK(gpu::pipelineCompileProgress().started == compiledBefore);

    // back in Full: marching again, and the frame a renderer that never entered Draft draws
    r.setDraft({});
    CHECK_FALSE(r.effectiveQualitySettings().cloudAmortize);
    for (int i = 0; i < 10; ++i) {
        REQUIRE(r.renderToImage(s, t, W, H).has_value());
        CHECK_FALSE(r.clouds().lastMarchSkipped());
    }
    auto back = r.renderToImage(s, t, W, H);
    REQUIRE(back.has_value());
    rendering::SceneRenderer fresh(*ctx, shaders);
    REQUIRE(fresh.init().has_value());
    auto ref = fresh.renderToImage(s, t, W, H);
    REQUIRE(ref.has_value());
    CHECK(gpu::hashImage(*back) == gpu::hashImage(*ref));
    CHECK(ctx->errorCount() == 0);
}

// ---- A7 on the crowd: the Crowd Lab's navigated agents are ordinary glTF nodes, flattened to entities on a rig, so the
// crowd's Draft treatment must take their shadows away (and say so) without touching what the crowd simulates.
#include "assets/asset_registry.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "signals/signal_bus.hpp"

#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>

TEST_CASE("the crowd's Draft treatment removes the Crowd Lab agents' shadows and reports it",
          "[gpu][renderer][draft][crowd][adr2201]") {
    const fs::path lab = fs::path(AVGEN_SOURCE_DIR) / "examples" / "labs" / "crowd";
    if (!fs::is_regular_file(fs::path(AVGEN_SOURCE_DIR) / "assets" / "imported" / "alien.gltf")) {
        SKIP("the crowd lab's cast is not linked into this checkout (tools/link-worktree-assets.sh)");
    }
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SOURCE_DIR) / "shaders"});
    std::ifstream in(lab / "e01-flat-plaza.scene.json");
    nlohmann::json doc = nlohmann::json::parse(in);
    assets::AssetRegistry registry{lab};
    auto loaded = scene::Composition::fromJson(doc, registry);
    REQUIRE(loaded.has_value());
    auto composition = std::move(*loaded);
    params::ParameterSet parameters;
    params::Modulator modulator;
    composition->attach(parameters, modulator);
    composition->setViewport(320, 180);
    REQUIRE_FALSE(composition->navigatedCrowd().empty());
    signals::SignalBus bus;
    FrameTime t{};
    for (int f = 0; f <= 120; ++f) { // two seconds of walking
        t.frameIndex = static_cast<std::uint64_t>(f);
        t.renderTime = f / 60.0;
        t.deltaTime = 1.0 / 60.0;
        parameters.resetFinals();
        composition->updateBehaviour(t, bus);
        composition->update(t);
    }
    scene::Scene s = composition->scene();
    for (auto& light : s.lights) {
        light.castsShadow = true;
    }
    std::size_t onRig = 0;
    for (const auto& e : s.entities) {
        if (e.rig != scene::kInvalidRig && e.castsShadow && e.importance != scene::Importance::Hero) {
            ++onRig;
        }
    }
    REQUIRE(onRig > 0);
    const std::vector<glm::vec2> before(composition->navigatedCrowd().state().pos.begin(),
                                        composition->navigatedCrowd().state().pos.end());

    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    auto full = r.renderToImage(s, t, 320, 180);
    REQUIRE(full.has_value());
    const std::uint32_t all = r.stats().shadowCasters;

    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    draft.overrides = {{"shadows", rendering::DraftTreatment::Full}, {"volume", rendering::DraftTreatment::Full},
                       {"motionBlurDof", rendering::DraftTreatment::Full},
                       {"volumetricLight", rendering::DraftTreatment::Full}}; // the crowd's treatment alone
    r.setDraft(draft);
    auto inDraft = r.renderToImage(s, t, 320, 180);
    REQUIRE(inDraft.has_value());
    INFO("casters full " << all << ", draft " << r.stats().shadowCasters << ", agent entities on a rig " << onRig);
    CHECK(r.stats().shadowCasters + onRig <= all);              // every crowd caster left the shadow views
    CHECK(gpu::hashImage(*inDraft) != gpu::hashImage(*full)); // the picture says so
    const auto state = r.draftState(s);
    CHECK(std::any_of(state.begin(), state.end(), [](const auto& f) {
        return f.feature == "crowd" && f.treatment == rendering::DraftTreatment::Reduced;
    }));
    // and nothing the crowd simulates moved: rendering in Draft does not step or touch the crowd
    const auto& after = composition->navigatedCrowd().state().pos;
    REQUIRE(after.size() == before.size());
    CHECK(std::equal(before.begin(), before.end(), after.begin()));
    CHECK(ctx->errorCount() == 0);
}

// ---- A7 on volumetric lighting: Reduced is the Preview tier's froxel grid, a ceiling on the frame's settings; the
// Volumetric Lab's dense-atmosphere case draws differently and says so, and Full gives the frame back.
TEST_CASE("volumetric light's Draft treatment draws the preview grid and reports it",
          "[gpu][renderer][draft][volumetric][adr2200]") {
    const fs::path lab = fs::path(AVGEN_SOURCE_DIR) / "examples" / "labs" / "volumetric";
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SOURCE_DIR) / "shaders"});
    std::ifstream in(lab / "e02-dense-atmosphere.scene.json");
    nlohmann::json doc = nlohmann::json::parse(in);
    assets::AssetRegistry registry{lab};
    auto loaded = scene::Composition::fromJson(doc, registry);
    REQUIRE(loaded.has_value());
    auto composition = std::move(*loaded);
    params::ParameterSet parameters;
    params::Modulator modulator;
    composition->attach(parameters, modulator);
    composition->setViewport(320, 180);
    signals::SignalBus bus;
    FrameTime t{};
    parameters.resetFinals();
    composition->updateBehaviour(t, bus);
    composition->update(t);
    const scene::Scene s = composition->scene();
    REQUIRE(rendering::VolumetricLightRenderer::active(s));

    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    r.setQualitySettings(rendering::QualitySettings::forTier(rendering::QualityTier::High));
    auto full = r.renderToImage(s, t, 320, 180);
    REQUIRE(full.has_value());

    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    draft.overrides = {{"shadows", rendering::DraftTreatment::Full}, {"volume", rendering::DraftTreatment::Full},
                       {"motionBlurDof", rendering::DraftTreatment::Full}}; // volumetric light's treatment alone
    CHECK(r.setDraft(draft).empty());
    CHECK(r.draftTreatment("volumetricLight") == rendering::DraftTreatment::Reduced);
    const rendering::QualitySettings& eff = r.effectiveQualitySettings();
    CHECK(eff.volumetricLightTile >= 24.0f);
    CHECK(eff.volumetricLightSlices <= 32u);
    CHECK(eff.volumetricLightSubsamples == 1u);
    auto reduced = r.renderToImage(s, t, 320, 180);
    REQUIRE(reduced.has_value());
    CHECK(gpu::hashImage(*reduced) != gpu::hashImage(*full)); // the picture says so
    const auto state = r.draftState(s);
    const auto row =
        std::find_if(state.begin(), state.end(), [](const auto& f) { return f.feature == "volumetricLight"; });
    REQUIRE(row != state.end());
    CHECK(row->treatment == rendering::DraftTreatment::Reduced);
    CHECK(row->detail == "preview grid");

    // Full for it alone: the row goes and the frame is the High one again
    draft.overrides.push_back({"volumetricLight", rendering::DraftTreatment::Full});
    r.setDraft(draft);
    const auto none = r.draftState(s);
    CHECK(std::none_of(none.begin(), none.end(), [](const auto& f) { return f.feature == "volumetricLight"; }));

    // the volume's StandIn beside the froxel apply: the march goes, the grid's air is still composited (the frame is
    // not the one with volumetric lighting off), and Full is the frame again
    draft.overrides = {{"shadows", rendering::DraftTreatment::Full}, {"volume", rendering::DraftTreatment::StandIn},
                       {"motionBlurDof", rendering::DraftTreatment::Full},
                       {"volumetricLight", rendering::DraftTreatment::Full}};
    CHECK(r.setDraft(draft).empty());
    auto standIn = r.renderToImage(s, t, 320, 180);
    REQUIRE(standIn.has_value());
    CHECK(r.stats().volume.steps == 0u); // no march
    scene::Scene off = s;
    off.environment.volumetricLight.enabled = false;
    auto standInNoGrid = r.renderToImage(off, t, 320, 180);
    REQUIRE(standInNoGrid.has_value());
    CHECK(gpu::hashImage(*standIn) != gpu::hashImage(*standInNoGrid));
    r.setDraft({});
    auto back = r.renderToImage(s, t, 320, 180);
    REQUIRE(back.has_value());
    CHECK(gpu::hashImage(*back) == gpu::hashImage(*full));
    CHECK(ctx->errorCount() == 0);
}

namespace {

// a UV sphere of `rings` x `segments`, wound outward (a plain material back-face culls an inward one to black): enough triangles that the LOD chain has something to take away
std::shared_ptr<scene::MeshData> sphereMesh(int rings, int segments) {
    auto m = std::make_shared<scene::MeshData>();
    m->name = "sphere";
    for (int r = 0; r <= rings; ++r) {
        const float v = static_cast<float>(r) / static_cast<float>(rings);
        const float phi = v * 3.14159265f;
        for (int s = 0; s <= segments; ++s) {
            const float u = static_cast<float>(s) / static_cast<float>(segments);
            const float theta = u * 6.2831853f;
            const glm::vec3 n(std::sin(phi) * std::cos(theta), std::cos(phi), std::sin(phi) * std::sin(theta));
            m->vertices.push_back({n, n, {u, v}});
        }
    }
    for (int r = 0; r < rings; ++r) {
        for (int s = 0; s < segments; ++s) {
            const auto a = static_cast<std::uint32_t>(r * (segments + 1) + s);
            const auto b = a + static_cast<std::uint32_t>(segments + 1);
            m->indices.insert(m->indices.end(), {a, a + 1, b, a + 1, b + 1, b}); // counter-clockwise seen from outside: front faces outward
        }
    }
    return m;
}

// pixels with any colour channel above a hair over black: what a plain sphere has to cover, so spheres that
// back-face cull to black fail loudly instead of leaving the comparisons to the one double-sided object
std::size_t litPixels(const gpu::Image8& img) {
    std::size_t n = 0;
    for (std::size_t k = 0; k + 3 < img.rgba.size(); k += 4) {
        n += (img.rgba[k] > 8 || img.rgba[k + 1] > 8 || img.rgba[k + 2] > 8) ? 1u : 0u;
    }
    return n;
}

scene::ProceduralGeometry sphereAt(const std::shared_ptr<scene::MeshData>& mesh, const std::string& name,
                                   glm::vec3 position) {
    scene::ProceduralGeometry g;
    g.name = name;
    g.source.kind = scene::PrimitiveKind::Mesh;
    g.source.asset = "sphere.glb";
    g.source.assetMesh = mesh;
    g.meshHash = 0x2421ull;
    g.structureVersion = 1;
    g.material.baseColor = {0.7f, 0.7f, 0.8f};
    g.material.roughness = 0.6f;
    scene::InstanceRecord r{};
    r.position = glm::vec4(position, 1.0f);
    r.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
    r.scale = {1.0f, 1.0f, 1.0f, 0.0f};
    r.random = {0.25f, 0.5f, 0.75f, 0.125f};
    r.color = {1.0f, 1.0f, 1.0f, 0.0f};
    g.instances.push_back(r);
    return g;
}

} // namespace

TEST_CASE("Draft's city Reduced draws a simplified level by distance and nothing out of view; Full never does",
          "[gpu][renderer][draft][city][adr2421]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 192, H = 108;
    scene::Scene s;
    s.environment.backgroundColor = {0.0f, 0.0f, 0.0f};
    s.environment.showSkybox = false;
    s.camera.position = {0.0f, 0.0f, 0.0f};
    s.camera.target = {0.0f, 0.0f, -1.0f};
    s.camera.fovYRadians = 0.87f;
    s.camera.nearPlane = 0.1f;
    s.camera.farPlane = 500.0f;
    scene::PunctualLight key;
    key.direction = glm::normalize(glm::vec3(-0.3f, -0.55f, -0.75f));
    key.intensity = 4.0f;
    s.addLight(key);
    const auto mesh = sphereMesh(24, 48); // 2,304 triangles
    s.procedurals.push_back(sphereAt(mesh, "near", {-0.6f, 0.0f, -2.0f}));
    s.procedurals.push_back(sphereAt(mesh, "mid", {0.0f, 0.0f, -10.0f}));
    s.procedurals.push_back(sphereAt(mesh, "far", {0.5f, 0.0f, -40.0f}));
    s.procedurals.push_back(sphereAt(mesh, "behind", {0.0f, 0.0f, 30.0f}));
    FrameTime t{};
    t.renderTime = 1.0;

    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    auto full = r.renderToImage(s, t, W, H);
    REQUIRE(full.has_value());
    const auto fullStats = r.stats().procedural;
    // the plain spheres are seen (12,038 lit pixels measured of 20,736), not culled to black
    INFO("lit pixels " << litPixels(*full));
    CHECK(litPixels(*full) >= 6000);
    CHECK(fullStats.draftCityObjects == 0);
    CHECK(fullStats.draftCityCulled == 0);
    CHECK_FALSE(r.effectiveQualitySettings().cityDraft);

    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    CHECK(r.setDraft(draft).empty());
    REQUIRE(r.draftTreatment("city") == rendering::DraftTreatment::Reduced);
    CHECK(r.effectiveQualitySettings().cityDraft);
    CHECK_FALSE(r.qualitySettings().cityDraft); // the request is kept as asked
    auto drafted = r.renderToImage(s, t, W, H);
    REQUIRE(drafted.has_value());
    const auto d = r.stats().procedural;
    CHECK(d.draftCityObjects == 4);
    CHECK(d.draftCityCulled == 1);      // the one behind the camera
    CHECK(d.draftCityLevels[0] == 1);   // "mid" at level 1
    CHECK(d.draftCityLevels[1] == 1);   // "far" at level 2
    CHECK(d.submittedCamera.triangles < fullStats.submittedCamera.triangles);
    CHECK(d.submittedCamera.draws < fullStats.submittedCamera.draws); // the culled one is not drawn
    CHECK(d.indirectDraws == 0);                                      // direct draws: no cull pass, no dispatch
    CHECK(d.cullDispatches == 0);
    // the city is listed as a Draft treatment, with what it does
    const auto rows = r.draftState(s);
    CHECK(std::any_of(rows.begin(), rows.end(), [](const rendering::DraftFeatureState& f) { return f.feature == "city"; }));

    // an override back to Full is the Full picture exactly
    draft.overrides.emplace_back("city", rendering::DraftTreatment::Full);
    CHECK(r.setDraft(draft).empty());
    CHECK_FALSE(r.effectiveQualitySettings().cityDraft);
    auto overridden = r.renderToImage(s, t, W, H);
    REQUIRE(overridden.has_value());
    CHECK(r.stats().procedural.draftCityObjects == 0);

    // and Full again is the frame the renderer drew before it ever heard of Draft
    r.setDraft({});
    auto back = r.renderToImage(s, t, W, H);
    REQUIRE(back.has_value());
    CHECK(gpu::hashImage(*back) == gpu::hashImage(*full));
    CHECK(r.stats().procedural.submittedCamera.triangles == fullStats.submittedCamera.triangles);
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Draft's city batch draws what the unbatched Draft city draws, in fewer draws, shadows included; Full never "
          "batches",
          "[gpu][renderer][draft][city][adr2510]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 192, H = 108;
    scene::Scene s;
    s.environment.backgroundColor = {0.0f, 0.0f, 0.0f};
    s.environment.showSkybox = false;
    s.camera.position = {0.0f, 1.5f, 0.0f};
    s.camera.target = {0.0f, 0.0f, -8.0f};
    s.camera.fovYRadians = 0.87f;
    s.camera.nearPlane = 0.1f;
    s.camera.farPlane = 500.0f;
    scene::PunctualLight key;
    key.direction = glm::normalize(glm::vec3(-0.3f, -0.8f, -0.4f));
    key.intensity = 4.0f;
    key.castsShadow = true;
    s.addLight(key);
    const auto mesh = sphereMesh(24, 48);
    // a ground the spheres shadow (a box primitive: not a Draft city object, drawn the ordinary way)
    scene::ProceduralGeometry ground;
    ground.name = "ground";
    ground.source.kind = scene::PrimitiveKind::Box;
    ground.structureVersion = 1;
    ground.material.baseColor = {0.8f, 0.8f, 0.8f};
    scene::InstanceRecord g{};
    g.position = {0.0f, -1.0f, -8.0f, 1.0f};
    g.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
    g.scale = {20.0f, 0.1f, 20.0f, 0.0f};
    g.color = {1.0f, 1.0f, 1.0f, 0.0f};
    ground.instances.push_back(g);
    s.procedurals.push_back(ground);
    // two spheres that share a mesh and a material (one run), one with three records, one two-sided and tinted
    s.procedurals.push_back(sphereAt(mesh, "a", {-1.2f, 0.0f, -4.0f}));
    s.procedurals.push_back(sphereAt(mesh, "b", {1.2f, 0.0f, -4.0f}));
    auto many = sphereAt(mesh, "many", {-3.0f, 0.0f, -12.0f});
    for (int k = 1; k < 3; ++k) {
        scene::InstanceRecord r = many.instances.front();
        r.position.x += 3.0f * static_cast<float>(k);
        r.color = {0.6f + 0.2f * static_cast<float>(k), 0.8f, 1.0f, static_cast<float>(k)};
        many.instances.push_back(r);
    }
    many.structureVersion = 2;
    s.procedurals.push_back(many);
    auto tinted = sphereAt(mesh, "tinted", {0.0f, 0.5f, -30.0f});
    tinted.material.baseColor = {0.9f, 0.3f, 0.2f};
    tinted.material.emissiveColor = {0.2f, 0.05f, 0.0f};
    tinted.material.emissiveIntensity = 2.0f;
    tinted.material.doubleSided = true;
    s.procedurals.push_back(tinted);
    for (auto& p : s.procedurals) {
        p.castsShadow = true;
    }
    FrameTime t{};
    t.renderTime = 1.0;

    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    auto full = r.renderToImage(s, t, W, H);
    REQUIRE(full.has_value());
    CHECK(r.stats().procedural.draftCityBatched == 0);
    {
        // the plain spheres alone (no ground, no double-sided one): they must be seen, not culled to black
        scene::Scene plain = s;
        plain.procedurals.erase(std::remove_if(plain.procedurals.begin(), plain.procedurals.end(),
                                               [](const scene::ProceduralGeometry& p) {
                                                   return p.name == "ground" || p.name == "tinted";
                                               }),
                                plain.procedurals.end());
        auto only = r.renderToImage(plain, t, W, H);
        REQUIRE(only.has_value());
        INFO("plain lit pixels " << litPixels(*only)); // 6,030 measured of 20,736
        CHECK(litPixels(*only) >= 3000);
    }

    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    CHECK(r.setDraft(draft).empty());
    // the batch off: the Draft city as ADR-2421 draws it
    r.procedurals().setDraftCityBatch(false);
    auto unbatched = r.renderToImage(s, t, W, H);
    REQUIRE(unbatched.has_value());
    const auto u = r.stats().procedural;
    CHECK(u.draftCityBatched == 0);
    CHECK(u.draftCityObjects == 4);

    // the batch on: its pipelines are compiled on Dawn's workers (about 20 s cold), so the first frames draw
    // unbatched; wait on the clock, pumping events, as the compiled-materials tests do
    r.procedurals().setDraftCityBatch(true);
    std::optional<gpu::Image8> batched;
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(180)) {
        auto img = r.renderToImage(s, t, W, H);
        REQUIRE(img.has_value());
        if (r.stats().procedural.draftCityBatched > 0) {
            batched = std::move(*img);
            break;
        }
        ctx->processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(batched.has_value());
    const auto b = r.stats().procedural;
    CHECK(b.draftCityBatched == 4);                        // every sphere
    CHECK(b.drawCalls < u.drawCalls);                      // "a" and "b" share a run, and "many" is one draw
    CHECK(b.submittedCamera.triangles == u.submittedCamera.triangles); // the same levels
    CHECK(b.submittedShadow.triangles == u.submittedShadow.triangles); // and the same casters
    // the picture is the unbatched Draft picture: the same chain, the same object slots
    REQUIRE(batched->width == unbatched->width);
    std::size_t differing = 0;
    int worst = 0;
    for (std::size_t k = 0; k < batched->rgba.size(); ++k) {
        const int dlt = std::abs(static_cast<int>(batched->rgba[k]) - static_cast<int>(unbatched->rgba[k]));
        worst = std::max(worst, dlt);
        differing += dlt > 0 ? 1u : 0u;
    }
    INFO("differing channels " << differing << ", worst " << worst);
    CHECK(worst <= 2);
    CHECK(differing * 1000 <= batched->rgba.size()); // at most 0.1% of channels, by a step or two

    // Full: never batched, and the frame the renderer drew before Draft
    r.setDraft({});
    auto back = r.renderToImage(s, t, W, H);
    REQUIRE(back.has_value());
    CHECK(r.stats().procedural.draftCityBatched == 0);
    CHECK(gpu::hashImage(*back) == gpu::hashImage(*full));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Draft's city lights shade the city at ReducedLights over rank-ordered froxels; the arm and Full leave it as "
          "it was",
          "[gpu][renderer][draft][city][adr2515]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 192, H = 108;
    scene::Scene s;
    s.environment.backgroundColor = {0.0f, 0.0f, 0.0f};
    s.environment.showSkybox = false;
    s.camera.position = {0.0f, 1.0f, 0.0f};
    s.camera.target = {0.0f, 0.0f, -6.0f};
    s.camera.fovYRadians = 0.87f;
    s.camera.nearPlane = 0.1f;
    s.camera.farPlane = 200.0f;
    const auto mesh = sphereMesh(24, 48); // wound outward, so the spheres show
    s.procedurals.push_back(sphereAt(mesh, "left", {-1.2f, 0.0f, -6.0f}));
    s.procedurals.push_back(sphereAt(mesh, "right", {1.2f, 0.0f, -6.0f}));
    // Twelve coloured local lights about the pair, more than the ReducedLights budget, the brightest last in the buffer
    // (index order would cap it away; rank order keeps it first).
    for (int n = 0; n < 12; ++n) {
        const float a = static_cast<float>(n) / 12.0f * 6.2831853f;
        scene::PunctualLight l;
        l.name = "ring" + std::to_string(n);
        l.type = scene::PunctualLight::Type::Point;
        l.position = {2.2f * std::cos(a), 1.2f, -6.0f + 2.2f * std::sin(a)};
        l.color = {0.5f + 0.5f * std::cos(a), 0.5f + 0.5f * std::sin(a), 0.6f};
        l.intensity = 20.0f + (n == 11 ? 400.0f : 0.0f);
        l.range = 12.0f;
        s.addLight(l);
    }
    FrameTime t{};
    t.renderTime = 1.0;

    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    // A ReducedLights budget well under the ring, so the cap has lights to drop (a light's influence radius follows its
    // intensity, so how many reach a froxel is not simply all twelve).
    rendering::QualitySettings q = rendering::QualitySettings::forTier(rendering::QualityTier::Realtime);
    q.reducedTierLocalLights = 2;
    r.setQualitySettings(q);
    // The procedural pipelines (and in Draft the batch's) compile on Dawn's workers, so the first frames do not draw
    // the spheres at all: render on the clock, pumping events, until the frame shows them (and the batch, if asked).
    const auto settle = [&](bool batched) -> std::optional<gpu::Image8> {
        const auto begin = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - begin < std::chrono::seconds(180)) {
            auto img = r.renderToImage(s, t, W, H);
            if (!img.has_value()) {
                return std::nullopt;
            }
            bool shown = false;
            for (std::size_t k = 0; k < img->rgba.size() && !shown; k += 4) {
                shown = (img->rgba[k] | img->rgba[k + 1] | img->rgba[k + 2]) != 0;
            }
            if (shown && (!batched || r.stats().procedural.draftCityBatched == 2)) {
                return std::move(*img);
            }
            ctx->processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return std::nullopt;
    };
    auto full = settle(false);
    REQUIRE(full.has_value());
    CHECK(r.stats().procedural.draftCityReducedLights == 0);
    CHECK_FALSE(r.stats().clusterRankOrder);

    rendering::DraftRequest draft;
    draft.mode = rendering::ViewMode::Draft;
    CHECK(r.setDraft(draft).empty());
    // the arm off: the Draft city lit as ADR-2421 left it
    r.setDraftCityLights(false);
    auto plain = settle(true);
    REQUIRE(plain.has_value());
    CHECK(r.stats().procedural.draftCityObjects == 2);
    CHECK(r.stats().procedural.draftCityReducedLights == 0);
    CHECK_FALSE(r.stats().clusterRankOrder);

    // on (the default): both spheres at ReducedLights, the lists best first, and the picture changed by the cap
    r.setDraftCityLights(true);
    auto lit = settle(true);
    REQUIRE(lit.has_value());
    CHECK(r.stats().procedural.draftCityReducedLights == 2);
    CHECK(r.stats().clusterRankOrder);
    REQUIRE(lit->rgba.size() == plain->rgba.size());
    std::size_t differing = 0;
    for (std::size_t k = 0; k < lit->rgba.size(); ++k) {
        differing += lit->rgba[k] != plain->rgba[k] ? 1u : 0u;
    }
    INFO("channels the tier changed " << differing);
    CHECK(differing > 0);

    // Full: no tier, index order, and the frame drawn before Draft
    r.setDraft({});
    auto back = settle(false);
    REQUIRE(back.has_value());
    CHECK(r.stats().procedural.draftCityReducedLights == 0);
    CHECK_FALSE(r.stats().clusterRankOrder);
    CHECK(gpu::hashImage(*back) == gpu::hashImage(*full));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("A frame split across command buffers is the frame a single buffer draws (ADR-2445)",
          "[gpu][renderer][submission][adr2445]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 192, H = 108;
    const scene::Scene s = cloudScene();
    FrameTime t{};
    t.renderTime = 1.0;
    t.frameIndex = 30;
    rendering::SceneRenderer whole(*ctx, shaders);
    REQUIRE(whole.init().has_value());
    auto a = whole.renderToImage(s, t, W, H);
    REQUIRE(a.has_value());
    CHECK(whole.frameSubmissions() == 0);

    rendering::SceneRenderer split(*ctx, shaders);
    REQUIRE(split.init().has_value());
    split.setSplitSubmissions(true);
    // the wiring: the call reaches the budget the march reads, and a whole frame's stays the default
    CHECK(split.clouds().marchUnitsPerSubmit() == rendering::kCloudMarchUnitsPerSubmitOffline);
    CHECK(whole.clouds().marchUnitsPerSubmit() == rendering::kCloudMarchUnitsPerSubmit);
    // the offline budget is finer than the default (the march is the longest buffer); force it fine enough that this
    // small march is several bands, so the split frame is proved against the whole one with the march itself cut
    // (this scene marches at half resolution, 64 steps, 4 light taps: 96 x 54 pixels x 64 x 5 units)
    const std::uint64_t marchUnits = std::uint64_t{W / 2} * (H / 2) * 64 * 5;
    split.clouds().setMarchUnitsPerSubmit(marchUnits / 4 + 1);
    auto b = split.renderToImage(s, t, W, H);
    REQUIRE(b.has_value());
    CHECK(split.clouds().lastMarchBands() == 4);
    CHECK(split.frameSubmissions() == 6); // the six split points before the last buffer
    CHECK(gpu::hashImage(*b) == gpu::hashImage(*a));
    // and again: the history the split frame leaves is the one a whole frame leaves
    t.renderTime += 1.0 / 30.0;
    ++t.frameIndex;
    auto a2 = whole.renderToImage(s, t, W, H);
    auto b2 = split.renderToImage(s, t, W, H);
    REQUIRE(a2.has_value());
    REQUIRE(b2.has_value());
    CHECK(gpu::hashImage(*b2) == gpu::hashImage(*a2));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a march cut to a time is the march cut to a budget (ADR-2710)", "[gpu][renderer][clouds][adr2710]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    constexpr std::uint32_t W = 192, H = 108;
    const scene::Scene s = cloudScene();
    FrameTime t{};
    t.renderTime = 1.0;
    t.frameIndex = 30;
    rendering::SceneRenderer budget(*ctx, shaders);
    REQUIRE(budget.init().has_value());
    budget.setSplitSubmissions(true);
    budget.clouds().setMarchBandTargetMs(0.0); // the budget alone
    rendering::SceneRenderer timed(*ctx, shaders);
    REQUIRE(timed.init().has_value());
    timed.setSplitSubmissions(true);
    CHECK(timed.clouds().marchBandMs() == 0.0);
    auto a = budget.renderToImage(s, t, W, H);
    auto b = timed.renderToImage(s, t, W, H);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    CHECK(gpu::hashImage(*b) == gpu::hashImage(*a));
    CHECK(timed.clouds().lastMarchBands() >= budget.clouds().lastMarchBands());
    CHECK(timed.clouds().marchBandMs() > 0.0); // a band was timed
    // a target no band can meet cuts the next frame to as many bands as the march has rows, and the picture is the same
    timed.clouds().setMarchBandTargetMs(1.0e-6);
    t.renderTime += 1.0 / 30.0;
    ++t.frameIndex;
    auto a2 = budget.renderToImage(s, t, W, H);
    auto b2 = timed.renderToImage(s, t, W, H);
    REQUIRE(a2.has_value());
    REQUIRE(b2.has_value());
    CHECK(timed.clouds().lastMarchBands() == H / 2);
    CHECK(gpu::hashImage(*b2) == gpu::hashImage(*a2));
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("an offline march is cut finer than a live one (ADR-2445)", "[renderer][clouds][adr2445]") {
    using rendering::cloudMarchBands;
    // a 960x540 march of 128 steps and 6 taps (a cold or pre-roll frame): one band at the default budget, four at the
    // offline one (each about 75 ms at the rate ADR-2131 measured). ADR-2472: a steady frame's 480x270 march is ONE band
    // there (two at the 2^26 budget of ADR-2445, which cost a Neon Dreams bench frame about 50 ms of GPU time).
    CHECK(cloudMarchBands(960, 540, 128, 6) == 1);
    CHECK(cloudMarchBands(960, 540, 128, 6, rendering::kCloudMarchUnitsPerSubmitOffline) == 4);
    CHECK(cloudMarchBands(480, 270, 128, 6, rendering::kCloudMarchUnitsPerSubmitOffline) == 1);
}

namespace {

// The grade's gain keyed in time: each pair is (seconds, gain on all three channels). Gain 0 is a frame of colour zero
// whatever the scene holds (an empty scene here is a lit sky), which is what a cut to black ends on.
// A track binds to its parameter when a project loads, so the keyed engine is saved and loaded back before it is used.
std::unique_ptr<app::Engine> engineWithGain(const fs::path& dir, const char* name,
                                            std::initializer_list<std::pair<double, float>> keys, float grain = 0.0f,
                                            float dither = 0.0f) {
    fs::create_directories(dir);
    const fs::path file = dir / (std::string(name) + ".json");
    {
        app::Engine authored(app::EngineMode::Offline);
        params::Track track;
        track.target = "post/grade/gain";
        for (const auto& [time, gain] : keys) {
            track.addKey(params::Key{time, {gain, gain, gain, 0.0f}});
        }
        authored.timeline().addTrack(track);
        const auto constant = [&](const char* target, float value) {
            params::Track t; // ADR-2471: the output stage's noise, held for the whole run
            t.target = target;
            t.addKey(params::Key{0.0, {value, value, value, 0.0f}});
            authored.timeline().addTrack(t);
        };
        if (grain > 0.0f) {
            constant("post/output/grain", grain);
        }
        if (dither > 0.0f) {
            constant("post/output/dither", dither);
        }
        REQUIRE(authored.saveProject(file).has_value());
    }
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    REQUIRE(engine->loadProject(file).has_value());
    return engine;
}

app::RenderSettings blackTestSettings(app::Engine& engine, const fs::path& out, double endSeconds) {
    app::RenderSettings settings = engine.renderSettings();
    settings.width = 96;
    settings.height = 54;
    settings.fps = 12.0;
    settings.startSeconds = 0.0;
    settings.endSeconds = endSeconds;
    settings.output = app::RenderOutput::PngSequence;
    settings.outputPath = out.string();
    return settings;
}

std::uint32_t maxChannel(const scene::TextureData& image) {
    std::uint32_t peak = 0;
    for (std::size_t i = 0; i + 3 < image.data.size(); i += 4) {
        peak = std::max<std::uint32_t>(peak, std::max({image.data[i], image.data[i + 1], image.data[i + 2]}));
    }
    return peak;
}

} // namespace

TEST_CASE("a render whose frames all come back black fails and names it (ADR-2445)",
          "[gpu][renderer][submission][adr2445]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const auto dir = fs::temp_directory_path() / "avgen_adr2445_black";
    fs::remove_all(dir);
    const auto run = [&](bool dark, const char* name) {
        auto engine = engineWithGain(dir, name, {{0.0, dark ? 0.0f : 1.0f}});
        app::RenderSettings settings = blackTestSettings(*engine, dir / name, 0.25);
        app::RenderJob job(*ctx, shaders, std::move(engine), settings, fs::path("."));
        REQUIRE(job.start().has_value());
        const auto ran = job.run();
        return std::pair{ran.has_value() && job.progress().error.empty(), job.progress().error};
    };
    // the control first: with no gain key the empty scene is a lit sky and the render succeeds
    const auto [okLit, errLit] = run(false, "lit");
    CHECK(okLit);
    CHECK(errLit.empty());
    const auto litFrame = assets::loadImage((dir / "lit" / "frame_000000.png").string(), false);
    REQUIRE(litFrame.has_value());
    INFO("the lit control's peak channel: " << maxChannel(*litFrame));
    CHECK(maxChannel(*litFrame) > 8);
    const auto [okBlack, errBlack] = run(true, "black");
    CHECK_FALSE(okBlack);
    CHECK(errBlack.find("entirely black") != std::string::npos);
    fs::remove_all(dir);
}

TEST_CASE("a scripted cut to black renders successfully (ADR-2445)", "[gpu][renderer][submission][adr2445]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const auto dir = fs::temp_directory_path() / "avgen_adr2445_cut";
    fs::remove_all(dir);
    // lit for the first 0.17 s, then a hard cut: frames 0-2 lit, frames 3-5 black
    auto engine = engineWithGain(dir, "cut", {{0.0, 1.0f}, {0.17, 1.0f}, {0.171, 0.0f}});
    app::RenderSettings settings = blackTestSettings(*engine, dir / "frames", 0.5);
    app::RenderJob job(*ctx, shaders, std::move(engine), settings, fs::path("."));
    REQUIRE(job.start().has_value());
    const auto ran = job.run();
    CHECK(ran.has_value());
    CHECK(job.progress().error.empty());
    CHECK(job.progress().framesWritten == job.progress().framesReadBack);
    CHECK(job.progress().framesWritten >= 5);
    // the premise: the frames after the cut really are black (peak channel 0), and the first is not
    const auto lastFrame = assets::loadImage((dir / "frames" / "frame_000005.png").string(), false);
    const auto firstFrame = assets::loadImage((dir / "frames" / "frame_000000.png").string(), false);
    REQUIRE(lastFrame.has_value());
    REQUIRE(firstFrame.has_value());
    INFO("peak channel after the cut: " << maxChannel(*lastFrame) << ", before: " << maxChannel(*firstFrame));
    CHECK(gpu::isBlackFrame(lastFrame->width, lastFrame->height, lastFrame->data));
    CHECK_FALSE(gpu::isBlackFrame(firstFrame->width, firstFrame->height, firstFrame->data));
    fs::remove_all(dir);
}

TEST_CASE("grain and dither over frames the scene never drew still fail the render (ADR-2471)",
          "[gpu][renderer][submission][adr2445][adr2471]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const auto dir = fs::temp_directory_path() / "avgen_adr2471_grain";
    fs::remove_all(dir);
    // gain 0 all run, grain on top (the ray tracing evaluation's three silent black frames): not exactly zero, still black
    auto engine = engineWithGain(dir, "grain", {{0.0, 0.0f}}, 0.1f, 1.0f);
    app::RenderSettings settings = blackTestSettings(*engine, dir / "grain", 0.25);
    app::RenderJob job(*ctx, shaders, std::move(engine), settings, fs::path("."));
    REQUIRE(job.start().has_value());
    const auto ran = job.run();
    CHECK((!ran.has_value() || !job.progress().error.empty()));
    CHECK(job.progress().error.find("entirely black") != std::string::npos);
    const auto f = assets::loadImage((dir / "grain" / "frame_000000.png").string(), false);
    REQUIRE(f.has_value());
    INFO("peak channel of the grain-over-black frame: " << maxChannel(*f));
    CHECK(maxChannel(*f) > 0); // the premise
    CHECK_FALSE(gpu::isBlackFrame(f->width, f->height, f->data)); // the exact-zero test missed it
    CHECK(gpu::isBlackFrame(f->width, f->height, f->data, gpu::noiseCeiling8(0.1f, 1.0f)));
    fs::remove_all(dir);
}

TEST_CASE("a fade in from black under grain renders successfully (ADR-2471)", "[gpu][renderer][submission][adr2445][adr2471]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const auto dir = fs::temp_directory_path() / "avgen_adr2471_fade";
    fs::remove_all(dir);
    // Neon Dreams' shape: grade gain 0 at t=0 rising to 1, grain on top; a black start is not a failure
    auto engine = engineWithGain(dir, "fade", {{0.0, 0.0f}, {0.25, 1.0f}}, 0.1f, 1.0f);
    app::RenderSettings settings = blackTestSettings(*engine, dir / "frames", 0.5);
    app::RenderJob job(*ctx, shaders, std::move(engine), settings, fs::path("."));
    REQUIRE(job.start().has_value());
    const auto ran = job.run();
    CHECK(ran.has_value());
    CHECK(job.progress().error.empty());
    fs::remove_all(dir);
}

// A survey, not a check (hidden: `avgen_render_tests "[.layers-survey]"` with AVGEN_LAYERS_SURVEY_OUT set to a file): which
// Layers each example scene offers, as the renderer reports them for the scene at t = 0. The Layers panel lists the
// features a scene has that implement Hidden; this is that list for every example that loads.
TEST_CASE("survey: the Layers each example scene offers", "[.][gpu][layers-survey][adr2941]") {
    const char* out = std::getenv("AVGEN_LAYERS_SURVEY_OUT");
    REQUIRE(out != nullptr);
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer r(*ctx, shaders);
    REQUIRE(r.init().has_value());
    std::set<std::string> hideable;
    for (const auto& d : r.draftDeclarations()) {
        if (d.supports(rendering::DraftTreatment::Hidden)) {
            hideable.insert(std::string(d.feature));
        }
    }
    const fs::path root = fs::path(AVGEN_SOURCE_DIR) / "examples";
    std::ifstream in(root / "index.json");
    const nlohmann::json index = nlohmann::json::parse(in);
    std::ofstream table(out);
    table << "| Example | Layers offered |\n|---|---|\n";
    for (const auto& e : index.at("examples")) {
        const std::string name = e.value("name", std::string{});
        const fs::path project = root / e.value("project", std::string{});
        if (e.value("project", std::string{}).empty() || !fs::exists(project)) {
            table << "| " << name << " | (project file not in this checkout) |\n";
            continue;
        }
        app::Engine engine(app::EngineMode::Offline);
        if (!engine.loadProject(project).has_value()) {
            table << "| " << name << " | (does not load here) |\n";
            continue;
        }
        FrameTime t{};
        engine.update(t);
        std::string line;
        for (const std::string& id : r.draftPresent(engine.scene())) {
            if (hideable.count(id) != 0) {
                line += (line.empty() ? "" : ", ") + (id == "volume" ? std::string("fog") : id);
            }
        }
        table << "| " << name << " | " << (line.empty() ? "none" : line) << " |\n";
        table.flush();
    }
}
