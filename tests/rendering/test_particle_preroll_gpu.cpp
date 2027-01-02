// ADR-2235 part 2 (R4 E): an offline range render plays in the particles a render from 0 has alive at its start.
//
// Neon Dreams' fireworks are one-frame `burst`s on timeline tracks. The ADR-360 pool warm-up re-runs the simulation
// against the arriving frame's scene, so a burst before a range's start was never emitted, and `--particle-warmup
// 240` left the reveal's frame byte-identical (R4 VERDICT). The render job's seek pre-roll now renders the real frames
// over the longest lifetime among systems that can have live particles at the start -- computed per scene, 0 when none
// can. A BURST system whose pool is empty at the pre-roll's start gets exactly the full render's particles (the
// coordinator's offline rule, no tolerance). ADR-2393 made a CONTINUOUS emitter exact too: a spawn's slot and seed come
// from its identity on the timeline (the ring's S plus its index in the frame), not from the pool's history, and the
// job's CPU pass computes S at the pre-roll's start. What stays statistical is a swarm anchored to the scatter and a
// route the seek's replay cannot rebuild, and the job warns that those are not seam-exact. The opt-out
// (`RenderSettings::preRoll` false) is recorded, never silent.

#include "app/engine.hpp"
#include "app/render_job.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/particle_renderer.hpp"
#include "rendering/scene_renderer.hpp"
#include "support/log_capture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/sinks/ostream_sink.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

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

// A rate-driven emitter (Neon Dreams' rockets: a spawn rate switched on for a run, then off), lifetime 0.7 s.
nlohmann::json rocketScene() {
    return {{"format", "avgen-scene"},
            {"version", 1},
            {"name", "rocket preroll"},
            {"camera", {{"mode", 1}, {"position", {0.0, 3.0, 9.0}}, {"target", {0.0, 3.0, 0.0}}, {"fov", 50.0}}},
            {"environment", {{"background", {0.02, 0.02, 0.04}}}},
            {"nodes",
             {{{"name", "rocket"},
               {"kind", "particles"},
               {"particles",
                {{"enabled", true}, {"capacity", 4096}, {"seed", 5}, {"shape", "sphere"},
                 {"position", {0.0, 1.0, 0.0}}, {"extent", {0.1, 0.1, 0.1}}, {"spawnRate", 0.0}, {"burst", 0.0},
                 {"lifetimeMin", 0.5}, {"lifetimeMax", 0.7}, {"direction", {0.0, 1.0, 0.0}}, {"spread", 0.3},
                 {"speedMin", 2.0}, {"speedMax", 3.0}, {"sizeStart", 0.05}, {"sizeEnd", 0.02},
                 {"colorStart", {1.0, 0.9, 0.6, 1.0}}, {"colorEnd", {1.0, 0.3, 0.1, 1.0}}, {"emissive", 3.0}}}}}}};
}

