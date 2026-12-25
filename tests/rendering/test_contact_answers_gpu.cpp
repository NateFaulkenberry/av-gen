// What contacts light up, throw and ripple, drawn (ADR-3238): the picture is the same after a play and a seek, each kind
// of answer shows where it should, and a scene without any draws what it drew before.
#include "app/edit_capture.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "entity/entity.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "support/contact_answers.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <fstream>
#include <memory>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kW = 640;
constexpr std::uint32_t kH = 400;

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

struct Difference {
    std::size_t pixels = 0;
    double red = 0.0, green = 0.0, blue = 0.0; // added, over all of them
};
Difference difference(const gpu::Image8& with, const gpu::Image8& without) {
    REQUIRE(with.rgba.size() == without.rgba.size());
    Difference d;
    for (std::size_t i = 0; i + 3 < with.rgba.size(); i += 4) {
        const int r = with.rgba[i] - without.rgba[i], g = with.rgba[i + 1] - without.rgba[i + 1], b = with.rgba[i + 2] - without.rgba[i + 2];
        d.pixels += r != 0 || g != 0 || b != 0 ? 1u : 0u;
        d.red += r;
        d.green += g;
        d.blue += b;
    }
    return d;
}

void dump(const char* name, const gpu::Image8& image) {
    if (const char* dir = std::getenv("AVGEN_EFFECT_DUMP"); dir != nullptr && *dir != '\0') {
        std::error_code ec;
        fs::create_directories(dir, ec);
        static_cast<void>(assets::writePng(fs::path(dir) / (std::string("answers-") + name + ".png"), kW, kH, image.rgba));
    }
}

struct Stage {
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<assets::AssetRegistry> registry = std::make_unique<assets::AssetRegistry>(test::contacts::scratch());
    signals::SignalBus bus;
    std::unique_ptr<scene::Composition> comp;
    long long frame = 0;

    Stage() {
        auto loaded = scene::Composition::fromJson(test::contacts::ruledClearing(), *registry);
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

gpu::Image8 draw(rendering::SceneRenderer& renderer, const scene::Scene& scene, FrameTime time) {
    time.deltaTime = 1.0 / 60.0; // the same for every arm
    renderer.resetTemporalHistory();
    auto image = renderer.renderToImage(scene, time, kW, kH);
    REQUIRE(image.has_value());
    return std::move(*image);
}

} // namespace

TEST_CASE("steps light the moss, throw specks and ring the water, the same after a play and a seek",
          "[gpu][contact][seek][determinism][adr3238]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    const auto ready = renderer.init();
    INFO((ready ? std::string{} : ready.error().message));
    REQUIRE(ready.has_value());
    Stage play;
    FrameTime time;
    scene::Scene& scene = play.comp->scene();
    // To a frame that has all three.
    while (play.frame <= 900 && !(play.frame > 200 && scene.answers.glows.size() > 1 && !scene.answers.bursts.empty() && !scene.answers.ripples.empty() &&
                                  scene.answers.ripples.front().age > 0.4f)) {
        time = play.tick();
    }
    REQUIRE_FALSE(scene.answers.ripples.empty());
    const long long at = play.frame - 1;
    INFO("frame " << at);
    scene.presses.before = scene.presses.now; // a landing has no motion, and the picture is what is compared
    const gpu::Image8 played = draw(renderer, scene, time);
    CHECK(renderer.stats().contactGlows > 0);
    CHECK(renderer.stats().contactSpecks > 0);
    CHECK(renderer.stats().contactRipples > 0);
    dump("played", played);

    Stage sought;
    sought.comp->seekWithDirector(static_cast<double>(at) / 60.0, sought.params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
    sought.frame = at;
    const FrameTime landing = sought.tick(true);
    CHECK(difference(draw(renderer, sought.comp->scene(), landing), played).pixels == 0);

    // One kind at a time over none.
    const scene::ContactAnswers kept = scene.answers;
    scene.answers = {};
    const gpu::Image8 none = draw(renderer, scene, time);
    CHECK(renderer.stats().contactGlows + renderer.stats().contactSpecks + renderer.stats().contactRipples == 0);
    dump("none", none);
    scene.answers.glows = kept.glows;
    const gpu::Image8 glows = draw(renderer, scene, time);
    dump("glows", glows);
    const Difference lit = difference(glows, none);
    INFO("glows: " << lit.pixels << " pixels, " << lit.red << " " << lit.green << " " << lit.blue);
    CHECK(lit.pixels > 100);
    CHECK(lit.green > lit.red); // its colour
    scene.answers = {};
    scene.answers.bursts = kept.bursts;
    const gpu::Image8 bursts = draw(renderer, scene, time);
    dump("bursts", bursts);
    CHECK(difference(bursts, none).pixels > 20);
    scene.answers = {};
    scene.answers.ripples = kept.ripples;
    const gpu::Image8 ripples = draw(renderer, scene, time);
    dump("ripples", ripples);
    CHECK(difference(ripples, none).pixels > 50);
    // Taking them away again leaves nothing behind.
    scene.answers = {};
    CHECK(difference(draw(renderer, scene, time), none).pixels == 0);
}

TEST_CASE("a glow lies on the ground, and not on what stands over it", "[gpu][contact][adr3238]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    Stage stage;
    const FrameTime time = stage.tick();
    scene::Scene& scene = stage.comp->scene();
    scene.answers = {};
    const gpu::Image8 none = draw(renderer, scene, time);
    const auto with = [&](float height) {
        scene.answers.glows = {{glm::vec3(-3.0f, height, 0.5f), 2.0f, glm::vec3(4.0f)}};
        return difference(draw(renderer, scene, time), none).pixels;
    };
    const std::size_t on = with(0.0f);
    CHECK(on > 500);
    CHECK(with(-3.0f) == 0); // a floor below: nothing here is within reach of it
    CHECK(with(12.0f) == 0);
}

TEST_CASE("the picture follows an undo of the contact rules, and a redo", "[gpu][contact][undo][seek][adr3238]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    const fs::path file = test::contacts::scratch() / "undo-picture.scene.json";
    std::ofstream(file) << test::contacts::ruledClearing().dump(1);
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(file).has_value());
    engine.composition()->setViewport(kW, kH);
    app::EditSystem edits;
    edits.attach(&engine);
    const auto picture = [&] {
        FrameTime time;
        time.renderTime = 4.0;
        time.frameIndex = 240;
        engine.seekSeconds(time.renderTime);
        engine.update(time);
        scene::Scene& scene = engine.composition()->scene();
        scene.presses.before = scene.presses.now;
        return draw(renderer, scene, time);
    };
    const gpu::Image8 before = picture();
    CHECK(renderer.stats().contactGlows > 0);

    app::EditCapture capture;
    capture.begin(engine);
    contact::RuleSet rules = engine.composition()->contactRules();
    std::erase_if(rules.rules, [](const contact::Rule& r) { return r.name == "footlights"; });
    engine.composition()->setContactRules(std::move(rules));
    engine.rebind();
    edits.history().push(capture.finish(engine, "No glow"));
    const gpu::Image8 after = picture();
    CHECK(renderer.stats().contactGlows == 0);
    CHECK(difference(after, before).pixels > 100);

    REQUIRE(edits.history().undoSize() == 1);
    REQUIRE(edits.history().undo(engine).ok());
    CHECK(difference(picture(), before).pixels == 0);
    REQUIRE(edits.history().redo(engine).ok());
    CHECK(difference(picture(), after).pixels == 0);
}
