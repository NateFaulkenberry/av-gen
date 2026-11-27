// ADR-2265, ADR-2268: the operator session beside the assistant's on one host, with one undo history, and the gesture
// primitive that makes a drag one transaction. Real engine, real sessions, this thread as the host thread.

#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "ui/session/gesture_transaction.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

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

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json"; }

std::unique_ptr<api::Session> makeSession(api::Host& host, std::string name = "ui-test",
                                          api::ClientKind kind = api::ClientKind::Studio) {
    api::SessionOptions o;
    o.client = api::ClientInfo{kind, std::move(name), "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump(); // this thread is the host thread from here: calls from it run inline
    return std::move(*s);
}

double baseOf(app::Engine& e, const char* path) { return static_cast<double>(e.params().find(path)->baseComponent(0)); }

} // namespace

// ---- the operator session and gestures -------------------------------------------------------------------------------

TEST_CASE("The operator session: Studio's kind and name, the default projects folder, the open project's folder",
          "[ui][session][operator]") {
    CHECK(us::defaultProjectsFolder(fs::path("/Users/someone")) == fs::path("/Users/someone/Documents/AV Gen"));
    CHECK(us::defaultProjectsFolder(fs::path()).empty());
    us::OperatorRoots roots;
    roots.projectsFolder = "/tmp/avgen-projects-here";
    roots.readRoots = {"/tmp"};
    const api::SessionOptions o = us::operatorSessionOptions(roots);
    CHECK(o.client.kind == api::ClientKind::Studio);
    CHECK(o.client.name == "avgen-studio-ui");
    CHECK(o.permissions.openProjectFolder);
    REQUIRE(o.permissions.writeRoots.size() == 1);
    CHECK(o.permissions.writeRoots[0] == fs::path("/tmp/avgen-projects-here"));
    CHECK(o.policy == api::HostPolicy::Live);

    // Created on demand: the folder need not exist for the session to name it.
    const fs::path home = fs::temp_directory_path() / ("avgen-op-home-" + std::to_string(::getpid()));
    fs::remove_all(home);
    const fs::path folder = us::defaultProjectsFolder(home);
    CHECK_FALSE(fs::exists(folder));
    app::Engine engine(app::EngineMode::Offline);
    app::EditSystem edits;
    edits.attach(&engine);
    api::LocalHost host(engine);
    roots.projectsFolder = folder;
    roots.readRoots.clear();
    auto op = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions(roots));
    REQUIRE(op.has_value());
    (*op)->session().pump();
    CHECK(fs::exists(folder) == false);
    REQUIRE(us::ensureFolder(folder).has_value());
    const auto created = (*op)->session().call("project.create", json{{"path", (folder / "tide" / "tide.json").string()}});
    INFO(created.summary << (created.error ? created.error->message : ""));
    CHECK(created.success);
    fs::remove_all(home);
}

TEST_CASE("Two Studio sessions on one host keep ONE undo history", "[ui][session][operator][edits]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    app::EditSystem edits;
    edits.attach(&engine);
    api::LocalHost host(engine);
    // The assistant's, as Studio builds it (application.cpp: initControlPlane).
    auto assistant = makeSession(host, "avgen-studio");
    app::EditHistoryTransactionSink assistantSink(engine, edits, assistant->transactionSink());
    REQUIRE(assistant->setTransactionSink(&assistantSink).has_value());
    // The person's.
    auto op = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions({}));
    REQUIRE(op.has_value());
    us::SessionClient client((*op)->session());
    const double fog0 = baseOf(engine, "scene/volumeDensity");

    // The person sets a value; the assistant runs a task of two edits in one transaction.
    REQUIRE(client.call(tool::parameter_set, json{{"path", "scene/volumeDensity"}, {"value", 0.31}}).result().success);
    const auto begun = assistant->call("transaction.begin", json{{"label", "Agent: brighter"}});
    REQUIRE(begun.success);
    api::CallOptions in;
    in.transaction = begun.result.at("id").get<std::string>();
    REQUIRE(assistant->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.62}}, in).success);
    REQUIRE(assistant->call("parameter.set", json{{"path", "camera/fov"}, {"value", 52.0}}, in).success);
    REQUIRE(assistant->call("transaction.commit", json{{"id", *in.transaction}}).success);

    CHECK(edits.history().undoSize() == 2); // one entry each, in one history
    REQUIRE(edits.execute(app::EditAction::Undo, engine)); // the assistant's task, whole
    CHECK_THAT(baseOf(engine, "scene/volumeDensity"), WithinAbs(0.31, 1e-5));
    REQUIRE(edits.execute(app::EditAction::Undo, engine)); // then the person's
    CHECK_THAT(baseOf(engine, "scene/volumeDensity"), WithinAbs(fog0, 1e-5));
    REQUIRE(assistant->setTransactionSink(nullptr).has_value());
}

