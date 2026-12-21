// An engine agent asked for a flickering fire light makes a noise source and routes it, through Studio's real control
// plane, relay and tools, played by the fake `claude` (tests/tools/fake_claude.cpp): it first guesses a parameter the
// source does not have and is told which it has, then makes the source, connects the signal the result names to the
// light, and the whole request is one undo. No account, no network.

#include "ai/control_plane.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"
#include "signals/source.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>

using namespace avgen;
using nlohmann::json;

namespace {

constexpr const char* kFireScene = R"({ "format": "avgen-scene", "version": 1, "name": "campfire",
  "lights": [ { "name": "fire", "type": "point", "position": [0, 1, 0], "intensity": 4.0 } ],
  "nodes": [ { "kind": "orb", "name": "stone", "position": [0, 0, 0] } ] })";

} // namespace

TEST_CASE("The engine agent makes a fire light flicker with a noise source and a route, as one undo",
          "[integration][ai][claude][sources]") {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane{engine, &jobs};
    app::EditSystem edits;
    auto sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
    plane.setTransactionSink(sink.get());
    rig.apply(plane, "acc-a");
    REQUIRE(engine.setCompositionJson(json::parse(kFireScene)).has_value());
    const std::size_t routesBefore = engine.modulator().routes().size();

    rig.script({
        fake::Turn{"The fire light should flicker: a noise source, then a route.",
                   {fake::Call{"c1", "signal.create_source",
                               json{{"kind", "noise"}, {"name", "fire_flicker"}, {"parameters", {{"speed", 8}}}}}}},
        fake::Turn{"",
                   {fake::Call{"c2", "signal.create_source",
                               json{{"kind", "noise"}, {"name", "fire_flicker"}, {"parameters", {{"rate", 8.0}}}}}}},
        fake::Turn{"",
                   {fake::Call{"c3", "modulation.create",
                               json{{"source", "${c2:/result/outputs/0}"},
                                    {"target", "lights/fire/intensity"},
                                    {"amount", 1.5}}}}},
        fake::Turn{"The fire light flickers: noise.fire_flicker drives its intensity."},
    });
    auto task = plane.submit("make the fire light flicker");
    REQUIRE(task != nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!task->finished() && std::chrono::steady_clock::now() < deadline) {
        plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    plane.pump();
    INFO("error: " << task->outcome().error);
    REQUIRE(task->state() == ai::TaskState::Completed);

    REQUIRE(rig.resultOf("c1").value("success", true) == false);
    CHECK(rig.resultOf("c1").at("error").at("recovery").get<std::string>().find("rate") != std::string::npos);
    REQUIRE(rig.resultOf("c2").value("success", false) == true);
    CHECK(rig.resultOf("c2").at("result").at("outputs").at(0) == "noise.fire_flicker");
    REQUIRE(rig.resultOf("c3").value("success", false) == true);

    CHECK(engine.sources().find("noise", "fire_flicker") != nullptr);
    CHECK(engine.params().find("sources/fire_flicker/rate")->baseComponent(0) == 8.0f);
    bool routed = false;
    for (const params::ModRoute& r : engine.modulator().routes()) {
        routed = routed || (r.source == "noise.fire_flicker" && r.target == "lights/fire/intensity");
    }
    CHECK(routed);
    // One request, one undo: it takes the source and the route away together.
    REQUIRE(edits.history().undoSize() == 1);
    edits.history().undo(engine);
    CHECK(engine.sources().find("noise", "fire_flicker") == nullptr);
    CHECK(engine.modulator().routes().size() == routesBefore);
    plane.shutdown();
}