// The rocket's rate: `on` from `t0` to `t1` (step keys), 0 elsewhere.
void writeRocketProject(const fs::path& file, double t0, double t1, double start, double end, const std::string& out) {
    nlohmann::json keys = nlohmann::json::array();
    if (t0 > 0.0) {
        keys.push_back({{"time", 0.0}, {"value", 0.0}, {"interp", "step"}});
    }
    keys.push_back({{"time", t0}, {"value", 300.0}, {"interp", "step"}});
    keys.push_back({{"time", t1}, {"value", 0.0}, {"interp", "step"}});
    const nlohmann::json j = {
        {"format", "avgen-project"},
        {"version", 4},
        {"assets", {{"scene", {{"kind", "composition"}, {"path", "rocket.scene.json"}}}}},
        {"timeline",
         {{"enabled", true},
          {"cues", nlohmann::json::array()},
          {"tracks",
           {{{"target", "particles/rocket/spawnRate"}, {"component", -1}, {"enabled", true}, {"timeBase", "seconds"},
             {"mode", "replace"}, {"loopLength", 0.0}, {"keys", keys}}}}}},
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

// ADR-2235 (sim-only pre-roll): a field-driven system -- a simulated ADR-032 grid (injected by a sphere, advected by a
// spiral) that pushes the particles, the spiral itself as a velocity field, and a noise spawn mask -- so a frame that
// skips the grid's step or the field block would leave different pools.
nlohmann::json fieldScene() {
    return {{"format", "avgen-scene"},
            {"version", 1},
            {"name", "field preroll"},
            {"camera", {{"mode", 1}, {"position", {0.0, 3.0, 12.0}}, {"target", {0.0, 3.0, 0.0}}, {"fov", 55.0}}},
            {"environment", {{"background", {0.02, 0.02, 0.04}}}},
            {"grids",
             {{{"name", "smoke"}, {"enabled", true}, {"mode", "scalar"}, {"wrap", "clamp"}, {"resolution", {16, 16, 16}},
               {"boundsMin", {-6.0, -1.0, -6.0}}, {"boundsMax", {6.0, 11.0, 6.0}}, {"injectField", "source"},
               {"velocityField", "lift"}, {"injectRate", 2.5}, {"advect", 1.0}, {"diffusion", 0.0},
               {"diffuseIterations", 2}, {"dissipation", 0.12}, {"simRate", 60.0}, {"maxSubSteps", 4}, {"seed", 11},
               {"seedAmount", 0.0}}}},
            {"nodes",
             {{{"name", "source"}, {"kind", "field"}, {"position", {0.0, 1.0, 0.0}},
               {"field", {{"kind", "sphere"}, {"radius", 2.0}, {"softness", 1.0}, {"strength", 1.0},
                          {"falloff", {{"kind", "smoothstep"}, {"inner", 0.0}, {"outer", 3.0}}}}}},
              {{"name", "lift"}, {"kind", "field"}, {"position", {0.0, 0.0, 0.0}},
               {"field", {{"kind", "spiral"}, {"axis", {0.0, 1.0, 0.0}}, {"spiralBias", 0.35}, {"strength", 4.0},
                          {"falloff", {{"kind", "none"}}}}}},
              {{"name", "smokeGrid"}, {"kind", "field"}, {"position", {0.0, 0.0, 0.0}},
               {"field", {{"kind", "grid"}, {"reference", "smoke"}, {"strength", 1.0}, {"falloff", {{"kind", "none"}}}}}},
              {{"name", "mask"}, {"kind", "field"}, {"position", {0.0, 0.0, 0.0}},
               {"field", {{"kind", "noise"}, {"frequency", 0.6}, {"strength", 1.0}, {"falloff", {{"kind", "none"}}}}}},
              {{"name", "motes"},
               {"kind", "particles"},
               {"particles",
                {{"enabled", true}, {"capacity", 4096}, {"seed", 9}, {"shape", "box"}, {"position", {0.0, 1.0, 0.0}},
                 {"extent", {3.0, 0.5, 3.0}}, {"spawnRate", 300.0}, {"lifetimeMin", 1.5}, {"lifetimeMax", 2.0},
                 {"direction", {0.0, 1.0, 0.0}}, {"spread", 0.5}, {"speedMin", 0.5}, {"speedMax", 1.0},
                 {"sizeStart", 0.04}, {"sizeEnd", 0.02}, {"emissive", 2.0}, {"emitMaskField", "mask"},
                 {"fieldForces",
                  {{{"field", "smokeGrid"}, {"mode", "force"}, {"strength", 3.0}},
                   {{"field", "lift"}, {"mode", "velocity"}, {"strength", 0.4}}}}}}}}}};
}

// A range job whose pools are read, byte for byte, at its first frame (after the pre-roll). `simOnly` off plays every
// pre-roll frame through the whole renderer: the reference.
struct PoolsAtStart {
    std::vector<rendering::ParticleRenderer::PoolBytes> pools;
    std::uint32_t preRollFrames = 0;
    std::uint32_t simOnlyFrames = 0;
};
PoolsAtStart poolsAtStart(gpu::Context& ctx, gpu::ShaderLibrary& shaders, const char* project, bool simOnly,
                          bool autoExposure = false) {
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    REQUIRE(engine->loadProject(project).has_value());
    if (autoExposure) {
        auto* mode = engine->params().findAs<int>("camera/exposure/mode");
        REQUIRE(mode != nullptr);
        mode->setBase(1);
        engine->params().resetFinals();
    }
    app::RenderSettings settings = engine->renderSettings();
    app::RenderJob job(ctx, shaders, std::move(engine), settings, fs::path("."));
    job.setSimOnlyPreRollForTest(simOnly);
    PoolsAtStart out;
    bool read = false;
    job.setFrameHook([&](app::Engine&, const FrameTime&,
                         rendering::SceneRenderer& renderer) -> Result<app::FrameHookStatus> {
        if (read) {
            return app::FrameHookStatus::Ready;
        }
        read = true;
        rendering::ParticleRenderer& particles = renderer.particles();
        for (std::size_t i = 0; i < particles.systems(); ++i) {
            auto bytes = particles.readPoolBytes(i);
            if (!bytes) {
                return std::unexpected(bytes.error());
            }
            out.pools.push_back(std::move(*bytes));
        }
        return app::FrameHookStatus::Ready;
    });
    REQUIRE(job.start().has_value());
    REQUIRE(job.run().has_value());
    out.preRollFrames = job.progress().preRollFrames;
    out.simOnlyFrames = job.preRollSimOnlyFrames();
    REQUIRE(read);
    return out;
}

void checkSamePools(const PoolsAtStart& sim, const PoolsAtStart& full) {
    REQUIRE(sim.pools.size() == full.pools.size());
    REQUIRE_FALSE(sim.pools.empty());
    for (std::size_t i = 0; i < sim.pools.size(); ++i) {
        INFO("system " << i);
        CHECK((sim.pools[i].particles == full.pools[i].particles));
        CHECK((sim.pools[i].deadList == full.pools[i].deadList));
        CHECK((sim.pools[i].aliveList == full.pools[i].aliveList));
        CHECK((sim.pools[i].counters == full.pools[i].counters));
        CHECK((sim.pools[i].history == full.pools[i].history));
    }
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
        std::ofstream("rocket.scene.json") << rocketScene().dump(1);
        std::ofstream("field.scene.json") << fieldScene().dump(1);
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
        const app::ParticlePreRoll roll = app::particlePreRoll(*e, 3.0, 30.0);
        CHECK(roll.frames == 45); // the burst is 1.0 s old: alive, 1.5 s = 45 frames
        CHECK(roll.continuous.empty()); // a burst is not continuous
    }
    {
        auto e = loadAt("burst.json", 5.0);
        CHECK(app::particlePreRoll(*e, 5.0, 30.0).frames == 0); // the only burst is 3 s old: nothing can be alive
    }
    {
        auto e = loadAt("burst.json", 1.0);
        CHECK(app::particlePreRoll(*e, 1.0, 30.0).frames == 0); // the burst is still to come
    }
    {
        auto e = loadAt("both.json", 5.0);
        const app::ParticlePreRoll roll = app::particlePreRoll(*e, 5.0, 30.0);
        CHECK(roll.frames == 61); // the continuous emitter: its 2.0 s lifetime and the frame before it (ADR-2393)
        CHECK(roll.continuous.empty()); // exact: the ring's S comes from the CPU pass, not from the pool
    }
}

namespace {
app::RenderProgress runJob(gpu::Context& ctx, gpu::ShaderLibrary& shaders, const char* project, bool preRoll) {
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    REQUIRE(engine->loadProject(project).has_value());
    app::RenderSettings settings = engine->renderSettings();
    settings.preRoll = preRoll;
    app::RenderJob job(ctx, shaders, std::move(engine), settings, fs::path("."));
    REQUIRE(job.start().has_value());
    REQUIRE(job.run().has_value());
    return job.progress();
}

struct Stats {
    double meanLuma = 0.0;
    std::size_t lit = 0; // pixels above a dim threshold: how much of the frame the particles cover
};
Stats stats(const std::vector<std::uint8_t>& rgba) {
    Stats s;
    const std::size_t n = rgba.size() / 4;
    for (std::size_t i = 0; i < n; ++i) {
        const double y = 0.2126 * rgba[i * 4] + 0.7152 * rgba[i * 4 + 1] + 0.0722 * rgba[i * 4 + 2];
        s.meanLuma += y;
        s.lit += y > 24.0 ? 1u : 0u;
    }
    s.meanLuma /= static_cast<double>(n);
    return s;
}
} // namespace

TEST_CASE("a range render starting inside a burst's life has the full render's particles, exactly",
          "[gpu][render][particles][r4][adr2235]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_gpu");
    // Bursts only. The shell bursts at 2.0 s; the range starts 0.6 s into its sparks' life. 2.6 s is the full
    // render's frame 78. The pool is empty before the burst in both renders, so the spawns take the same slots.
    writeProject("full.json", "burst.scene.json", 2.0, 0.0, 2.7, "full");
    writeProject("range.json", "burst.scene.json", 2.0, 2.6, 2.7, "range");
    writeProject("skipped.json", "burst.scene.json", 2.0, 2.6, 2.7, "skipped");
    runJob(*ctx, shaders, "full.json", true);
    const app::RenderProgress rolled = runJob(*ctx, shaders, "range.json", true);
    const app::RenderProgress skipped = runJob(*ctx, shaders, "skipped.json", false);
    REQUIRE(ctx->errorCount() == 0);

    CHECK(rolled.preRollFrames == 45); // the shell's 1.5 s lifetime
    CHECK(rolled.preRollSeconds > 0.0);
    CHECK_FALSE(rolled.preRollSkipped);
    CHECK(rolled.seamWarning.empty()); // bursts only: seam-exact, no warning
    // EXACT: the coordinator's offline rule, no tolerance, for a burst system.
    const auto full = frame(f.dir / "full", 78);
    CHECK((frame(f.dir / "range", 0) == full));
    CHECK((frame(f.dir / "range", 2) == frame(f.dir / "full", 80)));
    // The opt-out: recorded as skipped, no frames played -- and the picture lacks the sparks, which is the control that
    // the comparison above can see the difference.
    CHECK(skipped.preRollSkipped);
    CHECK(rolled.missing.empty());
    CHECK_FALSE(skipped.missing.empty()); // ADR-3448: said by name
    CHECK(skipped.preRollFrames == 0);
    CHECK((frame(f.dir / "skipped", 0) != full));
}

