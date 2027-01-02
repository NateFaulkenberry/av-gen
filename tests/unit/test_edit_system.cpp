// The application's editing model (ADR-101): one history, one clipboard, one dispatch.
//
// These tests use stand-in contexts rather than the world editor, because what is being checked is
// the *dispatch* -- who gets asked, in what order, and what the menu is told -- and a real editor
// would answer those questions with its own behaviour mixed in.

#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>
#include <vector>

using namespace avgen;

namespace {

// A context that records what it was asked and answers a fixed set of actions.
class FakeContext : public app::EditContext {
public:
    explicit FakeContext(std::string name, std::vector<app::EditAction> can = {})
        : name_(std::move(name)), can_(std::move(can)) {}

    [[nodiscard]] std::string_view editContextName() const override { return name_; }
    [[nodiscard]] bool canEdit(app::EditAction action) const override {
        return std::find(can_.begin(), can_.end(), action) != can_.end();
    }
    bool doEdit(app::EditAction action, app::Engine&, app::EditSystem&) override {
        if (decline) {
            declined.push_back(action);
            return false;
        }
        performed.push_back(action);
        return true;
    }
    void editSelectionRestored(const std::vector<std::string>& names) override {
        restored.push_back(names);
    }

    void allow(app::EditAction action) { can_.push_back(action); }

    bool decline = false;
    std::vector<app::EditAction> performed;
    std::vector<app::EditAction> declined;
    std::vector<std::vector<std::string>> restored;

private:
    std::string name_;
    std::vector<app::EditAction> can_;
};

} // namespace

TEST_CASE("An action goes to the editor that can do it", "[app][edits]") {
    app::Engine engine(app::EngineMode::Offline);
    app::EditSystem edits;

    FakeContext world("World", {app::EditAction::Copy, app::EditAction::Delete});
    FakeContext timeline("Timeline", {app::EditAction::Paste});
    edits.addContext(world);
    edits.addContext(timeline);

    SECTION("availability is asked of the contexts, not assumed") {
        CHECK(edits.canExecute(app::EditAction::Copy));
        CHECK(edits.canExecute(app::EditAction::Paste));
        CHECK(edits.canExecute(app::EditAction::Delete));
        // Nothing offers these, so the menu must grey them rather than advertise them.
        CHECK_FALSE(edits.canExecute(app::EditAction::Duplicate));
        CHECK_FALSE(edits.canExecute(app::EditAction::SelectAll));
    }

    SECTION("each action reaches the one editor that claimed it") {
        CHECK(edits.execute(app::EditAction::Copy, engine));
        CHECK(edits.execute(app::EditAction::Paste, engine));
        CHECK(world.performed == std::vector{app::EditAction::Copy});
        CHECK(timeline.performed == std::vector{app::EditAction::Paste});
    }

    SECTION("an action nobody claims does nothing and says so") {
        CHECK_FALSE(edits.execute(app::EditAction::Duplicate, engine));
        CHECK(world.performed.empty());
        CHECK(timeline.performed.empty());
    }

    SECTION("the focused editor is asked first when both could") {
        timeline.allow(app::EditAction::Copy);
        edits.setFocus(&timeline);
        CHECK(edits.execute(app::EditAction::Copy, engine));
        CHECK(timeline.performed == std::vector{app::EditAction::Copy});
        CHECK(world.performed.empty());
    }

    SECTION("a focused editor that cannot do it does not swallow the action") {
        // Focus is a preference, not a veto: the user clicked the timeline and pressed Delete, and
        // the thing they have selected is in the world.
        edits.setFocus(&timeline);
        CHECK(edits.execute(app::EditAction::Delete, engine));
        CHECK(world.performed == std::vector{app::EditAction::Delete});
    }

    SECTION("an editor that declines after all is not reported as having acted") {
        world.decline = true;
        CHECK_FALSE(edits.execute(app::EditAction::Delete, engine));
        CHECK(world.performed.empty());
        CHECK(world.declined == std::vector{app::EditAction::Delete});
    }
}