TEST_CASE("A gesture is one transaction and one undo entry, however many frames it drags", "[ui][session][gesture]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    app::EditSystem edits;
    edits.attach(&engine);
    api::LocalHost host(engine);
    auto op = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions({}));
    REQUIRE(op.has_value());
    (*op)->session().pump(); // this thread is the host thread, as Studio's UI thread is
    us::SessionClient client((*op)->session());
    const double fog0 = baseOf(engine, "scene/volumeDensity");

    SECTION("press, forty frames of drag, release") {
        us::GestureTransaction g(client, "Fog density");
        REQUIRE(g.begin());
        for (int frame = 0; frame < 40; ++frame) {
            // Several moves in one frame: only the latest is sent.
            g.set(tool::parameter_set, json{{"path", "scene/volumeDensity"}, {"value", 0.1 + frame * 0.01}},
                  "scene/volumeDensity");
            g.set(tool::parameter_set, json{{"path", "scene/volumeDensity"}, {"value", 0.1 + frame * 0.01 + 0.005}},
                  "scene/volumeDensity");
            client.beginFrame();
        }
        CHECK(g.sent() == 40);
        const auto done = g.commit();
        INFO(done.summary);
        REQUIRE(done.success);
        CHECK(g.state() == us::GestureTransaction::State::Committed);
        CHECK(edits.history().undoSize() == 1);
        CHECK_THAT(baseOf(engine, "scene/volumeDensity"), WithinAbs(0.1 + 39 * 0.01 + 0.005, 1e-5));
        REQUIRE(edits.execute(app::EditAction::Undo, engine));
        CHECK_THAT(baseOf(engine, "scene/volumeDensity"), WithinAbs(fog0, 1e-5));
    }
    SECTION("Esc commits nothing and puts the value back") {
        us::GestureTransaction g(client, "Fog density");
        REQUIRE(g.begin());
        g.set(tool::parameter_set, json{{"path", "scene/volumeDensity"}, {"value", 0.9}}, "scene/volumeDensity");
        client.beginFrame();
        CHECK_THAT(baseOf(engine, "scene/volumeDensity"), WithinAbs(0.9, 1e-5));
        REQUIRE(g.cancel().success);
        CHECK(edits.history().undoSize() == 0);
        CHECK_THAT(baseOf(engine, "scene/volumeDensity"), WithinAbs(fog0, 1e-5));
    }
    SECTION("a gesture dropped mid-drag is rolled back, and a second gesture cannot open beside the first") {
        {
            us::GestureTransaction g(client, "one");
            REQUIRE(g.begin());
            us::GestureTransaction h(client, "two");
            CHECK_FALSE(h.begin());
            CHECK(h.state() == us::GestureTransaction::State::Refused);
            REQUIRE(h.error().has_value());
            g.set(tool::parameter_set, json{{"path", "scene/volumeDensity"}, {"value", 0.77}}, "scene/volumeDensity");
            client.beginFrame();
        }
        CHECK(edits.history().undoSize() == 0);
        CHECK_THAT(baseOf(engine, "scene/volumeDensity"), WithinAbs(fog0, 1e-5));
        CHECK_FALSE((*op)->session().call("session.info").result.at("transaction").is_object());
    }
}
