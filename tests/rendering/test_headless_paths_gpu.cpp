// ADR-2233: a lab's frame is the same frame whichever public path renders it.
//
// Every lab case is reproduced through more than one door -- `avgen --render` (the CLI's render job, which SEEKS to a
// range), `render.capture` on an engine host (the API, which PLAYS from 0 by default, or seeks when asked) -- and a lab
// is only useful if those agree: a defect found through one and checked through another must be the same frame. So for
// each lab's first environment, at a case time:
//
//   A  the CLI's path: `makeOfflineRenderEngine` + a RenderJob with `RenderHistory::Seek`, one frame;
//   B  `render.capture {history: seek}` through an EngineHost and a Session;
//   C  `render.capture {history: play}`: every frame from 0 rendered and discarded first;
//   and A rendered again on a fresh engine (determinism), and A at a later time (the control: the probe sees motion).
//
// A == B is the path parity. A == C is the property a LAB fixture must have and an art scene need not: a lab frame is a
// pure function of the file and the time. A fixture that fails it (exposure metering, a simulation that integrates)
// cannot be reproduced by `--lab-case` and is fixed, or played from 0 by the runner, never quietly tolerated.
//
// The live paths (`--live-profile --mode headless`, the `--headless` capture loop) are a different image by design --
// the live quality ladder, the editor's renderer (ADR-2168) -- so they are not in this equality; `tools/labs/run.py
// paths` runs them through the real binary and requires exit 0 and no GPU error.

#include "api/engine_host.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/offline_render.hpp"
#include "app/render_job.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "gpu/slice_plan.hpp"
#include "rendering/scene_renderer.hpp"
#include "support/generated_input.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>
#include <memory>
#include <sstream>
#include <string>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kW = 192;
constexpr std::uint32_t kH = 108;
constexpr double kFps = 30.0;

fs::path freshDir(const std::string& name) {
    const fs::path d = testsupport::processTempDir() / ("headless_paths_" + name);
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d);
    return fs::weakly_canonical(d);
}

std::unique_ptr<gpu::Context> makeCtx() {
    static bool logInit = false;
    if (!logInit) {
        log::init(std::getenv("AVGEN_PIPELINE_TIMING") != nullptr ? log::Level::Info : log::Level::Warn);
        logInit = true;
    }
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    return std::move(*ctx);
}

// Path A: what `avgen --render <dir> --range t:t` does through Studio's host -- a fresh offline engine and a seek.
std::string cliFrame(gpu::Context& ctx, gpu::ShaderLibrary& shaders, const fs::path& project, double t,
                     const fs::path& out) {
    auto engine = app::makeOfflineRenderEngine(project);
    INFO((engine ? std::string() : engine.error().message));
    REQUIRE(engine.has_value());
    app::RenderSettings s;
    s.width = kW;
    s.height = kH;
    s.fps = kFps;
    s.startSeconds = t;
    s.endSeconds = t;
    s.outputPath = out;
    s.encoderThreads = 1;
    app::RenderJob job(ctx, shaders, std::move(*engine), s, project.parent_path());
    job.setHistory(app::RenderHistory::Seek);
    const auto ran = job.run();
    INFO((ran ? std::string() : ran.error().message));
    REQUIRE(ran.has_value());
    REQUIRE(job.progress().framesRendered == 1);
    REQUIRE(ctx.errorCount() == 0);
    return fmt::format("{:016x}", job.progress().lastFrameHash);
}

// Paths B and C: the API, through a real EngineHost and Session (render.capture, job.wait).
struct ApiRig {
    std::unique_ptr<api::EngineHost> host;
    std::unique_ptr<api::Session> session;
    fs::path root;

