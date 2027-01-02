// ADR-3441: clouds with no history are converged on that one instant.
//
// The march is jittered per pixel and per frame and the temporal resolve averages it. A frame with no history (a quick
// picture without a pre-roll, a render's frame 0, the first frame of a shot) was one raw march: coarse speckle and weave
// that reads as a fault in the mist. Such a frame now runs the march and the resolve several times over, and is within
// the noise of a picture that has been playing. AVGEN_CLOUD_CONVERGE_ROUNDS=1 is the single march of before; run these
// with it set to see them fail.

#include "app/engine.hpp"
#include "app/render_job.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/cloud_renderer.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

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

// AVGEN_CLOUD_CONVERGE_ROUNDS for one scope, restored afterwards
struct Rounds {
    std::optional<std::string> before;
    explicit Rounds(int n) {
        if (const char* v = std::getenv("AVGEN_CLOUD_CONVERGE_ROUNDS")) before = v;
        setenv("AVGEN_CLOUD_CONVERGE_ROUNDS", std::to_string(n).c_str(), 1);
    }
    ~Rounds() {
        if (before) setenv("AVGEN_CLOUD_CONVERGE_ROUNDS", before->c_str(), 1);
        else unsetenv("AVGEN_CLOUD_CONVERGE_ROUNDS");
    }
};

// a thick, side-lit sea with relief, seen from just above: the march's jitter shows most where lit cloud covers lit cloud
scene::Scene litSea() {
    scene::Scene s;
    s.camera.position = {0.0f, 140.0f, 0.0f};
    s.camera.target = {0.0f, 40.0f, -900.0f};
    s.camera.fovYRadians = 0.87f;
    s.camera.nearPlane = 0.5f;
    s.camera.farPlane = 60000.0f;
    s.clouds.sea.enabled = true;
    s.clouds.sea.base = -300.0f;
    s.clouds.sea.top = 0.0f;
    s.clouds.sea.coverage = 1.0f;
    s.clouds.sea.relief = 80.0f;
    s.clouds.sea.reliefScale = 500.0f;
    s.clouds.sea.billow = 40.0f;
    s.clouds.extinction = 0.03f;
    s.clouds.lightDirection = {0.8f, 0.35f, -0.2f};
    s.clouds.lightIntensity = 6.0f;
    s.clouds.lightColor = {1.0f, 0.75f, 0.45f};
    s.clouds.ambientTop = {0.12f, 0.16f, 0.3f};
    s.clouds.ambientBottom = {0.03f, 0.03f, 0.08f};
    s.clouds.temporal = 0.85f;
    return s;
}

void moveCamera(scene::Scene& s) { // another shot
    s.camera.position = {400.0f, 190.0f, -300.0f};
    s.camera.target = {-100.0f, 30.0f, -1100.0f};
}

constexpr std::uint32_t kW = 256, kH = 144;

FrameTime at(int frame) {
    FrameTime t{};
    t.frameIndex = static_cast<std::uint64_t>(frame);
    t.renderTime = frame / 30.0;
    t.deltaTime = frame == 0 ? 0.0 : 1.0 / 30.0;
    return t;
}

gpu::Image8 draw(rendering::SceneRenderer& r, const scene::Scene& s, int frame) {
    auto img = r.renderToImage(s, at(frame), kW, kH);
    REQUIRE(img.has_value());
    return std::move(*img);
}

// mean absolute difference per colour byte, in levels
double error(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    REQUIRE(a.size() == b.size());
    double sum = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (i % 4 != 3) sum += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
    }
    return sum / (static_cast<double>(a.size()) * 0.75);
}

std::vector<std::uint8_t> bytes(const gpu::Image8& img) {
    std::vector<std::uint8_t> out;
    out.reserve(static_cast<std::size_t>(img.width) * img.height * 4);
    for (std::uint32_t y = 0; y < img.height; ++y) {
        for (std::uint32_t x = 0; x < img.width; ++x) {
            const auto* p = img.pixel(x, y);
            out.insert(out.end(), p, p + 4);
        }
    }
    return out;
}

// AVGEN_TEST_PICTURES=<folder> keeps what was compared
void keep(const std::string& name, const std::vector<std::uint8_t>& rgba) {
    if (const char* dir = std::getenv("AVGEN_TEST_PICTURES")) {
        static_cast<void>(assets::writePng(fs::path(dir) / (name + ".png"), kW, kH, rgba));
    }
}

