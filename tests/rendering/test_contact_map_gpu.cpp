// The contact map (ADR-3235): what the device allows, that the map holds what `contact::pushAt` says, that a play and a
// seek draw the same map and the same picture, and that plants lean in it and nothing else changes.
#include "assets/asset_registry.hpp"
#include "assets/image.hpp"
#include "contact/press.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "entity/entity.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "support/contact_clearing.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <memory>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kW = 480;
constexpr std::uint32_t kH = 300;

std::unique_ptr<gpu::Context> makeContext() {
    static bool logInit = false;
    if (!logInit) {
        log::init(log::Level::Warn);
        logInit = true;
    }
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    return std::move(*ctx);
}

std::size_t differingPixels(const gpu::Image8& a, const gpu::Image8& b) {
    REQUIRE(a.rgba.size() == b.rgba.size());
    std::size_t differ = 0;
    for (std::size_t i = 0; i + 3 < a.rgba.size(); i += 4) {
        differ += a.rgba[i] != b.rgba[i] || a.rgba[i + 1] != b.rgba[i + 1] || a.rgba[i + 2] != b.rgba[i + 2] ? 1u : 0u;
    }
    return differ;
}

// With AVGEN_EFFECT_DUMP set, for a person to look at.
void dump(const char* name, const gpu::Image8& image) {
    if (const char* dir = std::getenv("AVGEN_EFFECT_DUMP"); dir != nullptr && *dir != '\0') {
        std::error_code ec;
        fs::create_directories(dir, ec);
        static_cast<void>(assets::writePng(fs::path(dir) / (std::string("contact-") + name + ".png"), kW, kH, image.rgba));
    }
}

json clearing() {
    json doc = test::contacts::clearing();
    doc["camera"] = {{"mode", 1}, {"position", {0.0, 2.4, 7.0}}, {"target", {0.0, 0.4, 0.0}}, {"fov", 45.0}, {"orbitSpeed", 0.0}};
    doc["lights"] = {{{"name", "key"}, {"type", "directional"}, {"direction", {0.35, -0.8, -0.45}}, {"intensity", 2.4}}};
    doc["environment"] = {{"background", {0.02, 0.03, 0.05}}, {"skybox", false}};
    return doc;
}

struct Stage {
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<assets::AssetRegistry> registry = std::make_unique<assets::AssetRegistry>(test::contacts::scratch());
    signals::SignalBus bus;
    std::unique_ptr<scene::Composition> comp;
    long long frame = 0;

    Stage() {
        auto loaded = scene::Composition::fromJson(clearing(), *registry);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        comp->setViewport(kW, kH);
        comp->scene().detailLimits = scene::DetailLimits::offlineDefault();
    }
    FrameTime tick(bool landing = false) {
        FrameTime time;
        time.renderTime = static_cast<double>(frame) / 60.0;
        time.deltaTime = frame == 0 || landing ? 0.0 : 1.0 / 60.0;
        time.frameIndex = static_cast<std::uint64_t>(frame);
        params.resetFinals();
        comp->updateBehaviour(time, bus);
        comp->update(time);
        ++frame;
        return time;
    }
};

struct Drawn {
    gpu::Image8 picture;
    gpu::ImageF map;
};

Drawn draw(gpu::Context& ctx, rendering::SceneRenderer& renderer, const scene::Scene& scene, FrameTime time) {
    time.deltaTime = 1.0 / 60.0; // the same for every arm
    renderer.resetTemporalHistory();
    auto image = renderer.renderToImage(scene, time, kW, kH);
    REQUIRE(image.has_value());
    Drawn out{std::move(*image), {}};
    if (renderer.contactMap().texture()) {
        auto map = gpu::readTextureF16(ctx, renderer.contactMap().texture(), rendering::kContactMapSize, rendering::kContactMapSize);
        REQUIRE(map.has_value());
        out.map = std::move(*map);
    }
    return out;
}

} // namespace

// Hidden: a reading, not a check. The number of textures one shader stage may read decides where the contact map binds.
TEST_CASE("the device's limits that the contact map is planned against", "[.][contact-limits][gpu]") {
    auto ctx = makeContext();
    const auto& l = ctx->capabilities().limits;
    std::cout << "sampled textures per stage " << l.maxSampledTexturesPerShaderStage << "\nsamplers per stage "
              << l.maxSamplersPerShaderStage << "\nstorage buffers per stage " << l.maxStorageBuffersPerShaderStage
              << "\nbind groups " << l.maxBindGroups << "\n";
}

