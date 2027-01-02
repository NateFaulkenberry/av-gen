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
#include "graph/detail.hpp"
#include "graph/graph.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <chrono>
#include <filesystem>
#include <thread>
#include <unistd.h>
#ifdef __APPLE__
#include <pthread.h>
#include <sys/qos.h>
#endif

using namespace avgen;
using nlohmann::json;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json"; }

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
    CHECK(got.changes.empty()); // a look changes nothing
    CHECK(got.result["camera"] == expected.value["camera"]);
    CHECK(got.result["node"] == expected.value["node"]);
}

TEST_CASE("The kept engine answers the same again and is only read", "[offline][adr3356]") {
    Rig rig;
    const auto a1 = rig.probe(1.0);
    const auto built1 = rig.engine.offlineWorker().built();
    const auto again = rig.probe(1.0);
    CHECK(rig.engine.offlineWorker().built() == built1); // the same moment of the same project: not built again
    // Another node or aspect of the same moment reads the kept engine and does not move it.
    const auto aspect = rig.probe(1.0, json{{"aspect", 1.0}});
    CHECK(aspect.success);
    CHECK(rig.engine.offlineWorker().built() == built1);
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
    auto worker = std::make_unique<app::OfflineWorker>();
    auto stuck = worker->submit(
        [&](app::OfflineEnv& env) {
            while (!env.control.stop.load()) {
                std::this_thread::sleep_for(2ms);
            }
        },
        "", false);
    std::this_thread::sleep_for(30ms);
    const auto t0 = std::chrono::steady_clock::now();
    worker.reset();
    CHECK(msSince(t0) < 200.0);
}

#ifdef __APPLE__
TEST_CASE("The worker runs one level below the window's thread", "[offline][adr3356]") {
    app::OfflineWorker worker;
    std::atomic<int> qos{-1};
    auto job = worker.submit(
        [&](app::OfflineEnv&) {
            qos_class_t cls{};
            int rel = 0;
            pthread_get_qos_class_np(pthread_self(), &cls, &rel);
            qos = static_cast<int>(cls);
        },
        "", false);
    REQUIRE(job->wait(5s));
    CHECK(qos.load() == static_cast<int>(QOS_CLASS_USER_INITIATED));
}
#endif

TEST_CASE("project.validate of the open project is answered from the worker and sees the edit made before it", "[offline][adr3356]") {
    Rig rig;
    const auto first = rig.s->call("project.validate", json::object());
    REQUIRE(first.success);
    CHECK(first.result["file"] == "(session)");
    CHECK(first.result.contains("findings"));
    CHECK(first.result["counts"].contains("error"));
    // Called again, from another thread, with the host's queue pumped: the same answer.
    api::CallResult again;
    std::atomic<bool> finished{false};
    std::thread caller([&] {
        again = rig.s->call("project.validate", json::object());
        finished = true;
    });
    const auto until = std::chrono::steady_clock::now() + 20s;
    while (!finished && std::chrono::steady_clock::now() < until) {
        rig.s->pump();
        std::this_thread::sleep_for(1ms);
    }
    caller.join();
    REQUIRE(again.success);
    CHECK(again.result == first.result);
}

// Measurements on a big project (never the person's own: the script copies it to scratch first). Skipped unless
// AVGEN_PROBE_MEASURE_PROJECT names the copy's project file. Prints numbers; asserts nothing about them.
#ifdef __APPLE__
#include <mach/mach.h>
#endif

namespace {
double residentMB() {
#ifdef __APPLE__
    mach_task_basic_info info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
    }
#endif
    return 0.0;
}
template <class F> double timeMs(F&& f) {
    const auto t0 = std::chrono::steady_clock::now();
    f();
    return msSince(t0);
}
} // namespace

