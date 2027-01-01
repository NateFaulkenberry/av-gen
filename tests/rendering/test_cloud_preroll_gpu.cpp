// ADR-2235 (R4 A): an offline range render plays the clouds' temporal history in before its first frame.
//
// The clouds' resolve (shaders/clouds_resolve.wgsl) blends each frame's jittered march into an accumulated history
// (`clouds.temporal`, 0.85 by default). A range that started mid-film began with no history, so its first frames were
// a single jittered march: on Neon Dreams' reveal half of the 78% of pixels a one-frame range got wrong
// (11-stage-b/02-volumetrics/08-r4-cloud-particle-history/VERDICT.md). The render job now pre-rolls
// `Clouds::historyPreRollFrames()` frames (43 at 0.85), which brings the history to within a quarter of a level of a
// render from 0's -- an exponential blend is never bit-exact, so the accepted standard for the CLOUD contribution is
// "within 1 level" (coordinator, 2026-12-01), asserted here explicitly. Everything else stays exact: the same scene
// with the clouds' history off must give the identical frame either way.

#include "app/engine.hpp"
#include "app/render_job.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "scene/clouds.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <utility>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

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

// A sky of four lobes with noise, drift and the default temporal weight, seen from a camera that moves, so the
// resolve reprojects as it does in a film.
nlohmann::json cloudScene(double temporal) {
    nlohmann::json lobes = nlohmann::json::array();
    const float cs[4][3] = {{-300, 120, 900}, {200, 160, 1200}, {0, 90, 700}, {450, 200, 1500}};
    for (const auto& c : cs) {
        lobes.push_back({{"c", {c[0], c[1], c[2]}}, {"r", 260.0}, {"scale", {1.0, 0.5, 1.0}}, {"density", 1.0},
                         {"soft", 0.45}});
    }
    return {{"format", "avgen-scene"},
            {"version", 1},
            {"name", "cloud preroll"},
            {"camera", {{"mode", 1}, {"position", {0.0, 50.0, 0.0}}, {"target", {0.0, 120.0, 1000.0}}, {"fov", 60.0}}},
            {"environment", {{"background", {0.25, 0.35, 0.55}}}},
            {"lights", {{{"name", "sun"}, {"type", "directional"}, {"direction", {-0.4, -0.6, 0.7}}, {"intensity", 3.0}}}},
            {"clouds",
             {{"lobes", lobes},
              {"noiseAmount", 0.6},
              {"drift", {6.0, 0.0, 3.0}},
              {"temporal", temporal}}}};
}

void writeProject(const fs::path& file, const std::string& scene, double start, double end, const std::string& out) {
    const nlohmann::json j = {
        {"format", "avgen-project"},
        {"version", 4},
        {"assets", {{"scene", {{"kind", "composition"}, {"path", scene}}}}},
        {"timeline",
         {{"enabled", true},
          {"cues", nlohmann::json::array()},
          {"tracks",
           {{{"target", "camera/position"}, {"component", -1}, {"enabled", true}, {"timeBase", "seconds"},
             {"mode", "replace"}, {"loopLength", 0.0},
             {"keys",
              {{{"time", 0.0}, {"value", {0.0, 50.0, 0.0}}, {"interp", "linear"}},
               {{"time", 4.0}, {"value", {120.0, 60.0, 80.0}}, {"interp", "linear"}}}}}}}}},
        {"render",
         {{"width", 128}, {"height", 72}, {"fps", 30}, {"start", start}, {"end", end}, {"output", "png"}, {"path", out}}}};
    std::ofstream(file) << j.dump(1);
}

std::vector<std::uint8_t> frame(const fs::path& dir, int i) {
    char name[32];
    std::snprintf(name, sizeof(name), "frame_%06d.png", i);
    auto img = assets::loadImage(dir / name, false);
    REQUIRE(img.has_value());
    return img->data;
}

// bytes that differ, and the worst difference in levels
std::pair<std::size_t, int> compare(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    REQUIRE(a.size() == b.size());
    std::pair<std::size_t, int> r{0, 0};
    for (std::size_t i = 0; i < a.size(); ++i) {
        const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
        r.first += d > 0 ? 1 : 0;
        r.second = std::max(r.second, d);
    }
    return r;
}

} // namespace