struct Rig {
    std::unique_ptr<gpu::Context> ctx = makeContext();
    gpu::ShaderLibrary shaders{*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)}};
    std::unique_ptr<rendering::SceneRenderer> renderer() {
        auto r = std::make_unique<rendering::SceneRenderer>(*ctx, shaders);
        REQUIRE(r->init().has_value());
        return r;
    }
    // the picture a play-through shows: 60 frames of the same instant's content
    std::vector<std::uint8_t> played(const scene::Scene& s) {
        auto r = renderer();
        for (int i = 0; i < 59; ++i) (void)draw(*r, s, i);
        return bytes(draw(*r, s, 59));
    }
};

nlohmann::json seaDocument() {
    return {{"format", "avgen-scene"},
            {"version", 1},
            {"name", "cloud converge"},
            {"camera", {{"mode", 1}, {"position", {0.0, 140.0, 0.0}}, {"target", {0.0, 40.0, -900.0}}, {"fov", 50.0}}},
            {"environment", {{"background", {0.05, 0.07, 0.15}}}},
            {"clouds",
             {{"sea", {{"base", -300.0}, {"top", 0.0}, {"coverage", 1.0}, {"relief", 80.0}, {"reliefScale", 500.0},
                       {"billow", 40.0}}},
              {"extinction", 0.03},
              {"lightDirection", {0.8, 0.35, -0.2}},
              {"lightIntensity", 6.0},
              {"lightColor", {1.0, 0.75, 0.45}},
              {"ambientTop", {0.12, 0.16, 0.3}},
              {"ambientBottom", {0.03, 0.03, 0.08}},
              {"temporal", 0.85}}}};
}

} // namespace

TEST_CASE("clouds with no history are converged: a render's first frame and the first frame of a shot",
          "[gpu][renderer][clouds][converge][adr3441]") {
    Rig rig;
    const scene::Scene sea = litSea();
    REQUIRE(sea.clouds.active());
    scene::Scene shot = sea;
    moveCamera(shot);
    shot.camera.cutSerial = 1;
    const auto playedSea = rig.played(sea);
    const auto playedShot = rig.played(shot);

    // frame 0
    auto r = rig.renderer();
    const auto first = bytes(draw(*r, sea, 0));
    CHECK(r->clouds().lastRounds() == rendering::kCloudConvergeRounds);
    for (int i = 1; i < 30; ++i) (void)draw(*r, sea, i);
    CHECK(r->clouds().lastRounds() == 1);
    // a hard cut inside the film: the history is dropped, and converged again
    scene::Scene cut = sea;
    moveCamera(cut);
    cut.camera.cutSerial = 1;
    const auto firstOfShot = bytes(draw(*r, cut, 30));
    CHECK(r->clouds().lastRounds() == rendering::kCloudConvergeRounds);

    std::vector<std::uint8_t> raw;
    {
        const Rounds one(1);
        raw = bytes(draw(*rig.renderer(), sea, 0));
    }
    keep("converge-one-march", raw);
    keep("converge-first", first);
    keep("converge-played", playedSea);
    const double rawError = error(raw, playedSea);
    const double firstError = error(first, playedSea);
    const double cutError = error(firstOfShot, playedShot);
    INFO("levels from the played picture: one march " << rawError << ", frame 0 " << firstError << ", after a cut "
                                                     << cutError);
    CHECK(rawError > 1.5); // the speckle is there to be removed
    CHECK(firstError < 0.4 * rawError);
    CHECK(cutError < 0.4 * rawError);

    // two renders of the same thing are identical
    CHECK(bytes(draw(*rig.renderer(), sea, 0)) == first);
    CHECK(rig.ctx->errorCount() == 0);
}

TEST_CASE("a window converges a new scene, never lengthens a show's frame, and holds a parked picture clean",
          "[gpu][renderer][clouds][converge][adr3441]") {
    Rig rig;
    const scene::Scene sea = litSea();
    scene::Scene cut = sea;
    moveCamera(cut);
    cut.camera.cutSerial = 1;
    const auto playedSea = rig.played(sea);

    auto window = rig.renderer();
    window->setLiveMarchTiming(true);
    const auto first = bytes(draw(*window, sea, 0));
    CHECK(window->clouds().lastRounds() == rendering::kCloudConvergeRounds); // a start, before anything was shown
    for (int i = 1; i < 30; ++i) (void)draw(*window, sea, i);
    (void)draw(*window, cut, 30);
    CHECK(window->clouds().lastRounds() == 1); // a cut in a running picture is left to the frames after it

    auto show = rig.renderer();
    show->setLiveMarchTiming(true);
    show->setWorkContext({.edits = 0, .show = true});
    (void)draw(*show, sea, 0);
    CHECK(show->clouds().lastRounds() == 1);

    // a frozen clock: the same instant drawn over and over stays as clean as a played picture
    auto parked = window.get();
    scene::Scene still = sea;
    still.camera.cutSerial = 2;
    for (int i = 0; i < 40; ++i) (void)draw(*parked, still, 45);
    const double parkedError = error(bytes(draw(*parked, still, 45)), playedSea);
    double rawError = 0.0;
    {
        const Rounds one(1);
        rawError = error(bytes(draw(*rig.renderer(), sea, 0)), playedSea);
    }
    INFO("levels from the played picture: one march " << rawError << ", parked " << parkedError << ", first "
                                                     << error(first, playedSea));
    CHECK(parkedError < 0.1 * rawError);
    CHECK(rig.ctx->errorCount() == 0);
}

