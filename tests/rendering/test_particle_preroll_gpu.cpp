// ADR-2235 part 2 (R4 E): an offline range render plays in the particles a render from 0 has alive at its start.
//
// Neon Dreams' fireworks are one-frame `burst`s on timeline tracks. The ADR-360 pool warm-up re-runs the simulation
// against the arriving frame's scene, so a burst before a range's start was never emitted, and `--particle-warmup
// 240` left the reveal's frame byte-identical (R4 VERDICT). The render job's seek pre-roll now renders the real frames
// over the longest lifetime among systems that can have live particles at the start -- computed per scene, 0 when none
// can -- so the particles are the full render's EXACTLY (the coordinator's offline rule; no tolerance). The opt-out
// (`RenderSettings::preRoll` false) is recorded, never silent.

#include "app/engine.hpp"
#include "app/render_job.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>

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

// One burst-only system (spawnRate 0) whose sparks live 1.5 s, and optionally a continuous one.
nlohmann::json particleScene(bool continuous) {
    nlohmann::json nodes = nlohmann::json::array();
    nodes.push_back({{"name", "shell"},
                     {"kind", "particles"},
                     {"particles",
                      {{"enabled", true}, {"capacity", 4096}, {"seed", 7}, {"shape", "sphere"},
                       {"position", {0.0, 3.0, 0.0}}, {"extent", {0.2, 0.2, 0.2}}, {"spawnRate", 0.0}, {"burst", 0.0},
                       {"lifetimeMin", 1.2}, {"lifetimeMax", 1.5}, {"direction", {0.0, 1.0, 0.0}}, {"spread", 1.0},
                       {"speedMin", 2.0}, {"speedMax", 4.0}, {"gravity", {0.0, -2.0, 0.0}}, {"drag", 0.3},
                       {"sizeStart", 0.08}, {"sizeEnd", 0.02}, {"colorStart", {1.0, 0.8, 0.4, 1.0}},
                       {"colorEnd", {1.0, 0.2, 0.6, 1.0}}, {"emissive", 4.0}}}});
    if (continuous) {
        nodes.push_back({{"name", "drizzle"},
                         {"kind", "particles"},
                         {"particles",
                          {{"enabled", true}, {"capacity", 4096}, {"seed", 3}, {"shape", "box"},
                           {"position", {0.0, 5.0, 0.0}}, {"extent", {3.0, 0.1, 3.0}}, {"spawnRate", 400.0},
                           {"lifetimeMin", 2.0}, {"lifetimeMax", 2.0}, {"direction", {0.0, -1.0, 0.0}},
                           {"spread", 0.1}, {"speedMin", 1.0}, {"speedMax", 1.0}, {"sizeStart", 0.03},
                           {"sizeEnd", 0.03}, {"emissive", 1.0}}}});
    }
    return {{"format", "avgen-scene"},
            {"version", 1},
            {"name", "particle preroll"},
            {"camera", {{"mode", 1}, {"position", {0.0, 3.0, 9.0}}, {"target", {0.0, 3.0, 0.0}}, {"fov", 50.0}}},
            {"environment", {{"background", {0.02, 0.02, 0.04}}}},
            {"nodes", nodes}};
}