TEST_CASE("a standing-rate emitter's range render is the full render, byte for byte",
          "[gpu][render][particles][r5][adr2393]") {
    // ADR-2393 (R5). A standing emitter's particles used to take pool slots by the pool's history, so a range could only
    // match statistically (mean luminance within 1.5%, lit pixels within 6%) and its particles jumped at a chunk seam. A
    // spawn's slot and seed now come from its identity on the timeline: the ring's S (the job's CPU pass over the frames
    // before the range) and the spawn's index in its frame. The range's frames are the full render's, exactly -- and
    // the job has nothing to warn about.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_continuous");
    writeProject("full.json", "both.scene.json", 2.0, 0.0, 5.1, "full");    // 5.0 s: frame 150; the shell long dead
    writeProject("range.json", "both.scene.json", 2.0, 5.0, 5.1, "range");
    const app::RenderProgress full = runJob(*ctx, shaders, "full.json", true);
    const app::RenderProgress rolled = runJob(*ctx, shaders, "range.json", true);
    REQUIRE(ctx->errorCount() == 0);
    CHECK(rolled.preRollFrames == 61);
    CHECK(rolled.seamWarning.empty());
    CHECK(full.particleSpawnsWithheld == 0);
    CHECK(rolled.particleSpawnsWithheld == 0);
    for (int k = 0; k < 3; ++k) {
        INFO("frame " << k);
        const auto a = frame(f.dir / "full", 150 + k);
        REQUIRE(stats(a).lit > 0); // the control: there is something to compare
        CHECK((a == frame(f.dir / "range", k)));
    }
}