TEST_CASE("the clouds' history pre-roll length follows the temporal weight", "[clouds][render][r4][adr2235]") {
    scene::Clouds c;
    c.lobes.push_back(scene::CloudLobe{});
    REQUIRE(c.active());
    c.temporal = 0.85f;
    CHECK(c.historyPreRollFrames() == 43);       // 0.85^43 < 1/1024
    c.temporal = 0.97f;
    CHECK(c.historyPreRollFrames() == 228);
    c.temporal = 1.0f;                           // the renderer clamps the weight to 0.97, and so does this
    CHECK(c.historyPreRollFrames() == 228);
    c.temporal = 0.0f;
    CHECK(c.historyPreRollFrames() == 0);        // no history, nothing to play in
    c.temporal = 0.85f;
    c.enabled = false;
    CHECK(c.historyPreRollFrames() == 0);        // no clouds, nothing to play in
}

TEST_CASE("a range render opens with the clouds' history a render from 0 had, to within 1 level",
          "[gpu][render][clouds][r4][adr2235]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const fs::path dir = testsupport::processTempDir() / "cloud_preroll";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path previous = fs::current_path();
    fs::current_path(dir);
    std::ofstream("clouds.scene.json") << cloudScene(0.85).dump(1);
    std::ofstream("still.scene.json") << cloudScene(0.0).dump(1);

    // 3.0 s is the full render's frame 90 and the range's frame 0 (end is exclusive).
    writeProject("full.json", "clouds.scene.json", 0.0, 3.1, "full");
    writeProject("range.json", "clouds.scene.json", 3.0, 3.1, "range");
    writeProject("stillfull.json", "still.scene.json", 0.0, 3.1, "stillfull");
    writeProject("stillrange.json", "still.scene.json", 3.0, 3.1, "stillrange");
    const auto run = [&](const char* project) {
        auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
        REQUIRE(engine->loadProject(project).has_value());
        app::RenderSettings settings = engine->renderSettings();
        app::RenderJob job(*ctx, shaders, std::move(engine), settings, fs::path("."));
        REQUIRE(job.start().has_value());
        REQUIRE(job.run().has_value());
    };
    run("full.json");
    run("range.json");
    run("stillfull.json");
    run("stillrange.json");
    setenv("AVGEN_NO_TEMPORAL_PREROLL", "1", 1); // the arm: the job as it was before R4 A
    writeProject("cold.json", "clouds.scene.json", 3.0, 3.1, "cold");
    run("cold.json");
    unsetenv("AVGEN_NO_TEMPORAL_PREROLL");
    fs::current_path(previous);

    const auto rolled = compare(frame(dir / "full", 90), frame(dir / "range", 0));
    // The no-history control is read one frame in: with no clouds' history there is no pre-roll, and a range's first
    // frame has no previous camera, so its motion blur is a cut's (ADR-912) -- that one frame is not what is tested.
    const auto still = compare(frame(dir / "stillfull", 91), frame(dir / "stillrange", 1));
    const auto cold = compare(frame(dir / "full", 90), frame(dir / "cold", 0));
    INFO("clouds with history, pre-rolled: " << rolled.first << " bytes differ, worst " << rolled.second);
    INFO("clouds without history: " << still.first << " bytes differ, worst " << still.second);
    INFO("clouds with history, no pre-roll: " << cold.first << " bytes differ, worst " << cold.second);
    // Everything but the clouds' history is exact: the same sky with no history gives the full render's frames.
    CHECK(still.first == 0);
    // The clouds' contribution: within 1 level, the accepted standard for an exponential history.
    CHECK(rolled.second <= 1);
    // The control: without the pre-roll the same comparison is visibly wrong, so the bound above is not vacuous.
    CHECK(cold.second > 1);
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("a quick picture of a scene with clouds only lacks nothing: the clouds settle by themselves",
          "[gpu][render][clouds][adr3441][adr3448]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const fs::path dir = testsupport::processTempDir() / "cloud_quick";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path previous = fs::current_path();
    fs::current_path(dir);
    std::ofstream("clouds.scene.json") << cloudScene(0.85).dump(1);
    writeProject("quick.json", "clouds.scene.json", 3.0, 3.1, "quick");
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    REQUIRE(engine->loadProject("quick.json").has_value());
    app::RenderSettings settings = engine->renderSettings();
    settings.preRoll = false;
    app::RenderJob job(*ctx, shaders, std::move(engine), settings, fs::path("."));
    REQUIRE(job.start().has_value());
    REQUIRE(job.run().has_value());
    fs::current_path(previous);
    const app::RenderProgress done = job.progress();
    CHECK(done.preRollSkipped);
    CHECK(done.missing.empty()); // nothing to call it a Preview for
    CHECK(ctx->errorCount() == 0);
}
