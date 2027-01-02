// ADR-2159 (Engine API stage S6): render and capture jobs through an EngineHost with its real GPU half, driven
// through the session's tools exactly as `avgen call` drives them (the host thread is the caller, and job.wait
// steps the jobs).
//
// The fixture is a stateful, audio-reactive scene, built through the API: a box whose emissive boost an
// `audio.bass` route with an attack/decay envelope drives, from a click track, under a camera the timeline sweeps.
// The route's envelope integrates over time, which is what makes seeking to a frame and playing to it different
// things (ADR-2159's probe).

#include "api/engine_host.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/hybrid_trace.hpp"
#include "app/offline_render.hpp"
#include "app/render_job.hpp"
#include "rendering/scene_renderer.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "gpu/pipeline_compile.hpp"
#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <chrono>
#include <iterator>
#include <vector>
#include <memory>
#include <regex>
#include <sstream>
#include <set>
#include <thread>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kScene = R"({
  "format": "avgen-scene", "version": 1, "name": "jobs",
  "camera": { "mode": 1, "position": [-3.0, 1.5, 6.0], "target": [0.0, 0.0, 0.0], "fov": 45.0 },
  "environment": { "background": [0.02, 0.02, 0.05] },
  "lights": [ { "name": "key", "type": "directional", "direction": [-0.5, -0.7, -0.4], "intensity": 3.0 } ],
  "nodes": [
    { "name": "box", "kind": "procedural", "procedural": {
        "source": { "kind": "box", "size": [2, 1, 1] },
        "material": { "emissiveColor": [1, 0.5, 0.2], "emissiveIntensity": 1.5 } } }
  ]
})";

fs::path freshDir(const std::string& name) {
    const fs::path d = testsupport::processTempDir() / ("engine_host_gpu_" + name);
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d);
    return fs::weakly_canonical(d);
}

// The project files, once per process: a scene, a project naming it with a camera sweep, and a click track.
fs::path fixtureProject() {
    static const fs::path project = [] {
        const fs::path dir = freshDir("fixture");
        std::ofstream(dir / "jobs.scene.json") << kScene;
        const json doc{
            {"format", "avgen-project"},
            {"version", 4},
            {"assets", {{"scene", {{"kind", "composition"}, {"path", "jobs.scene.json"}}}}},
            {"timeline",
             {{"enabled", true},
              {"cues", json::array()},
              {"tracks",
               {{{"target", "camera/position"}, {"component", -1}, {"enabled", true}, {"timeBase", "seconds"},
                 {"mode", "replace"}, {"loopLength", 0.0},
                 {"keys",
                  {{{"time", 0.0}, {"value", {-3.0, 1.5, 6.0}}, {"interp", "linear"}},
                   {{"time", 4.0}, {"value", {3.0, 1.5, 6.0}}, {"interp", "linear"}}}}}}}}},
            {"render", {{"width", 160}, {"height", 90}, {"fps", 24}, {"output", "png"}}}};
        std::ofstream(dir / "jobs.json") << doc.dump(1);
        const std::uint32_t rate = 48000;
        const auto clicks = testsupport::clickTrack(120.0f, rate, rate * 4);
        REQUIRE(audio::AudioFile::fromInterleaved(clicks, 1, rate).writeWav(dir / "clicks.wav").has_value());
        return dir / "jobs.json";
    }();
    return project;
}

struct GpuRig {
    fs::path root;
    std::unique_ptr<api::EngineHost> host;
    std::unique_ptr<api::Session> session;

