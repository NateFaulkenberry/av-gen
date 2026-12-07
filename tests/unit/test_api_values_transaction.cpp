// ADR-2409 (E40): `transaction.begin {scope: "values"}`, a rollback point that holds only the named parameters'
// bases. Rollback restores exactly those; a write outside the scope is refused; the Studio history sink records one
// undo entry holding only them; and, on Neon Dreams where it exists, begin and rollback cost under 2 ms.

#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "support/generated_input.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json"; }

std::unique_ptr<api::Session> makeSession(api::Host& host) {
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump();
    return std::move(*s);
}

float base(app::Engine& engine, const char* path) { return engine.params().find(path)->baseComponent(0); }

std::string code(const api::CallResult& r) { return r.error ? ai::toolErrorCodeName(r.error->code) : "none"; }

json valuesBegin(api::Session& s, std::vector<std::string> paths) {
    return json{{"label", "drag"}, {"scope", "values"}, {"parameters", std::move(paths)}};
}

} // namespace

TEST_CASE("a values transaction rolls back exactly its parameters", "[api][transaction][values]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    auto s = makeSession(host);
    const float density0 = base(engine, "scene/volumeDensity");
    const float fov0 = base(engine, "camera/fov");

    const auto begun = s->call("transaction.begin", valuesBegin(*s, {"scene/volumeDensity"}));
    REQUIRE(begun.success);
    CHECK(begun.result.at("scope") == "values");
    CHECK(begun.result.at("rollbackPoint").is_null());
    api::CallOptions in;
    in.transaction = begun.result.at("id").get<std::string>();
    REQUIRE(s->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.77}}, in).success);
    REQUIRE(s->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.88}}, in).success);
    // Something else writes another parameter while the gesture is open (outside any call): not the gesture's.
    engine.params().find("camera/fov")->setBaseComponent(0, 33.0f);

    const auto rolled = s->call("transaction.rollback", json{{"id", in.transaction}});
    REQUIRE(rolled.success);
    CHECK(base(engine, "scene/volumeDensity") == density0);
    CHECK(base(engine, "camera/fov") == 33.0f);
    CHECK(rolled.result.at("affected").at("parameters").at("changed") == json::array({"scene/volumeDensity"}));
    (void)fov0;
}

TEST_CASE("a values transaction refuses what it does not hold, and changes nothing", "[api][transaction][values]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    auto s = makeSession(host);
    const float fov0 = base(engine, "camera/fov");
    const auto begun = s->call("transaction.begin", valuesBegin(*s, {"scene/volumeDensity"}));
    REQUIRE(begun.success);
    api::CallOptions in;
    in.transaction = begun.result.at("id").get<std::string>();

    const auto outside = s->call("parameter.set", json{{"path", "camera/fov"}, {"value", 50.0}}, in);
    CHECK(code(outside) == "FAILED_PRECONDITION");
    REQUIRE(outside.error);
    CHECK(outside.error->details.value("field", std::string{}) == "scope");
    CHECK(code(s->call("parameter.reset", json{{"path", "camera/fov"}}, in)) == "FAILED_PRECONDITION");
    CHECK(code(s->call("scene.create_node", json{{"name", "g"}, {"kind", "group"}}, in)) == "FAILED_PRECONDITION");
    CHECK(code(s->call("sequencer.add_keyframe", json{{"target", "camera/fov"}, {"time", 1.0}}, in)) ==
          "FAILED_PRECONDITION");
    CHECK(base(engine, "camera/fov") == fov0);
    CHECK(engine.composition()->findNode("g") == nullptr);
    CHECK(engine.timeline().findTrack("camera/fov") == nullptr);
    // The in-scope write still works, and a reset inside the scope is allowed.
    CHECK(s->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.4}}, in).success);
    CHECK(s->call("parameter.reset", json{{"path", "scene/volumeDensity"}}, in).success);
    CHECK(s->call("transaction.rollback", json{{"id", in.transaction}}).success);
}

TEST_CASE("a values transaction's arguments are checked before anything opens", "[api][transaction][values]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    auto s = makeSession(host);
    CHECK(code(s->call("transaction.begin", json{{"scope", "values"}})) == "INVALID_ARGUMENTS");
    CHECK(code(s->call("transaction.begin", valuesBegin(*s, {"no/such"}))) == "NOT_FOUND");
    CHECK(code(s->call("transaction.begin", json{{"parameters", {"scene/volumeDensity"}}})) == "INVALID_ARGUMENTS");
    CHECK(code(s->call("transaction.begin", json{{"scope", "everything"}})) == "INVALID_ARGUMENTS");
    CHECK(s->call("transaction.status", json::object()).result.at("state") == "none");
}

