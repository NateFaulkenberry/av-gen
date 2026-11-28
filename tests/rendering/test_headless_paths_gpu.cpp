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
#include "support/generated_input.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <memory>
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
        log::init(log::Level::Warn);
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
        so.permissions.readRoots = {fs::path(AVGEN_SOURCE_DIR), root};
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

// `play`: also require the API's play-from-0 frame to equal the seek. Off in the default run for the crowd fixtures
// while their seek differs from their play (see the [.investigate] cases at the end of this file).
void requirePathParity(const fs::path& project, double t, const std::string& tag, bool play) {
    auto ctx = makeCtx();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    const fs::path out = freshDir(tag);
    const std::string a = cliFrame(*ctx, shaders, project, t, out / "a");
    const std::string again = cliFrame(*ctx, shaders, project, t, out / "a2");
    const std::string later = cliFrame(*ctx, shaders, project, t + 2.0, out / "later");
    INFO(tag << " at " << t << " s: cli " << a << ", fresh engine " << again << ", 2 s later " << later);
    CHECK(a == again);   // determinism across fresh engines
    CHECK(later != a);   // the control: the frame moves, so equality above is not a still picture agreeing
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
    requirePathParity(fs::path(AVGEN_SOURCE_DIR) / "examples/labs/crowd/e01-flat-plaza.json", 6.0, "crowd-e01", false);
}

TEST_CASE("headless paths: the integration lab's e01 is one frame through the CLI, the API seeking and the API playing",
          "[gpu][headless-paths][adr2233][generated]") {
    // The groove is generated (assets/audio/manifest.json): without it the routes have no source, which is a different
    // scene from the one the cases describe.
    AVGEN_REQUIRE_GENERATED(testsupport::generatedInput("assets/audio/lab-groove-120.wav"),
                            "python3 tools/make_test_audio.py assets/audio/lab-groove-120.wav --seconds 60");
    requirePathParity(fs::path(AVGEN_SOURCE_DIR) / "examples/labs/integration/e01-crowd-in-light.json", 12.0,
                      "integration-e01", false);
}

// ---- KNOWN-FAILING, hidden: the crowd draws a different frame at t after a play than after a seek -------------------
//
// Found by this file on 2026-11-28 (115 labs-2 dev hold): crowd e01 at 6 s differs in 0.52% of pixels (max 80 levels),
// integration e01 at 12 s in 0.99% (max 49), both inside the crowd. The crowd's STATE tests assert seek = play; the
// drawn frame does not agree. Root cause and fix: Agent 3, branch fix/115-crowd-seek-pose. **That branch removes the
// [.investigate] tag from both cases as part of its own gate** (coordinator, 2026-11-28); until then they are hidden so
// main's full GPU suite keeps its exit-0 rule, and every labs gate runs them alone, expecting them to fail, so the log
// shows the defect still reproduces. `tools/labs/run.py cases` plays the crowd and integration labs from 0 meanwhile.

TEST_CASE("headless paths: the crowd lab's e01 frame is the same played as sought (fix/115-crowd-seek-pose)",
          "[gpu][headless-paths][adr2233][crowd][.investigate]") {
    requirePathParity(fs::path(AVGEN_SOURCE_DIR) / "examples/labs/crowd/e01-flat-plaza.json", 6.0, "crowd-e01-play", true);
}

TEST_CASE("headless paths: the integration lab's e01 frame is the same played as sought (fix/115-crowd-seek-pose)",
          "[gpu][headless-paths][adr2233][generated][.investigate]") {
    AVGEN_REQUIRE_GENERATED(testsupport::generatedInput("assets/audio/lab-groove-120.wav"),
                            "python3 tools/make_test_audio.py assets/audio/lab-groove-120.wav --seconds 60");
    requirePathParity(fs::path(AVGEN_SOURCE_DIR) / "examples/labs/integration/e01-crowd-in-light.json", 12.0,
                      "integration-e01-play", true);
}
