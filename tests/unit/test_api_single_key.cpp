// ADR-2408: sequencer.move_key and sequencer.delete_key -- one timeline key at a time, through the
// Session, as one undo entry, refused during a show, and a bad id changes nothing.

#include "ai/control_plane.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>

using namespace avgen;
using nlohmann::json;

namespace {

class ShowHost final : public api::Host {
public:
    explicit ShowHost(app::Engine& engine) : engine_(&engine) {}
    app::Engine& engine() override { return *engine_; }
    ai::MainThreadQueue& queue() override { return queue_; }
    void installHooks(ai::ToolContext&) override {}
    bool showRunning() override { return show; }
    std::optional<double> showRemainingSeconds() override { return 5.0; }
    bool show = false;

private:
    app::Engine* engine_;
    ai::MainThreadQueue queue_;
};

void addGain(app::Engine& engine) {
    engine.params().add(
        params::ParamDesc<float>{.path = "test/gain", .defaultValue = 1.0f, .hardMin = 0.0f, .hardMax = 10.0f});
    params::Track track;
    track.target = "test/gain";
    for (const auto& [t, v] : {std::pair{1.0, 1.0f}, std::pair{2.0, 2.0f}, std::pair{4.0, 4.0f}}) {
        track.keys.push_back(params::Key{t, params::KeyValue{v, 0.0f, 0.0f, 0.0f}});
    }
    engine.timeline().addTrack(std::move(track));
    REQUIRE(engine.timeline().bind(engine.params()).has_value());
}

std::vector<double> times(app::Engine& engine) {
    std::vector<double> out;
    for (const params::Key& k : engine.timeline().findTrack("test/gain")->keys) {
        out.push_back(k.time);
    }
    return out;
}

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    ShowHost host{engine};
    std::unique_ptr<api::Session> session;
    explicit Rig(api::HostPolicy policy = api::HostPolicy::Authoring) {
        engine.newComposition();
        addGain(engine);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.policy = policy;
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        session = std::move(*s);
        session->pump();
    }
};

std::string code(const api::CallResult& r) {
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

} // namespace

TEST_CASE("move_key moves one key, keeps its value, and keeps the keys sorted", "[api][timeline][single-key]") {
    Rig rig;
    const auto r = rig.session->call("sequencer.move_key", json{{"target", "test/gain"}, {"time", 2.0}, {"newTime", 5.0}});
    INFO(r.summary);
    REQUIRE(r.success);
    CHECK(times(rig.engine) == std::vector<double>{1.0, 4.0, 5.0});
    CHECK(rig.engine.timeline().findTrack("test/gain")->keys.back().value[0] == 2.0f);
    CHECK(rig.engine.timeline().findTrack("test/gain")->param != nullptr);
}

TEST_CASE("delete_key deletes one key", "[api][timeline][single-key]") {
    Rig rig;
    REQUIRE(rig.session->call("sequencer.delete_key", json{{"target", "test/gain"}, {"time", 2.0}}).success);
    CHECK(times(rig.engine) == std::vector<double>{1.0, 4.0});
}

TEST_CASE("a bad id is refused and nothing changes", "[api][timeline][single-key]") {
    Rig rig;
    const json before = rig.engine.timeline().toJson();
    const auto refuse = [&](const char* tool, json args, const char* want) {
        INFO(tool << " " << args.dump());
        const auto r = rig.session->call(tool, args);
        CHECK_FALSE(r.success);
        CHECK(code(r) == want);
        CHECK(rig.engine.timeline().toJson() == before);
    };
    refuse("sequencer.move_key", {{"target", "test/nope"}, {"time", 2.0}, {"newTime", 3.0}}, "NOT_FOUND");
    refuse("sequencer.move_key", {{"target", "test/gain"}, {"component", 2}, {"time", 2.0}, {"newTime", 3.0}}, "NOT_FOUND");
    refuse("sequencer.move_key", {{"target", "test/gain"}, {"time", 3.0}, {"newTime", 3.5}}, "NOT_FOUND");
    refuse("sequencer.move_key", {{"target", "test/gain"}, {"time", 2.0}, {"newTime", 4.0}}, "CONFLICT");
    refuse("sequencer.move_key", {{"target", "test/gain"}, {"time", 2.0}, {"newTime", -1.0}}, "OUT_OF_RANGE");
    refuse("sequencer.move_key", {{"target", "test/gain"}, {"time", 2.0}}, "INVALID_ARGUMENTS");
    refuse("sequencer.delete_key", {{"target", "test/nope"}, {"time", 2.0}}, "NOT_FOUND");
    refuse("sequencer.delete_key", {{"target", "test/gain"}, {"time", 2.5}}, "NOT_FOUND");

    // The only key of a track is not deleted: that is remove_track.
    REQUIRE(rig.session->call("sequencer.delete_key", json{{"target", "test/gain"}, {"time", 1.0}}).success);
    REQUIRE(rig.session->call("sequencer.delete_key", json{{"target", "test/gain"}, {"time", 2.0}}).success);
    const json one = rig.engine.timeline().toJson();
    const auto last = rig.session->call("sequencer.delete_key", json{{"target", "test/gain"}, {"time", 4.0}});
    CHECK_FALSE(last.success);
    CHECK(rig.engine.timeline().toJson() == one);
}