TEST_CASE("Undo and redo belong to the system, not to an editor", "[app][edits]") {
    app::Engine engine(app::EngineMode::Offline);
    app::EditSystem edits;
    // A context that claims undo cannot have it: undo acts on the history, and an editor answering
    // privately is exactly the isolated stack this system replaces.
    FakeContext greedy("Greedy", {app::EditAction::Undo, app::EditAction::Redo});
    edits.addContext(greedy);

    CHECK_FALSE(edits.canExecute(app::EditAction::Undo));
    CHECK_FALSE(edits.execute(app::EditAction::Undo, engine));
    CHECK(greedy.performed.empty());
}

TEST_CASE("The menu is told what will actually happen", "[app][edits]") {
    app::EditSystem edits;
    // Nothing to undo: the plain word, and the item greyed.
    CHECK(edits.menuLabel(app::EditAction::Undo) == "Undo");
    CHECK(edits.menuLabel(app::EditAction::Redo) == "Redo");
    CHECK_FALSE(edits.canExecute(app::EditAction::Undo));

    ui::EditCommand command("Move 3 objects");
    command.params.push_back(ui::ParamChange{"nodes/a/position", {0.0f}, {1.0f}});
    edits.history().push(std::move(command));

    // Now it names the command, so the menu says what Cmd+Z will take back.
    CHECK(edits.menuLabel(app::EditAction::Undo) == "Undo Move 3 objects");
    CHECK(edits.canExecute(app::EditAction::Undo));
    CHECK(edits.menuLabel(app::EditAction::Redo) == "Redo"); // nothing redoable yet

    // And every action has a name and a shortcut, so a new one cannot be added to the enum and
    // reach the menu as a blank.
    for (const app::EditAction action : app::editActions()) {
        INFO("action " << static_cast<int>(action));
        CHECK(std::string(app::editActionName(action)).size() > 0);
        CHECK(std::string(app::editActionShortcut(action)).size() > 0);
    }
}

TEST_CASE("History is global, so it survives moving between editors", "[app][edits]") {
    // The property that distinguishes this from a stack per editor. Three edits from two editors,
    // interleaved; undo takes them back newest first regardless of which editor made them, because
    // the user knows only that Cmd+Z takes back the last thing they did.
    app::Engine engine(app::EngineMode::Offline);
    app::EditSystem edits;

    const auto record = [&edits](const char* label) {
        ui::EditCommand command(label);
        command.params.push_back(ui::ParamChange{"nodes/a/position", {0.0f}, {1.0f}});
        edits.history().push(std::move(command));
    };
    record("Move Alien");    // world
    record("Add Marker");    // timeline
    record("Rotate Alien");  // world again

    CHECK(edits.menuLabel(app::EditAction::Undo) == "Undo Rotate Alien");
    CHECK(edits.execute(app::EditAction::Undo, engine));
    CHECK(edits.menuLabel(app::EditAction::Undo) == "Undo Add Marker");
    CHECK(edits.execute(app::EditAction::Undo, engine));
    CHECK(edits.menuLabel(app::EditAction::Undo) == "Undo Move Alien");
    CHECK(edits.execute(app::EditAction::Undo, engine));
    CHECK_FALSE(edits.canExecute(app::EditAction::Undo));

    // And forward again, in order.
    CHECK(edits.menuLabel(app::EditAction::Redo) == "Redo Move Alien");
    CHECK(edits.execute(app::EditAction::Redo, engine));
    CHECK(edits.menuLabel(app::EditAction::Redo) == "Redo Add Marker");
}

TEST_CASE("An undo hands the selection back to the editors", "[app][edits]") {
    // Undoing a delete that gave back five objects and left nothing selected is the case this
    // exists for: the objects are there and the user cannot tell which ones returned.
    app::Engine engine(app::EngineMode::Offline);
    app::EditSystem edits;
    FakeContext world("World");
    edits.addContext(world);

    ui::EditCommand command("Delete 2 objects");
    command.params.push_back(ui::ParamChange{"nodes/a/position", {0.0f}, {1.0f}});
    command.selectionBefore = {"rock", "fern"};
    edits.history().push(std::move(command));

    REQUIRE(edits.execute(app::EditAction::Undo, engine));
    REQUIRE(world.restored.size() == 1);
    CHECK(world.restored[0] == std::vector<std::string>{"rock", "fern"});
}