TEST_CASE("render jobs: a quick picture and frame 0 are converged, and a pre-rolled range is as it was",
          "[gpu][render][clouds][converge][adr3441]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const fs::path dir = testsupport::processTempDir() / "cloud_converge";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path previous = fs::current_path();
    fs::current_path(dir);
    std::ofstream("sea.scene.json") << seaDocument().dump(1);
    const auto run = [&](const std::string& out, double start, double end, bool preRoll) {
        const nlohmann::json j = {
            {"format", "avgen-project"},
            {"version", 4},
            {"assets", {{"scene", {{"kind", "composition"}, {"path", "sea.scene.json"}}}}},
            {"render", {{"width", kW}, {"height", kH}, {"fps", 30}, {"start", start}, {"end", end}, {"output", "png"},
                        {"path", out}}}};
        std::ofstream(out + ".json") << j.dump(1);
        auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
        REQUIRE(engine->loadProject(out + ".json").has_value());
        app::RenderSettings settings = engine->renderSettings();
        settings.preRoll = preRoll;
        app::RenderJob job(*ctx, shaders, std::move(engine), settings, fs::path("."));
        REQUIRE(job.start().has_value());
        REQUIRE(job.run().has_value());
    };
    const auto frame = [&](const std::string& out, int i) {
        char name[32];
        std::snprintf(name, sizeof(name), "frame_%06d.png", i);
        auto img = assets::loadImage(dir / out / name, false);
        REQUIRE(img.has_value());
        return img->data;
    };
    run("film", 0.0, 2.1, true);    // frame 60 is a played picture of the still sea
    run("range", 2.0, 2.1, true);   // the same instant, pre-rolled
    run("quick", 2.0, 2.02, false); // and without the pre-roll
    run("again", 2.0, 2.02, false);
    {
        const Rounds one(1);
        run("oldrange", 2.0, 2.1, true);
        run("oldquick", 2.0, 2.02, false);
    }
    fs::current_path(previous);

    const auto played = frame("film", 60);
    const double rawError = error(frame("oldquick", 0), played);
    const double quickError = error(frame("quick", 0), played);
    const double zeroError = error(frame("film", 0), played);
    INFO("levels from the played picture: one march " << rawError << ", quick picture " << quickError << ", frame 0 "
                                                     << zeroError);
    CHECK(rawError > 1.5);
    CHECK(quickError < 0.4 * rawError);
    CHECK(zeroError < 0.4 * rawError);
    CHECK(frame("quick", 0) == frame("again", 0));
    for (int i = 0; i < 3; ++i) {
        CHECK(frame("range", i) == frame("oldrange", i)); // bit for bit
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("cloud convergence: error and time by round count", "[.][measure][adr3441]") {
    Rig rig;
    const scene::Scene sea = litSea();
    constexpr std::uint32_t W = 960, H = 540;
    const auto big = [&](rendering::SceneRenderer& r, int i) {
        auto img = r.renderToImage(sea, at(i), W, H);
        REQUIRE(img.has_value());
        return bytes(*img);
    };
    auto played = rig.renderer();
    for (int i = 0; i < 89; ++i) (void)big(*played, i);
    const auto reference = big(*played, 89);
    std::vector<std::uint8_t> previous;
    for (const int n : {1, 2, 4, 8, 12, 16, 24, 32, 64}) {
        const Rounds rounds(n);
        auto r = rig.renderer();
        (void)big(*r, 0); // pipelines, noise
        scene::Scene again = sea;
        again.camera.cutSerial = 1;
        double best = 1e30;
        std::vector<std::uint8_t> img;
        for (int k = 0; k < 3; ++k) {
            again.camera.cutSerial = static_cast<std::uint32_t>(1 + k);
            const auto began = std::chrono::steady_clock::now();
            auto out = r->renderToImage(again, at(0), W, H);
            best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count());
            REQUIRE(out.has_value());
            img = bytes(*out);
        }
        std::printf("rounds %2d: %.3f levels from played, %.3f from the previous count, frame %.1f ms\n", n,
                    error(img, reference), previous.empty() ? 0.0 : error(img, previous), best);
        previous = img;
    }
}
