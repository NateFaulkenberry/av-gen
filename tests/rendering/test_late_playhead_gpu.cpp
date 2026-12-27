// ADR-3352: a picture asked for hours into a project.
//
// A live project's playhead runs for as long as the show does. A one-frame job there used to replay everything from 0:
// the particles' spawn count, the characters and the modulation, on the thread that draws the window. A preview now
// replays a bounded stretch before its frame and says so; a still early enough to be exact, and every range, is the
// frame a render from 0 has.

#include "api/engine_host.hpp"
#include "api/session.hpp"
#include "app/offline_render.hpp"
#include "app/engine.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr double kHoursIn = 35000.0;
// A first render's own setup takes 1 to 2 s of one step here, at any time; the replay from 0 took 19 s.
constexpr double kLongestStepMs = 5000.0;

json emitter(const std::string& name, int seed, double rate, double life, double x) {
    return {{"name", name},
            {"kind", "particles"},
            {"particles",
             {{"enabled", true}, {"capacity", 4096}, {"seed", seed}, {"shape", "box"}, {"position", {x, 2.0, 0.0}},
              {"extent", {1.0, 0.2, 1.0}}, {"spawnRate", rate}, {"lifetimeMin", life * 0.5}, {"lifetimeMax", life},
              {"direction", {0.0, -1.0, 0.0}}, {"spread", 0.3}, {"speedMin", 0.5}, {"speedMax", 1.0},
              {"sizeStart", 0.08}, {"sizeEnd", 0.04}, {"emissive", 3.0}}}};
}

// Four particle systems, two bodies that move by themselves, a route on a slow wave, and one from a source that is no
// function of time onto an emitter, as a live project's keys are: counting the spawns then takes the whole update.
json sceneDoc() {
    json nodes = json::array();
    for (int i = 0; i < 2; ++i) {
        nodes.push_back({{"name", fmt::format("body{}", i)},
                         {"kind", "procedural"},
                         {"position", {i * 2.0 - 1.0, 0.0, 0.0}},
                         {"procedural",
                          {{"source", {{"kind", "box"}, {"size", {1, 1, 1}}}},
                           {"material", {{"emissiveColor", {1, 0.5, 0.2}}, {"emissiveIntensity", 1.0}}}}}});
    }
    nodes.push_back(emitter("rain", 3, 300.0, 1.0, 0.0));
    nodes.push_back(emitter("dust", 4, 200.0, 2.0, -2.0));
    nodes.push_back(emitter("motes", 5, 100.0, 3.0, 2.0));
    nodes.push_back(emitter("sparks", 6, 250.0, 0.8, 1.0));
    json entities = json::array();
    for (int i = 0; i < 2; ++i) {
        const std::string name = fmt::format("body{}", i);
        entities.push_back({{"name", name},
                            {"node", name},
                            {"seed", 7 + i},
                            {"behaviors",
                             {{{"kind", "hover"}, {"amplitude", 0.4}, {"rate", 0.3}},
                              {{"kind", "drift"}, {"radius", 0.8}, {"rate", 0.2}}}}});
    }
    return {{"format", "avgen-scene"},
            {"version", 1},
            {"name", "late"},
            {"camera", {{"mode", 1}, {"position", {0.0, 1.5, 8.0}}, {"target", {0.0, 0.5, 0.0}}, {"fov", 45.0}}},
            {"environment", {{"background", {0.02, 0.02, 0.05}}}},
            {"nodes", nodes},
            {"entities", entities}};
}

constexpr const char* kTint = R"(/*{
  "INPUTS": [ { "NAME": "amount", "TYPE": "float", "DEFAULT": 0.5, "MIN": 0.0, "MAX": 1.0 } ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
  return vec4<f32>(uv, inputs.amount, 1.0);
}
)";

struct Timed {
    json record;
    double seconds = 0.0;
    double worstStepMs = 0.0;
};

struct Rig {
    fs::path root;
    std::unique_ptr<api::EngineHost> host;
    std::unique_ptr<api::Session> session;

