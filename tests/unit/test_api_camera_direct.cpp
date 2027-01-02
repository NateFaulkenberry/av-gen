// ADR-2590 (G-9 D6): the Auto-director's cut through the API. camera.direct (Enable, and Re-cut), camera.direct_disable,
// camera.direct_resume and camera.direct_discard call the operations the Camera menu calls, on a director-driven Song
// project, as one undo step each; Discard asks the person first and defaults to No; a show refuses all four.

#include "ai/control_plane.hpp"
#include "ai/engine_tools.hpp"
#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/camera_director.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"
#include "params/timeline.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// The Song project of the examples whose cut is saved in the file: 6 camera tracks, 13 shot spans, mode song.
fs::path songProject() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "landscape" / "glowmere-valley-2-song.json"; }

std::string codeOf(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

// Everything a cut is, as documents: the camera tracks, the camera collection, the focus schedule and the parked half.
struct Cut {
    json timeline;
    json cameras;
    json spans;
    json parked;
    json settings;
    static Cut of(app::Engine& engine) {
        Cut c;
        c.timeline = engine.timeline().toJson();
        c.cameras = engine.composition()->cameraDirection().toJson();
        c.spans = engine.projectBlock("cameraShotSpans");
        c.parked = engine.projectBlock("parkedDirector");
        c.settings = engine.projectBlock("autoDirector");
        return c;
    }
    bool operator==(const Cut&) const = default;
};

// A session over the Song project with Studio's history sink installed: one call is one history entry.
struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    std::unique_ptr<api::LocalHost> host;
    app::EditSystem edits;
    std::unique_ptr<api::Session> s;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    bool loaded = false;

    explicit Rig(api::ClientKind kind = api::ClientKind::Test, api::HostPolicy policy = api::HostPolicy::Authoring,
                 const std::string& name = "test") {
        root = fs::temp_directory_path() / ("avgen_direct_" + std::to_string(getpid()) + "_" + name);
        fs::create_directories(root);
        if (!fs::exists(songProject())) {
            return;
        }
        loaded = engine.loadProject(songProject()).has_value() && engine.composition() != nullptr;
        if (!loaded) {
            return;
        }
        host = std::make_unique<api::LocalHost>(engine);
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, name, "1"};
        o.policy = policy;
        auto made = api::Session::create(std::move(o), *host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
    }
    ~Rig() {
        if (s) {
            (void)s->setTransactionSink(nullptr);
        }
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    api::CallResult call(const std::string& tool, const json& args = json::object(), const api::CallOptions& o = {}) {
        return s->call(tool, args, o);
    }
    api::CallResult ok(const std::string& tool, const json& args = json::object(), const api::CallOptions& o = {}) {
        auto r = call(tool, args, o);
        INFO(tool << ": " << codeOf(r));
        REQUIRE(r.success);
        return r;
    }
    json director() { return ok("camera.get").result.at("director"); }
    [[nodiscard]] std::size_t undoSize() const { return edits.history().undoSize(); }
    bool undo() { return edits.execute(app::EditAction::Undo, engine); }
    bool redo() { return edits.execute(app::EditAction::Redo, engine); }
};

} // namespace

#define REQUIRE_SONG_PROJECT(rig)                                          \
    if (!(rig).loaded) {                                                   \
        SKIP("the Song project is not loadable in this checkout");         \
    }

TEST_CASE("The four tools are in the catalogue at level 4, all undoable, Discard destructive and asked first",
          "[api][camera][direct][adr2590]") {
    ai::ToolRegistry registry;
    ai::registerEngineTools(registry);
    for (const char* name : {"camera.direct", "camera.direct_disable", "camera.direct_resume", "camera.direct_discard"}) {
        INFO(name);
        const ai::Tool* tool = registry.find(name);
        REQUIRE(tool != nullptr);
        CHECK(tool->definition.since == 4);
        CHECK(tool->definition.annotations.mutatesProject);
        CHECK(tool->definition.annotations.liveShow == ai::LiveShow::Never);
        CHECK(tool->definition.inputSchema.at("type") == "object");
    }
    CHECK(registry.find("camera.direct")->definition.annotations.undoable);
    CHECK(registry.find("camera.direct_disable")->definition.annotations.undoable);
    CHECK(registry.find("camera.direct_resume")->definition.annotations.undoable);
    const auto& discard = registry.find("camera.direct_discard")->definition.annotations;
    CHECK(discard.destructive);
    CHECK(discard.undoable);                  // Undo restores it ...
    CHECK_FALSE(discard.confirmation.empty()); // ... and the runner still asks first, saying Resume cannot
}