    ApiRig(const fs::path& project, const std::string& name) {
        root = freshDir(name);
        api::EngineHostOptions o;
        app::GpuBackendOptions gpuOptions;
        gpuOptions.shaderSearchDirs = {fs::path(AVGEN_SHADER_SOURCE_DIR)};
        gpuOptions.pipelineCache = false;
        o.renderBackend = app::gpuRenderBackendFactory(std::move(gpuOptions));
        o.gpuLockPath = root / "avgen-gpu.lock"; // the suite already runs under the machine's lock
        host = std::make_unique<api::EngineHost>(std::move(o));
        host->bindHostThread();
        api::SessionOptions so;
        so.client = api::ClientInfo{api::ClientKind::Test, "headless-paths", "1"};
        // The project's own folder too: a lab fixture that is a scene file is opened through a wrapper written to a
        // temporary folder (wrapScene below).
        so.permissions.readRoots = {fs::path(AVGEN_SOURCE_DIR), root, project.parent_path()};
        so.permissions.writeRoots = {root};
        auto s = api::Session::create(std::move(so), *host);
        REQUIRE(s.has_value());
        session = std::move(*s);
        const api::CallResult opened = session->call("project.open", json{{"path", project.string()}});
        INFO(opened.toWire().dump());
        REQUIRE(opened.success);
    }
    ~ApiRig() {
        if (session) {
            session->close();
        }
    }
    std::string capture(double t, const char* history, const std::string& file) {
        const api::CallResult r = session->call(
            "render.capture", json{{"time", t}, {"fps", kFps}, {"width", kW}, {"height", kH}, {"history", history},
                                   {"path", (root / file).string()}});
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        REQUIRE(r.job.has_value());
        const api::CallResult w = session->call("job.wait", json{{"id", *r.job}, {"timeoutMs", 900'000}});
        INFO(w.toWire().dump());
        REQUIRE(w.success);
        REQUIRE(w.result.at("state") == "succeeded");
        return w.result.at("result").at("frameHash").get<std::string>();
    }
};

// `play`: also require the API's play-from-0 frame to equal the seek. `moving`: the fixture changes over 2 s, so the
// "2 s later" control applies; a still fixture (the lighting and shadow labs) has no motion to show, and its control is
// instead that the picture has ambient occlusion in it at all (ADR-2218: what used to differ was the AO history).
void requirePathParity(const fs::path& project, double t, const std::string& tag, bool play, bool moving = true) {
    auto ctx = makeCtx();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const fs::path out = freshDir(tag);
    const std::string a = cliFrame(*ctx, shaders, project, t, out / "a");
    const std::string again = cliFrame(*ctx, shaders, project, t, out / "a2");
    const std::string later = cliFrame(*ctx, shaders, project, t + 2.0, out / "later");
    INFO(tag << " at " << t << " s: cli " << a << ", fresh engine " << again << ", 2 s later " << later);
    CHECK(a == again);   // determinism across fresh engines
    if (moving) {
        CHECK(later != a); // the control: the frame moves, so equality above is not a still picture agreeing
    }
    ApiRig rig(project, tag + "-api");
    const std::string seek = rig.capture(t, "seek", "seek.png");
    INFO("api seek " << seek);
    CHECK(seek == a); // path parity: the API's seek is the CLI's render
    if (play) {
        const std::string played = rig.capture(t, "play", "play.png");
        INFO("api play " << played);
        CHECK(played == a); // a lab fixture's frame does not depend on how the engine reached the time
    }
}

} // namespace

TEST_CASE("headless paths: the crowd lab's e01 is one frame through the CLI, the API seeking and the API playing",
          "[gpu][headless-paths][adr2233][crowd]") {
    requirePathParity(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/labs/crowd/e01-flat-plaza.json", 6.0, "crowd-e01", false);
}

TEST_CASE("headless paths: the integration lab's e01 is one frame through the CLI, the API seeking and the API playing",
          "[gpu][headless-paths][adr2233][generated]") {
    // The groove is generated (assets/audio/manifest.json): without it the routes have no source, which is a different
    // scene from the one the cases describe.
    AVGEN_REQUIRE_GENERATED(testsupport::generatedInput("assets/audio/lab-groove-120.wav"),
                            "python3 tools/make_test_audio.py assets/audio/lab-groove-120.wav --seconds 60");
    requirePathParity(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/labs/integration/e01-crowd-in-light.json", 12.0,
                      "integration-e01", false);
}

// ---- ADR-2218: an offline frame does not depend on how the engine reached the time ---------------------------------
//
// Found on 2026-11-28 (115 labs-2 gate; R3 bisect, 11-stage-b/02-volumetrics/04-r3-seekplay/VERDICT.md): the crowd's
// e01 at 6 s, the integration lab's e01 at 12 s and the lighting and shadow labs' fixtures drew a different frame
// after a play than after a seek -- 0.1% to 6% of pixels -- and an offline range render that started mid-film did not
// match the full render's frame. The cause was GTAO's temporal history alone (with AO off every path was
// byte-identical). An offline render job's AO is now stateless at every tier (ADR-2218), and every path here is a
// render job. The live view and the editor keep AO history and differ by design; the control that a played and a fresh
// renderer CAN differ is in tests/rendering/test_ao_prepass_normals_gpu.cpp.

TEST_CASE("headless paths: the crowd lab's e01 frame is the same played as sought (ADR-2218)",
          "[gpu][headless-paths][adr2233][adr2218][crowd]") {
    requirePathParity(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/labs/crowd/e01-flat-plaza.json", 6.0, "crowd-e01-play", true);
}

// ADR-2239: after ADR-2218 the integration lab's e01 still drew a different frame at 12 s after a play than after a
// seek (R3 gate, 2026-11-29). Not AO and not the crowd: its `audio.bass -> scene/volumeDensity` route (attack 20 /
// decay 400 ms) integrates per step, and the seek replayed it on a fixed 60 Hz grid ahead of a 30 fps play -- up to an
// LSB on the fog for 48 frames, bit-exact at 60 fps (115 test labs, 2026-12-02). The replay now steps on the job's fps.
TEST_CASE("headless paths: the integration lab's e01 frame is the same played as sought (ADR-2239)",
          "[gpu][headless-paths][adr2233][adr2239][generated]") {
    AVGEN_REQUIRE_GENERATED(testsupport::generatedInput("assets/audio/lab-groove-120.wav"),
                            "python3 tools/make_test_audio.py assets/audio/lab-groove-120.wav --seconds 60");
    requirePathParity(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/labs/integration/e01-crowd-in-light.json", 12.0,
                      "integration-e01-play", true);
}

namespace {
// The lighting and shadow labs' fixtures are scene files; a render path opens a project, so wrap one.
fs::path wrapScene(const char* scene, const std::string& tag) {
    const fs::path dir = freshDir(tag + "-project");
    const fs::path project = dir / (tag + ".json");
    json p = {{"format", "avgen-project"},
              {"version", 4},
              {"assets", {{"scene", {{"kind", "composition"}, {"path", (fs::path(AVGEN_SOURCE_DIR) / scene).string()}}}}}};
    std::ofstream(project) << p.dump(1);
    return project;
}
} // namespace

TEST_CASE("headless paths: the lighting lab's fixture is the same frame played as sought (ADR-2218)",
          "[gpu][headless-paths][adr2218][lighting]") {
    requirePathParity(wrapScene("tests/fixtures/labs/lighting-lab.scene.json", "lighting-lab"), 0.5, "lighting-play", true,
                      false);
}

TEST_CASE("headless paths: the shadow lab's fixture is the same frame played as sought (ADR-2218)",
          "[gpu][headless-paths][adr2218][shadow]") {
    requirePathParity(wrapScene("tests/fixtures/labs/shadow-lab.scene.json", "shadow-lab"), 0.5, "shadow-play", true, false);
}

namespace {
// The `--render` path: the project's own render block (its tier among it), with the size, frame rate and range on
// top, exactly as `Application::runRenderToEnd` puts the CLI's flags on top of it. `tier` empty keeps the project's.
std::string renderJobLastFrame(gpu::Context& ctx, gpu::ShaderLibrary& shaders, const fs::path& project, double start,
                               double end, const fs::path& out, const std::string& tier, double fps = kFps) {
    auto engine = app::makeOfflineRenderEngine(project);
    REQUIRE(engine.has_value());
    app::RenderSettings s = (*engine)->renderSettings();
    s.width = kW;
    s.height = kH;
    s.fps = fps;
    s.startSeconds = start;
    s.endSeconds = end;
    s.outputPath = out;
    s.encoderThreads = 1;
    if (!tier.empty()) {
        s.tier = tier;
    }
    app::RenderJob job(ctx, shaders, std::move(*engine), s, project.parent_path());
    job.setHistory(app::RenderHistory::Seek);
    const auto ran = job.run();
    INFO((ran ? std::string() : ran.error().message));
    REQUIRE(ran.has_value());
    REQUIRE(ctx.errorCount() == 0);
    return fmt::format("{:016x}", job.progress().lastFrameHash);
}

// A render from 0 to t, and the frame at t rendered alone: the last frame of each must be the same picture.
void requireRangeEqualsFull(const fs::path& project, double t, const std::string& tag, const std::string& tier,
                            double fps = kFps) {
    auto ctx = makeCtx();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    // A range's end is exclusive, so the full render runs half a frame past t to make t its last frame.
    const std::string full =
        renderJobLastFrame(*ctx, shaders, project, 0.0, t + 0.5 / fps, freshDir(tag + "-full"), tier, fps);
    const std::string alone = renderJobLastFrame(*ctx, shaders, project, t, t, freshDir(tag + "-alone"), tier, fps);
    INFO(tag << " (tier " << (tier.empty() ? std::string("the project's own") : tier) << ", " << fps
             << " fps): the full render's last frame " << full << ", the frame alone " << alone);
    CHECK(full == alone);
}
} // namespace

// The coordinator's offline rule: a render that starts mid-film delivers the frames a render from 0 would have. Through
// the `--render` path at each project's own tier (every fixture here renders at the default, offline), on the three
// fixtures whose frames used to depend on the path -- and once at High, because the switch is the render job, not the
// tier: an owner's project may render at any tier.
TEST_CASE("headless paths: a range render from mid-film matches the full render's frame, at the project's tier (ADR-2218)",
          "[gpu][headless-paths][adr2218]") {
    SECTION("lighting lab") {
        requireRangeEqualsFull(wrapScene("tests/fixtures/labs/lighting-lab.scene.json", "lighting-range"), 15.0 / kFps,
                               "lighting-range", "");
    }
    SECTION("shadow lab") {
        requireRangeEqualsFull(wrapScene("tests/fixtures/labs/shadow-lab.scene.json", "shadow-range"), 15.0 / kFps,
                               "shadow-range", "");
    }
    SECTION("crowd e01 at 6 s") {
        requireRangeEqualsFull(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/labs/crowd/e01-flat-plaza.json", 6.0,
                               "crowd-range", "");
    }
}

// ADR-2239: the routes' chains land where a render from 0 has them, at the job's own frame rate -- the project's 30 fps,
// and 24 fps, which is not a divisor of the 60 Hz grid the replay used to step on.
TEST_CASE("headless paths: a range render of the integration lab's e01 matches the full render at 30 and 24 fps (ADR-2239)",
          "[gpu][headless-paths][adr2239][generated]") {
    AVGEN_REQUIRE_GENERATED(testsupport::generatedInput("assets/audio/lab-groove-120.wav"),
                            "python3 tools/make_test_audio.py assets/audio/lab-groove-120.wav --seconds 60");
    const fs::path e01 = fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/labs/integration/e01-crowd-in-light.json";
    SECTION("30 fps") { requireRangeEqualsFull(e01, 12.0, "integration-range-30", "", 30.0); }
    SECTION("24 fps") { requireRangeEqualsFull(e01, 12.0, "integration-range-24", "", 24.0); }
}

TEST_CASE("headless paths: the range rule holds for a render job at the High tier too (ADR-2218: the job, not the tier)",
          "[gpu][headless-paths][adr2218]") {
    requireRangeEqualsFull(wrapScene("tests/fixtures/labs/shadow-lab.scene.json", "shadow-range-high"), 15.0 / kFps,
                           "shadow-range-high", "high");
}

TEST_CASE("headless paths: a seek capture records its pre-roll, and an opted-out one records it skipped (ADR-2235)",
          "[gpu][headless-paths][adr2235]") {
    // The job result must say what the range was given: the frames played before it (and their seconds), or that the
    // request skipped them -- a quick preview's frames are not the film's, and that is never silent.
    ApiRig rig(wrapScene("tests/fixtures/labs/lighting-lab.scene.json", "preroll-result"), "preroll-result-api");
    const auto capture = [&](bool preRoll, const std::string& file) {
        const api::CallResult r = rig.session->call(
            "render.capture", json{{"time", 0.5}, {"fps", kFps}, {"width", kW}, {"height", kH}, {"history", "seek"},
                                   {"preRoll", preRoll}, {"path", (rig.root / file).string()}});
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        REQUIRE(r.job.has_value());
        const api::CallResult w = rig.session->call("job.wait", json{{"id", *r.job}, {"timeoutMs", 900'000}});
        INFO(w.toWire().dump());
        REQUIRE(w.success);
        REQUIRE(w.result.at("state") == "succeeded");
        return w.result.at("result");
    };
    const json skipped = capture(false, "skipped.png");
    INFO(skipped.dump());
    CHECK(skipped.at("preRoll") == "skipped");
    const json rolled = capture(true, "rolled.png");
    INFO(rolled.dump());
    REQUIRE(rolled.at("preRoll").is_object());
    CHECK(rolled.at("preRoll").contains("frames")); // 0 here: the lighting lab has no clouds and no particles
    CHECK(rolled.at("preRoll").contains("seconds"));
}

// A render job's renderer used to compile the scene's material programs on the thread that stepped the job, in one
// wait of seconds when the programs were new to the machine (a first render after an update). A job a window steps
// must keep every call short: the warm-up asks for the programs and the start polls until they are ready. The shaders
// are copied with a constant changed, so no machine cache holds the programs and the compile really is cold.
namespace {
void coldStartNeverHoldsACall(const char* scene, const std::string& tag) {
    const fs::path shaderDir = freshDir(tag + "-shaders");
    fs::copy(fs::path(AVGEN_SHADER_SOURCE_DIR), shaderDir, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    {
        const fs::path common = shaderDir / "common.wgsl";
        std::ifstream in(common);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        const auto at = text.find("const PI: f32 = 3.14159265;");
        REQUIRE(at != std::string::npos);
        // AVGEN_TEST_PI_TICKS repeats an earlier run's constant, so the second run finds its programs already compiled.
        const char* fixed = std::getenv("AVGEN_TEST_PI_TICKS");
        const long long ticks = fixed != nullptr ? std::atoll(fixed)
                                                 : std::chrono::steady_clock::now().time_since_epoch().count() % 900000;
        WARN("PI ticks " << ticks);
        text.replace(at, 27, fmt::format("const PI: f32 = 3.1{:06d};", 100000 + ticks));
        std::ofstream(common) << text;
        // The lit shading's own constant too: a material program is generated from this file.
        const fs::path shade = shaderDir / "pbr_shade.wgsl";
        std::ifstream shadeIn(shade);
        std::string shadeText((std::istreambuf_iterator<char>(shadeIn)), std::istreambuf_iterator<char>());
        shadeIn.close();
        const auto d = shadeText.find("PI * d * d + 1e-7");
        REQUIRE(d != std::string::npos);
        shadeText.replace(d, 17, fmt::format("PI * d * d + 1.{:06d}e-7", ticks));
        std::ofstream(shade) << shadeText;
    }
    auto ctx = makeCtx();
    gpu::ShaderLibrary shaders(*ctx, {shaderDir});
    // Studio's own renderer is alive when a job starts, and its base pipelines (everything that is not a material
    // program) are compiled; only the material programs are new to a job. Made here, outside the timed part.
    rendering::SceneRenderer live(*ctx, shaders);
    REQUIRE(live.init().has_value());
    const fs::path project = wrapScene(scene, tag);
    auto engine = app::makeOfflineRenderEngine(project);
    REQUIRE(engine.has_value());
    app::RenderSettings s = (*engine)->renderSettings();
    s.width = kW;
    s.height = kH;
    s.fps = kFps;
    s.startSeconds = 0.0;
    s.endSeconds = 0.2;
    s.outputPath = freshDir(tag + "-out");
    s.encoderThreads = 1;
    app::RenderJob job(*ctx, shaders, std::move(*engine), s, project.parent_path());
    job.setYielding(true);
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::time_point a) { return std::chrono::duration<double, std::milli>(Clock::now() - a).count(); };
    // One call per window frame, as Studio makes it (about 16 ms apart), not a spin: a spin adds load of its own and
    // makes "calls over 100 ms" mean nothing.
    const auto pace = [](double tookMs) {
        if (tookMs < 16.0) {
            std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(16.0 - tookMs));
        }
    };
    double longest = 0.0;
    std::string hitches; // every call over 100 ms: kind, number, ms
    int hitchCount = 0;
    double loadAverage[3] = {0.0, 0.0, 0.0};
    static_cast<void>(getloadavg(loadAverage, 3));
    double over100 = 0.0; // the total of every call over 100 ms: the hitches a window would show
    double firstFrameMs = -1.0;
    const auto began = Clock::now();
    bool started = false;
    int calls = 0;
    while (!started) {
        const auto t0 = Clock::now();
        auto r = job.startSlice(0.01);
        const double took = ms(t0);
        pace(took);
        longest = std::max(longest, took);
        over100 += took > 100.0 ? took : 0.0;
        if (took > 100.0) {
            hitches += fmt::format(" start#{}={:.0f}", calls, took);
            ++hitchCount;
        }
        if (took > 250.0) {
            WARN("startSlice call " << calls << " took " << took << " ms");
        }
        ++calls;
        REQUIRE(r.has_value());
        started = *r;
    }
    const double startMs = ms(began);
    bool done = false;
    while (!done) {
        const auto t0 = Clock::now();
        done = job.step(1, 0.01);
        const double took = ms(t0);
        pace(took);
        longest = std::max(longest, took);
        over100 += took > 100.0 ? took : 0.0;
        if (took > 100.0) {
            hitches += fmt::format(" step#{}={:.0f}", calls, took);
            ++hitchCount;
        }
        if (firstFrameMs < 0.0 && job.progress().framesRendered >= 1) {
            firstFrameMs = ms(began);
        }
        if (took > 250.0) {
            WARN("step call " << calls << " took " << took << " ms");
        }
        ++calls;
    }
    INFO("start " << startMs << " ms, longest call " << longest << " ms");
    WARN("start " << startMs << " ms, first frame " << firstFrameMs << " ms, longest call " << longest
                  << " ms, calls over 100 ms total " << over100 << " ms in " << hitchCount << " call(s):" << hitches
                  << "; load average at the start " << loadAverage[0]);
    CHECK(startMs > 500.0); // the compile was cold: if this fails the test proves nothing
    // A guard against a compile on the calling thread and nothing more: a cold compile holds a call for seconds, while a
    // stage that builds a renderer is a few hundred ms, which a window still shows as a hitch.
    CHECK(longest < 1000.0);
    CHECK(ctx->errorCount() == 0);

    // A second render in the same session has the pipelines the first one compiled.
    auto again = app::makeOfflineRenderEngine(project);
    REQUIRE(again.has_value());
    app::RenderSettings s2 = s;
    s2.outputPath = freshDir(tag + "-again");
    app::RenderJob second(*ctx, shaders, std::move(*again), s2, project.parent_path());
    second.setYielding(true);
    const auto secondBegan = Clock::now();
    double secondLongest = 0.0;
    bool secondStarted = false;
    while (!secondStarted) {
        const auto t0 = Clock::now();
        auto r = second.startSlice(0.01);
        secondLongest = std::max(secondLongest, ms(t0));
        pace(ms(t0));
        REQUIRE(r.has_value());
        secondStarted = *r;
    }
    const double secondStartMs = ms(secondBegan);
    WARN("first render start " << startMs << " ms; second render start " << secondStartMs << " ms, longest call "
                               << secondLongest << " ms");
    CHECK(secondStartMs < startMs);
    CHECK(secondLongest < 1000.0);
    second.cancel();
    while (!second.step(1, 0.01)) {
    }
}
} // namespace

TEST_CASE("render job: starting on programs the machine has never compiled never holds a call for the compile",
          "[gpu][render-job][yielding][first-render]") {
    coldStartNeverHoldsACall("tests/fixtures/labs/lighting-lab.scene.json", "cold-start");
}

// The unlit fast path's pipelines are made the first time a frame draws an unlit surface, not at start-up: a scene of
// them (the HDR lab's emissive panels) used to hold the warm-up frame for the whole compile on the calling thread.
TEST_CASE("render job: starting on a scene of unlit surfaces never holds a call for their pipelines",
          "[gpu][render-job][yielding][first-render][unlit]") {
    coldStartNeverHoldsACall("tests/fixtures/labs/hdr-lab.scene.json", "cold-start-unlit");
}

// ADR-3386: a rehearsal's takes hand on what their passes cost, and the next take may start at another moment, in front of
// something far dearer. Its renderer is new, so it has no earlier frame to see that change against: the job says it.
TEST_CASE("render job: costs handed over by another job are doubted, once", "[gpu][render-job][adr3386]") {
    auto ctx = makeCtx();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const fs::path project = wrapScene("tests/fixtures/labs/lighting-lab.scene.json", "handed-costs");
    const auto book = std::make_shared<gpu::SliceBook>();
    std::uint32_t again = 0; // warm-ups that drew once more after a compile, which counts as a change of its own
    const auto measuredBy = [&](const std::string& out) {
        // Dear enough to be doubted after a change, cheap enough to go out whole without one.
        book->learnWhole("scene-pass", static_cast<double>(kW) * kH, 60.0);
        auto engine = app::makeOfflineRenderEngine(project);
        REQUIRE(engine.has_value());
        app::RenderSettings s = (*engine)->renderSettings();
        s.width = kW;
        s.height = kH;
        s.fps = kFps;
        s.startSeconds = 0.0;
        s.endSeconds = 0.1;
        s.outputPath = freshDir(out);
        s.encoderThreads = 1;
        app::RenderJob job(*ctx, shaders, std::move(*engine), s, project.parent_path());
        job.setYielding(true);
        job.setSliceBook(book);
        std::ostringstream logged;
        const auto logger = spdlog::default_logger();
        const auto level = logger->level();
        logger->sinks().push_back(std::make_shared<spdlog::sinks::ostream_sink_mt>(logged));
        logger->set_level(spdlog::level::debug);
        std::string error;
        for (bool started = false; !started && error.empty();) {
            auto r = job.startSlice(0.01);
            error = r ? "" : r.error().message;
            started = r && *r;
        }
        while (error.empty() && !job.step(1, 0.01)) {
        }
        logger->set_level(level);
        logger->sinks().pop_back();
        CHECK(error.empty());
        CHECK(job.progress().framesRendered == 3);
        const std::string text = logged.str();
        int times = 0;
        for (auto at = text.find("measuring 'scene-pass'"); at != std::string::npos;
             at = text.find("measuring 'scene-pass'", at + 1)) {
            ++times;
        }
        again += text.find("the warm-up frame is drawn once more") != std::string::npos ? 1u : 0u;
        return times;
    };
    // Once: by the warm-up's renderer. The job's own renderer draws the same moment and takes its word.
    CHECK(measuredBy("handed-costs-1") == 1);
    CHECK(book->changes() == 1 + again);
    CHECK(measuredBy("handed-costs-2") == 1);
    CHECK(book->changes() == 2 + again);
}

// ADR-1805: the warm-up leaves out what has no pipeline yet, a glass's own pass among them. That pass was measured in the
// job's own frames instead, the calling thread waiting on each band.
TEST_CASE("render job: a yielding job has measured every pass before its own frames", "[gpu][render-job][yielding][adr1805]") {
    auto ctx = makeCtx();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const fs::path dir = freshDir("measured-first-project");
    const auto box = [](const char* name, double x, double z, json material) {
        return json{{"name", name}, {"kind", "procedural"}, {"position", {x, 0.0, z}},
                    {"procedural", {{"source", {{"kind", "box"}, {"size", {3.0, 3.0, 0.3}}, {"subdivisions", 1}}},
                                    {"distribution", {{"kind", "single"}}}, {"material", std::move(material)}}}};
    };
    const json scene{{"format", "avgen-scene"}, {"version", 1}, {"name", "Glass before a wall"},
                     {"camera", {{"mode", 1}, {"position", {0.0, 0.0, 9.0}}, {"target", {0.0, 0.0, 0.0}}, {"fov", 40.0}}},
                     {"nodes", {box("wall", 0.0, -2.0, {{"baseColor", {0.8, 0.3, 0.1}}}),
                                box("glass", 0.5, 1.0, {{"baseColor", {0.9, 0.95, 1.0}},
                                                        {"refraction", {{"strength", 0.05}, {"opacity", 0.1}}}})}}};
    std::ofstream(dir / "glass.scene.json") << scene.dump(1);
    const fs::path project = dir / "glass.json";
    std::ofstream(project) << json{{"format", "avgen-project"}, {"version", 4},
                                   {"assets", {{"scene", {{"kind", "composition"}, {"path", "glass.scene.json"}}}}}}.dump(1);
    auto engine = app::makeOfflineRenderEngine(project);
    REQUIRE(engine.has_value());
    app::RenderSettings s = (*engine)->renderSettings();
    s.width = 640;
    s.height = 360;
    s.fps = kFps;
    s.startSeconds = 0.0;
    s.endSeconds = 0.1;
    s.outputPath = freshDir("measured-first");
    s.encoderThreads = 1;
    app::RenderJob job(*ctx, shaders, std::move(*engine), s, project.parent_path());
    job.setYielding(true);
    const auto book = std::make_shared<gpu::SliceBook>();
    job.setSliceBook(book);

    std::ostringstream logged;
    const auto logger = spdlog::default_logger();
    const auto level = logger->level();
    logger->sinks().push_back(std::make_shared<spdlog::sinks::ostream_sink_mt>(logged));
    logger->set_level(spdlog::level::debug);
    std::string error;
    for (bool started = false; !started && error.empty();) {
        auto r = job.startSlice(0.01);
        error = r ? "" : r.error().message;
        started = r && *r;
    }
    const std::string inStart = logged.str();
    logged.str("");
    while (error.empty() && !job.step(1, 0.01)) {
    }
    const std::string inFrames = logged.str();
    logger->set_level(level);
    logger->sinks().pop_back();
    CHECK(error.empty());
    CHECK(job.progress().framesRendered == 3);
    CHECK(inStart.find("measuring 'scene-pass'") != std::string::npos);
    CHECK(inStart.find("measuring 'scene-pass-after-refraction-copy'") != std::string::npos);
    const auto at = inFrames.find("measuring '");
    INFO(inFrames.substr(at == std::string::npos ? inFrames.size() : at, 100));
    CHECK(at == std::string::npos);
    CHECK(ctx->errorCount() == 0);
}