TEST_CASE("a values transaction commits as one undo entry holding only its parameters", "[api][transaction][values]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    app::EditSystem edits;
    edits.attach(&engine);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    app::EditHistoryTransactionSink sink(engine, edits, s->transactionSink());
    REQUIRE(s->setTransactionSink(&sink).has_value());
    const float density0 = base(engine, "scene/volumeDensity");

    const auto begun = s->call("transaction.begin", valuesBegin(*s, {"scene/volumeDensity"}));
    REQUIRE(begun.success);
    api::CallOptions in;
    in.transaction = begun.result.at("id").get<std::string>();
    REQUIRE(s->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.61}}, in).success);
    REQUIRE(s->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.62}}, in).success);
    const auto committed = s->call("transaction.commit", json{{"id", in.transaction}});
    REQUIRE(committed.success);
    CHECK(committed.result.at("affected").at("parameters").at("changed") == json::array({"scene/volumeDensity"}));
    REQUIRE(edits.history().undoSize() == 1);
    CHECK(edits.history().undoLabel() == "drag");
    CHECK(base(engine, "scene/volumeDensity") == 0.62f);
    REQUIRE(edits.execute(app::EditAction::Undo, engine));
    CHECK(base(engine, "scene/volumeDensity") == density0);
    REQUIRE(edits.execute(app::EditAction::Redo, engine));
    CHECK(base(engine, "scene/volumeDensity") == 0.62f);

    // A rolled-back gesture leaves no entry.
    const auto again = s->call("transaction.begin", valuesBegin(*s, {"scene/volumeDensity"}));
    in.transaction = again.result.at("id").get<std::string>();
    REQUIRE(s->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.1}}, in).success);
    REQUIRE(s->call("transaction.rollback", json{{"id", in.transaction}}).success);
    CHECK(base(engine, "scene/volumeDensity") == 0.62f);
    CHECK(edits.history().undoSize() == 1);
    REQUIRE(s->setTransactionSink(nullptr).has_value());
}

// The measurement (ADR-2409): begin and rollback of a one-parameter gesture, on Neon Dreams where it is generated.
// `document` is the whole-document rollback point every gesture used before; `values` is the new one.
TEST_CASE("E40 timing: a values gesture's begin and rollback on Neon Dreams", "[neon][generated][values][.e40-timing]") {
    AVGEN_REQUIRE_NEON_DREAMS();
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(testsupport::generatedInput("examples/neon-dreams/scene/neon-dreams.json")).has_value());
    app::EditSystem edits;
    edits.attach(&engine);
    api::LocalHost host(engine);
    auto s = makeSession(host);
    app::EditHistoryTransactionSink sink(engine, edits, s->transactionSink());
    REQUIRE(s->setTransactionSink(&sink).has_value());
    const std::string path = "camera/fov";
    REQUIRE(engine.params().find(path) != nullptr);
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    for (const char* scope : {"document", "values"}) {
        double beginBest = 1e9, rollbackBest = 1e9, commitBest = 1e9;
        for (int i = 0; i < 5; ++i) {
            json args{{"label", "drag"}, {"scope", scope}};
            if (std::string(scope) == "values") {
                args["parameters"] = json::array({path});
            }
            const auto t0 = Clock::now();
            const auto begun = s->call("transaction.begin", args);
            const auto t1 = Clock::now();
            REQUIRE(begun.success);
            api::CallOptions in;
            in.transaction = begun.result.at("id").get<std::string>();
            REQUIRE(s->call("parameter.set", json{{"path", path}, {"value", 40.0 + i}}, in).success);
            const auto t2 = Clock::now();
            const auto rolled = s->call("transaction.rollback", json{{"id", in.transaction}});
            const auto t3 = Clock::now();
            REQUIRE(rolled.success);
            beginBest = std::min(beginBest, ms(t0, t1));
            rollbackBest = std::min(rollbackBest, ms(t2, t3));
            const auto b2 = s->call("transaction.begin", args);
            in.transaction = b2.result.at("id").get<std::string>();
            REQUIRE(s->call("parameter.set", json{{"path", path}, {"value", 50.0 + i}}, in).success);
            const auto c0 = Clock::now();
            REQUIRE(s->call("transaction.commit", json{{"id", in.transaction}}).success);
            commitBest = std::min(commitBest, ms(c0, Clock::now()));
        }
        std::printf("E40 timing [%s]: begin %.3f ms, rollback %.3f ms, commit %.3f ms (best of 5)\n", scope, beginBest,
                    rollbackBest, commitBest);
        if (std::string(scope) == "values") {
            CHECK(beginBest < 2.0);
            CHECK(rollbackBest < 2.0);
        }
    }
    REQUIRE(s->setTransactionSink(nullptr).has_value());
}