TEST_CASE("Disable, Resume, Discard and Enable each do what the Camera menu does, and say the cut's state",
          "[api][camera][direct][adr2590]") {
    Rig rig;
    REQUIRE_SONG_PROJECT(rig);
    const json before = rig.director();
    REQUIRE(before.at("steering") == true);
    REQUIRE(before.at("hasCut") == true);
    CHECK(before.at("mode") == "song");
    const Cut cut0 = Cut::of(rig.engine);
    const std::size_t shots = rig.engine.shotSpans().size();
    REQUIRE(shots > 0);

    // Disable: parked, not deleted. The focus schedule stays.
    const auto off = rig.ok("camera.direct_disable");
    CHECK(off.result.at("parkedTracks").get<std::size_t>() > 0);
    CHECK(off.result.at("cut").at("steering") == false);
    CHECK(off.result.at("cut").at("parked") == true);
    CHECK(off.result.at("cut").at("hasCut") == true);
    CHECK(off.result.at("cut").at("shots") == shots);
    CHECK(rig.engine.directorParked());
    CHECK_FALSE(rig.engine.timeline().isAutomated("camera/position"));
    // Already disabled: the menu item is greyed, and the tool says why.
    CHECK(codeOf(rig.call("camera.direct_disable")) == "FAILED_PRECONDITION");

    // Resume: the same cut, exactly, with no re-bake.
    const auto on = rig.ok("camera.direct_resume");
    CHECK(on.result.at("tracks").get<std::size_t>() > 0);
    CHECK(on.result.at("cut").at("steering") == true);
    CHECK(on.result.at("cut").at("parked") == false);
    CHECK(Cut::of(rig.engine) == cut0);
    CHECK(codeOf(rig.call("camera.direct_resume")) == "FAILED_PRECONDITION"); // nothing parked now

    // Discard of a parked cut: Resume cannot bring it back.
    rig.ok("camera.direct_disable");
    const auto gone = rig.ok("camera.direct_discard");
    CHECK(gone.result.at("removed").get<std::size_t>() > 0);
    CHECK(gone.result.at("cut").at("hasCut") == false);
    CHECK(gone.result.at("cut").at("shots") == 0);
    CHECK_FALSE(rig.engine.directorParked());
    CHECK(codeOf(rig.call("camera.direct_resume")) == "FAILED_PRECONDITION");
    CHECK(codeOf(rig.call("camera.direct_discard")) == "FAILED_PRECONDITION"); // there is no cut to discard

    // Enable: a new cut, from the scene's heroes and the project's settings.
    const auto made = rig.ok("camera.direct");
    CHECK(made.result.at("tracks").get<std::size_t>() > 0);
    CHECK(made.result.at("cut").at("steering") == true);
    CHECK(made.result.at("cut").at("hasCut") == true);
    CHECK(made.result.at("cut").at("shots").get<std::size_t>() > 0);
    CHECK(made.result.at("cut").at("stale") == false);
    CHECK(made.result.at("director").at("sections").is_array());
    CHECK(rig.engine.timeline().isAutomated("camera/position"));
}

TEST_CASE("A setting changed after the cut makes it stale, and camera.direct is the re-cut", "[api][camera][direct][adr2590]") {
    Rig rig;
    REQUIRE_SONG_PROJECT(rig);
    rig.ok("camera.direct"); // a cut this session made, so there is a record of the settings it was made with
    CHECK(rig.director().at("stale") == false);
    rig.ok("document.patch", json{{"document", "project"},
                                  {"patch", json::array({json{{"op", "replace"}, {"path", "/autoDirector/maxShot"}, {"value", 9.0}}})}});
    const json afterPatch = rig.director();
    CHECK(afterPatch.at("stale") == true); // the patch never re-cuts by itself
    CHECK(afterPatch.at("steering") == true);
    const auto recut = rig.ok("camera.direct");
    CHECK(recut.result.at("cut").at("stale") == false);
    CHECK(rig.director().at("stale") == false);
}

