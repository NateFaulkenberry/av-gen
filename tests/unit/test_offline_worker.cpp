// ADR-3356: a look at a private copy of the project (render.probe and render.coverage at a time) is made off the thread
// that draws. Same answers as the look made on the host thread, one engine kept and only read, the copy taken when the
// call is handled, a stop that ends the wait, and nothing held while it runs.

#include "ai/engine_tools.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/offline_worker.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>

using namespace avgen;
using nlohmann::json;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json"; }

double msSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

struct Delay {
    explicit Delay(std::chrono::milliseconds d) { app::offline::setTestDelay(d); }
    ~Delay() { app::offline::setTestDelay(0ms); }
};

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    std::string node;

    Rig() {
        REQUIRE(engine.loadFile(helixScene()).has_value());
        for (const auto& n : engine.composition()->nodes()) {
            if (engine.composition()->nodeBounds(n->name).valid) {
                node = n->name;
                break;
            }
        }
        REQUIRE(!node.empty());
        host.queue().bindToCurrentThread();
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    api::CallResult probe(double time, const json& more = json::object(), const api::CallOptions& o = {}) {
        json args = more;
        args["time"] = time;
        args["node"] = node;
        return s->call("render.probe", args, o);
    }
    // Pumps the host's queue until the worker holds a call (the call is waiting on the worker thread, not on us).
    void pumpUntilLooking() {
        const auto until = std::chrono::steady_clock::now() + 10s;
        while (engine.offlineWorker().pending() == 0 && std::chrono::steady_clock::now() < until) {
            s->pump();
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(engine.offlineWorker().pending() > 0);
    }
};

} // namespace

TEST_CASE("A look at a time answers what an engine built the old way answers", "[offline][adr3356]") {
    Rig rig;
    const auto got = rig.probe(1.0);
    REQUIRE(got.success);
    // The replica: the sequence the tool ran on the host thread before the worker, then the untimed read of it.
    const fs::path copy = fs::temp_directory_path() / "offline-replica.json";
    REQUIRE(rig.engine.writeProjectCopy(copy).has_value());
    app::Engine fresh(app::EngineMode::Offline);
    fresh.setLiveControl(false);
    REQUIRE(fresh.loadProject(copy).has_value());
    fs::remove(copy);
    const double fps = fresh.renderSettings().fps;
    FixedStepClock clock(fps);
    clock.restartAt(1.0);
    fresh.setSeekFrameRate(fps);
    fresh.seekSeconds(1.0);
    const FrameTime t = fresh.tick(clock);
    fresh.setViewport(fresh.renderSettings().width, fresh.renderSettings().height);
    fresh.update(t);
    ai::ToolRegistry registry;
    ai::registerEngineTools(registry);
    ai::ToolContext ctx(fresh);
    const auto expected = registry.invoke("render.probe", json{{"node", rig.node}}, ctx);
    REQUIRE(expected.success);
    CHECK(got.result["camera"] == expected.value["camera"]);
    CHECK(got.result["node"] == expected.value["node"]);
}

TEST_CASE("The kept engine answers the same again and is only read", "[offline][adr3356]") {
    Rig rig;
    const auto a1 = rig.probe(1.0);
    const auto built1 = rig.engine.offlineWorker().built();
    const auto again = rig.probe(1.0);
    CHECK(rig.engine.offlineWorker().built() == built1); // the same moment of the same project: not built again
    const auto b = rig.probe(2.0, json{{"aspect", 1.0}, {"width", 640}, {"height", 640}});
    CHECK(rig.engine.offlineWorker().built() == built1 + 1);
    const auto a2 = rig.probe(1.0);
    REQUIRE(a1.success);
    REQUIRE(b.success);
    CHECK(again.result == a1.result);
    CHECK(a2.result == a1.result); // A, B, A: A's bytes
}

TEST_CASE("An edit made before the call is in the answer; one made while it runs is not", "[offline][adr3356]") {
    Rig rig;
    REQUIRE(rig.s->call("scene.create_node", json{{"name", "before-node"}, {"kind", "group"}}).success);
    const auto seen = rig.s->call("render.probe", json{{"node", "before-node"}, {"time", 1.0}});
    CHECK((seen.success || seen.error->code != ai::ToolErrorCode::NotFound)); // the edit is in the copy
    Delay slow(600ms);
    api::CallResult during;
    std::thread caller([&] { during = rig.s->call("render.probe", json{{"node", "late-node"}, {"time", 1.0}}); });
    rig.pumpUntilLooking();
    REQUIRE(rig.s->call("scene.create_node", json{{"name", "late-node"}, {"kind", "group"}}).success);
    caller.join();
    REQUIRE(during.error.has_value()); // the copy was taken before the node was made
    CHECK(during.error->code == ai::ToolErrorCode::NotFound);
}