TEST_CASE("no seam warning for a range from 0, or for a scene of bursts only", "[gpu][render][particles][r4][adr2235]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_nowarn");
    writeProject("from0.json", "both.scene.json", 2.0, 0.0, 0.1, "from0");      // continuous, but from 0
    writeProject("bursts.json", "burst.scene.json", 2.0, 2.6, 2.7, "bursts");    // after 0, bursts only
    CHECK(runJob(*ctx, shaders, "from0.json", true).seamWarning.empty());
    CHECK(runJob(*ctx, shaders, "bursts.json", true).seamWarning.empty());
    REQUIRE(ctx->errorCount() == 0);
}

TEST_CASE("an intermittent emitter whose pool the timeline proves empty is pre-rolled back to its run, exactly",
          "[gpu][render][particles][r4][adr2235]") {
    // The rocket's rate is on from 2.0 s to 2.5 s; its sparks live 0.7 s; the range starts at 2.8 s. One lifetime back
    // (2.1 s) the run is already going, so the pre-roll walks back to the run's start, 2.0 s -- and the 0.7 s before that
    // hold no emission, so the pool was empty there in a render from 0 as well. One frame more, so the run's first frame
    // is not the pre-roll's dt = 0 frame: 25 frames, exact.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_intermittent");
    writeRocketProject("lengths.json", 2.0, 2.5, 0.0, 0.1, "x");
    {
        auto e = loadAt("lengths.json", 2.8);
        const app::ParticlePreRoll roll = app::particlePreRoll(*e, 2.8, 30.0);
        CHECK(roll.frames == 25);         // back to 2.0 s and one frame before it (the run's first frame keeps its dt), not one lifetime (21)
        CHECK(roll.continuous.empty());   // proven: exact, no seam warning
    }
    writeRocketProject("full.json", 2.0, 2.5, 0.0, 2.9, "full");    // 2.8 s is frame 84
    writeRocketProject("range.json", 2.0, 2.5, 2.8, 2.9, "range");
    runJob(*ctx, shaders, "full.json", true);
    const app::RenderProgress rolled = runJob(*ctx, shaders, "range.json", true);
    REQUIRE(ctx->errorCount() == 0);
    CHECK(rolled.preRollFrames == 25);
    CHECK(rolled.seamWarning.empty());
    CHECK((frame(f.dir / "range", 0) == frame(f.dir / "full", 84)));
    CHECK((frame(f.dir / "range", 2) == frame(f.dir / "full", 86)));
}

TEST_CASE("an emitter the timeline cannot prove empty is pre-rolled one lifetime and is exact all the same",
          "[render][particles][r4][adr2235][adr2393]") {
    // The rate is on from 0 s: the walk back reaches the song's start, so there is no empty pool to begin from. With the
    // ring seeded from the spawn that no longer matters: one lifetime and the frame before it, and no seam warning.
    Fixture f("particle_preroll_unprovable");
    writeRocketProject("since0.json", 0.0, 2.5, 0.0, 0.1, "x");
    auto e = loadAt("since0.json", 2.2);
    const app::ParticlePreRoll roll = app::particlePreRoll(*e, 2.2, 30.0);
    CHECK(roll.frames == 22);
    CHECK(roll.continuous.empty());
}

TEST_CASE("a pre-roll never starts on a frame an exact system emits on: a burst exactly one lifetime back is exact",
          "[gpu][render][particles][r4][adr2235]") {
    // The shell bursts at 1.1 s and lives 1.5 s; the range starts at 2.6 s -- so one lifetime back is the burst's own
    // frame. A clock's first tick has dt = 0: the burst would be born there without its first step of motion, which a
    // render from 0 gives it. The pre-roll therefore starts one frame earlier: 46 frames, and the range is exact.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_edge");
    writeProject("lengths.json", "burst.scene.json", 1.1, 0.0, 0.1, "x");
    {
        auto e = loadAt("lengths.json", 2.6);
        CHECK(app::particlePreRoll(*e, 2.6, 30.0).frames == 46);
    }
    writeProject("full.json", "burst.scene.json", 1.1, 0.0, 2.7, "full");     // 2.6 s is frame 78
    writeProject("range.json", "burst.scene.json", 1.1, 2.6, 2.7, "range");
    runJob(*ctx, shaders, "full.json", true);
    const app::RenderProgress rolled = runJob(*ctx, shaders, "range.json", true);
    REQUIRE(ctx->errorCount() == 0);
    CHECK(rolled.preRollFrames == 46);
    CHECK(rolled.seamWarning.empty());
    CHECK((frame(f.dir / "range", 0) == frame(f.dir / "full", 78)));
    CHECK((frame(f.dir / "range", 2) == frame(f.dir / "full", 80)));
}