TEST_CASE("The project is dirty when it differs from what was saved", "[app][edits][revisions]") {
    // ADR-2154: the edit history bumps the engine's project revisions, and an undo back to the saved
    // state is clean again -- compared by the history's state identity rather than its depth, so a
    // re-edit after an undo is dirty even though the count agrees (see EditHistory::stateId).
    app::Engine engine(app::EngineMode::Offline);
    // A composition: an undo with none to edit reports a problem, and an undo that could not apply is
    // not trusted to land on a known state.
    REQUIRE(engine.loadFile(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json")
                .has_value());
    engine.markProjectSaved(); // a document to lose: before one, nothing is ever dirty
    app::EditSystem edits;
    edits.attach(&engine);
    // A real parameter, so an undo applies cleanly: an undo that could not apply is not trusted to
    // land on a known state.
    const std::string path = "scene/volumeDensity";
    REQUIRE(engine.params().find(path) != nullptr);
    const float origin = engine.params().find(path)->baseComponent(0);
    float current = origin;
    const auto edit = [&](const char* label, float to) {
        ui::EditCommand command(label);
        engine.params().find(path)->setBaseComponent(0, to);
        command.params.push_back(ui::ParamChange{path, {current}, {to}});
        current = to;
        edits.history().push(std::move(command));
    };
    const auto dirty = [&engine] { return engine.revisions().dirty(); };

    CHECK_FALSE(dirty());
    edit("Create Alien", origin + 1.0f);
    CHECK(dirty());

    engine.markProjectSaved();
    CHECK_FALSE(dirty());

    SECTION("undoing back to the saved state is clean again") {
        edit("Move Alien", origin + 2.0f);
        CHECK(dirty());
        REQUIRE(edits.execute(app::EditAction::Undo, engine));
        CHECK_FALSE(dirty());
        // ...and redo is the unsaved state again.
        REQUIRE(edits.execute(app::EditAction::Redo, engine));
        CHECK(dirty());
    }

    SECTION("undoing past the saved state is dirty") {
        REQUIRE(edits.execute(app::EditAction::Undo, engine));
        CHECK(dirty());
        REQUIRE(edits.execute(app::EditAction::Redo, engine));
        CHECK_FALSE(dirty());
    }

    SECTION("a different edit at the saved depth is dirty") {
        // The case depth cannot answer. Edit, undo, edit again: one command deep either way, and
        // the second one is not the document that was saved.
        edit("Move Alien", origin + 2.0f);
        REQUIRE(edits.execute(app::EditAction::Undo, engine));
        REQUIRE_FALSE(dirty());
        edit("Move Alien Again", origin + 7.0f);
        CHECK(dirty());
    }

    SECTION("a change outside the history is not undone by an undo") {
        // A Session call (a save is not one) that the history did not record: undoing the history's
        // own edit must not call the project clean, because that change is still there.
        edit("Move Alien", origin + 2.0f);
        engine.bumpProjectRevision();
        REQUIRE(edits.execute(app::EditAction::Undo, engine));
        CHECK(dirty());
    }

    SECTION("a project boundary clears the history and changes no revision") {
        edit("Move Alien", origin + 2.0f);
        CHECK(dirty());
        engine.newProject(); // the load resets the revisions...
        edits.clearHistory(); // ...and the history goes with the old document
        CHECK_FALSE(dirty());
        CHECK_FALSE(edits.canExecute(app::EditAction::Undo));
        CHECK_FALSE(edits.canExecute(app::EditAction::Redo));
    }
}

TEST_CASE("An unattached edit system bumps nothing", "[app][edits][revisions]") {
    // The tests above that only check dispatch construct one with no engine; so does nothing in the
    // application, which attaches its own at start-up.
    app::Engine engine(app::EngineMode::Offline);
    engine.markProjectSaved();
    app::EditSystem edits;
    ui::EditCommand command("Move");
    command.params.push_back(ui::ParamChange{"nodes/a/position", {0.0f}, {1.0f}});
    edits.history().push(std::move(command));
    CHECK_FALSE(engine.revisions().dirty());
}

TEST_CASE("The clipboard carries what it holds, not just bytes", "[app][edits]") {
    app::EditSystem edits;
    CHECK(edits.clipboard().empty());
    CHECK_FALSE(edits.clipboard().holds("world/nodes"));

    app::ClipboardPayload payload;
    payload.type = "world/nodes";
    payload.source = "World";
    payload.count = 3;
    payload.data = std::make_shared<const std::vector<int>>(std::vector<int>{1, 2, 3});
    edits.clipboard().set(std::move(payload));

    CHECK_FALSE(edits.clipboard().empty());
    CHECK(edits.clipboard().holds("world/nodes"));
    // A context asks before offering Paste, so a timeline never offers to paste a tree.
    CHECK_FALSE(edits.clipboard().holds("timeline/items"));
    CHECK(edits.clipboard().payload().version == 1);
    CHECK(edits.clipboard().payload().count == 3);
    // Read back as what the type says, and null for anything else -- a caller cannot reinterpret a
    // timeline's payload as a tree by asking confidently.
    CHECK(edits.clipboard().payload().as<std::vector<int>>("world/nodes") != nullptr);
    CHECK(edits.clipboard().payload().as<std::vector<int>>("timeline/items") == nullptr);

    edits.clipboard().clear();
    CHECK(edits.clipboard().empty());
    CHECK_FALSE(edits.clipboard().holds("world/nodes"));
}

// ---- the AI transaction bridge (ADR-101) --------------------------------------------------------

namespace {

// Stands in for the snapshot sink that sits underneath. Records what it was told so the test can
// check that the promise it makes -- rollback -- is still being made.
class FakeFallback : public ai::TransactionSink {
public:
    void begin(const std::string& label) override { began.push_back(label); }
    void commit(const std::string& label) override { committed.push_back(label); }
    void abort() override { ++aborts; }
    [[nodiscard]] bool available() const override { return ok; }
    [[nodiscard]] std::string_view kind() const override { return "fake"; }

    bool ok = true;
    std::vector<std::string> began;
    std::vector<std::string> committed;
    int aborts = 0;
};

} // namespace

TEST_CASE("An assistant's task becomes one entry in the history", "[app][edits][ai]") {
    // Before this, a task that succeeded left nothing in the history: it was backed by a snapshot
    // that only a failure ever used. "The assistant moved my camera" could not be taken back the
    // way every other edit can.
    app::Engine engine(app::EngineMode::Offline);
    app::EditSystem edits;
    FakeFallback fallback;
    app::EditHistoryTransactionSink sink(engine, edits, fallback);
    // `applyEdit` refuses a session with no composition, so an undo here would report success and
    // do nothing -- which is how the missing warning above was found.
    engine.newComposition();

    // Something for the task to change. Registered before `begin`, so there is a "before" for it.
    params::IParameter& gain =
        engine.params().add(params::ParamDesc<float>{.path = "test/gain", .defaultValue = 1.0f,
                                                     .hardMin = 0.0f, .hardMax = 10.0f});

    SECTION("a task that changes parameters is one undoable command") {
        sink.begin("Make it night");
        // Several writes, the way a task makes them.
        gain.setBaseComponent(0, 2.0f);
        gain.setBaseComponent(0, 3.0f);
        gain.setBaseComponent(0, 4.0f);
        sink.commit("Make it night");

        // One entry, named for the task rather than for any of its writes.
        REQUIRE(edits.history().undoSize() == 1);
        CHECK(edits.history().undoLabel() == "Make it night");
        CHECK(edits.canExecute(app::EditAction::Undo));

        // And undoing it returns the value it had before the task, not the one before the last write.
        REQUIRE(edits.execute(app::EditAction::Undo, engine));
        CHECK(gain.baseComponent(0) == 1.0f);
        REQUIRE(edits.execute(app::EditAction::Redo, engine));
        CHECK(gain.baseComponent(0) == 4.0f);
    }

    SECTION("a task that changed nothing leaves no entry") {
        // An entry saying "Describe the scene" that undoes nothing is a history nobody can read.
        sink.begin("Describe the scene");
        sink.commit("Describe the scene");
        CHECK(edits.history().undoSize() == 0);
        CHECK_FALSE(edits.canExecute(app::EditAction::Undo));
    }

    SECTION("an aborted task leaves no entry") {
        // It did not happen. An entry for it would offer to undo an edit the user never saw.
        sink.begin("A task that fails");
        gain.setBaseComponent(0, 9.0f);
        sink.abort();
        CHECK(edits.history().undoSize() == 0);
        CHECK(fallback.aborts == 1); // and the snapshot underneath is what put the document back
    }

    SECTION("the snapshot underneath still gets its calls") {
        // This sink makes a task undoable; the snapshot makes it abortable. Different promises, and
        // dropping the second while adding the first would be a quiet loss of rollback.
        sink.begin("Something");
        gain.setBaseComponent(0, 5.0f);
        sink.commit("Something");
        CHECK(fallback.began == std::vector<std::string>{"Something"});
        CHECK(fallback.committed == std::vector<std::string>{"Something"});
    }

    SECTION("availability is the fallback's answer, since it is what can roll back") {
        CHECK(sink.available());
        fallback.ok = false;
        CHECK_FALSE(sink.available());
    }
}

TEST_CASE("Undoing an assistant iteration restores the values, is logged and named, and moves the revision",
          "[app][edits][ai]") {
    app::Engine engine(app::EngineMode::Offline);
    app::EditSystem edits;
    FakeFallback fallback;
    app::EditHistoryTransactionSink sink(engine, edits, fallback);
    engine.newComposition();
    edits.attach(&engine);
    params::IParameter& fog =
        engine.params().add(params::ParamDesc<float>{.path = "test/fog", .defaultValue = 0.1f, .hardMin = 0.0f, .hardMax = 1.0f});
    params::IParameter& sky =
        engine.params().add(params::ParamDesc<float>{.path = "test/sky", .defaultValue = 0.2f, .hardMin = 0.0f, .hardMax = 1.0f});
    const std::string request =
        "Make the scene much warmer: change the sky, the fog colour and the lights, one at a time, and explain each";

    sink.begin(request);
    fog.setBaseComponent(0, 0.7f);
    sky.setBaseComponent(0, 0.9f);
    sink.commit(request);
    const std::uint64_t state = edits.history().stateId();
    const std::uint64_t revisionAfterTask = engine.revisions().project;
    REQUIRE(edits.history().undoSize() == 1);
    CHECK_FALSE(edits.history().isUndone(state));

    // The Create view names it by its number once it knows it.
    REQUIRE(edits.history().relabel(state, "Iteration 3: " + request));
    const std::string menu = edits.menuLabel(app::EditAction::Undo);
    CHECK(menu.rfind("Undo Iteration 3: Make the scene", 0) == 0);
    CHECK(menu.size() < 70); // a long request is cut for the menu, the history keeps it whole
    CHECK(edits.history().undoLabel() == "Iteration 3: " + request);

    REQUIRE(edits.execute(app::EditAction::Undo, engine));
    CHECK(fog.baseComponent(0) == 0.1f); // both parameters back to the pre-iteration values
    CHECK(sky.baseComponent(0) == 0.2f);
    CHECK(edits.lastReplayNote() == "undo: Iteration 3: " + request); // the one info line, naming what was undone
    CHECK(edits.history().isUndone(state));
    CHECK(engine.revisions().project != revisionAfterTask); // viewport and inspector key off the revision
    CHECK(edits.menuLabel(app::EditAction::Redo).rfind("Redo Iteration 3", 0) == 0);

    REQUIRE(edits.execute(app::EditAction::Redo, engine));
    CHECK(fog.baseComponent(0) == 0.7f);
    CHECK_FALSE(edits.history().isUndone(state));
    CHECK(edits.lastReplayNote().rfind("redo: Iteration 3", 0) == 0);
}

TEST_CASE("Jumping to a point in the history is the steps you would have taken", "[app][edits]") {
    app::Engine engine(app::EngineMode::Offline);
    engine.newComposition();
    app::EditSystem edits;
    auto& gain = engine.params().add(params::ParamDesc<float>{
        .path = "test/gain", .defaultValue = 0.0f, .hardMin = 0.0f, .hardMax = 100.0f});

    const auto edit = [&](const char* label, float from, float to) {
        ui::EditCommand command(label);
        command.params.push_back(ui::ParamChange{"test/gain", {from}, {to}});
        edits.history().push(std::move(command));
        gain.setBaseComponent(0, to);
    };
    edit("A", 0.0f, 1.0f);
    edit("B", 1.0f, 2.0f);
    edit("C", 2.0f, 3.0f);
    REQUIRE(edits.history().undoSize() == 3);

    SECTION("back to a chosen point, and forward again") {
        CHECK(edits.jumpTo(1, engine) == 2); // two undos
        CHECK(edits.history().undoSize() == 1);
        CHECK(gain.baseComponent(0) == 1.0f);
        CHECK(edits.history().undoLabel() == "A");

        CHECK(edits.jumpTo(3, engine) == 2); // two redos
        CHECK(gain.baseComponent(0) == 3.0f);
        CHECK(edits.history().undoLabel() == "C");
    }

    SECTION("all the way back") {
        CHECK(edits.jumpTo(0, engine) == 3);
        CHECK_FALSE(edits.canExecute(app::EditAction::Undo));
        CHECK(gain.baseComponent(0) == 0.0f);
    }

    SECTION("jumping where you already are does nothing") {
        CHECK(edits.jumpTo(3, engine) == 0);
        CHECK(gain.baseComponent(0) == 3.0f);
    }

    SECTION("past the end is clamped rather than refused") {
        CHECK(edits.jumpTo(99, engine) == 0); // already at the newest
        edits.jumpTo(1, engine);
        CHECK(edits.jumpTo(99, engine) == 2); // as far forward as there is
        CHECK(gain.baseComponent(0) == 3.0f);
    }

    SECTION("editing after a jump discards what was ahead") {
        // The standard rule, and it needs no special handling here precisely because a jump is made
        // of ordinary undos: the next push clears the redo stack the way it always does.
        edits.jumpTo(1, engine);
        REQUIRE(edits.history().redoSize() == 2);
        edit("D", 1.0f, 9.0f);
        CHECK(edits.history().redoSize() == 0);
        CHECK(edits.history().undoSize() == 2);
        CHECK(edits.history().undoLabel() == "D");
    }
}

TEST_CASE("The write gate refuses every action that writes, and only those (C1, the one-writer guard)",
          "[app][edits][writer]") {
    app::Engine engine(app::EngineMode::Offline);
    app::EditSystem edits;
    FakeContext editor("World", {app::EditAction::Delete, app::EditAction::Cut, app::EditAction::Paste,
                                 app::EditAction::Duplicate, app::EditAction::Copy, app::EditAction::SelectAll,
                                 app::EditAction::SelectNone});
    edits.addContext(editor);
    ui::EditCommand command("Move 3 objects");
    command.params.push_back(ui::ParamChange{"nodes/a/position", {0.0f}, {1.0f}});
    edits.history().push(std::move(command));

    std::string reason; // empty: nobody holds the writer
    edits.setWriteGate([&] { return reason; });
    CHECK(edits.writeRefusal().empty());
    CHECK(edits.execute(app::EditAction::Delete, engine)); // idle: free
    CHECK(edits.refusedWrites() == 0);

    reason = "Claude is working. Press Stop in Create to edit.";
    CHECK(edits.writeRefusal() == reason);
    for (const app::EditAction a : {app::EditAction::Undo, app::EditAction::Redo, app::EditAction::Cut,
                                    app::EditAction::Paste, app::EditAction::Duplicate, app::EditAction::Delete}) {
        INFO(app::editActionName(a));
        CHECK(app::EditSystem::writesProject(a));
        CHECK_FALSE(edits.execute(a, engine));
    }
    CHECK(edits.refusedWrites() == 6);
    CHECK(edits.history().canUndo()); // the undo did not run
    CHECK(edits.jumpTo(0, engine) == 0); // a jump is built from undo, so it is refused too
    editor.performed.clear();
    for (const app::EditAction a : {app::EditAction::Copy, app::EditAction::SelectAll, app::EditAction::SelectNone}) {
        INFO(app::editActionName(a));
        CHECK_FALSE(app::EditSystem::writesProject(a));
        CHECK(edits.execute(a, engine)); // reading and selecting stay allowed
    }
    CHECK(editor.performed.size() == 3);

    reason.clear(); // the task ended, or Stop rolled it back
    CHECK(edits.execute(app::EditAction::Undo, engine));
    CHECK_FALSE(edits.history().canUndo());
}