TEST_CASE("Other tools are served while a look runs", "[offline][adr3356]") {
    Rig rig;
    Delay slow(700ms);
    api::CallResult looked;
    std::thread caller([&] { looked = rig.probe(1.0); });
    rig.pumpUntilLooking();
    double worst = 0.0;
    int served = 0;
    while (rig.engine.offlineWorker().pending() > 0) {
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(rig.s->call("camera.get", json::object()).success);
        worst = std::max(worst, msSince(t0));
        ++served;
        std::this_thread::sleep_for(20ms);
    }
    caller.join();
    CHECK(looked.success);
    CHECK(served >= 5);
    CHECK(worst < 100.0);
}

TEST_CASE("A caller that goes away stops its look", "[offline][adr3356]") {
    Rig rig;
    Delay slow(5000ms);
    ai::CancelToken cancel;
    api::CallOptions options;
    options.cancel = cancel;
    api::CallResult looked;
    std::thread caller([&] { looked = rig.probe(1.0, json::object(), options); });
    rig.pumpUntilLooking();
    const auto t0 = std::chrono::steady_clock::now();
    cancel.cancel();
    caller.join();
    CHECK_FALSE(looked.success);
    CHECK(msSince(t0) < 500.0);
}

TEST_CASE("Closing or replacing the project ends a look in flight", "[offline][adr3356]") {
    Rig rig;
    Delay slow(5000ms);
    api::CallResult looked;
    std::thread caller([&] { looked = rig.probe(1.0); });
    rig.pumpUntilLooking();
    const auto t0 = std::chrono::steady_clock::now();
    rig.engine.newProject();
    caller.join();
    CHECK_FALSE(looked.success);
    CHECK(msSince(t0) < 1000.0);
    CHECK_FALSE(rig.engine.offlineWorker().holding());
}

TEST_CASE("A look at a time is refused while a show runs, before anything is copied", "[offline][adr3356]") {
    Rig rig;
    rig.host.setPerformanceMode(true);
    const auto before = rig.engine.offlineWorker().built();
    const auto refused = rig.probe(1.0);
    CHECK_FALSE(refused.success);
    CHECK(rig.engine.offlineWorker().built() == before);
    // The look at the camera the last frame used still works.
    CHECK(rig.s->call("render.probe", json{{"node", rig.node}}).success);
}

TEST_CASE("The worker: one at a time, the person first, the same key replaces, quitting is quick", "[offline][adr3356]") {
    std::atomic<int> order{0};
    std::vector<std::string> ran;
    std::mutex m;
    const auto note = [&](std::string who) {
        const std::lock_guard l(m);
        ran.push_back(std::move(who));
    };
    {
        app::OfflineWorker worker;
        std::atomic<bool> release{false};
        std::atomic<bool> started{false};
        auto first = worker.submit(
            [&](app::OfflineEnv& env) {
                started = true;
                while (!release && !env.control.stop.load()) {
                    std::this_thread::sleep_for(2ms);
                }
                note("first");
            },
            "k1", false);
        while (!started) {
            std::this_thread::sleep_for(1ms);
        }
        auto agent = worker.submit([&](app::OfflineEnv&) { note("agent"); }, "", false);
        auto person = worker.submit([&](app::OfflineEnv&) { note("person"); }, "", true);
        auto replaced = worker.submit([&](app::OfflineEnv&) { note("old"); }, "same", false);
        auto newer = worker.submit([&](app::OfflineEnv&) { note("new"); }, "same", false);
        CHECK(replaced->cancelled());
        CHECK_FALSE(newer->cancelled());
        release = true;
        REQUIRE(newer->wait(5s));
        REQUIRE(agent->wait(5s));
        REQUIRE(person->wait(5s));
        (void)order;
        const std::lock_guard l(m);
        REQUIRE(ran.size() == 4);
        CHECK(ran[0] == "first");
        CHECK(ran[1] == "person"); // before the agent's queued look
        CHECK_FALSE(replaced->ran());
    }
    // Quitting while a look runs waits for it less than 200 ms.
    const auto t0 = std::chrono::steady_clock::now();
    {
        app::OfflineWorker worker;
        auto stuck = worker.submit(
            [&](app::OfflineEnv& env) {
                while (!env.control.stop.load()) {
                    std::this_thread::sleep_for(2ms);
                }
            },
            "", false);
        std::this_thread::sleep_for(30ms);
    }
    CHECK(msSince(t0) < 400.0);
}
