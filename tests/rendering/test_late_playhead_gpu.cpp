// ADR-3352: a picture asked for hours into a project.
//
// A live project's playhead runs for as long as the show does. A one-frame job there used to replay everything from 0:
// the particles' spawn count, the characters and the modulation, on the thread that draws the window. A preview now
// replays a bounded stretch before its frame and says so; a still early enough to be exact, and every range, is the
// frame a render from 0 has.

#include "api/engine_host.hpp"
#include "api/session.hpp"
#include "app/offline_render.hpp"
#include "core/log.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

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
    explicit Rig(const std::string& name, bool live = true) {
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
        gpuOptions.yieldingJobs = true;
        o.prepareOnWorker = true;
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