TEST_CASE("a rolled-back key edit puts the timeline back", "[api][timeline][single-key]") {
    Rig rig;
    const json before = rig.engine.timeline().toJson();
    const std::string id = rig.session->call("transaction.begin", json{{"label", "keys"}}).result.at("id");
    api::CallOptions in;
    in.transaction = id;
    REQUIRE(rig.session->call("sequencer.move_key", json{{"target", "test/gain"}, {"time", 2.0}, {"newTime", 3.0}}, in).success);
    REQUIRE(rig.session->call("sequencer.delete_key", json{{"target", "test/gain"}, {"time", 4.0}}, in).success);
    CHECK(rig.engine.timeline().toJson() != before);
    REQUIRE(rig.session->call("transaction.rollback", json{{"id", id}}).success);
    CHECK(rig.engine.timeline().toJson() == before);
}

TEST_CASE("a live host refuses key edits while a show runs", "[api][timeline][single-key][live]") {
    Rig rig(api::HostPolicy::Live);
    const json before = rig.engine.timeline().toJson();
    rig.host.show = true;
    for (const auto& [tool, args] : std::vector<std::pair<std::string, json>>{
             {"sequencer.move_key", json{{"target", "test/gain"}, {"time", 2.0}, {"newTime", 3.0}}},
             {"sequencer.delete_key", json{{"target", "test/gain"}, {"time", 2.0}}}}) {
        const auto r = rig.session->call(tool, args);
        INFO(tool);
        CHECK(code(r) == "BUSY");
    }
    CHECK(rig.engine.timeline().toJson() == before);
    rig.host.show = false;
    CHECK(rig.session->call("sequencer.move_key", json{{"target", "test/gain"}, {"time", 2.0}, {"newTime", 3.0}}).success);
}

TEST_CASE("a task's key edits are one undo on the editor's history, and redo restores them",
          "[api][timeline][single-key][undo]") {
    app::Engine engine(app::EngineMode::Offline);
    engine.newComposition();
    addGain(engine);
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane{engine, &jobs};
    rig.apply(plane);
    app::EditSystem edits;
    app::EditHistoryTransactionSink sink(engine, edits, plane.transactionSink());
    plane.setTransactionSink(&sink);
    const json before = engine.timeline().toJson();

    rig.script(std::vector<fake::Turn>{
        fake::Turn{"Moving one key and deleting another.",
                   {fake::Call{"c1", "sequencer.move_key", json{{"target", "test/gain"}, {"time", 2.0}, {"newTime", 3.0}}},
                    fake::Call{"c2", "sequencer.delete_key", json{{"target", "test/gain"}, {"time", 4.0}}}}},
        fake::Turn{"Done.", {}},
    });
    auto task = plane.submit("tidy the gain keys");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!task->finished() && std::chrono::steady_clock::now() < deadline) {
        plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    plane.pump();
    REQUIRE(task->state() == ai::TaskState::Completed);
    const json after = engine.timeline().toJson();
    REQUIRE(after != before);
    REQUIRE(edits.history().undoSize() == 1);
    REQUIRE(edits.execute(app::EditAction::Undo, engine));
    CHECK(engine.timeline().toJson() == before);
    REQUIRE(edits.execute(app::EditAction::Redo, engine));
    CHECK(engine.timeline().toJson() == after);
}