TEST_CASE("Enable with no heroes says so and changes nothing", "[api][camera][direct][adr2590]") {
    app::Engine engine(app::EngineMode::Offline);
    engine.newComposition();
    api::LocalHost host(engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    (*made)->pump();
    const json before = engine.timeline().toJson();
    const auto r = (*made)->call("camera.direct", json::object());
    REQUIRE_FALSE(r.success);
    CHECK(codeOf(r) == "FAILED_PRECONDITION");
    CHECK(r.error->message.find("heroes") != std::string::npos);
    CHECK(engine.timeline().toJson() == before);
}

TEST_CASE("Enable, Disable and Discard are one undo step each, and undo and redo put the cut back exactly",
          "[api][camera][direct][undo][adr2590]") {
    Rig rig;
    REQUIRE_SONG_PROJECT(rig);

    SECTION("Disable") {
        const Cut cut0 = Cut::of(rig.engine);
        const std::size_t entries = rig.undoSize();
        rig.ok("camera.direct_disable");
        REQUIRE(rig.undoSize() == entries + 1);
        const Cut parked = Cut::of(rig.engine);
        CHECK_FALSE(parked.parked.is_null());
        REQUIRE(rig.undo());
        CHECK(Cut::of(rig.engine) == cut0); // the tracks are back AND the parked half is gone
        CHECK_FALSE(rig.engine.directorParked());
        REQUIRE(rig.redo());
        CHECK(Cut::of(rig.engine) == parked);
        CHECK(rig.engine.directorParked());
    }
    SECTION("Resume") {
        rig.ok("camera.direct_disable");
        const Cut parked = Cut::of(rig.engine);
        const std::size_t entries = rig.undoSize();
        rig.ok("camera.direct_resume");
        REQUIRE(rig.undoSize() == entries + 1);
        REQUIRE(rig.undo());
        CHECK(Cut::of(rig.engine) == parked);
        CHECK(rig.engine.directorParked());
    }
    SECTION("Discard") {
        const Cut cut0 = Cut::of(rig.engine);
        const std::size_t entries = rig.undoSize();
        rig.ok("camera.direct_discard");
        REQUIRE(rig.undoSize() == entries + 1);
        const Cut after = Cut::of(rig.engine);
        CHECK(after.spans.is_null());
        REQUIRE(rig.undo());
        CHECK(Cut::of(rig.engine) == cut0);
        REQUIRE(rig.redo());
        CHECK(Cut::of(rig.engine) == after);
    }
    SECTION("Enable") {
        rig.ok("camera.direct_discard");
        const Cut none = Cut::of(rig.engine);
        const std::size_t entries = rig.undoSize();
        rig.ok("camera.direct");
        REQUIRE(rig.undoSize() == entries + 1);
        const Cut made = Cut::of(rig.engine);
        REQUIRE(rig.undo());
        CHECK(Cut::of(rig.engine) == none);
        REQUIRE(rig.redo());
        CHECK(Cut::of(rig.engine) == made);
    }
}

TEST_CASE("A refused call leaves no history entry", "[api][camera][direct][undo][adr2590]") {
    Rig rig;
    REQUIRE_SONG_PROJECT(rig);
    const std::size_t entries = rig.undoSize();
    CHECK(codeOf(rig.call("camera.direct_resume")) == "FAILED_PRECONDITION");
    CHECK(rig.undoSize() == entries);
}

TEST_CASE("A show refuses all four, for a client other than Studio's, with the standard reason",
          "[api][camera][direct][live][adr2590]") {
    Rig rig(api::ClientKind::Mcp, api::HostPolicy::Live, "show");
    REQUIRE_SONG_PROJECT(rig);
    bool show = true;
    rig.host->setShowPredicate([&show] { return show; }, [] { return std::optional<double>(12.5); });
    const Cut cut0 = Cut::of(rig.engine);
    for (const char* name : {"camera.direct", "camera.direct_disable", "camera.direct_resume", "camera.direct_discard"}) {
        INFO(name);
        const api::CallResult r = rig.call(name);
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
        CHECK(r.error->details.at("liveShow") == "never");
        CHECK_FALSE(rig.s->availability(name).available);
    }
    CHECK(Cut::of(rig.engine) == cut0);
    show = false;
    CHECK(rig.s->availability("camera.direct_disable").available);
    rig.ok("camera.direct_disable");
}

TEST_CASE("The change is attributed to the agent that made it", "[api][camera][direct][actor][adr2590]") {
    Rig rig(api::ClientKind::StudioAgent, api::HostPolicy::Authoring, "actor");
    REQUIRE_SONG_PROJECT(rig);
    const auto begin = rig.ok("transaction.begin", json{{"label", "recut"}});
    const std::string id = begin.result.at("id").get<std::string>();
    api::CallOptions as;
    as.transaction = id;
    as.actor = api::Actor{"art", "toolu_D6"};
    rig.ok("camera.direct_disable", json::object(), as);
    rig.ok("camera.direct_resume", json::object(), as);

    const auto status = rig.ok("transaction.status", json{{"id", id}});
    const json& log = status.result.at("callLog");
    REQUIRE(log.size() == 2);
    for (const json& entry : log) {
        CHECK(entry.at("actor") == json{{"role", "art"}, {"delegation", "toolu_D6"}});
        bool named = false;
        for (const json& c : entry.at("changes")) {
            named = named || c.at("target") == "camera/director";
        }
        CHECK(named);
    }
    const auto done = rig.ok("transaction.commit", json{{"id", id}});
    const json& at = done.result.at("affected").at("attribution");
    CHECK(at.at("unnamedCalls").empty());
    for (const auto& [path, actors] : at.at("parameters").items()) {
        INFO(path);
        CHECK(actors != json::array({"unattributed"}));
    }
}

TEST_CASE("Discard is asked of the person first, and No leaves the cut; Yes deletes it, once",
          "[api][camera][direct][decision][adr2590]") {
    if (!fs::exists(songProject())) {
        SKIP("the Song project is not present in this checkout");
    }
    const fs::path folder = fs::temp_directory_path() / ("avgen_direct_plane_" + std::to_string(getpid()));
    fs::remove_all(folder);
    fs::create_directories(folder);
    struct Cleanup {
        fs::path p;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(p, ec);
        }
    } cleanup{folder};

    app::Engine engine(app::EngineMode::Offline);
    if (!engine.loadProject(songProject()) || engine.composition() == nullptr) {
        SKIP("the Song project is not loadable in this checkout");
    }
    app::JobSystem jobs{2};
    fake::Rig rig;
    api::SessionOptions options = ai::studioSessionOptions();
    options.permissions.readRoots = {folder};
    options.permissions.writeRoots = {folder};
    ai::ControlPlane plane(engine, &jobs, options);
    app::EditSystem edits;
    edits.attach(&engine);
    auto sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
    plane.setTransactionSink(sink.get());
    rig.apply(plane, "acc-a");
    plane.session().pump();

    const auto waitFor = [&](const std::function<bool()>& condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!condition()) {
            plane.pump();
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        return true;
    };
    const auto until = [&](const std::shared_ptr<ai::AgentTask>& t, ai::TaskState s) {
        return waitFor([&] { return t->state() == s || t->finished(); }) && t->state() == s;
    };

    const Cut cut0 = Cut::of(engine);
    SECTION("No leaves the cut") {
        rig.script({fake::Turn{"Discarding it.", {fake::Call{"c1", "camera.direct_discard", json::object()}}}, fake::Turn{"Left."}});
        const auto task = plane.submit("discard the cut");
        REQUIRE(task);
        REQUIRE(until(task, ai::TaskState::Held));
        const auto pending = plane.pendingDecision();
        REQUIRE(pending);
        CHECK(pending->tool == "camera.direct_discard");
        CHECK(pending->kind == ai::DecisionKind::YesNo);
        CHECK(pending->defaultOption == "no");
        CHECK(pending->prompt.find("Resume cannot bring it back") != std::string::npos);
        CHECK(Cut::of(engine) == cut0); // nothing happened while the question was open
        REQUIRE(plane.answerDecision(pending->id, "no"));
        REQUIRE(until(task, ai::TaskState::Completed));
        CHECK(Cut::of(engine) == cut0);
        CHECK(edits.history().undoSize() == 0);
    }
    SECTION("Yes deletes it, as one undo step") {
        rig.script({fake::Turn{"Discarding it.", {fake::Call{"c1", "camera.direct_discard", json::object()}}}, fake::Turn{"Done."}});
        const auto task = plane.submit("discard the cut");
        REQUIRE(task);
        REQUIRE(until(task, ai::TaskState::Held));
        const auto pending = plane.pendingDecision();
        REQUIRE(pending);
        REQUIRE(plane.answerDecision(pending->id, "yes"));
        REQUIRE(until(task, ai::TaskState::Completed));
        CHECK_FALSE(engine.timeline().isAutomated("camera/position"));
        CHECK(engine.shotSpans().empty());
        CHECK(edits.history().undoSize() == 1);
        REQUIRE(edits.execute(app::EditAction::Undo, engine));
        CHECK(Cut::of(engine) == cut0);
    }
    plane.shutdown();
}