TEST_CASE("a simulate-only pre-roll leaves the particle pools a full pre-roll leaves, byte for byte",
          "[gpu][render][particles][r4][adr2235][sim-only]") {
    // ADR-2235: the pre-roll frames beyond max(ring, clouds, 1) run simulate-only -- the engine update, the field block,
    // the spline table, the ADR-032 grid's step and the particle passes, no raster, clouds, post or readback. The
    // particle compute reads nothing a frame draws, so the pools at the range's first frame -- the particle records, the
    // dead and alive lists (slot layout and order), the counters and the trail history -- are the same bytes as a
    // pre-roll that drew every frame. Three scenes: an intermittent emitter (exact, 25 frames), a burst plus a
    // continuous emitter (statistical, one lifetime), and a field-driven system (a simulated grid, a velocity field and
    // a noise spawn mask).
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_sim_only");
    writeRocketProject("rocket.json", 2.0, 2.5, 2.8, 2.9, "rocket");
    writeProject("both.json", "both.scene.json", 1.1, 5.0, 5.1, "both");
    {
        const nlohmann::json j = {
            {"format", "avgen-project"},
            {"version", 4},
            {"assets", {{"scene", {{"kind", "composition"}, {"path", "field.scene.json"}}}}},
            {"render", {{"width", 128}, {"height", 72}, {"fps", 30}, {"start", 3.0}, {"end", 3.1}, {"output", "png"},
                        {"path", "field"}}}};
        std::ofstream("field.json") << j.dump(1);
    }
    for (const char* project : {"rocket.json", "both.json", "field.json"}) {
        INFO(project);
        const PoolsAtStart sim = poolsAtStart(*ctx, shaders, project, true);
        const PoolsAtStart full = poolsAtStart(*ctx, shaders, project, false);
        REQUIRE(ctx->errorCount() == 0);
        CHECK(sim.preRollFrames == full.preRollFrames);
        CHECK(sim.simOnlyFrames + 1 == sim.preRollFrames); // no clouds, no ring: one full frame, the rest sim-only
        CHECK(full.simOnlyFrames == 0);
        CHECK(sim.preRollFrames > 1);
        checkSamePools(sim, full);
    }
}

TEST_CASE("a scene whose skipped passes keep state the particle frames cannot step pre-rolls in full",
          "[gpu][render][particles][r4][adr2235][sim-only]") {
    // ADR-2235: automatic exposure is an IIR that meters the drawn picture (ADR-385), so a frame that draws nothing
    // cannot step it; the job then draws every pre-roll frame (and says so) rather than leave a different exposure.
    // (A Post / Late shader layer with a persistent target takes the same path.)
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_sim_only_fallback");
    writeRocketProject("rocket.json", 2.0, 2.5, 2.8, 2.9, "rocket");
    const PoolsAtStart manual = poolsAtStart(*ctx, shaders, "rocket.json", true, false);
    const PoolsAtStart automatic = poolsAtStart(*ctx, shaders, "rocket.json", true, true);
    REQUIRE(ctx->errorCount() == 0);
    CHECK(manual.simOnlyFrames > 0);      // the control: the same scene with manual exposure does run sim-only
    CHECK(automatic.simOnlyFrames == 0);  // automatic exposure: every frame drawn
    CHECK(automatic.preRollFrames == manual.preRollFrames);
}

// ---- ADR-2393 (R5): spawn-id seeding and the ring -----------------------------------------------------------------

namespace {

// A route-driven rate: lfo.wob (a pure function of time, so the seek's replay rebuilds it) added to the drizzle's rate,
// which then varies between 100 and 700 a second. Both scenes carry the drizzle; the shell never bursts here.
void writeRouteProject(const fs::path& file, double start, double end, const std::string& out) {
    const nlohmann::json j = {
        {"format", "avgen-project"},
        {"version", 4},
        {"assets", {{"scene", {{"kind", "composition"}, {"path", "both.scene.json"}}}}},
        {"parameters", {{"sources/wob/rate", 0.37}, {"particles/drizzle/spawnRate", 100.0}}},
        {"sources", {{{"kind", "lfo"}, {"name", "wob"}, {"settings", {{"shape", "sine"}}}}}},
        {"routes",
         {{{"source", "lfo.wob"}, {"target", "particles/drizzle/spawnRate"}, {"amount", 600.0}, {"op", "add"},
           {"polarity", "unipolar"}, {"chain", nlohmann::json::object()}}}},
        {"render",
         {{"width", 128}, {"height", 72}, {"fps", 30}, {"start", start}, {"end", end}, {"output", "png"}, {"path", out}}}};
    std::ofstream(file) << j.dump(1);
}

// What a job's frame hook sees of one system's spawn ring before each frame it is asked to draw: the cumulative spawn
// count S (the ledger's total) and the frame's instant.
struct RingTrace {
    std::vector<std::uint64_t> total;
    std::vector<double> time;
};
RingTrace traceRing(gpu::Context& ctx, gpu::ShaderLibrary& shaders, const char* project, const std::string& system) {
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    REQUIRE(engine->loadProject(project).has_value());
    app::RenderSettings settings = engine->renderSettings();
    app::RenderJob job(ctx, shaders, std::move(engine), settings, fs::path("."));
    RingTrace out;
    job.setFrameHook([&](app::Engine& e, const FrameTime& t, rendering::SceneRenderer& renderer) -> Result<app::FrameHookStatus> {
        for (const auto& w : renderer.particles().spawnsWithheld(e.scene())) {
            if (w.system == system) {
                out.total.push_back(w.spawns);
                out.time.push_back(t.renderTime);
            }
        }
        return app::FrameHookStatus::Ready;
    });
    REQUIRE(job.start().has_value());
    REQUIRE(job.run().has_value());
    REQUIRE(ctx.errorCount() == 0);
    return out;
}

} // namespace