TEST_CASE("Measure: what a look costs on a big project", "[offline-measure][.]") {
    const char* env = std::getenv("AVGEN_PROBE_MEASURE_PROJECT");
    if (env == nullptr) {
        SKIP("set AVGEN_PROBE_MEASURE_PROJECT to a COPY of a big project's .json");
    }
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    host.queue().bindToCurrentThread();
    double loadMs = timeMs([&] { REQUIRE(engine.loadProject(env).has_value()); });
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "measure", "1"};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& s = **made;
    s.pump();
    const fs::path copy = fs::temp_directory_path() / "measure-copy.json";
    std::printf("MEASURE load %.1f ms, project %s\n", loadMs, env);
    // The host thread's part: the in-memory document copy (what is held on the frame), median of 5.
    std::vector<double> snap, text, oldCopy;
    for (int i = 0; i < 5; ++i) {
        app::Engine::AutosaveSnapshot taken;
        snap.push_back(timeMs([&] { taken = engine.recoveryDocument(copy); }));
        text.push_back(timeMs([&] { (void)app::Engine::snapshotText(std::move(taken)); }));
        oldCopy.push_back(timeMs([&] { (void)engine.writeProjectCopy(copy); }));
    }
    const auto median = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    std::printf("MEASURE host-thread snapshot (recoveryDocument) median %.2f ms (limit 16)\n", median(snap));
    std::printf("MEASURE worker text conversion median %.2f ms\n", median(text));
    std::printf("MEASURE old host-thread writeProjectCopy median %.2f ms\n", median(oldCopy));
    std::error_code ec;
    fs::remove(copy, ec);
    // The engine's size and the look's cost, cold then kept.
    const double before = residentMB();
    json cold, warm;
    double coldMs = timeMs([&] { cold = s.call("render.probe", json{{"time", 1.0}, {"limit", 5}}).result; });
    const double after = residentMB();
    double warmMs = timeMs([&] { warm = s.call("render.probe", json{{"time", 1.0}, {"limit", 5}}).result; });
    std::printf("MEASURE render.probe at 1.0 s: cold %.0f ms, kept %.0f ms; resident %.0f -> %.0f MB (engine ~%.0f MB)\n",
                coldMs, warmMs, before, after, after - before);
    std::printf("MEASURE same bytes cold/kept: %s\n", cold == warm ? "yes" : "NO");
    double validateMs = 0.0;
    validateMs = timeMs([&] { (void)s.call("project.validate", json::object()); });
    std::printf("MEASURE project.validate (open project) total %.0f ms; host thread held only for the snapshot above\n",
                validateMs);
    double coverageMs = timeMs([&] { (void)s.call("render.coverage", json{{"time", 1.0}}); });
    std::printf("MEASURE render.coverage at 1.0 s %.0f ms\n", coverageMs);
    // What a frame sees while a look runs: calls served meanwhile.
    api::CallResult looked;
    std::atomic<bool> finished{false};
    std::thread caller([&] {
        looked = s.call("render.probe", json{{"time", 2.0}, {"limit", 5}});
        finished = true;
    });
    double worst = 0.0;
    int served = 0;
    while (!finished) {
        const auto t0 = std::chrono::steady_clock::now();
        s.pump();
        (void)s.call("camera.get", json::object());
        worst = std::max(worst, msSince(t0));
        ++served;
        std::this_thread::sleep_for(5ms);
    }
    caller.join();
    std::printf("MEASURE while a different-moment look ran: %d camera.get calls served, worst %.1f ms\n", served, worst);
}