    // `live`: with the route no replay can rebuild.
    // `studio`: jobs are stepped by the thread that draws the window; else each blocks until it is done, as a
    // command-line render does.
    explicit Rig(const std::string& name, bool live = true, bool studio = true) {
        static bool logInit = false;
        if (!logInit) {
            log::init(log::Level::Warn);
            logInit = true;
        }
        const fs::path d = testsupport::processTempDir() / ("late_playhead_" + name);
        std::error_code ec;
        fs::remove_all(d, ec);
        fs::create_directories(d);
        root = fs::weakly_canonical(d);
        std::ofstream(root / "late.scene.json") << sceneDoc().dump(1);
        const json doc{{"format", "avgen-project"},
                       {"version", 4},
                       {"assets", {{"scene", {{"kind", "composition"}, {"path", "late.scene.json"}}}}},
                       {"render", {{"width", 160}, {"height", 90}, {"fps", 30}, {"output", "png"}}}};
        std::ofstream(root / "late.json") << doc.dump(1);
        // The host as Studio makes it: jobs are stepped by the thread that draws the window.
        api::EngineHostOptions o;
        app::GpuBackendOptions gpuOptions;
        gpuOptions.shaderSearchDirs = {fs::path(AVGEN_SHADER_SOURCE_DIR)};
        gpuOptions.pipelineCache = false;
        gpuOptions.yieldingJobs = studio;
        o.prepareOnWorker = studio;
        o.sliceMs = 10.0;
        o.renderBackend = app::gpuRenderBackendFactory(std::move(gpuOptions));
        o.gpuLockPath = root / "avgen-gpu.lock"; // the suite already runs under the machine's lock
        host = std::make_unique<api::EngineHost>(std::move(o));
        host->bindHostThread();
        api::SessionOptions so;
        so.client = api::ClientInfo{api::ClientKind::Test, "late-playhead-gpu", "1"};
        so.permissions.readRoots = {root};
        so.permissions.writeRoots = {root};
        auto s = api::Session::create(std::move(so), *host);
        REQUIRE(s.has_value());
        session = std::move(*s);
        require("project.open", json{{"path", (root / "late.json").string()}});
        require("signal.create_source", json{{"kind", "lfo"}, {"name", "slow"}});
        if (live) {
            require("signal.create_source", json{{"kind", "random"}, {"name", "hits"}});
            require("modulation.create", json{{"source", "random.hits"},
                                              {"target", "particles/dust/spawnRate"},
                                              {"amount", 8.0},
                                              {"op", "add"}});
        }
        require("modulation.create", json{{"source", "lfo.slow"},
                                          {"target", "nodes/body0/emissiveBoost"},
                                          {"amount", 4.0},
                                          {"op", "add"},
                                          {"chain", {{"attackMs", 20.0}, {"decayMs", 400.0}}}});
    }
    std::string start(const std::string& tool, const json& args) {
        const api::CallResult r = require(tool, args);
        REQUIRE(r.job.has_value());
        return *r.job;
    }
    json record(const std::string& id) {
        const auto rec = session->jobs().get(id);
        REQUIRE(rec.has_value());
        return rec->toJson();
    }
    std::string phase(const std::string& id) { return record(id).at("phase").get<std::string>(); }
    // Steps until the job says it is replaying, some way in.
    void untilReplaying(const std::string& id) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(120);
        while (phase(id).find("replaying to") == std::string::npos) {
            INFO(record(id).dump());
            REQUIRE_FALSE(api::jobFinished(session->jobs().get(id)->state));
            REQUIRE(std::chrono::steady_clock::now() < until);
            (void)host->stepJobs();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    json finish(const std::string& id) {
        for (;;) {
            json rec = record(id);
            const std::string state = rec.at("state");
            if (state == "succeeded" || state == "failed" || state == "cancelled") {
                return rec;
            }
            (void)host->stepJobs();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    ~Rig() {
        if (session) {
            session->close();
        }
    }
    api::CallResult require(const std::string& tool, const json& args) {
        api::CallResult r = session->call(tool, args);
        INFO(tool << ": " << r.toWire().dump().substr(0, 3000));
        REQUIRE(r.success);
        return r;
    }
    // Drives one job as the window's loop does, and times each step: the longest is how long the window stands still.
    Timed drive(const std::string& tool, const json& args) {
        Timed out;
        const auto began = std::chrono::steady_clock::now();
        const api::CallResult r = require(tool, args);
        REQUIRE(r.job.has_value());
        for (;;) {
            const auto rec = session->jobs().get(*r.job);
            REQUIRE(rec.has_value());
            if (api::jobFinished(rec->state)) {
                out.record = rec->toJson();
                break;
            }
            const auto t0 = std::chrono::steady_clock::now();
            (void)host->stepJobs();
            out.worstStepMs = std::max(
                out.worstStepMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        out.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        INFO(out.record.dump().substr(0, 3000));
        REQUIRE(out.record.at("state") == "succeeded");
        return out;
    }
    Timed still(double time, const std::string& path, json extra = json::object()) {
        json args{{"time", time}, {"fps", 30}, {"width", 160}, {"height", 90}, {"path", path}};
        args.update(extra);
        return drive("render.capture", args);
    }
};

bool warnsApproximate(const json& record) {
    for (const json& w : record.at("result").at("warnings")) {
        if (w.get<std::string>().find("not the exact ones") != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("a shader check hours into a playing project takes seconds, and says its particles are not exact",
          "[gpu][api][late-playhead][adr3352]") {
    Rig rig("check");
    (void)rig.still(0.0, "warm.png"); // the pipelines compile here, not in what is timed
    rig.require("sequencer.set_playhead", json{{"seconds", kHoursIn}});
    const Timed t = rig.drive("shader.check", json{{"name", "tint"}, {"source", kTint}, {"width", 160}});
    WARN("shader.check at the playhead, " << kHoursIn << " s: " << t.seconds << " s, longest step " << t.worstStepMs << " ms");
    CHECK(t.record.at("result").at("range").at("start").get<double>() == kHoursIn);
    CHECK(t.seconds < 30.0);
    CHECK(t.worstStepMs < kLongestStepMs);
    CHECK(warnsApproximate(t.record));
}

TEST_CASE("a still hours in takes seconds, however its history was left, and says so",
          "[gpu][api][late-playhead][adr3352]") {
    Rig rig("still");
    (void)rig.still(0.0, "warm.png");
    const Timed sought = rig.still(kHoursIn, "sought.png", json{{"history", "seek"}});
    WARN("still at " << kHoursIn << " s: " << sought.seconds << " s, longest step " << sought.worstStepMs << " ms");
    // What a still costs with nothing before it, and just inside the ten minutes, where everything is still replayed.
    const Timed first = rig.still(0.0, "first.png", json{{"history", "seek"}});
    const Timed exact = rig.still(599.0, "exact.png", json{{"history", "seek"}});
    WARN("still at 0 s: " << first.seconds << " s, longest step " << first.worstStepMs << " ms; at 599 s: " << exact.seconds
                          << " s, longest step " << exact.worstStepMs << " ms");
    CHECK_FALSE(warnsApproximate(exact.record));
    CHECK(sought.seconds < 30.0);
    CHECK(sought.worstStepMs < kLongestStepMs);
    CHECK(warnsApproximate(sought.record));
    CHECK(sought.record.at("result").at("replayedSeconds").get<double>() == 60.0);
    // With no history named the tool plays from 0 up to ten minutes in, and not for hours past it.
    const Timed unnamed = rig.still(kHoursIn, "unnamed.png");
    CHECK(unnamed.record.at("result").at("history") == "seek");
    CHECK(unnamed.seconds < 30.0);
    CHECK(warnsApproximate(unnamed.record));
    // The same question has the same answer.
    CHECK(unnamed.record.at("result").at("frameHash") == sought.record.at("result").at("frameHash"));
}

TEST_CASE("a still early enough is the frame a range has, and a range hours in is not approximated",
          "[gpu][api][late-playhead][adr3352]") {
    Rig rig("exact", false);
    const json range{{"range", "90:90.2"}, {"fps", 30}, {"width", 160}, {"height", 90}, {"output", "png"}, {"history", "seek"}};
    json args = range;
    args["path"] = "seq";
    const Timed seq = rig.drive("render.start", args);
    const Timed early = rig.still(90.0, "early.png", json{{"history", "seek"}});
    const Timed nearly = rig.still(599.0, "nearly.png", json{{"history", "seek"}});
    // Printed so that two builds can be compared.
    WARN("hashes: range at 90 s " << seq.record.at("result").at("sequenceHash").get<std::string>() << ", still at 90 s "
                                  << early.record.at("result").at("frameHash").get<std::string>() << ", still at 599 s "
                                  << nearly.record.at("result").at("frameHash").get<std::string>() << "; the still at 599 s took "
                                  << nearly.seconds << " s, longest step " << nearly.worstStepMs << " ms");
    CHECK(early.record.at("result").at("frameHash") == seq.record.at("result").at("frameHashes").at(0));
    CHECK_FALSE(warnsApproximate(seq.record));
    CHECK_FALSE(warnsApproximate(early.record));
    CHECK_FALSE(warnsApproximate(nearly.record));
    // A range past ten minutes is still counted from 0.
    json late = range;
    late["range"] = "700:700.1";
    late["path"] = "late-seq";
    const Timed lateSeq = rig.drive("render.start", late);
    WARN("hashes: range at 700 s " << lateSeq.record.at("result").at("sequenceHash").get<std::string>());
    CHECK_FALSE(warnsApproximate(lateSeq.record));
}

TEST_CASE("the tools that read a frame without drawing it do not replay hours either", "[gpu][api][late-playhead][adr3352]") {
    Rig rig("read");
    for (const char* tool : {"render.probe", "render.coverage"}) {
        const auto t0 = std::chrono::steady_clock::now();
        const json out = rig.require(tool, json{{"time", kHoursIn}}).result;
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        WARN(tool << " at " << kHoursIn << " s: " << s << " s");
        CHECK(s < 5.0);
        CHECK(out.value("note", std::string()).find("last 60 seconds") != std::string::npos);
        const json early = rig.require(tool, json{{"time", 5.0}}).result;
        CHECK(early.value("note", std::string()).empty());
    }
}

namespace {

json lateRange(double from, const std::string& path) {
    return {{"range", fmt::format("{}:{}", from, from + 0.1)}, {"fps", 30}, {"width", 160}, {"height", 90},
            {"output", "png"}, {"history", "seek"}, {"path", path}};
}

double secondsOf(const std::function<void()>& work) {
    const auto t0 = std::chrono::steady_clock::now();
    work();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace

TEST_CASE("a range hours in and a still just inside ten minutes replay beside the window, and are the same frames",
          "[gpu][api][late-playhead][adr3354]") {
    std::string range;
    std::string still;
    json warnings;
    {
        Rig blocking("blocking", true, false);
        const json r = blocking.drive("render.start", lateRange(3000.0, "seq")).record.at("result");
        range = r.at("sequenceHash");
        warnings = r.at("warnings");
        still = blocking.still(599.0, "still.png", json{{"history", "seek"}}).record.at("result").at("frameHash");
    }
    Rig rig("beside");
    (void)rig.still(0.0, "warm.png");
    const Timed near = rig.drive("render.start", lateRange(3000.0, "seq"));
    CHECK(near.record.at("result").at("sequenceHash") == range);
    // What the replay logged on its own thread is the job's to report, as when it ran on the host's.
    CHECK_FALSE(warnings.empty());
    CHECK(near.record.at("result").at("warnings") == warnings);
    const Timed exact = rig.still(599.0, "still.png", json{{"history", "seek"}});
    CHECK(exact.record.at("result").at("frameHash") == still);

    // Hours in, where the count of the particles alone takes many seconds. What the job says moves.
    const std::string id = rig.start("render.start", lateRange(kHoursIn, "late"));
    std::set<std::string> phases;
    double worst = 0.0;
    const auto began = std::chrono::steady_clock::now();
    while (!api::jobFinished(rig.session->jobs().get(id)->state)) {
        worst = std::max(worst, secondsOf([&] { (void)rig.host->stepJobs(); }));
        phases.insert(rig.phase(id));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    WARN("range at " << kHoursIn << " s: " << took << " s, longest step " << worst * 1000.0 << " ms, " << phases.size()
                     << " phases; at 3000 s longest step " << near.worstStepMs << " ms; still at 599 s longest step "
                     << exact.worstStepMs << " ms");
    CHECK(rig.record(id).at("state") == "succeeded");
    CHECK(worst * 1000.0 < kLongestStepMs);
    CHECK(phases.size() > 10);
    CHECK(std::ranges::any_of(phases, [](const std::string& p) { return p.starts_with("preparing: replaying to 9:43:20 (pass "); }));
}

TEST_CASE("a replay is cancelled within a second, one at a time, and the next job is unharmed",
          "[gpu][api][late-playhead][adr3354]") {
    Rig rig("cancel");
    const std::string reference = rig.still(2.0, "ref.png").record.at("result").at("frameHash");
    for (int i = 0; i < 3; ++i) {
        const std::string id = rig.start("render.start", lateRange(kHoursIn, fmt::format("gone{}", i)));
        rig.untilReplaying(id);
        const double seconds = secondsOf([&] {
            rig.require("job.cancel", json{{"id", id}});
            CHECK(rig.finish(id).at("state") == "cancelled");
        });
        CHECK(seconds < 1.0);
    }
    // Asked for while the cancelled one may still be stopping.
    const Timed after = rig.still(2.0, "after.png");
    CHECK(after.record.at("result").at("frameHash") == reference);
    // The same for a still that is replayed in full.
    const std::string id = rig.start("render.capture", json{{"time", 599.0}, {"fps", 30}, {"width", 160}, {"height", 90},
                                                            {"path", "exact.png"}, {"history", "seek"}});
    rig.untilReplaying(id);
    CHECK(secondsOf([&] {
              rig.require("job.cancel", json{{"id", id}});
              CHECK(rig.finish(id).at("state") == "cancelled");
          }) < 1.0);
}

TEST_CASE("a project closed, or the app quit, in the middle of a replay does not wait for it",
          "[gpu][api][late-playhead][adr3354]") {
    {
        Rig rig("close");
        const std::string id = rig.start("render.start", lateRange(kHoursIn, "gone"));
        rig.untilReplaying(id);
        CHECK(secondsOf([&] {
                  rig.session->close();
                  (void)rig.host->stepJobs();
              }) < 1.0);
        rig.session.reset();
        for (int i = 0; i < 200; ++i) { // the window goes on, and lets go of the job when its thread has stopped
            (void)rig.host->stepJobs();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    Rig rig("quit");
    const std::string id = rig.start("render.start", lateRange(kHoursIn, "gone"));
    rig.untilReplaying(id);
    CHECK(secondsOf([&] {
              rig.session.reset();
              rig.host.reset();
          }) < 2.0);
}

TEST_CASE("a show that starts in the middle of a replay holds it, it goes on after, and a save gets through", "[gpu][api][late-playhead][adr3354]") {
    Rig rig("show");
    bool on = false;
    rig.host->local().setShowState([&on] {
        return on ? api::showStateFor(api::ShowFacts{.outputsOpen = 1, .transportPlaying = true})
                  : api::showStateFor(api::ShowFacts{});
    });
    const std::string reference =
        rig.drive("render.start", lateRange(9000.0, "ref")).record.at("result").at("sequenceHash");
    const std::string id = rig.start("render.start", lateRange(9000.0, "held"));
    rig.untilReplaying(id);
    // A save is written, or refused with a reason. `edit` names something only a file written now can hold.
    const auto save = [&](const std::string& edit) {
        rig.require("signal.create_source", json{{"kind", "lfo"}, {"name", edit}});
        const api::CallResult r = rig.session->call("project.save", json::object());
        std::ifstream in(rig.root / "late.json");
        const std::string text{std::istreambuf_iterator<char>(in), {}};
        INFO(edit << ": " << r.toWire().dump().substr(0, 1000));
        CHECK((text.find(edit) != std::string::npos) == r.success);
        if (!r.success) {
            REQUIRE(r.error.has_value());
            CHECK_FALSE(r.error->message.empty());
        }
        return r.success;
    };
    CHECK(save("while_replaying"));
    CHECK(rig.phase(id).find("replaying to") != std::string::npos); // it did not wait for the replay, nor end it
    on = true;
    rig.host->updateShow();
    (void)rig.host->stepJobs();
    WARN("a save during the show: " << (save("during_the_show") ? "written" : "refused, with a reason"));
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(12); // several times what is left of it
    while (std::chrono::steady_clock::now() < until) {
        (void)rig.host->stepJobs();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(rig.phase(id).find("show") != std::string::npos);
    on = false;
    rig.host->updateShow();
    CHECK(save("right_after_the_show"));
    (void)rig.host->stepJobs();
    (void)rig.host->stepJobs();
    CHECK(rig.phase(id).find("replaying to 2:30:00") != std::string::npos); // it had not gone on behind the show
    const json done = rig.finish(id);
    INFO(done.dump().substr(0, 2000));
    REQUIRE(done.at("state") == "succeeded");
    CHECK(done.at("result").at("sequenceHash") == reference);
}

// Not a check: what the window's own frame costs beside a replay (run it alone, on a quiet machine).
TEST_CASE("the window's frame time beside a replay", "[.measure][gpu][late-playhead-frame-time]") {
    Rig rig("frames");
    (void)rig.still(0.0, "warm.png");
    auto context = gpu::Context::create(gpu::ContextDesc{});
    REQUIRE(context.has_value());
    gpu::ShaderLibrary shaders(**context, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(**context, shaders);
    REQUIRE(renderer.init().has_value());
    app::Engine playing(app::EngineMode::Offline);
    REQUIRE(playing.loadProject(rig.root / "late.json").has_value());
    FixedStepClock clock(60.0);
    const auto measure = [&](const char* what, const std::function<bool()>& more) {
        std::vector<double> ms;
        while (more()) {
            ms.push_back(1000.0 * secondsOf([&] {
                             const FrameTime t = playing.tick(clock);
                             playing.setViewport(1280, 720);
                             playing.update(t);
                             REQUIRE(renderer.renderToImage(playing.scene(), t, 1280, 720).has_value());
                             (void)rig.host->stepJobs();
                         }));
        }
        REQUIRE(ms.size() > 20);
        std::ranges::sort(ms);
        WARN(what << ": " << ms.size() << " frames, median " << ms[ms.size() / 2] << " ms, 95% " << ms[ms.size() * 95 / 100]
                  << " ms, longest " << ms.back() << " ms");
    };
    const auto count = [n = 0](int most) mutable { return n++ < most; };
    measure("warming", [c = count]() mutable { return c(200); });
    for (int round = 0; round < 3; ++round) {
        measure("alone", [c = count]() mutable { return c(600); });
        const std::string id = rig.start("render.start", lateRange(kHoursIn, fmt::format("r{}", round)));
        rig.untilReplaying(id);
        measure("beside a replay", [&, c = count]() mutable {
            return c(600) && rig.phase(id).find("replaying to") != std::string::npos;
        });
        rig.require("job.cancel", json{{"id", id}});
        (void)rig.finish(id);
    }
}