TEST_CASE("a route-driven emitter's range render is the full render, byte for byte",
          "[gpu][render][particles][r5][adr2393]") {
    // The route's source is a pure function of the instant, so the seek's replay rebuilds it (ADR-2239) and the job's
    // CPU pass over the frames before the range counts the spawns a render from 0 had emitted. A varying rate, so that
    // S is not a multiple of anything.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_route");
    writeRouteProject("full.json", 0.0, 5.1, "full");
    writeRouteProject("range.json", 5.0, 5.1, "range");
    runJob(*ctx, shaders, "full.json", true);
    const app::RenderProgress rolled = runJob(*ctx, shaders, "range.json", true);
    REQUIRE(ctx->errorCount() == 0);
    CHECK(rolled.seamWarning.empty());
    CHECK(rolled.preRollFrames > 0);
    for (int k = 0; k < 3; ++k) {
        INFO("frame " << k);
        const auto a = frame(f.dir / "full", 150 + k);
        REQUIRE(stats(a).lit > 0);
        CHECK((a == frame(f.dir / "range", k)));
    }
}

namespace {
// The log lines a job writes while it traces a range's spawn ring: the trace, and what was said about the spawn pass.
struct PassTrace {
    RingTrace trace;
    std::string log;
};
PassTrace tracePass(gpu::Context& ctx, gpu::ShaderLibrary& shaders, const char* project, const std::string& system,
                    bool forceFull) {
    std::ostringstream captured;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(captured);
    sink->set_level(spdlog::level::info);
    auto logger = spdlog::default_logger();
    const auto level = logger->level();
    logger->set_level(spdlog::level::info);
    logger->sinks().push_back(sink);
    if (forceFull) {
        setenv("AVGEN_SPAWN_BASE_FULL", "1", 1);
    }
    PassTrace out;
    out.trace = traceRing(ctx, shaders, project, system);
    unsetenv("AVGEN_SPAWN_BASE_FULL");
    logger->sinks().pop_back();
    logger->set_level(level);
    out.log = captured.str();
    return out;
}
} // namespace

TEST_CASE("the range-start spawn pass evaluates only the drivers, and counts what the full update counts",
          "[gpu][render][particles][r5][adr2393]") {
    // ADR-2393 (amendment): the CPU pass over the frames before a range runs `Engine::updateDrivers` -- the audio, the cues,
    // the sources, the timeline's tracks and the routes -- not the whole update, when nothing the rest of the update does can
    // reach a particle system's rate, burst, lifetime or visibility. Its count is the full update's: the same ring at the
    // range's first frame, for a track-driven burst, a standing rate and a route on an LFO.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_driver_pass");
    struct Arm {
        const char* name;
        const char* system;
        std::function<void(const char*, double, double)> write;
    };
    const std::vector<Arm> arms{
        {"route", "drizzle", [](const char* file, double s, double e) { writeRouteProject(file, s, e, "x"); }},
        {"standing", "drizzle",
         [](const char* file, double s, double e) { writeProject(file, "both.scene.json", 2.0, s, e, "x"); }},
        {"rocket", "rocket",
         [](const char* file, double s, double e) { writeRocketProject(file, 2.0, 2.5, s, e, "x"); }},
    };
    for (const Arm& arm : arms) {
        INFO(arm.name);
        arm.write("range.json", 3.0, 3.1);
        const PassTrace light = tracePass(*ctx, shaders, "range.json", arm.system, false);
        const PassTrace full = tracePass(*ctx, shaders, "range.json", arm.system, true);
        REQUIRE_FALSE(light.trace.total.empty());
        REQUIRE(light.trace.total.size() == full.trace.total.size());
        for (std::size_t k = 0; k < light.trace.total.size(); ++k) {
            CHECK(light.trace.total[k] == full.trace.total[k]);
        }
        CHECK(light.trace.total.front() > 0);
        CHECK(light.log.find("by the drivers-only pass") != std::string::npos);
        CHECK(full.log.find("by the full update") != std::string::npos);
        CHECK(full.log.find("AVGEN_SPAWN_BASE_FULL=1") != std::string::npos); // and says why
    }
}