TEST_CASE("the contact map holds what is pressed, in any order and from any camera", "[gpu][contact][adr3235]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    const auto ready = renderer.init();
    INFO((ready ? std::string{} : ready.error().message));
    REQUIRE(ready.has_value());
    scene::Scene scene;
    for (int i = 0; i < 40; ++i) {
        const auto f = static_cast<float>(i);
        scene.presses.now.push_back({{2.0f * std::sin(f), 2.0f * std::cos(1.7f * f)}, {0.3f * std::cos(f), 0.2f}, 0.4f + 0.02f * f, i % 5 == 0 ? -0.2f : 0.9f});
    }
    const auto check = [&](const glm::vec3& camera) {
        scene.camera.position = camera;
        scene.camera.target = camera + glm::vec3(0.0f, -0.3f, -1.0f);
        const gpu::ImageF map = draw(*ctx, renderer, scene, FrameTime{}).map;
        REQUIRE_FALSE(map.rgba.empty());
        const glm::vec2 centre = rendering::contactMapCentre(camera);
        float worst = 0.0f;
        float most = 0.0f;
        for (std::uint32_t y = 0; y < rendering::kContactMapSize; ++y) {
            for (std::uint32_t x = 0; x < rendering::kContactMapSize; ++x) {
                const glm::vec2 at = centre + (glm::vec2(x, y) + 0.5f) * rendering::kContactMapTexel - 0.5f * rendering::kContactMapMetres;
                if (std::abs(at.x) > 4.0f || std::abs(at.y) > 4.0f) {
                    continue;
                }
                const float* t = &map.rgba[(static_cast<std::size_t>(y) * rendering::kContactMapSize + x) * 4];
                const glm::vec2 drawn(t[0] - t[1], t[2] - t[3]);
                worst = std::max(worst, glm::length(drawn - contact::pushAt(scene.presses.now, at)));
                most = std::max(most, glm::length(drawn));
            }
        }
        CHECK(most > 0.5f);
        CHECK(worst < 0.005f); // half floats, and the edge of a press between two samples
    };
    check({0.0f, 2.0f, 6.0f});
    std::reverse(scene.presses.now.begin(), scene.presses.now.end());
    check({0.0f, 2.0f, 6.0f});
    check({17.13f, 2.0f, -9.41f}); // a cut
}

TEST_CASE("plants lean where people pass, the same after a play and a seek", "[gpu][contact][seek][determinism][adr3235]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    const auto ready = renderer.init();
    INFO((ready ? std::string{} : ready.error().message));
    REQUIRE(ready.has_value());
    constexpr long long kAt = 260;
    Stage play;
    FrameTime time;
    while (play.frame <= kAt) {
        time = play.tick();
    }
    scene::Scene& scene = play.comp->scene();
    REQUIRE_FALSE(scene.presses.now.empty());
    scene.presses.before = scene.presses.now; // a landing has no motion, and the picture is what is compared
    const Drawn played = draw(*ctx, renderer, scene, time);
    dump("played", played.picture);

    Stage sought;
    sought.comp->seekWithDirector(static_cast<double>(kAt) / 60.0, sought.params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
    sought.frame = kAt;
    const Drawn landed = draw(*ctx, renderer, sought.comp->scene(), sought.tick(true));
    CHECK(played.map.rgba == landed.map.rgba);
    CHECK(differingPixels(played.picture, landed.picture) == 0);

    // Nothing pressed: the plants stand, and they are all that moved.
    const scene::Scene::Presses kept = scene.presses;
    scene.presses = {};
    const Drawn upright = draw(*ctx, renderer, scene, time);
    dump("upright", upright.picture);
    const std::size_t leaned = differingPixels(played.picture, upright.picture);
    INFO(leaned << " pixels");
    CHECK(leaned > 200);
    CHECK(leaned < kW * kH / 4);
    // And with nothing in the scene that leans, presses change nothing.
    scene.presses = kept;
    for (scene::Entity& e : scene.entities) {
        e.press = {};
    }
    for (scene::ProceduralGeometry& pg : scene.procedurals) {
        pg.pressGive = 0.0f;
    }
    CHECK(differingPixels(draw(*ctx, renderer, scene, time).picture, upright.picture) == 0);
}
