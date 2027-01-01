// ADR-2261..2267: the Session access layer Studio's panels call through. Everything here drives a real `app::Engine`
// through a real `api::Session` on a `LocalHost`, with this thread as the host thread (as Studio's UI thread is).
//
// What is checked is what quietly goes wrong in a UI that calls an engine: a frame that blocks on a heavy read, edits
// that run out of order when the budget runs out, a refused call retried every frame, a cache that re-reads a steady
// project, and a jobs list that misses one table. The operator session and gestures: test_ui_operator_session.cpp.

#include "api/describe.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/offline_worker.hpp"
#include "ui/session/availability.hpp"
#include "ui/session/info_poller.hpp"
#include "ui/session/job_feed.hpp"
#include "ui/session/read_cache.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>
#include <unistd.h>

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;
namespace us = avgen::ui::session;
namespace tool = avgen::ui::session::tool;
namespace fs = std::filesystem;

namespace {

std::unique_ptr<api::Session> makeSession(api::Host& host, std::string name = "ui-test",
                                          api::ClientKind kind = api::ClientKind::Studio) {
    api::SessionOptions o;
    o.client = api::ClientInfo{kind, std::move(name), "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump(); // this thread is the host thread from here: calls from it run inline
    return std::move(*s);
}

// A clock that moves 1 ms each time it is read: an inline call reads it twice, so it "costs" 1 ms.
struct StepClock {
    std::shared_ptr<std::chrono::steady_clock::time_point> t =
        std::make_shared<std::chrono::steady_clock::time_point>(std::chrono::steady_clock::time_point{} +
                                                                std::chrono::hours{1});
    std::chrono::steady_clock::time_point operator()() const {
        *t += std::chrono::milliseconds{1};
        return *t;
    }
};

// Pumps the host queue and starts frames until `done` or a deadline.
template <typename Pred>
bool frameUntil(api::Session& s, us::SessionClient& client, Pred done, int maxMs = 10'000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{maxMs};
    while (!done() && std::chrono::steady_clock::now() < deadline) {
        s.pump();
        client.beginFrame();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return done();
}

double baseOf(app::Engine& e, const char* path) { return static_cast<double>(e.params().find(path)->baseComponent(0)); }

} // namespace

// ---- routing --------------------------------------------------------------------------------------------------------

TEST_CASE("Routing comes from the catalogue: cheap reads and instant edits are immediate, the rest deferred",
          "[ui][session][client]") {
    CHECK(us::immediateTool(tool::session_info));
    CHECK(us::immediateTool(tool::parameter_set));
    CHECK(us::immediateTool(tool::parameter_get));
    CHECK(us::immediateTool(tool::transaction_begin));
    CHECK_FALSE(us::immediateTool(tool::project_open));     // session class, loads a project
    CHECK_FALSE(us::immediateTool(tool::project_save));
    CHECK_FALSE(us::immediateTool(tool::scene_create_node)); // structural
    CHECK_FALSE(us::immediateTool(tool::render_capture));    // job
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::SessionClient client(*s);
    // Cheap by annotation and heavy in fact: never inline.
    CHECK_FALSE(client.wouldRunInline(tool::document_get));
    CHECK_FALSE(client.wouldRunInline(tool::scene_get_summary));
    CHECK(client.wouldRunInline(tool::parameter_get));
}

TEST_CASE("An immediate call runs inline and is done when call returns", "[ui][session][client]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::SessionClient client(*s);
    bool called = false;
    us::CallSpec spec;
    spec.onDone = [&](const api::CallResult& r) { called = r.success; };
    const us::CallHandle h = client.call(tool::parameter_set, json{{"path", "orb/scale"}, {"value", 1.7}}, spec);
    REQUIRE(h.done());
    CHECK(h.route() == us::RouteTaken::Inline);
    CHECK(h.result().success);
    CHECK(called);
    CHECK_THAT(baseOf(engine, "orb/scale"), WithinAbs(1.7, 1e-5));
    CHECK(client.thisFrame().callsPerTool.at("parameter.set") == 1);
    CHECK(client.lastMutation().has_value());
}

TEST_CASE("Past the 2 ms budget, immediate calls carry to the next frame and keep their order",
          "[ui][session][client][budget]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::SessionClient::Options o;
    o.now = StepClock{};
    us::SessionClient client(*s, o);
    std::vector<us::CallHandle> h;
    for (int i = 1; i <= 5; ++i) {
        h.push_back(client.call(tool::parameter_set, json{{"path", "orb/scale"}, {"value", 1.0 + i * 0.1}}));
    }
    // Each inline call costs 1 ms on this clock: two fit the budget, the other three carry.
    CHECK(h[0].done());
    CHECK(h[1].done());
    CHECK(h[2].pending());
    CHECK(h[2].route() == us::RouteTaken::Carried);
    CHECK(client.thisFrame().carried == 3);
    CHECK(client.thisFrame().inlineMs <= 2.0 + 1e-9);
    CHECK_THAT(baseOf(engine, "orb/scale"), WithinAbs(1.2, 1e-5));
    // A cheap read made while anything is carried joins the carry: it must not read ahead of edits made before it.
    const us::CallHandle read = client.call(tool::parameter_get, json{{"paths", {"orb/scale"}}});
    CHECK(read.pending());

    client.beginFrame();
    CHECK(h[2].done());
    CHECK(h[3].done());
    CHECK(h[4].pending());
    client.beginFrame();
    CHECK(h[4].done());
    CHECK(read.done());
    CHECK_THAT(baseOf(engine, "orb/scale"), WithinAbs(1.5, 1e-5)); // the last one written last
    CHECK(client.inFlight() == 0);
}

TEST_CASE("A deferred call goes through the runner and the host queue, and lands at a frame start",
          "[ui][session][client]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::SessionClient client(*s);
    us::CallSpec spec;
    spec.route = us::Route::Deferred;
    const us::CallHandle h = client.call(tool::parameter_get, json{{"paths", {"orb/scale"}}}, spec);
    CHECK(h.route() == us::RouteTaken::Deferred);
    CHECK(h.pending());
    // Nothing lands until the host has pumped AND a frame has started.
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    CHECK(h.pending());
    REQUIRE(frameUntil(*s, client, [&] { return h.done(); }));
    CHECK(h.result().success);
    CHECK(client.inFlight() == 0);
}

TEST_CASE("Identical in-flight reads share one call", "[ui][session][client]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::SessionClient client(*s);
    int callbacks = 0;
    us::CallSpec spec;
    spec.route = us::Route::Deferred;
    spec.onDone = [&](const api::CallResult&) { ++callbacks; };
    const us::CallHandle a = client.call(tool::parameter_get, json{{"paths", {"orb/scale"}}}, spec);
    const us::CallHandle b = client.call(tool::parameter_get, json{{"paths", {"orb/scale"}}}, spec);
    const us::CallHandle c = client.call(tool::parameter_get, json{{"paths", {"camera/fov"}}}, spec);
    CHECK(client.inFlight() == 2);
    REQUIRE(frameUntil(*s, client, [&] { return a.done() && c.done(); }));
    CHECK(b.done());
    CHECK(callbacks == 3); // each asker is told
}

TEST_CASE("The UI never waits on a job: job.wait is refused without reaching the engine", "[ui][session][client]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::SessionClient client(*s);
    const us::CallHandle h = client.call(tool::job_wait, json{{"id", "job-1"}});
    REQUIRE(h.done());
    CHECK(h.route() == us::RouteTaken::Refused);
    REQUIRE(h.result().error.has_value());
    CHECK(h.result().error->code == ai::ToolErrorCode::FailedPrecondition);
}

TEST_CASE("Destroying the client with a deferred call still queued does not hang or run it", "[ui][session][client]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    const double before = baseOf(engine, "orb/scale");
    const auto start = std::chrono::steady_clock::now();
    {
        us::SessionClient client(*s);
        us::CallSpec spec;
        spec.route = us::Route::Deferred;
        (void)client.call(tool::parameter_set, json{{"path", "orb/scale"}, {"value", 9.0}}, spec);
        std::this_thread::sleep_for(std::chrono::milliseconds{30}); // the runner is now waiting on the host queue
    }
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds{5});
    s->pump();
    CHECK_THAT(baseOf(engine, "orb/scale"), WithinAbs(before, 1e-6));
}

// ---- the poller and the cache ------------------------------------------------------------------------------------

TEST_CASE("The poller polls every 250 ms, fast after the UI's own edit, and moves its epoch only on revisions",
          "[ui][session][poller]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    StepClock clock;
    us::SessionClient::Options o;
    o.now = clock;
    us::SessionClient client(*s, o);
    us::InfoPoller poller(client);
    using ms = std::chrono::milliseconds;
    auto t = std::chrono::steady_clock::time_point{} + std::chrono::hours{2};

    client.beginFrame();
    CHECK(poller.tick(t)); // the first tick polls at once
    REQUIRE(poller.latest().has_value());
    const std::uint64_t epoch = poller.epoch();
    std::size_t calls = 0;
    for (int frame = 1; frame <= 60; ++frame) { // one second at 60 fps, nothing changing
        client.beginFrame();
        t += ms{16};
        poller.tick(t);
        calls += client.thisFrame().callsPerTool.contains("session.info") ? 1 : 0;
    }
    CHECK(calls >= 3);
    CHECK(calls <= 4);
    CHECK(poller.epoch() == epoch); // a steady project never moves the epoch

    // The UI's own edit: the next second polls at 100 ms.
    client.beginFrame();
    *clock.t = t;
    (void)client.call(tool::parameter_set, json{{"path", "orb/scale"}, {"value", 2.5}});
    calls = 0;
    for (int frame = 1; frame <= 50; ++frame) { // 800 ms
        client.beginFrame();
        t += ms{16};
        *clock.t = t;
        poller.tick(t);
        calls += client.thisFrame().callsPerTool.contains("session.info") ? 1 : 0;
    }
    CHECK(calls >= 7);
    CHECK(poller.epoch() > epoch); // the edit moved revisions.project (a never-saved session is never dirty: D5)
}

TEST_CASE("The read cache reads once per revision, debounces values, and drops everything on another project",
          "[ui][session][cache]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    // Reads here must land in the frame that asks, so the clock stands still: a slow machine would carry the later ones.
    us::SessionClient::Options o;
    o.now = [] { return std::chrono::steady_clock::time_point{}; };
    us::SessionClient client(*s, o);
    us::ReadCache cache(client);
    using ms = std::chrono::milliseconds;
    auto t = std::chrono::steady_clock::time_point{} + std::chrono::hours{3};
    us::RevisionKey key{1, 10, 5};
    const json args{{"paths", {"orb/scale"}}};

    cache.update(key, t);
    auto r = cache.read(tool::parameter_get, args, us::Refetch::OnProject);
    REQUIRE(r.value != nullptr); // an immediate read lands inline
    CHECK(r.fresh);
    for (int i = 0; i < 100; ++i) { // a hundred frames of a steady project: no more calls
        client.beginFrame();
        cache.update(key, t += ms{16});
        r = cache.read(tool::parameter_get, args, us::Refetch::OnProject);
    }
    CHECK(cache.fetches() == 1);

    SECTION("a project revision is debounced by 250 ms for values, not for structure") {
        key.project = 11;
        cache.update(key, t += ms{16});
        r = cache.read(tool::parameter_get, args, us::Refetch::OnProject);
        CHECK_FALSE(r.fresh);
        CHECK(r.value != nullptr); // the stale value is still shown
        CHECK(cache.fetches() == 1);
        (void)cache.read(tool::parameter_get, json{{"paths", {"camera/fov"}}}, us::Refetch::OnScene);
        CHECK(cache.fetches() == 2); // a new structure read is fetched at once
        cache.update(key, t += ms{300});
        r = cache.read(tool::parameter_get, args, us::Refetch::OnProject);
        CHECK(r.fresh);
        CHECK(cache.fetches() == 3);
    }
    SECTION("a watched read is asked again after its interval with no revision moving") {
        const json watched{{"limit", 1}};
        const std::uint64_t before = cache.fetches();
        client.beginFrame();
        r = cache.read(tool::sequence_get_state, watched, us::Refetch::Watched);
        REQUIRE(r.value != nullptr);
        const std::uint64_t serial = r.serial;
        cache.update(key, t += ms{400});
        r = cache.read(tool::sequence_get_state, watched, us::Refetch::Watched);
        CHECK(cache.fetches() == before + 1);
        cache.update(key, t += ms{200});
        client.beginFrame();
        r = cache.read(tool::sequence_get_state, watched, us::Refetch::Watched);
        CHECK(cache.fetches() == before + 2);
        CHECK(r.serial == serial + 1);
    }
    SECTION("another project drops every entry") {
        key.generation = 2;
        cache.update(key, t += ms{16});
        CHECK(cache.size() == 0);
    }
    SECTION("a refused read is not retried until the revisions move") {
        const json bad{{"name", "no-such-node"}};
        const std::uint64_t before = cache.fetches();
        for (int i = 0; i < 10; ++i) {
            client.beginFrame();
            r = cache.read(tool::scene_get_node, bad, us::Refetch::OnScene);
        }
        REQUIRE(r.error.has_value());
        CHECK(r.value == nullptr);
        CHECK(cache.fetches() == before + 1);
        key.scene = 6; // the scene moved: the read may be answered differently now
        cache.update(key, t += ms{16});
        (void)cache.read(tool::scene_get_node, bad, us::Refetch::OnScene);
        CHECK(cache.fetches() == before + 2);
    }
}

// ---- gates -----------------------------------------------------------------------------------------------------------

TEST_CASE("gateFor maps the engine's answers to the five states, worst first", "[ui][session][gates]") {
    using us::GateState;
    CHECK(us::gateFor({.supported = false}).state == GateState::Hidden);
    CHECK(us::gateFor({.permitted = false, .deniedReason = "outside the roots"}).state == GateState::Locked);
    CHECK(us::gateFor({.permitted = false, .deniedReason = "outside the roots"}).reason == "outside the roots");
    CHECK(us::gateFor({.available = false, .unavailableReason = "no project"}).state == GateState::Disabled);
    CHECK(us::gateFor({}, us::BusyMark{"the show started", "when it stops"}).state == GateState::Busy);
    CHECK(us::gateFor({}).state == GateState::Enabled);
    // Not permitted outranks not available, which outranks the show.
    const auto both = us::gateFor({.available = false, .permitted = false}, std::nullopt,
                                  us::Gate{GateState::Busy, "Not during a show: x", "Waits for the show to stop"});
    CHECK(both.state == GateState::Locked);
    const std::vector<us::Gate> gates = {us::Gate::ok(), us::Gate{GateState::Busy, "show", ""},
                                         us::Gate{GateState::Disabled, "no project", ""}};
    CHECK(us::combine(gates).reason == "no project");
    CHECK(us::combine({}).enabled());
}

TEST_CASE("The UI's show tiers are the catalogue's: Paused edits, Never structure and whole-document reads, Safe the rest",
          "[ui][session][live]") {
    using us::LiveTier;
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::AvailabilityCache cache(*s);
    us::SessionInfoView info = us::parseSessionInfo(s->call("session.info").result);
    info.show.active = true;
    (void)cache.refresh(info, 1);

    // ADR-2418 (F-12): the table is gone; every ToolId carries the catalogue's own tier, and a show gates exactly the
    // tools that are not Safe, with the catalogue's words.
    const nlohmann::json catalogue = api::toolCatalogue(api::makeCatalogueRegistry());
    for (const nlohmann::json& t : catalogue.at("tools")) {
        const std::string name = t.at("name").get<std::string>();
        const nlohmann::json& a = t.at("annotations");
        INFO(name);
        const auto it = std::find_if(tool::kAll.begin(), tool::kAll.end(), [&](const us::ToolId& id) { return id.name == name; });
        REQUIRE(it != tool::kAll.end());
        const us::ToolId& id = *it;
        CHECK(std::string(us::liveTierName(id.liveShow)) == a.at("liveShow").get<std::string>());
        CHECK(std::string(id.liveShowWhy) == a.value("liveShowWhy", std::string{}));
        CHECK((id.liveShow == LiveTier::Safe) == id.liveShowWhy.empty());
        const us::Gate gate = cache.gate(id);
        if (id.liveShow == LiveTier::Safe) {
            CHECK(gate.state != us::GateState::Busy);
            continue;
        }
        // A tool the engine says is unavailable, or not permitted, outranks the show; the rest is Busy with the reason.
        if (gate.state == us::GateState::Busy) {
            CHECK(gate.retry == "Waits for the show to stop");
            CHECK(gate.reason == "Not during a show: " + std::string(id.liveShowWhy));
        }
    }
    CHECK(cache.gate(tool::parameter_set).state == us::GateState::Busy);
    CHECK(cache.gate(tool::parameter_set).reason == "Not during a show: " + std::string(tool::parameter_set.liveShowWhy));
    CHECK(cache.gate(tool::parameter_get).enabled());
    CHECK(cache.gate(tool::transaction_commit).enabled());

    const auto tierOf = [](std::string_view name) {
        const auto it = std::find_if(tool::kAll.begin(), tool::kAll.end(), [&](const us::ToolId& t) { return t.name == name; });
        REQUIRE(it != tool::kAll.end());
        return it->liveShow;
    };
    for (const std::string_view name : {"parameter.set", "parameter.reset", "environment.set", "camera.set",
                                        "modulation.set_depth", "scene.set_node_transform", "scene.set_node_visible",
                                        "transaction.begin"}) {
        INFO(name);
        CHECK(tierOf(name) == LiveTier::Paused);
    }
    for (const std::string_view name : {"document.patch", "scene.create_node", "scene.delete_node", "render.start",
                                        "render.capture", "project.validate", "document.get", "project.diff_saved",
                                        "asset.import", "audio.import_stem", "audio.remove_stem", "sequencer.set_playhead",
                                        "transport.step", "performance.set_live_quality", "project.open", "project.save"}) {
        INFO(name);
        CHECK(tierOf(name) == LiveTier::Never);
    }
    for (const std::string_view name : {"session.info", "parameter.get", "parameter.search", "job.cancel", "job.list",
                                        "modulation.list", "transaction.commit", "transaction.rollback", "view.set_mode",
                                        "scene.get_node"}) {
        INFO(name);
        CHECK(tierOf(name) == LiveTier::Safe);
    }
}

TEST_CASE("A values gesture is allowed during a show; a document gesture is not (ADR-2418)", "[ui][session][live]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::AvailabilityCache cache(*s);
    us::SessionInfoView info = us::parseSessionInfo(s->call("session.info").result);
    info.show.active = true;
    (void)cache.refresh(info, 1);

    CHECK(tool::transaction_begin.liveWhen.argument == "scope");
    CHECK(tool::transaction_begin.tierFor() == us::LiveTier::Paused);
    CHECK(tool::transaction_begin.tierFor("document") == us::LiveTier::Paused);
    CHECK(tool::transaction_begin.tierFor("values") == us::LiveTier::Safe);
    CHECK(tool::transaction_begin.whyFor("values").empty());
    CHECK(cache.gate(tool::transaction_begin).state == us::GateState::Busy);
    CHECK(cache.gate(tool::transaction_begin, "document").state == us::GateState::Busy);
    CHECK(cache.gate(tool::transaction_begin, "values").state != us::GateState::Busy);
    // The tools a values gesture wraps keep their own tiers.
    CHECK(cache.gate(tool::parameter_set, "values").state == us::GateState::Busy);
    // No other tool has a clause.
    for (const us::ToolId& t : tool::kAll) {
        INFO(t.name);
        CHECK((t.name == "transaction.begin") == !t.liveWhen.argument.empty());
    }
}

TEST_CASE("The availability cache rebuilds on what can change its answers, never per poll", "[ui][session][gates]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    bool show = false;
    host.setShowPredicate([&] { return show; });
    auto s = makeSession(host);
    us::AvailabilityCache cache(*s);
    CHECK(us::unsupportedTools(*s).empty()); // the header and the registry are one build

    const auto info = [&] { return us::parseSessionInfo(s->call("session.info").result); };
    CHECK(cache.refresh(info(), 1));
    CHECK_FALSE(cache.refresh(info(), 1)); // nothing moved
    CHECK(cache.builds() == 1);
    // No project open: the engine itself says the project-needing tools are unavailable.
    // Whatever the engine says is unavailable now is Disabled (or Locked, when also not permitted), with its reason.
    const us::SessionInfoView now = info();
    REQUIRE_FALSE(now.tools.unavailable.empty());
    for (const us::ToolReason& r : now.tools.unavailable) {
        const auto it = std::find_if(tool::kAll.begin(), tool::kAll.end(), [&](const us::ToolId& t) { return t.name == r.name; });
        REQUIRE(it != tool::kAll.end());
        const us::Gate g = cache.gate(*it);
        INFO(r.name);
        CHECK((g.state == us::GateState::Disabled || g.state == us::GateState::Locked));
        if (g.state == us::GateState::Disabled) {
            CHECK(g.reason == r.reason);
        }
    }
    CHECK(cache.gate(tool::parameter_get).enabled());

    show = true;
    CHECK(cache.refresh(info(), 1));
    CHECK(cache.gate(tool::render_start).state != us::GateState::Enabled);
    CHECK(cache.gate(tool::parameter_set).state == us::GateState::Busy); // an Edit gesture waits for the show to stop
    CHECK(cache.gate(tool::parameter_get).enabled());
    show = false;
    CHECK(cache.refresh(info(), 1));
    CHECK(cache.gate(tool::parameter_set).enabled());

    // A BUSY that came back after the gate said Enabled: Busy until the next tick, never re-queued.
    cache.noteBusy(tool::parameter_set, ai::ToolError{ai::ToolErrorCode::Busy, "the show started", "later", nullptr});
    CHECK(cache.gate(tool::parameter_set).state == us::GateState::Busy);
    (void)cache.refresh(info(), 1);
    CHECK(cache.gate(tool::parameter_set).enabled());
    const us::ToolId made_up{.name = "made.up", .domain = "made"};
    CHECK(cache.gate(made_up).state == us::GateState::Hidden);
}

// ---- jobs ------------------------------------------------------------------------------------------------------------

TEST_CASE("The job feed merges the two tables and re-lists only the one that changed", "[ui][session][jobs]") {
    auto operatorTable = std::make_shared<api::JobTable>();
    auto assistantTable = std::make_shared<api::JobTable>();
    us::JobFeed feed;
    feed.add(std::make_unique<us::JobTableSource>(us::JobOrigin::Operator, "You", operatorTable));
    feed.add(std::make_unique<us::JobTableSource>(us::JobOrigin::Assistant, "Assistant", assistantTable));
    CHECK_FALSE(feed.refresh()); // all empty
    CHECK(feed.jobs().empty());

    // A table records a new job without an event, so creations are caught by the forced re-list at the poll's cadence.
    const std::string a = operatorTable->create("render.capture", "capture", json::object(), "");
    const std::string b = assistantTable->create("render.start", "sequence", json::object(), "");
    CHECK_FALSE(feed.refresh());
    CHECK(feed.refresh(/*relistAll=*/true));
    REQUIRE(feed.jobs().size() == 2);
    CHECK(feed.jobs()[0].origin == us::JobOrigin::Operator);
    CHECK(feed.jobs()[1].origin == us::JobOrigin::Assistant);
    CHECK(feed.unfinished() == 2);
    CHECK_FALSE(feed.refresh()); // no event: nothing re-listed

    assistantTable->update(b, [](api::JobRecord& r) {
        r.state = api::JobState::Running;
        r.phase = "rendering";
        r.progress = 0.4;
    });
    CHECK(feed.refresh());
    REQUIRE(feed.headline() != nullptr);
    CHECK(feed.headline()->job.id == b); // the running one, over the queued one
    operatorTable->update(a, [](api::JobRecord& r) { r.phase = "held: show active"; });
    CHECK(feed.refresh());
    CHECK(feed.jobs()[0].job.heldOrWaiting());
    CHECK_FALSE(feed.jobs()[0].job.finished());
}

TEST_CASE("A tool this build does not have reads as Hidden, not in this build", "[ui][session][gates]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::AvailabilityCache cache(*s);
    (void)cache.refresh(us::parseSessionInfo(s->call("session.info").result), 1);
    const us::Gate absent = cache.gateByName("project.no_such_tool");
    CHECK(absent.state == us::GateState::Hidden);
    CHECK(absent.reason == "not available");
    CHECK(cache.gateByName("parameter.get").enabled());
}

TEST_CASE("The engine's own show answer corrects the polled view at once, and the next poll still comes",
          "[ui][session][poller]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    StepClock clock;
    us::SessionClient::Options o;
    o.now = clock;
    us::SessionClient client(*s, o);
    us::InfoPoller poller(client);
    auto t = std::chrono::steady_clock::time_point{} + std::chrono::hours{2};
    client.beginFrame();
    CHECK(poller.tick(t));
    REQUIRE(poller.latest().has_value());
    const bool was = poller.latest()->show.active;
    CHECK_FALSE(poller.correctShowActive(was)); // agreeing changes nothing
    CHECK(poller.correctShowActive(!was));
    CHECK(poller.latest()->show.active == !was);
    CHECK_FALSE(poller.correctShowActive(!was));
    client.beginFrame();
    t += std::chrono::milliseconds{16};
    CHECK(poller.tick(t)); // a poll was asked for: the view arrives within a frame or two, as the engine says it
    for (int i = 0; i < 5 && poller.latest()->show.active != was; ++i) {
        client.beginFrame();
        t += std::chrono::milliseconds{16};
        poller.tick(t);
    }
    CHECK(poller.latest()->show.active == was);
}

// ---- ADR-3356: a look at a private copy of the project is the looks runner's, not the frame's -------------------------

TEST_CASE("A look at a time never holds the frame or the calls behind it, and a newer one for the same key replaces it",
          "[ui][session][client][adr3356]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
    api::LocalHost host(engine);
    auto s = makeSession(host);
    us::SessionClient client(*s);
    app::offline::setTestDelay(std::chrono::milliseconds{700});
    struct Reset {
        ~Reset() { app::offline::setTestDelay(std::chrono::milliseconds{0}); }
    } reset;
    us::CallSpec look;
    look.supersedeKey = "notes.pick.test";
    const us::CallHandle older = client.call(tool::render_probe, json{{"time", 1.0}, {"limit", 5}}, look);
    const us::CallHandle newer = client.call(tool::render_probe, json{{"time", 2.0}, {"limit", 5}}, look);
    CHECK(older.route() == us::RouteTaken::Deferred); // never inline, whatever the budget
    us::CallSpec other;
    other.route = us::Route::Deferred;
    const us::CallHandle quick = client.call(tool::parameter_get, json{{"paths", {"orb/scale"}}}, other);
    double worstFrame = 0.0;
    bool quickBeforeLook = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while ((!older.done() || !newer.done()) && std::chrono::steady_clock::now() < deadline) {
        const auto t0 = std::chrono::steady_clock::now();
        s->pump();
        client.beginFrame();
        worstFrame = std::max(worstFrame, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        quickBeforeLook = quickBeforeLook || (quick.done() && !newer.done());
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    REQUIRE(older.done());
    REQUIRE(newer.done());
    CHECK(quickBeforeLook);          // another deferred call was served while the look was still running
    CHECK(worstFrame < 100.0);       // the frame was not held
    CHECK_FALSE(older.result().success); // replaced by the newer pick of the same field
    CHECK(newer.result().success);
}