TEST_CASE("S at a range start equals the full render's cumulative spawn count at that frame",
          "[gpu][render][particles][r5][adr2393]") {
    // S is the ring's cumulative spawn count before a frame. A range computes it on the CPU (the first-tick rule:
    // frame 0 at dt = 0, and the pre-roll's own first tick, which owes no rate, carries the difference), so the count the
    // renderer holds at the range's first frame is the one a render from 0 holds there. Three starts: a varying
    // routed rate; a standing rate; and the rocket's run, whose pre-roll start `settleStart` moved off the one-lifetime
    // start (25 frames, where one lifetime is 21).
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_s");
    struct Arm {
        const char* name;
        const char* system;
        double start;
        std::function<void(const char*, double, double)> write; // (file, start, end)
    };
    const std::vector<Arm> arms{
        {"route", "drizzle", 5.0, [](const char* file, double s, double e) { writeRouteProject(file, s, e, "x"); }},
        {"standing", "drizzle", 5.0,
         [](const char* file, double s, double e) { writeProject(file, "both.scene.json", 2.0, s, e, "x"); }},
        {"rocket", "rocket", 2.8,
         [](const char* file, double s, double e) { writeRocketProject(file, 2.0, 2.5, s, e, "x"); }},
    };
    for (const Arm& arm : arms) {
        INFO(arm.name);
        arm.write("full.json", 0.0, arm.start + 0.2); // a little past the range: the last range frame is in it
        arm.write("range.json", arm.start, arm.start + 0.1);
        const RingTrace full = traceRing(*ctx, shaders, "full.json", arm.system);
        const RingTrace range = traceRing(*ctx, shaders, "range.json", arm.system);
        REQUIRE_FALSE(range.total.empty());
        // the range's first frame, found by its instant in the full render's trace (the film's first frame, at 0, is not
        // one the hook sees, so an index by frame number is one off)
        std::size_t first = 0;
        while (first < full.time.size() && std::abs(full.time[first] - range.time[0]) > 1.0e-6) {
            ++first;
        }
        REQUIRE(first < full.time.size());
        REQUIRE(full.total.size() >= first + range.total.size());
        for (std::size_t k = 0; k < range.total.size(); ++k) {
            INFO("range frame " << k << " at " << range.time[k] << " s");
            CHECK(range.total[k] == full.total[first + k]);
        }
        CHECK(full.total[first] > 0);
        if (std::string(arm.name) == "rocket") {
            // the control for "settleStart moved it": the pre-roll is 25 frames, not the lifetime's 21
            auto e = loadAt("range.json", arm.start);
            CHECK(app::particlePreRoll(*e, arm.start, 30.0).frames == 25);
        }
    }
}

namespace {
// A scene with the drizzle's pool cut to `capacity` slots (the smallest is 64), its rate and lifetime as given, and
// optionally a fill-once system: a standing burst equal to its capacity with a lifetime longer than the film.
nlohmann::json overflowScene(std::uint32_t capacity, double rate, double life, bool fillOnce) {
    auto scene = particleScene(true);
    auto& drizzle = scene["nodes"][1]["particles"];
    drizzle["capacity"] = capacity;
    drizzle["spawnRate"] = rate;
    drizzle["lifetimeMin"] = life;
    drizzle["lifetimeMax"] = life;
    if (fillOnce) {
        auto& shell = scene["nodes"][0]["particles"];
        shell["capacity"] = 200;
        shell["burst"] = 200.0;
        shell["lifetimeMin"] = 1000.0;
        shell["lifetimeMax"] = 1000.0;
        shell["speedMin"] = 0.2;
        shell["speedMax"] = 0.4;
        shell["gravity"] = {0.0, 0.0, 0.0};
    }
    return scene;
}
void writeSceneProject(const char* project, const char* sceneFile, double start, double end, const char* out) {
    const nlohmann::json p = {
        {"format", "avgen-project"},
        {"version", 4},
        {"assets", {{"scene", {{"kind", "composition"}, {"path", sceneFile}}}}},
        {"render", {{"width", 128}, {"height", 72}, {"fps", 30}, {"start", start}, {"end", end}, {"output", "png"},
                    {"path", out}}}};
    std::ofstream(project) << p.dump(1);
}
} // namespace

