// ADR-2235 part 2 (R4 E): an offline range render plays in the particles a render from 0 has alive at its start.
//
// Neon Dreams' fireworks are one-frame `burst`s on timeline tracks. The ADR-360 pool warm-up re-runs the simulation
// against the arriving frame's scene, so a burst before a range's start was never emitted, and `--particle-warmup
// 240` left the reveal's frame byte-identical (R4 VERDICT). The render job's seek pre-roll now renders the real frames
// over the longest lifetime among systems that can have live particles at the start -- computed per scene, 0 when none
// can. A BURST system whose pool is empty at the pre-roll's start gets exactly the full render's particles (the
// coordinator's offline rule, no tolerance). A CONTINUOUS emitter cannot: a spawn's pool slot, which its seed hashes,
// depends on the pool's whole history (ADR-015), so it is checked statistically and the job warns that it is not
// seam-exact. The opt-out (`RenderSettings::preRoll` false) is recorded, never silent.

#include "app/engine.hpp"
#include "app/render_job.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/particle_renderer.hpp"
#include "rendering/scene_renderer.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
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
        CHECK(roll.frames == 60); // the continuous emitter: its 2.0 s lifetime
        CHECK(roll.continuous == std::vector<std::string>{"drizzle"});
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
    CHECK(skipped.preRollFrames == 0);
    CHECK((frame(f.dir / "skipped", 0) != full));
}

TEST_CASE("a continuous emitter's range render matches the full render statistically, and says it is not seam-exact",
          "[gpu][render][particles][r4][adr2235]") {
    // A continuous emitter's particles take pool slots by the pool's history, so a range cannot have the full render's
    // particles bit for bit (ADR-2235's documented gap). What it must have: the same particles in number, and a frame
    // that differs only in which seeds landed where -- the same coverage and the same brightness, within the bounds
    // below -- and the job must name the system in its seam warning.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    Fixture f("particle_preroll_continuous");
    writeProject("full.json", "both.scene.json", 2.0, 0.0, 5.1, "full");    // 5.0 s: frame 150; the shell long dead
    writeProject("range.json", "both.scene.json", 2.0, 5.0, 5.1, "range");
    runJob(*ctx, shaders, "full.json", true);
    const app::RenderProgress rolled = runJob(*ctx, shaders, "range.json", true);
    REQUIRE(ctx->errorCount() == 0);
    CHECK(rolled.preRollFrames == 60);
    CHECK(rolled.seamWarning == "continuous particle systems are not seam-exact: drizzle");

    // Tolerances (stated, with their reasons): the drizzle emits 400 particles a second for 2 s, so ~800 are alive in
    // both renders; the scatter of a different seed set moves the frame's mean luminance by well under 1% and the lit
    // pixel count by a few percent. Bounds: mean luminance within 1.5% relative, lit pixels within 6% relative.
    for (int k = 0; k < 3; ++k) {
        const Stats a = stats(frame(f.dir / "full", 150 + k));
        const Stats b = stats(frame(f.dir / "range", k));
        INFO("frame " << k << ": mean luma " << a.meanLuma << " vs " << b.meanLuma << ", lit " << a.lit << " vs " << b.lit);
        REQUIRE(a.lit > 0);
        CHECK(std::abs(a.meanLuma - b.meanLuma) <= 0.015 * a.meanLuma);
        CHECK(std::abs(static_cast<double>(a.lit) - static_cast<double>(b.lit)) <= 0.06 * static_cast<double>(a.lit));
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

TEST_CASE("an emitter the timeline cannot prove empty stays statistical and is named in the seam warning",
          "[render][particles][r4][adr2235]") {
    // The rate is on from 0 s: the walk back reaches the song's start, so there is no empty pool to begin from.
    Fixture f("particle_preroll_unprovable");
    writeRocketProject("since0.json", 0.0, 2.5, 0.0, 0.1, "x");
    auto e = loadAt("since0.json", 2.2);
    const app::ParticlePreRoll roll = app::particlePreRoll(*e, 2.2, 30.0);
    CHECK(roll.frames == 21); // one lifetime, statistically
    CHECK(roll.continuous == std::vector<std::string>{"rocket"});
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