TEST_CASE("The kept engine is let go of: after a short idle time, when a show starts, on close, and before a validation builds its own",
          "[offline][adr3356]") {
    const auto waitFor = [](auto done) {
        const auto until = std::chrono::steady_clock::now() + 5s;
        while (!done() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(5ms);
        }
        return done();
    };
    Rig rig;
    auto& worker = rig.engine.offlineWorker();
    REQUIRE(rig.probe(1.0).success);
    REQUIRE(waitFor([&] { return worker.holding(); }));
    // A show starts: released.
    rig.engine.noteShowState(false);
    CHECK(worker.holding());
    rig.engine.noteShowState(true);
    CHECK(waitFor([&] { return !worker.holding(); }));
    // The project is closed or replaced: released.
    REQUIRE(rig.probe(1.0).success);
    REQUIRE(waitFor([&] { return worker.holding(); }));
    rig.engine.newProject();
    CHECK(waitFor([&] { return !worker.holding(); }));
    // A validation builds an engine of its own: the kept one goes first, so two are never alive together.
    REQUIRE(rig.engine.loadFile(helixScene()).has_value());
    REQUIRE(rig.probe(1.0).success);
    REQUIRE(waitFor([&] { return worker.holding(); }));
    REQUIRE(rig.s->call("project.validate", json::object()).success);
    CHECK(waitFor([&] { return !worker.holding(); }));
    // Idle for a short while: released (the time is 10 s in a run; shortened here).
    app::offline::setKeepFor(150ms);
    struct Restore {
        ~Restore() { app::offline::setKeepFor(10'000ms); }
    } restore;
    REQUIRE(rig.probe(1.0).success);
    CHECK(waitFor([&] { return !worker.holding(); }));
}

TEST_CASE("Quitting while a look is inside its engine build ends quickly and leaves nothing behind", "[offline][adr3356]") {
    // The real work (write the copy, build an engine, replay it) is the part that cannot be stopped between two steps of
    // a replay. Whatever moment the worker is destroyed at, it returns within 200 ms and the thread ends alone.
    Rig rig;
    const fs::path copy = fs::temp_directory_path() / "offline-quit-copy.json";
    auto taken = rig.engine.recoveryDocument(copy);
    const std::string text = app::Engine::snapshotText(std::move(taken));
    for (int round = 0; round < 12; ++round) {
        auto worker = std::make_unique<app::OfflineWorker>();
        app::OfflineSpec spec;
        spec.text = text;
        spec.copy = fs::temp_directory_path() / fmt::format("offline-quit-{}.json", round);
        spec.seconds = 1.0;
        auto job = worker->submit(
            [spec](app::OfflineEnv& env) { (void)env.views.acquire(spec, env.control); }, "", false);
        std::this_thread::sleep_for(std::chrono::milliseconds(round * 3));
        const auto t0 = std::chrono::steady_clock::now();
        worker.reset();
        CHECK(msSince(t0) < 250.0);
        CHECK(job->wait(10s)); // the caller is released: a job the worker dropped is ended, not left waiting
    }
}

// ---- where graph files are looked up belongs to the graph, not to the process (ADR-3356) ----------------------------

namespace {

graph::Graph ringGraph() {
    graph::Graph g;
    g.name = "ring";
    {
        graph::Node* source = g.addNode("generators/primitive", "column").value();
        source->params["kind"] = "cylinder";
    }
    {
        graph::Node* ring = g.addNode("distributions/radial", "radial").value();
        ring->params["count"] = 4;
    }
    g.addNode("output/procedural", "columns");
    REQUIRE(g.connect("column", "mesh", "columns", "source"));
    REQUIRE(g.connect("radial", "spec", "columns", "spec"));
    return g;
}

graph::Graph parentOf(const std::string& child) {
    graph::Graph g;
    g.name = "parent";
    graph::Node* instance = g.addNode("subgraph/instance", "tower").value();
    instance->subgraph = child;
    return g;
}

fs::path freshGraphDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / fmt::format("offline-graph-{}-{}", name, ::getpid());
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

} // namespace

TEST_CASE("Loading a graph from another folder does not move where an open graph finds its subgraphs",
          "[offline][adr3356][graph]") {
    const fs::path a = freshGraphDir("a");
    const fs::path b = freshGraphDir("b");
    REQUIRE(ringGraph().saveFile(a / "ring.graph.json"));
    REQUIRE(parentOf("ring.graph.json").saveFile(a / "parent.graph.json"));
    REQUIRE(ringGraph().saveFile(b / "other.graph.json"));
    auto open = graph::Graph::loadFile(a / "parent.graph.json"); // the open project's graph
    REQUIRE(open);
    // Another engine loads a graph from somewhere else, on another thread, without the worker's private folder.
    std::thread elsewhere([&] { REQUIRE(graph::Graph::loadFile(b / "other.graph.json")); });
    elsewhere.join();
    open->markAllDirty();
    graph::GraphOutput out;
    REQUIRE(open->evaluate(out));
    CHECK(out.warnings.empty());
    CHECK(out.procedurals.size() == 1);
}

TEST_CASE("What the offline worker loads does not move the process's graph folder", "[offline][adr3356][graph]") {
    const fs::path a = freshGraphDir("c");
    const fs::path b = freshGraphDir("d");
    REQUIRE(ringGraph().saveFile(a / "ring.graph.json"));
    REQUIRE(ringGraph().saveFile(b / "other.graph.json"));
    REQUIRE(graph::Graph::loadFile(a / "ring.graph.json"));
    const fs::path before = graph::sourceDirectory();
    CHECK(before == a);
    {
        app::OfflineWorker worker;
        auto job = worker.submit([&](app::OfflineEnv&) { REQUIRE(graph::Graph::loadFile(b / "other.graph.json")); }, "",
                                 false);
        REQUIRE(job->wait(5s));
        CHECK(job->ran());
    }
    CHECK(graph::sourceDirectory() == before);
}

TEST_CASE("A thread with its own graph folder neither moves nor sees the process's", "[offline][adr3356][graph]") {
    graph::setSourceDirectory("/process/folder");
    std::filesystem::path seenInside, seenAfterOnThread;
    std::thread other([&] {
        {
            graph::detail::PrivateSourceDirectory own;
            graph::setSourceDirectory("/private/folder");
            seenInside = graph::sourceDirectory();
        }
        seenAfterOnThread = graph::sourceDirectory(); // the scope is over: the process's again
    });
    other.join();
    CHECK(seenInside == "/private/folder");
    CHECK(seenAfterOnThread == "/process/folder");
    CHECK(graph::sourceDirectory() == "/process/folder");
    graph::setSourceDirectory({});
}