TEST_CASE("an overflowing pool withholds the newest spawns, says so, and a fill-once pool never refills",
          "[gpu][render][particles][r5][adr2393]") {
    // ADR-2393 (coordinator ruling 2026-12-07). A 64-slot pool fed 400 spawns a second for particles that live 2 s cannot
    // hold them: it fills, and the NEWEST spawns are withheld (as when the pool was full before the ring) -- nothing
    // alive is overwritten. The withheld count is every spawn the owed arithmetic asked for beyond the 64 slots, logged
    // once by name and reported in the job's progress. A fill-once system (a standing burst equal to its capacity, a
    // lifetime longer than the film -- the Astral Forge faces, the fish schools) fills on its first frame and is never
    // reborn: the same particles, at the same ages, on every later frame.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_withheld");
    std::ofstream("wrap.scene.json") << overflowScene(64, 400.0, 2.0, true).dump(1);
    writeSceneProject("wrap.json", "wrap.scene.json", 0.0, 1.0, "wrap");

    const test::LogCapture captured(spdlog::level::warn); // ADR-2882: whatever level the binary's default logger is at

    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    REQUIRE(engine->loadProject("wrap.json").has_value());
    app::RenderSettings settings = engine->renderSettings();
    app::RenderJob job(*ctx, shaders, std::move(engine), settings, fs::path("."));
    std::vector<rendering::ParticleSnapshot> drizzle, shellA, shellB;
    std::uint64_t spawns = 0, withheld = 0, shellSpawns = 0;
    std::size_t calls = 0;
    job.setFrameHook([&](app::Engine& e, const FrameTime&, rendering::SceneRenderer& renderer) -> Result<app::FrameHookStatus> {
        ++calls;
        if (calls == 10 || calls == 30) {
            for (const auto& w : renderer.particles().spawnsWithheld(e.scene())) {
                if (w.system == "drizzle" && calls == 30) {
                    spawns = w.spawns;
                    withheld = w.count;
                }
                if (w.system == "shell" && calls == 30) {
                    shellSpawns = w.spawns;
                }
            }
            for (std::size_t i = 0; i < renderer.particles().systems(); ++i) {
                auto snap = renderer.particles().readParticles(i);
                if (!snap) {
                    return std::unexpected(snap.error());
                }
                const std::string& name = e.scene().particles[i].name;
                if (name == "drizzle" && calls == 30) {
                    drizzle = std::move(*snap);
                } else if (name == "shell") {
                    (calls == 10 ? shellA : shellB) = std::move(*snap);
                }
            }
        }
        return app::FrameHookStatus::Ready;
    });
    REQUIRE(job.start().has_value());
    REQUIRE(job.run().has_value());
    REQUIRE(ctx->errorCount() == 0);

    REQUIRE(calls >= 30);
    // the pool holds exactly 64 particles, the FIRST 64 spawns (the newest were withheld), none overwritten
    CHECK(spawns == 64);
    REQUIRE(drizzle.size() == 64);
    float oldest = 0.0f;
    for (const auto& p : drizzle) {
        CHECK(p.life > 0.0f);
        oldest = std::max(oldest, p.age);
    }
    CHECK(oldest > 0.5f); // nothing was reborn: the first spawns are still the pool's occupants, and old
    CHECK(withheld > 0);
    // 400 a second for the 29 frames that have run since the first is about 373 owed; 64 were born, the rest withheld
    CHECK(withheld + spawns >= 360);
    CHECK(withheld + spawns <= 400);
    // fill-once: full on the first frame, and the later frame holds the same particles, only older
    CHECK(shellSpawns == 200);
    REQUIRE(shellA.size() == 200);
    REQUIRE(shellB.size() == 200);
    for (std::size_t i = 0; i < 200; ++i) {
        REQUIRE(shellA[i].life == shellB[i].life);   // no rebirth: the same lives (a rebirth rerolls them)
        REQUIRE(shellA[i].seed == shellB[i].seed);
        REQUIRE(shellB[i].age > shellA[i].age);
    }
    CHECK(job.progress().particleSpawnsWithheld >= withheld);
    const std::string log = captured.str();
    CHECK(log.find("withheld") != std::string::npos);
    CHECK(log.find("'drizzle'") != std::string::npos);
    CHECK(log.find("particle system 'drizzle'") != std::string::npos); // the budget warning, by name, at the start
}

TEST_CASE("a range render across an overflowing window is the full render, byte for byte",
          "[gpu][render][particles][r5][adr2393]") {
    // The headroom is a function of the ledger, and the ledger a range starts with is the one the CPU pass built from the
    // same arithmetic, so the spawns a range withholds are the ones a render from 0 withheld. A 64-slot pool, 300
    // spawns a second, a 1.5 s lifetime: overflowing from the first second on, and at the range's start (5.0 s) the pool
    // is a rolling mixture of ages.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_withheld_range");
    std::ofstream("over.scene.json") << overflowScene(64, 300.0, 1.5, false).dump(1);
    writeSceneProject("full.json", "over.scene.json", 0.0, 5.1, "full");
    writeSceneProject("range.json", "over.scene.json", 5.0, 5.1, "range");
    const app::RenderProgress full = runJob(*ctx, shaders, "full.json", true);
    const app::RenderProgress rolled = runJob(*ctx, shaders, "range.json", true);
    REQUIRE(ctx->errorCount() == 0);
    CHECK(full.particleSpawnsWithheld > 0);
    CHECK(rolled.particleSpawnsWithheld > 0); // the range's count includes the frames its CPU pass walked
    for (int k = 0; k < 3; ++k) {
        INFO("frame " << k);
        const auto a = frame(f.dir / "full", 150 + k);
        REQUIRE(stats(a).lit > 0);
        CHECK((a == frame(f.dir / "range", k)));
    }
}