    // `yielding`: the host as Studio makes it (the capture-freeze fix): the snapshot prepared on a worker, the job's
    // start and frames submitted a stage at a time and polled.
    explicit GpuRig(const std::string& name, bool yielding = false, const char* scene = nullptr,
                    const fs::path& shaderDir = {}) {
        static bool logInit = false;
        if (!logInit) {
            log::init(log::Level::Warn);
            logInit = true;
        }
        root = freshDir(name);
        const fs::path source = fixtureProject().parent_path();
        for (const char* f : {"jobs.json", "jobs.scene.json", "clicks.wav"}) {
            fs::copy_file(source / f, root / f, fs::copy_options::overwrite_existing);
        }
        if (scene != nullptr) {
            std::ofstream(root / "jobs.scene.json") << scene;
        }
        api::EngineHostOptions o;
        app::GpuBackendOptions gpuOptions;
        gpuOptions.shaderSearchDirs = {shaderDir.empty() ? fs::path(AVGEN_SHADER_SOURCE_DIR) : shaderDir};
        gpuOptions.pipelineCache = false;
        gpuOptions.yieldingJobs = yielding;
        o.prepareOnWorker = yielding;
        o.sliceMs = yielding ? 10.0 : o.sliceMs; // Studio's slice
        o.renderBackend = app::gpuRenderBackendFactory(std::move(gpuOptions));
        o.gpuLockPath = root / "avgen-gpu.lock"; // the suite already runs under the machine's lock
        host = std::make_unique<api::EngineHost>(std::move(o));
        host->bindHostThread();
        api::SessionOptions so;
        so.client = api::ClientInfo{api::ClientKind::Test, "engine-host-gpu", "1"};
        so.permissions.readRoots = {root};
        so.permissions.writeRoots = {root};
        auto s = api::Session::create(std::move(so), *host);
        REQUIRE(s.has_value());
        session = std::move(*s);
        require("project.open", json{{"path", (root / "jobs.json").string()}});
        require("asset.import_audio", json{{"file", (root / "clicks.wav").string()}});
        require("modulation.create", json{{"source", "audio.bass"},
                                          {"target", "nodes/box/emissiveBoost"},
                                          {"amount", 6.0},
                                          {"op", "add"},
                                          {"chain", {{"attackMs", 20.0}, {"decayMs", 400.0}}}});
    }
    ~GpuRig() {
        if (session) {
            session->close();
        }
    }
    api::CallResult require(const std::string& tool, const json& args) {
        api::CallResult r = session->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE(r.success);
        return r;
    }
    json run(const std::string& tool, const json& args) {
        const api::CallResult r = require(tool, args);
        REQUIRE(r.job.has_value());
        const api::CallResult w = session->call("job.wait", json{{"id", *r.job}, {"timeoutMs", 600'000}});
        INFO(w.toWire().dump());
        REQUIRE(w.success);
        return w.result;
    }
    std::string capture(int frame, const std::string& history, const std::string& path) {
        const json done = run("render.capture", json{{"frame", frame}, {"fps", 24}, {"width", 160}, {"height", 90},
                                                     {"history", history}, {"path", path}});
        INFO(done.dump());
        REQUIRE(done.at("state") == "succeeded");
        REQUIRE(done.at("outputs").size() == 1);
        return done.at("result").at("frameHash").get<std::string>();
    }
};

std::size_t pixelsDiffering(const fs::path& a, const fs::path& b) {
    auto x = assets::loadImage(a, false);
    auto y = assets::loadImage(b, false);
    REQUIRE(x.has_value());
    REQUIRE(y.has_value());
    REQUIRE(x->data.size() == y->data.size());
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < x->data.size(); i += 4) {
        n += (x->data[i] != y->data[i] || x->data[i + 1] != y->data[i + 1] || x->data[i + 2] != y->data[i + 2]) ? 1 : 0;
    }
    return n;
}

} // namespace

TEST_CASE("engine host: a capture of frame N is frame N of a sequence from 0, in a fresh host too, played or sought",
          "[gpu][api][jobs][adr2159]") {
    constexpr int kFrame = 12;
    std::string played;
    std::string seeked;
    {
        GpuRig rig("capture");
        CHECK(rig.host->canRender());
        CHECK_FALSE(rig.host->jobStats().deviceCreated); // nothing has rendered yet: no device
        played = rig.capture(kFrame, "play", "a.png");
        CHECK(rig.host->jobStats().deviceCreated);
        const json seq = rig.run("render.start", json{{"range", "0:0.75"}, {"fps", 24}, {"width", 160}, {"height", 90},
                                                       {"output", "png"}, {"path", "seq"}});
        INFO(seq.dump());
        REQUIRE(seq.at("state") == "succeeded");
        const json& hashes = seq.at("result").at("frameHashes");
        REQUIRE(hashes.size() == 18);
        CHECK(hashes[kFrame].get<std::string>() == played);
        // The files agree as well as the hashes: the capture's PNG is the sequence's frame byte for byte.
        CHECK(*sha256File(rig.root / "a.png") == *sha256File(rig.root / "seq" / fmt::format("frame_{:06d}.png", kFrame)));
        seeked = rig.capture(kFrame, "seek", "a-seek.png");
        const std::size_t differing = pixelsDiffering(rig.root / "a.png", rig.root / "a-seek.png");
        WARN("history play " << played << ", seek " << seeked << ": " << differing << " of " << 160 * 90
                             << " pixels differ");
        // ADR-2159 measured the route's attack/decay envelope landing elsewhere after a seek: the seek replayed it on a
        // 60 Hz grid ahead of this 24 fps job. ADR-2239: the job's seek replays on its own fps, so the seeked frame IS
        // the played one (and `history: play` stays the default for what a replay cannot rebuild).
        CHECK(seeked == played);
        // At frame 0 there is no history, and the two are the same render.
        CHECK(rig.capture(0, "play", "z-play.png") == rig.capture(0, "seek", "z-seek.png"));
    }
    {
        GpuRig fresh("capture_fresh"); // a second host: its own device, its own engine, the same project
        CHECK(fresh.capture(kFrame, "play", "a.png") == played);
    }
}

TEST_CASE("engine host: a render right after parameter.set, unsaved, shows the change", "[gpu][api][jobs][adr2159]") {
    GpuRig rig("unsaved");
    const std::string before = rig.capture(6, "play", "before.png");
    const std::string onDisk = *sha256File(rig.root / "jobs.json");
    rig.require("parameter.set", json{{"path", "camera/fov"}, {"value", 70.0}});
    const std::string after = rig.capture(6, "play", "after.png");
    CHECK(after != before);
    CHECK(pixelsDiffering(rig.root / "before.png", rig.root / "after.png") > 100);
    CHECK(*sha256File(rig.root / "jobs.json") == onDisk); // nothing saved
}

TEST_CASE("engine host: a camera move renders each frame through that frame's pose and leaves the project alone",
          "[gpu][api][jobs][adr2770]") {
    GpuRig rig("camera_move");
    // The film's own camera is animated by the timeline; a move must override it for the render and touch nothing.
    const std::string onDisk = *sha256File(rig.root / "jobs.json");
    const json revisionsBefore = rig.require("session.info", json::object()).result.at("revisions");
    const json documentBefore = rig.require("document.get", json{{"document", "project"}}).result.at("hash");

    const json move{{"type", "orbit"}, {"pivot", {0.0, 0.0, 0.0}}, {"distance", 6.0}, {"height", 1.5}, {"laps", 1}};
    const json seq = rig.run("render.start", json{{"range", "0:1"}, {"fps", 4}, {"width", 160}, {"height", 90},
                                                   {"output", "png"}, {"path", "orbit"}, {"camera", {{"move", move}}}});
    INFO(seq.dump());
    REQUIRE(seq.at("state") == "succeeded");
    REQUIRE(seq.at("outputs").size() == 4);
    CHECK(seq.at("result").at("camera").at("source") == "move");

    // Frame k of the move is the frame a fixed pose at that frame's angle draws: a quarter lap per frame, from +Z.
    for (int k = 0; k < 4; ++k) {
        const double a = k * M_PI / 2.0;
        const json capture = rig.run("render.capture",
                                     json{{"frame", k}, {"fps", 4}, {"width", 160}, {"height", 90},
                                          {"path", fmt::format("pose{}.png", k)},
                                          {"camera", {{"eye", {6.0 * std::sin(a), 1.5, 6.0 * std::cos(a)}},
                                                      {"aim", {0.0, 0.0, 0.0}}}}});
        REQUIRE(capture.at("state") == "succeeded");
        INFO("frame " << k);
        CHECK(pixelsDiffering(rig.root / "orbit" / fmt::format("frame_{:06d}.png", k),
                              rig.root / fmt::format("pose{}.png", k)) <= 4);
    }
    // ... and the four frames are four different views (the camera really moved), unlike the film's own sweep seen
    // from one pose.
    CHECK(pixelsDiffering(rig.root / "orbit" / "frame_000000.png", rig.root / "orbit" / "frame_000002.png") > 500);

    // A re-render from the manifest's own request is the same sequence, hash for hash.
    std::ifstream in(rig.root / "orbit" / "avgen-render.json");
    const json manifest = json::parse(in);
    const json again = rig.run("render.start", json{{"range", "0:1"}, {"fps", 4}, {"width", 160}, {"height", 90},
                                                     {"output", "png"}, {"path", "orbit-again"},
                                                     {"camera", {{"move", manifest.at("request").at("camera").at("move")}}}});
    REQUIRE(again.at("state") == "succeeded");
    CHECK(again.at("result").at("frameHashes") == seq.at("result").at("frameHashes"));

    // The project: nothing written, nothing newer, byte-identical.
    CHECK(*sha256File(rig.root / "jobs.json") == onDisk);
    CHECK(rig.require("session.info", json::object()).result.at("revisions") == revisionsBefore);
    CHECK(rig.require("document.get", json{{"document", "project"}}).result.at("hash") == documentBefore);
}

TEST_CASE("engine host: a cancel mid-sequence keeps and lists the frames written; out-of-root output does no GPU work",
          "[gpu][api][jobs][adr2159]") {
    GpuRig rig("cancel");
    const api::CallResult outside =
        rig.session->call("render.start", json{{"range", "0:1"}, {"output", "png"}, {"path", "/tmp/avgen-outside"}});
    REQUIRE_FALSE(outside.success);
    CHECK(outside.error->code == ai::ToolErrorCode::PermissionDenied);
    CHECK_FALSE(rig.host->jobStats().deviceCreated);
    CHECK(rig.session->call("job.list").result.at("jobs").empty());

    const api::CallResult started = rig.require(
        "render.start", json{{"range", "0:4"}, {"fps", 24}, {"width", 160}, {"height", 90}, {"output", "png"}, {"path", "long"}});
    const std::string id = *started.job;
    for (int i = 0; i < 2000; ++i) {
        (void)rig.host->stepJobs();
        const auto r = rig.session->jobs().get(id);
        REQUIRE(r);
        if (r->state == api::JobState::Running && r->framesDone >= 6) {
            break;
        }
    }
    REQUIRE(rig.session->call("job.cancel", json{{"id", id}}).success);
    const json done = rig.session->call("job.wait", json{{"id", id}, {"timeoutMs", 60'000}}).result;
    INFO(done.dump());
    CHECK(done.at("state") == "cancelled");
    const std::size_t listed = done.at("outputs").size();
    CHECK(listed >= 6);
    CHECK(listed < 96);
    for (const json& o : done.at("outputs")) {
        CHECK(fs::exists(o.at("path").get<std::string>()));
        CHECK(o.at("sha256").is_string());
    }
    CHECK(done.at("result").at("frameHashes").size() >= listed);
}

TEST_CASE("engine host: while a show runs no render starts or steps, the show holds the lock, and the render after it "
          "is the render without it",
          "[gpu][api][jobs][show][adr2167]") {
    GpuRig rig("show");
    bool on = false;
    rig.host->local().setShowState([&on] {
        // ADR-2176: off is the owner editing with the transport playing and live input open -- not a show, so the
        // reference render below runs; on is an output window open.
        return on ? api::showStateFor(api::ShowFacts{.outputsOpen = 1, .transportPlaying = true})
                  : api::showStateFor(api::ShowFacts{.transportPlaying = true, .liveInput = true});
    });
    // Long enough that one 50 ms slice cannot finish it (a 160x90 frame takes about a millisecond).
    const json args{{"range", "0:20"}, {"fps", 24}, {"width", 160}, {"height", 90}, {"output", "png"}};
    // The reference, with no show.
    json ref = args;
    ref["path"] = "ref";
    const json reference = rig.run("render.start", ref);
    REQUIRE(reference.at("state") == "succeeded");

    // A refusal costs no GPU work.
    on = true;
    const api::CallResult refused = rig.session->call("render.capture", json{{"frame", 3}, {"path", "x.png"}});
    REQUIRE_FALSE(refused.success);
    CHECK(refused.error->code == ai::ToolErrorCode::Busy);
    CHECK(refused.error->details.at("field") == "show");
    REQUIRE(rig.host->updateShow().held);
    CHECK(api::readLockPid(rig.root / "avgen-gpu.lock") == static_cast<long>(::getpid()));
    on = false;
    rig.host->updateShow();
    CHECK_FALSE(fs::exists(rig.root / "avgen-gpu.lock"));

    // A render that is running when the show starts pauses between frames, and resumes when it stops.
    json run = args;
    run["path"] = "paused";
    const api::CallResult started = rig.require("render.start", run);
    REQUIRE(started.job.has_value());
    std::uint64_t before = 0;
    for (int i = 0; i < 200 && before < 3; ++i) {
        (void)rig.host->stepJobs();
        before = rig.session->call("job.status", json{{"id", *started.job}}).result.value("framesDone", std::uint64_t{0});
    }
    REQUIRE(before >= 3);
    REQUIRE(rig.session->call("job.status", json{{"id", *started.job}}).result.at("state") == "running");
    REQUIRE(before < 480);
    on = true;
    rig.host->updateShow();
    for (int i = 0; i < 30; ++i) {
        (void)rig.host->stepJobs();
    }
    const json paused = rig.session->call("job.status", json{{"id", *started.job}}).result;
    CHECK(paused.at("framesDone").get<std::uint64_t>() == before);
    CHECK(paused.at("phase").get<std::string>().rfind("paused: show active", 0) == 0);
    on = false;
    rig.host->updateShow();
    const api::CallResult w = rig.session->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 600'000}});
    REQUIRE(w.success);
    REQUIRE(w.result.at("state") == "succeeded");
    CHECK(w.result.at("result").at("sequenceHash") == reference.at("result").at("sequenceHash"));
    CHECK(w.result.at("result").at("frameHashes") == reference.at("result").at("frameHashes"));
}

// ---- ADR-2341: renderer "hybrid" through the API ------------------------------------------------------------------

TEST_CASE("engine host: a hybrid capture is the --hybrid path's frame, with its coverage; the API takes the CLI's tracer",
          "[gpu][api][jobs][adr2341]") {
    GpuRig rig("hybrid");
    const json done = rig.run("render.capture", json{{"frame", 24}, {"fps", 24}, {"width", 160}, {"height", 90},
                                                     {"history", "seek"}, {"path", "hybrid.png"},
                                                     {"renderer", "hybrid"},
                                                     {"pathtrace", {{"samples", 4}, {"bounces", 2}, {"threads", 4}}}});
    INFO(done.dump());
    REQUIRE(done.at("state") == "succeeded");
    REQUIRE(done.at("outputs").size() == 1);
    const json& result = done.at("result");
    CHECK(result.at("renderer") == "hybrid");
    const json& trace = result.at("trace");
    CHECK(trace.at("framesTraced") == 1);
    CHECK(trace.at("samples") == 4);
    CHECK(trace.at("bounces") == 2);
    CHECK(trace.at("threads") == 4);
    const json& coverage = trace.at("coverage");
    REQUIRE(coverage.is_object());
    CHECK_FALSE(coverage.at("rows").empty());
    for (const json& f : coverage.at("findings")) {
        CHECK(f.at("code").get<std::string>().rfind("trace.", 0) == 0);
    }
    // render.coverage answers the same rows for the same frame, before any job.
    const api::CallResult asked = rig.require("render.coverage", json{{"frame", 24}, {"fps", 24}});
    CHECK(asked.result.at("rows") == coverage.at("rows"));

    // The same frame through a RenderJob with HybridFrameTracer::trace in its hook, as `avgen --hybrid` runs it: the
    // snapshot the job rendered, the request's settings, seek history. One tracer, one compositor: one frame.
    const fs::path snapshot = done.at("provenance").at("snapshot").at("path").get<std::string>();
    REQUIRE(fs::exists(snapshot));
    app::GpuBackendOptions gpuOptions;
    gpuOptions.shaderSearchDirs = {fs::path(AVGEN_SHADER_SOURCE_DIR)};
    gpuOptions.pipelineCache = false;
    app::GpuRenderBackend backend(gpuOptions);
    REQUIRE(backend.ensureDevice().has_value());
    auto engine = app::makeOfflineRenderEngine(snapshot);
    REQUIRE(engine.has_value());
    app::RenderSettings settings = (*engine)->renderSettings();
    settings.width = 160;
    settings.height = 90;
    settings.fps = 24.0;
    settings.startSeconds = 1.0;
    settings.endSeconds = 1.0 + 1.0 / 24.0;
    settings.supersample = 1.0f;
    settings.output = app::RenderOutput::PngSequence;
    settings.pattern = "frame_{:06d}.png";
    settings.outputPath = rig.root / "cli";
    app::PathTraceSettings p = (*engine)->pathTraceSettings();
    p.samplesPerPixel = 4;
    p.maxDepth = 2;
    p.threads = 4;
    auto traceSettings = app::hybridTraceSettings(p, settings.width, settings.height);
    REQUIRE(traceSettings.has_value());
    // ADR-2490: `--hybrid` denoises by default when the build can (the capture above asked for nothing), so the CLI's
    // tracer resolves the same way.
    app::HybridFrameTracer tracer(*traceSettings, p.hybridDenoise());
    auto job = std::make_shared<app::RenderJob>(backend.context(), backend.shaders(), std::move(*engine), settings,
                                                rig.root);
    job->setHistory(app::RenderHistory::Seek);
    job->setFrameHook([&](app::Engine& eng, const FrameTime& time,
                          rendering::SceneRenderer& renderer) -> Result<app::FrameHookStatus> {
        if (auto r = job->settleGpu(); !r) return std::unexpected(r.error());
        auto frame = tracer.trace(eng, time.renderTime);
        if (!frame) return std::unexpected(frame.error());
        if (auto r = renderer.setTracedFrame(std::move(*frame)); !r) return std::unexpected(r.error());
        return app::FrameHookStatus::Ready;
    });
    REQUIRE(job->run().has_value());
    REQUIRE(job->frameHashes().size() == 1);
    CHECK(api::hashHex(job->frameHashes().front()) == result.at("frameHash").get<std::string>());
    CHECK(*sha256File(rig.root / "hybrid.png") == *sha256File(rig.root / "cli" / "frame_000000.png"));
}

TEST_CASE("engine host: a hybrid job reports its trace stages and samples, holds the lock while it traces, and cancels "
          "mid-trace",
          "[gpu][api][jobs][adr2341]") {
    GpuRig rig("hybrid_cancel");
    // A trace that would take many minutes: only a cancel ends it.
    const api::CallResult started =
        rig.require("render.capture", json{{"frame", 0}, {"fps", 24}, {"width", 160}, {"height", 90},
                                           {"history", "seek"}, {"path", "never.png"}, {"renderer", "hybrid"},
                                           {"pathtrace", {{"samples", 65536}, {"threads", 2}}}});
    REQUIRE(started.job.has_value());
    const std::string id = *started.job;
    const fs::path lock = rig.root / "avgen-gpu.lock";
    std::set<std::string> stages;
    json record;
    bool lockHeldWhileTracing = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    while (std::chrono::steady_clock::now() < deadline) {
        (void)rig.host->stepJobs();
        record = rig.session->call("job.status", json{{"id", id}}).result;
        if (record.at("trace").is_object() && record.at("trace").value("active", false)) {
            stages.insert(record.at("trace").at("stage").get<std::string>());
            lockHeldWhileTracing = lockHeldWhileTracing && fs::exists(lock);
            if (record.at("trace").at("stage") == "rendering" && record.at("trace").at("samplesDone").get<int>() > 0) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    INFO(record.dump());
    REQUIRE(record.at("trace").at("stage") == "rendering");
    CHECK(record.at("phase").get<std::string>().rfind("tracing frame 1 of 1: rendering, ", 0) == 0);
    CHECK(record.at("trace").at("samplesTotal") == 65536);
    CHECK(record.at("progress").get<double>() > 0.0);
    CHECK(record.at("progress").get<double>() < 0.5);
    CHECK(lockHeldWhileTracing);
    CHECK(rig.host->jobStats().tracing);

    // A show starts: the trace stops at its next sample batch (job.cancel's check); after the show the frame is traced
    // again from its start.
    bool show = false;
    rig.host->local().setShowState([&show] {
        return show ? api::showStateFor(api::ShowFacts{.outputsOpen = 1}) : api::ShowState{};
    });
    show = true;
    const auto showBegan = std::chrono::steady_clock::now();
    while (rig.host->jobStats().tracing || rig.session->call("job.status", json{{"id", id}}).result.at("trace").value(
                                               "active", false)) {
        (void)rig.host->stepJobs();
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
        if (std::chrono::steady_clock::now() - showBegan > std::chrono::seconds(30)) {
            break;
        }
    }
    // The tracer's own thread has stopped: nothing traces while the show runs.
    for (int i = 0; i < 20; ++i) {
        (void)rig.host->stepJobs();
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    const json paused = rig.session->call("job.status", json{{"id", id}}).result;
    INFO(paused.dump());
    CHECK(std::chrono::steady_clock::now() - showBegan < std::chrono::seconds(30));
    CHECK(paused.at("phase").get<std::string>().rfind("paused: show active", 0) == 0);
    show = false;
    json again;
    for (int i = 0; i < 3000; ++i) {
        (void)rig.host->stepJobs();
        again = rig.session->call("job.status", json{{"id", id}}).result;
        if (again.at("trace").value("active", false)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    INFO(again.dump());
    CHECK(again.at("trace").value("active", false)); // the frame traces again
    CHECK(again.at("trace").at("frame") == 0);

    const auto cancelled = std::chrono::steady_clock::now();
    REQUIRE(rig.session->call("job.cancel", json{{"id", id}}).success);
    const json done = rig.session->call("job.wait", json{{"id", id}, {"timeoutMs", 60'000}}).result;
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - cancelled).count();
    INFO(done.dump());
    CHECK(done.at("state") == "cancelled");
    CHECK(done.at("outputs").empty());
    CHECK_FALSE(fs::exists(rig.root / "never.png"));
    CHECK(seconds < 30.0); // between sample batches, not at the end of 65,536 samples
    CHECK_FALSE(fs::exists(lock)); // and the lock goes with it
    CHECK(done.at("result").at("trace").at("interruptions") == 1);
    WARN("hybrid trace stages seen: " << nlohmann::json(stages).dump() << "; cancelled in " << seconds << " s");
}

// ---- ADR-2446 (F-11): a render held by Perform resumes with the same hashes --------------------------------------------

TEST_CASE("engine host: performance mode holds a running render and a queued one, and both come out as the render without it",
          "[gpu][api][jobs][show][perform][f11][adr2446]") {
    GpuRig rig("perform-held");
    // The show here is Perform's own: `LocalHost::setPerformanceMode`, what the Perform controller turns on (F-1); no
    // output window, no predicate.
    const json args{{"range", "0:20"}, {"fps", 24}, {"width", 160}, {"height", 90}, {"output", "png"}};
    json ref = args;
    ref["path"] = "ref";
    const json reference = rig.run("render.start", ref);
    REQUIRE(reference.at("state") == "succeeded");

    const auto framesDone = [&](const std::string& id) {
        return rig.session->call("job.status", json{{"id", id}}).result.value("framesDone", std::uint64_t{0});
    };

    // 1. A render that is running when the show starts pauses between frames.
    json run = args;
    run["path"] = "running";
    const api::CallResult started = rig.require("render.start", run);
    REQUIRE(started.job.has_value());
    std::uint64_t before = 0;
    for (int i = 0; i < 200 && before < 3; ++i) {
        (void)rig.host->stepJobs();
        before = framesDone(*started.job);
    }
    REQUIRE(before >= 3);
    REQUIRE(before < 480);
    rig.host->local().setPerformanceMode(true);
    rig.host->updateShow();
    CHECK(rig.host->local().showState().active);
    for (int i = 0; i < 30; ++i) {
        (void)rig.host->stepJobs();
    }
    const json paused = rig.session->call("job.status", json{{"id", *started.job}}).result;
    CHECK(paused.at("framesDone").get<std::uint64_t>() == before);
    CHECK(paused.at("phase").get<std::string>().rfind("paused: show active", 0) == 0);

    // 2. A render submitted during the show stays queued, and renders nothing.
    json later = args;
    later["path"] = "queued";
    const api::CallResult refused = rig.session->call("render.start", later);
    // The API refuses a new submission during a show (ADR-2167); the operator's own queue holds one. Either way: no frame.
    if (refused.success && refused.job) {
        for (int i = 0; i < 30; ++i) {
            (void)rig.host->stepJobs();
        }
        CHECK(framesDone(*refused.job) == 0);
    } else {
        REQUIRE_FALSE(refused.success);
        CHECK(refused.error->code == ai::ToolErrorCode::Busy);
        CHECK(refused.error->details.at("field") == "show");
    }

    // Leaving Perform: the held render resumes and finishes with the reference's hashes.
    rig.host->local().setPerformanceMode(false);
    rig.host->updateShow();
    const api::CallResult w = rig.session->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 600'000}});
    REQUIRE(w.success);
    REQUIRE(w.result.at("state") == "succeeded");
    CHECK(w.result.at("result").at("sequenceHash") == reference.at("result").at("sequenceHash"));
    CHECK(w.result.at("result").at("frameHashes") == reference.at("result").at("frameHashes"));
    if (refused.success && refused.job) {
        const api::CallResult w2 = rig.session->call("job.wait", json{{"id", *refused.job}, {"timeoutMs", 600'000}});
        REQUIRE(w2.success);
        CHECK(w2.result.at("result").at("frameHashes") == reference.at("result").at("frameHashes"));
    }
}

// The capture-freeze fix (ADR-364's second amendment, ADR-2159's amendment): Studio's host steps an agent's capture in its
// frame loop, a stage and a frame at a time, and never waits for the GPU. The frames it writes must be the blocking job's
// exactly -- the same GPU commands in the same order, only the waits polled -- on a scene with history (the envelope
// route), a seek pre-roll (a continuous particle system: its frames are rendered by `step` in yielding mode) and a
// sequence (a kept frame at a time). And the yielding job's start is many steps, not one.
TEST_CASE("engine host: a yielding job writes the blocking job's frames, and its start is spread over many steps",
          "[gpu][api][jobs][capture-freeze]") {
    constexpr const char* kParticles = R"({
  "format": "avgen-scene", "version": 1, "name": "jobs",
  "camera": { "mode": 1, "position": [-3.0, 1.5, 6.0], "target": [0.0, 0.0, 0.0], "fov": 45.0 },
  "environment": { "background": [0.02, 0.02, 0.05] },
  "lights": [ { "name": "key", "type": "directional", "direction": [-0.5, -0.7, -0.4], "intensity": 3.0 } ],
  "nodes": [
    { "name": "box", "kind": "procedural", "procedural": {
        "source": { "kind": "box", "size": [2, 1, 1] },
        "material": { "emissiveColor": [1, 0.5, 0.2], "emissiveIntensity": 1.5 } } },
    { "name": "drizzle", "kind": "particles", "particles": {
        "enabled": true, "capacity": 2048, "seed": 3, "shape": "box", "position": [0.0, 2.0, 0.0],
        "extent": [2.0, 0.1, 2.0], "spawnRate": 300.0, "lifetimeMin": 1.0, "lifetimeMax": 1.0,
        "direction": [0.0, -1.0, 0.0], "spread": 0.1, "speedMin": 1.0, "speedMax": 1.0,
        "sizeStart": 0.04, "sizeEnd": 0.04, "emissive": 2.0 } }
  ]
})";
    struct Run {
        std::vector<std::string> hashes;      // capture frame hashes, then the sequence's
        std::vector<std::string> files;       // sha256 of every file written
        std::size_t steps = 0;                // stepJobs calls over all the jobs
        std::size_t startSteps = 0;           // of those, before the first job reached Running
        double worstStepMs = 0.0;
        double seconds = 0.0;
        std::vector<std::uint64_t> preRoll;   // each job's pre-roll frames
    };
    const auto drive = [&](bool yielding) {
        Run out;
        GpuRig rig(yielding ? "yield" : "block", yielding, kParticles);
        const auto began = std::chrono::steady_clock::now();
        const auto job = [&](const std::string& tool, const json& args) {
            const api::CallResult r = rig.require(tool, args);
            REQUIRE(r.job.has_value());
            bool running = false;
            for (;;) {
                const auto rec = rig.session->jobs().get(*r.job);
                REQUIRE(rec.has_value());
                if (api::jobFinished(rec->state)) {
                    INFO(rec->toJson().dump());
                    REQUIRE(rec->state == api::JobState::Succeeded);
                    return rec->toJson();
                }
                running = running || rec->state == api::JobState::Running;
                const auto t0 = std::chrono::steady_clock::now();
                (void)rig.host->stepJobs();
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                out.worstStepMs = std::max(out.worstStepMs, ms);
                ++out.steps;
                out.startSteps += running ? 0 : 1;
            }
        };
        for (const auto& [frame, history] : std::vector<std::pair<int, std::string>>{{12, "play"}, {30, "seek"}}) {
            const std::string path = fmt::format("c-{}-{}.png", history, frame);
            const json done = job("render.capture", json{{"frame", frame}, {"fps", 24}, {"width", 320}, {"height", 180},
                                                         {"history", history}, {"path", path}});
            out.hashes.push_back(done.at("result").at("frameHash").get<std::string>());
            out.files.push_back(*sha256File(rig.root / path));
            const json& pre = done.at("result").at("preRoll");
            out.preRoll.push_back(pre.is_object() ? pre.at("frames").get<std::uint64_t>() : 0);
        }
        const json seq = job("render.start", json{{"range", "0.5:1.0"}, {"fps", 24}, {"width", 320}, {"height", 180},
                                                  {"output", "png"}, {"history", "seek"}, {"path", "seq"}});
        for (const auto& h : seq.at("result").at("frameHashes")) {
            out.hashes.push_back(h.get<std::string>());
        }
        for (int i = 0; i < 12; ++i) {
            out.files.push_back(*sha256File(rig.root / "seq" / fmt::format("frame_{:06d}.png", i)));
        }
        out.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        return out;
    };
    const Run blocking = drive(false);
    const Run yielding = drive(true);
    WARN("blocking: " << blocking.steps << " step(s), worst " << blocking.worstStepMs << " ms, " << blocking.seconds
                      << " s; yielding: " << yielding.steps << " step(s) (" << yielding.startSteps
                      << " before the first job ran), worst " << yielding.worstStepMs << " ms, " << yielding.seconds
                      << " s");
    REQUIRE(blocking.hashes.size() == 14);
    CHECK(yielding.hashes == blocking.hashes);
    CHECK(yielding.files == blocking.files);
    // The seek capture and the sequence had a pre-roll to render (the drizzle's particles alive at their start), so the
    // deferred pre-roll is what this compares.
    CHECK(blocking.preRoll.at(1) > 0);
    CHECK(yielding.preRoll == blocking.preRoll);
    // Each blocking job loads and starts in the one step that finds it at the front; each yielding one loads on a
    // worker and starts a stage or two per step (setup, the warm-up's renderer and engine, two warm-up frames each
    // submitted and polled, the renderer, the outputs, the position): at least five steps for each of the three jobs.
    CHECK(blocking.startSteps == 3);
    CHECK(yielding.startSteps >= 15);
}

namespace {
// A copy of the shaders with a constant changed, so no cache on the machine holds a program built from them.
fs::path coldShaderCopy(const std::string& tag) {
    const fs::path dir = freshDir("cold-" + tag);
    fs::copy(fs::path(AVGEN_SHADER_SOURCE_DIR), dir, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    const fs::path common = dir / "common.wgsl";
    std::ifstream in(common);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    const auto at = text.find("const PI: f32 = 3.14159265;");
    REQUIRE(at != std::string::npos);
    const long long ticks = std::chrono::steady_clock::now().time_since_epoch().count() % 900000;
    text.replace(at, 27, fmt::format("const PI: f32 = 3.1{:06d};", 100000 + ticks));
    std::ofstream(common) << text;
    // The lit shading's own constant too: a material program is generated from this file, and one that did not read
    // the changed PI could stay warm in the machine's cache.
    const fs::path shade = dir / "pbr_shade.wgsl";
    std::ifstream shadeIn(shade);
    std::string shadeText((std::istreambuf_iterator<char>(shadeIn)), std::istreambuf_iterator<char>());
    shadeIn.close();
    const auto d = shadeText.find("PI * d * d + 1e-7");
    REQUIRE(d != std::string::npos);
    shadeText.replace(d, 17, fmt::format("PI * d * d + 1.{:06d}e-7", ticks));
    std::ofstream(shade) << shadeText;
    return dir;
}

std::size_t filesUnder(const fs::path& dir) {
    std::size_t n = 0;
    std::error_code ec;
    if (fs::exists(dir, ec)) {
        for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
            n += e.is_regular_file(ec) ? 1 : 0;
        }
    }
    return n;
}
} // namespace

// A job stopped, replaced, closed or quit while its renderer's material programs are still compiling: nothing hangs,
// nothing is left half written, the window's steps stay short, and the next render starts as usual. The shaders are a
// cold copy, so the programs really are in flight; Studio's own renderer is made first, as it is there.
TEST_CASE("engine host: a job cancelled, closed or quit while its material programs compile leaves nothing behind",
          "[gpu][api][jobs][first-render]") {
    using Clock = std::chrono::steady_clock;
    const auto since = [](Clock::time_point a) { return std::chrono::duration<double, std::milli>(Clock::now() - a).count(); };
    const fs::path shaders = coldShaderCopy("cancel");
    GpuRig rig("cancel-cold", true, nullptr, shaders);
    REQUIRE(rig.host->ensureDevice().has_value());
    auto* gpu = dynamic_cast<app::GpuRenderBackend*>(rig.host->backend());
    REQUIRE(gpu != nullptr);
    auto live = std::make_unique<rendering::SceneRenderer>(gpu->context(), gpu->shaders());
    REQUIRE(live->init().has_value());
    double worstStep = 0.0;
    int slowSteps = 0;
    double slowTotal = 0.0;
    const auto step = [&] {
        const auto t0 = Clock::now();
        (void)rig.host->stepJobs();
        const double took = since(t0);
        worstStep = std::max(worstStep, took);
        if (took > 100.0) {
            ++slowSteps;
            slowTotal += took;
        }
        if (took < 16.0) { // one step per window frame, as Studio makes it, not a spin
            std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(16.0 - took));
        }
    };
    // Steps the host until the job has been preparing for `ms`; the job must still be preparing (the compile in flight).
    const auto prepareFor = [&](const std::string& id, double ms, bool mustBePreparing = true) {
        const auto began = Clock::now();
        while (since(began) < ms) {
            step();
            const auto rec = rig.session->jobs().get(id);
            REQUIRE(rec.has_value());
            INFO("the job: " << rec->toJson().dump());
            if (mustBePreparing) {
                REQUIRE((rec->state == api::JobState::Queued || rec->state == api::JobState::Preparing));
            }
        }
    };
    const auto startSequence = [&](const std::string& path) {
        return *rig.require("render.start", json{{"range", "0:1"}, {"fps", 24}, {"width", 160}, {"height", 90},
                                                 {"output", "png"}, {"path", path}}).job;
    };
    SECTION("cancel, then a new render at once") {
        const std::string id = startSequence("seq-a");
        prepareFor(id, 500.0);
        REQUIRE(rig.session->call("job.cancel", json{{"id", id}}).success);
        const auto cancelled = Clock::now();
        while (!api::jobFinished(rig.session->jobs().get(id)->state)) {
            step();
            REQUIRE(since(cancelled) < 30'000.0);
        }
        CHECK(rig.session->jobs().get(id)->state == api::JobState::Cancelled);
        CHECK(since(cancelled) < 5000.0); // the cancel lands within a few steps, not after the compile
        CHECK(filesUnder(rig.root / "seq-a") == 0);
        // the next render, started at once
        const auto second = Clock::now();
        const api::CallResult next = rig.require("render.capture", json{{"frame", 3}, {"fps", 24}, {"width", 160}, {"height", 90},
                                                                       {"history", "seek"}, {"path", "after-cancel.png"}});
        REQUIRE(next.job.has_value());
        while (!api::jobFinished(rig.session->jobs().get(*next.job)->state)) {
            step();
            REQUIRE(since(second) < 600'000.0);
        }
        CHECK(rig.session->jobs().get(*next.job)->state == api::JobState::Succeeded);
        CHECK(fs::exists(rig.root / "after-cancel.png"));
        WARN("second render after a cancel took " << since(second) << " ms; worst step " << worstStep << " ms");
    }
    SECTION("a second render queued while the first one's shaders compile") {
        const std::string first = startSequence("seq-e");
        prepareFor(first, 500.0);
        const std::string second = startSequence("seq-f");
        const auto began = Clock::now();
        while (!api::jobFinished(rig.session->jobs().get(second)->state)) {
            step();
            REQUIRE(since(began) < 600'000.0);
        }
        CHECK(rig.session->jobs().get(first)->state == api::JobState::Succeeded);
        CHECK(rig.session->jobs().get(second)->state == api::JobState::Succeeded);
    }
    SECTION("a show starts before the shaders have been asked for") {
        bool on = false;
        rig.host->local().setShowState([&on] {
            return on ? api::showStateFor(api::ShowFacts{.outputsOpen = 1, .transportPlaying = true}) : api::ShowState{};
        });
        const std::string id = startSequence("seq-g");
        const std::size_t before = gpu::primesStarted();
        on = true;
        for (int i = 0; i < 120; ++i) {
            step();
        }
        CHECK(gpu::primesStarted() == before); // nothing is compiled ahead while the show runs
        CHECK_FALSE(api::jobFinished(rig.session->jobs().get(id)->state));
        on = false;
        const auto began = Clock::now();
        while (!api::jobFinished(rig.session->jobs().get(id)->state)) {
            step();
            REQUIRE(since(began) < 600'000.0);
        }
        CHECK(rig.session->jobs().get(id)->state == api::JobState::Succeeded);
        CHECK(gpu::primesStarted() > before);
    }
    SECTION("the status says what it waits for") {
        const std::string id = startSequence("seq-h");
        bool said = false;
        const auto began = Clock::now();
        while (!said && !api::jobFinished(rig.session->jobs().get(id)->state)) {
            step();
            said = rig.session->jobs().get(id)->phase == "preparing: loading";
            REQUIRE(since(began) < 600'000.0);
        }
        CHECK(said);
        REQUIRE(rig.session->call("job.cancel", json{{"id", id}}).success);
    }
    SECTION("the project closed") {
        const std::string id = startSequence("seq-b");
        prepareFor(id, 500.0); // the scene is small: its programs are ready within a couple of seconds
        // The rig has unsaved changes (its modulation route), so the close names its discard.
        const api::CallResult closed = rig.session->call("project.close", json{{"ifDirty", "discard"}});
        INFO(closed.toWire().dump());
        REQUIRE(closed.success);
        // It really closed: the session holds the new, empty project, and the file that was open is named as closed.
        CHECK(closed.result.at("closed").is_string());
        CHECK(rig.session->call("project.close", json{{"ifDirty", "discard"}}).result.at("closed").is_null());
        // The job runs on its own snapshot of the project: closing it neither hangs nor harms the job. Step on while the
        // compile is in flight, then stop it and check that nothing was left behind.
        prepareFor(id, 300.0, false); // it may have gone on to render by now
        REQUIRE(rig.session->call("job.cancel", json{{"id", id}}).success);
        const auto began = Clock::now();
        while (!api::jobFinished(rig.session->jobs().get(id)->state)) {
            step();
            REQUIRE(since(began) < 30'000.0);
        }
        const api::JobState end = rig.session->jobs().get(id)->state;
        CHECK((end == api::JobState::Cancelled || end == api::JobState::Succeeded));
        if (end == api::JobState::Cancelled) {
            CHECK(filesUnder(rig.root / "seq-b") < 24);
        }
    }
    SECTION("the project closed and nobody cancels the job") {
        const std::string id = startSequence("seq-d");
        prepareFor(id, 500.0);
        const api::CallResult closed = rig.session->call("project.close", json{{"ifDirty", "discard"}});
        INFO(closed.toWire().dump());
        REQUIRE(closed.success);
        CHECK(closed.result.at("closed").is_string());
        const auto began = Clock::now();
        while (!api::jobFinished(rig.session->jobs().get(id)->state)) {
            step();
            REQUIRE(since(began) < 600'000.0);
        }
        // The job renders from its own snapshot of the project: closing the project does not stop it or change it.
        CHECK(rig.session->jobs().get(id)->state == api::JobState::Succeeded);
        CHECK(filesUnder(rig.root / "seq-d") >= 24);
        WARN("a job whose project was closed finished in " << since(began) << " ms");
    }
    SECTION("the host quits") {
        const std::string id = startSequence("seq-c");
        prepareFor(id, 500.0);
        const auto began = Clock::now();
        rig.session->close();
        rig.session.reset();
        live.reset(); // Studio's renderer goes before its device
        rig.host.reset(); // the compile is still in flight
        CHECK(since(began) < 30'000.0);
        CHECK(filesUnder(rig.root / "seq-c") == 0);
        WARN("quit during a compile took " << since(began) << " ms");
    }
    CHECK(worstStep < 1000.0);
    WARN("worst host step " << worstStep << " ms; " << slowSteps << " step(s) over 100 ms, " << slowTotal << " ms in all; load "
                                << [] { double l[1] = {0.0}; return getloadavg(l, 1) > 0 ? l[0] : -1.0; }());
}

// A shader the compiler refuses: the job ends with the compiler's words; it does not wait for a pipeline for ever.
TEST_CASE("engine host: a render whose shaders do not compile fails with the compiler's message",
          "[gpu][api][jobs][first-render]") {
    const fs::path shaders = coldShaderCopy("broken");
    {
        std::ofstream(shaders / "pbr_shade.wgsl", std::ios::app) << "\nconst kBroken: f32 = not_a_thing;\n";
    }
    GpuRig rig("broken", true, nullptr, shaders);
    REQUIRE(rig.host->ensureDevice().has_value());
    const std::string id = *rig.require("render.start", json{{"range", "0:1"}, {"fps", 24}, {"width", 160}, {"height", 90},
                                                            {"output", "png"}, {"path", "broken-seq"}}).job;
    const auto began = std::chrono::steady_clock::now();
    while (!api::jobFinished(rig.session->jobs().get(id)->state)) {
        (void)rig.host->stepJobs();
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
        REQUIRE(std::chrono::steady_clock::now() - began < std::chrono::minutes(5));
    }
    const auto record = rig.session->jobs().get(id);
    INFO(record->toJson().dump());
    CHECK(record->state == api::JobState::Failed);
    CHECK(record->toJson().dump().find("not_a_thing") != std::string::npos);
}

TEST_CASE("engine host: a feature a track or a route switches on partway through a render builds nothing on this thread",
          "[gpu][api][jobs][litfeatures]") {
    const fs::path glass = fs::path(AVGEN_GLASS_FIXTURE_DIR) / "glass.glb";
    if (!fs::exists(glass)) {
        SKIP("the glass fixture was not generated");
    }
    constexpr const char* kGlass = R"({
  "format": "avgen-scene", "version": 1, "name": "jobs",
  "camera": { "mode": 1, "position": [0.8, 1.5, 4.5], "target": [0.0, 1.0, 0.0], "fov": 45.0 },
  "environment": { "background": [0.02, 0.02, 0.05] },
  "lights": [ { "name": "key", "type": "directional", "direction": [-0.5, -0.7, -0.4], "intensity": 3.0 } ],
  "nodes": [ { "name": "gate", "kind": "gltf", "asset": "glass.glb" },
             { "name": "box", "kind": "procedural", "procedural": {
                 "source": { "kind": "box", "size": [0.2, 0.2, 0.2] } } } ]
})";
    GpuRig rig("foreseen", true, kGlass);
    fs::copy_file(glass, rig.root / "glass.glb", fs::copy_options::overwrite_existing);
    json project;
    std::ifstream(rig.root / "jobs.json") >> project;
    // By a timeline step, or by a route from an oscillator that starts at zero and passes half at 0.5 s.
    const bool routed = GENERATE(false, true);
    CAPTURE(routed);
    if (!routed) {
        project["timeline"]["tracks"].push_back(json::parse(R"json({
          "target": "scene/stylized", "component": -1, "enabled": true, "timeBase": "seconds",
          "mode": "replace", "loopLength": 0.0,
          "keys": [ { "time": 0.0, "value": [0.0], "interp": "step" }, { "time": 1.0, "value": [1.0], "interp": "step" } ]
        })json"));
    }
    std::ofstream(rig.root / "jobs.json") << project.dump(1);
    rig.require("project.open", json{{"path", (rig.root / "jobs.json").string()}, {"ifDirty", "discard"}});
    if (routed) {
        rig.require("signal.create_source", json{{"kind", "lfo"}, {"name", "rise"}});
        rig.require("modulation.create", json{{"source", "lfo.rise"}, {"target", "scene/stylized"}, {"amount", 1.0}});
    }

    const api::CallResult r = rig.require("render.start", json{{"range", "0:2"}, {"fps", 12}, {"width", 320},
                                                               {"height", 180}, {"output", "png"}, {"path", "seq"}});
    REQUIRE(r.job.has_value());
    bool watching = false;
    for (;;) {
        const auto rec = rig.session->jobs().get(*r.job);
        REQUIRE(rec.has_value());
        if (api::jobFinished(rec->state)) {
            INFO(rec->toJson().dump());
            REQUIRE(rec->state == api::JobState::Succeeded);
            break;
        }
        if (!watching && rec->toJson().value("framesDone", 0) >= 1) {
            watching = true;
            gpu::clearPipelineStartLog();
        }
        (void)rig.host->stepJobs();
    }
    REQUIRE(watching);
    std::string built;
    for (const std::string& label : gpu::pipelineStartLog()) {
        if (label.starts_with("pbr") || label.starts_with("entity") || label.find("compiled") != std::string::npos) {
            built += label + " ";
        }
    }
    INFO("built after the first frame: " << built);
    CHECK(built.empty());
}

// A rehearsal draws the same project once for each take, with a new renderer each time. A pass nobody has measured is
// drawn in bands with the window's thread waiting on each, so a take that forgets what the one before it measured
// holds the window for that long again (hundreds of milliseconds, take after take). This scene has no march and no pass
// near 40 ms: those are measured once in each take (ADR-3386).
TEST_CASE("engine host: a rehearsal measures a pass once, not once for each of its takes",
          "[gpu][api][jobs][adr1805]") {
    GpuRig rig("rehearsal-measures-once", true);
    rig.require("signal.create_source",
                json{{"kind", "macro"},
                     {"name", "rehearsed"},
                     {"settings", {{"knobs", {{{"name", "rehearsedKnob"}, {"default", 0.0}}}}}}});
    rig.require("midi.add_mapping", json{{"kind", "note"}, {"number", 60}, {"numberHigh", 83},
                                         {"parameter", "macros/rehearsedKnob"}});
    rig.require("modulation.create", json{{"source", "macro.rehearsedKnob"},
                                          {"target", "camera/lens/focalLength"}, {"amount", 4.0}});
    rig.require("project.set_live_mode", json{{"live", true}});

    std::ostringstream logged;
    const auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(logged);
    const auto logger = spdlog::default_logger();
    const auto level = logger->level();
    logger->sinks().push_back(sink);
    logger->set_level(spdlog::level::debug);
    const json done = rig.run("rehearsal.run", json{{"sweep", true}});
    logger->set_level(level);
    logger->sinks().pop_back();
    INFO(done.dump().substr(0, 2000));
    REQUIRE(done.at("state") == "succeeded");

    // Only the first take may measure. It may name a pass more than once: on a busy machine its warm-up stops for the
    // window's frame and goes on with the same pass.
    const std::string text = logged.str();
    const std::string taken = "render complete:"; // a take's last frame is drawn
    const std::size_t first = text.find(taken);
    REQUIRE(first != std::string::npos);
    REQUIRE(text.find(taken, first + taken.size()) != std::string::npos); // there were more takes to look at
    const std::regex line("measuring '([^']*)'");
    const auto measured = [&](const std::string& part) {
        std::vector<std::string> passes;
        for (std::sregex_iterator it(part.begin(), part.end(), line), end; it != end; ++it) {
            passes.push_back((*it)[1].str());
        }
        return passes;
    };
    CHECK_FALSE(measured(text.substr(0, first)).empty()); // the picture is large enough for passes to be measured
    CHECK(measured(text.substr(first)) == std::vector<std::string>{});
}