// The shell bursts once, at `burstAt` (a one-frame step pulse, as Neon Dreams' tracks are).
void writeProject(const fs::path& file, const std::string& scene, double burstAt, double start, double end,
                  const std::string& out) {
    const nlohmann::json j = {
        {"format", "avgen-project"},
        {"version", 4},
        {"assets", {{"scene", {{"kind", "composition"}, {"path", scene}}}}},
        {"timeline",
         {{"enabled", true},
          {"cues", nlohmann::json::array()},
          {"tracks",
           {{{"target", "particles/shell/burst"}, {"component", -1}, {"enabled", true}, {"timeBase", "seconds"},
             {"mode", "replace"}, {"loopLength", 0.0},
             {"keys",
              {{{"time", 0.0}, {"value", 0.0}, {"interp", "step"}},
               {{"time", burstAt}, {"value", 600.0}, {"interp", "step"}},
               {{"time", burstAt + 1.0 / 30.0}, {"value", 0.0}, {"interp", "step"}}}}}}}}},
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

std::unique_ptr<app::Engine> loadAt(const char* project, double t) {
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    REQUIRE(engine->loadProject(project).has_value());
    engine->seekSeconds(t);
    return engine;
}

struct Fixture {
    fs::path dir;
    fs::path previous;
    explicit Fixture(const char* name) : dir(testsupport::processTempDir() / name), previous(fs::current_path()) {
        fs::remove_all(dir);
        fs::create_directories(dir);
        fs::current_path(dir);
        std::ofstream("burst.scene.json") << particleScene(false).dump(1);
        std::ofstream("both.scene.json") << particleScene(true).dump(1);
    }
    ~Fixture() { fs::current_path(previous); }
};

} // namespace

TEST_CASE("the particle pre-roll is the longest lifetime among systems that can be alive at the start",
          "[render][particles][r4][adr2235]") {
    Fixture f("particle_preroll_frames");
    // The shell bursts at 2.0 s and its sparks live at most 1.5 s.
    writeProject("burst.json", "burst.scene.json", 2.0, 0.0, 1.0, "x");
    writeProject("both.json", "both.scene.json", 2.0, 0.0, 1.0, "x");
    {
        auto e = loadAt("burst.json", 3.0);
        CHECK(app::particlePreRollFrames(*e, 3.0, 30.0) == 45); // the burst is 1.0 s old: alive, 1.5 s = 45 frames
    }
    {
        auto e = loadAt("burst.json", 5.0);
        CHECK(app::particlePreRollFrames(*e, 5.0, 30.0) == 0); // the only burst is 3 s old: nothing can be alive
    }
    {
        auto e = loadAt("burst.json", 1.0);
        CHECK(app::particlePreRollFrames(*e, 1.0, 30.0) == 0); // the burst is still to come
    }
    {
        auto e = loadAt("both.json", 5.0);
        CHECK(app::particlePreRollFrames(*e, 5.0, 30.0) == 60); // the continuous emitter: its 2.0 s lifetime
    }
}

TEST_CASE("a range render starting inside a burst's life has the full render's particles, exactly",
          "[gpu][render][particles][r4][adr2235]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_gpu");
    // The shell bursts at 2.0 s; the range starts 0.6 s into its sparks' life. 2.6 s is the full render's frame 78.
    writeProject("full.json", "both.scene.json", 2.0, 0.0, 2.7, "full");
    writeProject("range.json", "both.scene.json", 2.0, 2.6, 2.7, "range");
    const auto run = [&](const char* project, bool preRoll) {
        auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
        REQUIRE(engine->loadProject(project).has_value());
        app::RenderSettings settings = engine->renderSettings();
        settings.preRoll = preRoll;
        app::RenderJob job(*ctx, shaders, std::move(engine), settings, fs::path("."));
        REQUIRE(job.start().has_value());
        REQUIRE(job.run().has_value());
        return job.progress();
    };
    run("full.json", true);
    const app::RenderProgress rolled = run("range.json", true);
    writeProject("skipped.json", "both.scene.json", 2.0, 2.6, 2.7, "skipped");
    const app::RenderProgress skipped = run("skipped.json", false);
    REQUIRE(ctx->errorCount() == 0);

    // The pre-roll the job reports: the continuous emitter's 2.0 s (60 frames) is the longest live lifetime.
    CHECK(rolled.preRollFrames == 60);
    CHECK(rolled.preRollSeconds > 0.0);
    CHECK_FALSE(rolled.preRollSkipped);
    // EXACT: the coordinator's offline rule, no tolerance for particles.
    const auto full = frame(f.dir / "full", 78);
    CHECK(frame(f.dir / "range", 0) == full);
    CHECK(frame(f.dir / "range", 2) == frame(f.dir / "full", 80));
    // The opt-out: recorded as skipped, no frames played -- and the picture is the one without the sparks' history,
    // which is the control that the comparison above can see the difference.
    CHECK(skipped.preRollSkipped);
    CHECK(skipped.preRollFrames == 0);
    CHECK(frame(f.dir / "skipped", 0) != full);
}
