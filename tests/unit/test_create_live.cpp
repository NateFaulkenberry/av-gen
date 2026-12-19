// ADR-2360 (amendment 2026-12-06, "live"): the Create thread shows an iteration as it happens.
//
// Part 1, the rows from a task's own steps (no process): the orchestrator's text as its own message, one compact row per
// tool call, the folded run, the closing message not repeated, the Working row, Stop's account of what it had applied.
// Part 2, through the real bridge with the fake `claude` (a scripted provider): several thread events spread over the run
// rather than one at the end, Stop after the 2nd call, Undo of a finished iteration.
// Part 3, hidden: the same flow on the REAL Claude Code, written to a timeline (tests/integration/create_live_harness.cpp).

#include "ai/agent_task.hpp"
#include "ai/control_plane.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"
#include "ui/workspace/create_claude.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <set>
#include <thread>
#include <unistd.h>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;

namespace {

ai::Activity step(ai::ActivityKind kind, std::string title, std::string detail = {}, std::string target = {},
                  bool mutates = false) {
    ai::Activity a;
    a.kind = kind;
    a.title = std::move(title);
    a.detail = std::move(detail);
    a.target = std::move(target);
    a.mutates = mutates;
    return a;
}

void call(ai::AgentTask& t, const std::string& tool, const std::string& title, const std::string& target,
          bool mutates, bool finish = true, bool ok = true) {
    t.append(step(ai::ActivityKind::ToolStarted, tool, title, target, mutates));
    if (finish) {
        auto done = step(ok ? ai::ActivityKind::ToolCompleted : ai::ActivityKind::ToolFailed, tool, "", target, mutates);
        done.success = ok;
        t.append(std::move(done));
    }
}

Iteration iterationOf(const std::shared_ptr<ai::AgentTask>& task) {
    Iteration it;
    it.id = "r/" + task->id();
    it.n = 1;
    it.request = task->prompt();
    it.task = task;
    return it;
}

std::filesystem::path scratch(const char* label) {
    const auto p = std::filesystem::temp_directory_path() / ("avgen-live-" + std::string(label) + "-" + std::to_string(::getpid()));
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}

ui::session::SessionInfoView projectIn(const std::filesystem::path& folder) {
    ui::session::SessionInfoView v;
    v.project.state = "open";
    v.project.file = (folder / "project.json").string();
    v.project.folder = folder.string();
    v.project.writable = true;
    v.revisions = {1, 1, 1, false};
    v.apiLevel = 2;
    return v;
}

} // namespace

TEST_CASE("A running iteration's thread shows its text, its calls and a Working row; the closing message is not repeated",
          "[ui][create][live]") {
    auto task = std::make_shared<ai::AgentTask>("make it warmer");
    task->setState(ai::TaskState::ExecutingTools);
    task->append(step(ai::ActivityKind::Plan, "Plan", "First the sky."));
    call(*task, "parameter.set", "Set parameter", "sky.zenith -> [1,0.5,0.3]", true);
    task->append(step(ai::ActivityKind::ModelText, "Note", "The sky is warmer. Now the fog."));
    call(*task, "parameter.read", "Read parameter", "scene/fogColor", false);
    call(*task, "parameter.set", "Set parameter", "scene/fogColor", true, /*finish=*/false);

    const Iteration it = iterationOf(task);
    const std::vector<ThreadRow> rows = liveRows(it, "");
    REQUIRE(rows.size() == 6);
    CHECK(rows[0].kind == ThreadRowKind::Orchestrator);
    CHECK(rows[0].text == "First the sky.");
    CHECK(rows[1].kind == ThreadRowKind::Activity);
    CHECK(rows[1].title == "Set parameter");
    CHECK(rows[1].text == "sky.zenith -> [1,0.5,0.3]");
    CHECK_FALSE(rows[1].running);
    CHECK(rows[2].kind == ThreadRowKind::Orchestrator);
    CHECK(rows[2].text == "The sky is warmer. Now the fog.");
    CHECK(rows[3].kind == ThreadRowKind::Activity);
    CHECK(rows[4].kind == ThreadRowKind::Activity);
    CHECK(rows[4].running);
    CHECK(rows[5].kind == ThreadRowKind::Working);
    CHECK(rows[5].text.find("Working: Set parameter: scene/fogColor") == 0);
    // Every key is unique and stable across a rebuild (the view caches heights by it).
    std::set<std::string> keys;
    for (const ThreadRow& r : rows) {
        CHECK(keys.insert(r.key).second);
    }
    const std::vector<ThreadRow> again = liveRows(it, "");
    REQUIRE(again.size() == rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        CHECK(again[i].key == rows[i].key);
    }
    // The closing message of a finished iteration is the journal's: when the last note is the same text, it stands for
    // it (in its own place) and the thread leaves the journal's copy out.
    task->append(step(ai::ActivityKind::ModelText, "Note", "All done."));
    bool shown = false;
    CHECK(liveRows(it, "All done.", &shown).size() == rows.size() + 1);
    CHECK(shown);
    CHECK(liveRows(it, "Something else.", &shown).size() == rows.size() + 1);
    CHECK_FALSE(shown);
}

TEST_CASE("A long run of calls shows the newest and folds the rest into Details", "[ui][create][live]") {
    auto task = std::make_shared<ai::AgentTask>("many");
    task->setState(ai::TaskState::WaitingForModel);
    for (int i = 0; i < 10; ++i) {
        call(*task, "parameter.read", "Read parameter", "p" + std::to_string(i), false);
    }
    const std::vector<ThreadRow> rows = liveRows(iterationOf(task), "");
    std::size_t steps = 0;
    std::size_t folds = 0;
    for (const ThreadRow& r : rows) {
        steps += r.kind == ThreadRowKind::Activity ? 1 : 0;
        folds += r.kind == ThreadRowKind::Status ? 1 : 0;
    }
    CHECK(steps == kVisibleSteps);
    CHECK(folds == 1);
    CHECK(rows.front().text == "4 earlier steps: Details > Steps");
    CHECK(rows.back().kind == ThreadRowKind::Working);
    CHECK(rows.back().text.find("Waiting for the model") != std::string::npos);
}

TEST_CASE("A stopped iteration says what it had applied and that it was rolled back", "[ui][create][live]") {
    auto task = std::make_shared<ai::AgentTask>("make it warmer");
    task->setState(ai::TaskState::ExecutingTools);
    call(*task, "scene.summary", "Read scene summary", "", false);
    call(*task, "parameter.set", "Set parameter", "sky.zenith", true);
    call(*task, "parameter.set", "Set parameter", "fog.color", true);
    task->append(step(ai::ActivityKind::TransactionRolledBack, "Rolled back", "cancelled"));
    ai::TaskOutcome o;
    o.cancelled = true;
    o.rolledBack = true;
    o.error = "cancelled";
    task->finish(o);

    Iteration it = iterationOf(task);
    REQUIRE(statusOf(it) == IterationStatus::Stopped);
    const std::vector<ThreadRow> rows = liveRows(it, "");
    REQUIRE(rows.size() == 3);
    CHECK_FALSE(rows[0].undone); // a read changed nothing
    CHECK(rows[1].undone);
    CHECK(rows[2].undone);
    bool found = false;
    for (const ThreadRow& c : systemCards(it, {})) {
        if (c.key.ends_with("/stopped")) {
            found = true;
            CHECK(c.text == "Stopped after 3 steps. It had changed Set parameter: sky.zenith; Set parameter: fog.color. "
                            "All of it was rolled back.");
        }
    }
    CHECK(found);
    // The clipboard forms carry the same words.
    const std::string chat = conversationText(liveRows(it, ""));
    CHECK(chat.find("Set parameter: sky.zenith (rolled back)") != std::string::npos);
}

TEST_CASE("A cap that ended the iteration is said in the thread, since no closing message follows", "[ui][create][live]") {
    auto task = std::make_shared<ai::AgentTask>("many changes");
    task->setState(ai::TaskState::ExecutingTools);
    ai::Activity cap = step(ai::ActivityKind::Note, "Turn budget reached", "stopped after 13 model turn(s)");
    cap.success = false;
    task->append(cap);
    ai::TaskOutcome o;
    o.success = true;
    task->finish(o);
    bool found = false;
    for (const ThreadRow& c : systemCards(iterationOf(task), {})) {
        found = found || (c.kind == ThreadRowKind::Status && c.text == "Turn budget reached: stopped after 13 model turn(s)");
    }
    CHECK(found);
}

TEST_CASE("The Send text is the draft with its trailing blanks cut; Stop is enabled through every working state",
          "[ui][create][live]") {
    CHECK(composerSendText("make it warmer\n") == "make it warmer");
    CHECK(composerSendText("two\n\nlines  \t\n") == "two\n\nlines");
    CHECK(composerSendText("  \n ").empty());
    CHECK(composerSendText("keep  inner   spaces") == "keep  inner   spaces");
    ComposerFacts f;
    f.hasPlane = true;
    f.configured = true;
    f.projectOpen = true;
    f.hasText = true;
    CHECK(sendGate(f).enabled());
    CHECK(sendAction(f) == SendAction::Start);
    f.taskRunning = true;
    CHECK(sendAction(f) == SendAction::Queue);
    CHECK(stopGate(f).enabled());
    // Copy is the row's words, verbatim.
    ThreadRow r;
    r.kind = ThreadRowKind::Orchestrator;
    r.text = "I changed the **sky**.\n- one";
    CHECK(rowCopyable(r));
    CHECK(rowText(r) == r.text);
}

// ---- through the bridge, with the fake `claude` -----------------------------------------------------------------

namespace {

struct Bridge {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane{engine, &jobs};
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    ui::studio::StudioStore store;
    CreateModel model{"live"};
    std::filesystem::path folder = scratch("bridge");
    std::set<std::string> named;

    Bridge() {
        REQUIRE(engine.loadComposition(std::filesystem::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json")
                    .has_value());
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        rig.apply(plane, "acc-live");
        model.plane = &plane;
        model.store = &store;
        store.applyInfo(projectIn(folder));
        model.update(std::chrono::system_clock::now());
    }
    ~Bridge() {
        plane.shutdown();
        std::filesystem::remove_all(folder);
    }
    double param(const char* path) { return static_cast<double>(engine.params().find(path)->baseComponent(0)); }

    std::vector<ThreadRow> thread() {
        ThreadInputs in;
        in.log = &model.log();
        in.waiting = &model.waiting();
        return buildThread(in);
    }
    // One frame: the model's update and the plane's pump, as Studio's loop does.
    void frame() {
        plane.pump();
        model.update(std::chrono::system_clock::now());
        nameIterationEdits(model.log(), edits.history(), named);
    }
};

std::string signature(const std::vector<ThreadRow>& rows) {
    std::string s;
    for (const ThreadRow& r : rows) {
        if (r.kind == ThreadRowKind::Activity || r.kind == ThreadRowKind::Orchestrator || r.kind == ThreadRowKind::Status) {
            s += r.key + (r.running ? "*" : "") + "|";
        }
    }
    return s;
}

fake::Turn turn(std::string text, const char* id, double value, int delayMs) {
    return fake::Turn{std::move(text),
                      {fake::Call{id, "parameter.set", json{{"path", "scene/volumeDensity"}, {"value", value}}}},
                      {},
                      json{{"delayMs", delayMs}}};
}

} // namespace

TEST_CASE("Create thread: a multi-change iteration shows several events over the run, not one at the end",
          "[ui][create][live][integration]") {
    Bridge b;
    b.rig.script(std::vector<fake::Turn>{
        turn("Sky first.", "c1", 0.02, 250),
        turn("Now the fog.", "c2", 0.03, 250),
        turn("Then the light.", "c3", 0.04, 250),
        fake::Turn{"Changed the sky, the fog and the light.", {}, {}, json{{"delayMs", 250}}},
    });
    const auto began = std::chrono::steady_clock::now();
    REQUIRE(b.model.submit("make it warmer, one change at a time", std::chrono::system_clock::now()));
    const auto task = b.model.log().newest()->task;
    std::string last;
    std::vector<double> changes; // seconds, each time the visible events changed
    std::size_t maxRows = 0;
    bool sawWorking = false;
    while (!task->finished() && std::chrono::steady_clock::now() - began < std::chrono::seconds{30}) {
        b.frame();
        const auto rows = b.thread();
        for (const ThreadRow& r : rows) {
            sawWorking = sawWorking || r.kind == ThreadRowKind::Working;
        }
        if (const std::string sig = signature(rows); sig != last) {
            last = sig;
            changes.push_back(std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
            maxRows = std::max(maxRows, rows.size());
        }
        // Stop is available at every moment of the run.
        // (the task may end between the loop test and here; `finished` only ever goes one way)
        CHECK((stopGate(b.model.composerFacts(false)).enabled() || task->finished()));
        std::this_thread::sleep_for(std::chrono::milliseconds{15});
    }
    b.frame();
    REQUIRE(task->state() == ai::TaskState::Completed);
    CHECK(sawWorking);
    // Text and call rows appeared one after another while it ran: at least 6 changes (3 texts, 3 calls, in/out of running),
    // the first well before the end.
    REQUIRE(changes.size() >= 6);
    const double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    CHECK(changes.front() < total * 0.6);
    CHECK(changes[changes.size() / 2] < total * 0.9);

    // The finished thread: three texts and three calls, the closing message once, no Working row.
    const auto rows = b.thread();
    int closing = 0;
    int calls = 0;
    for (const ThreadRow& r : rows) {
        closing += r.kind == ThreadRowKind::Orchestrator && r.text == "Changed the sky, the fog and the light." ? 1 : 0;
        calls += r.kind == ThreadRowKind::Activity ? 1 : 0;
        CHECK(r.kind != ThreadRowKind::Working);
    }
    CHECK(closing == 1);
    CHECK(calls == 3);
    // One iteration, one undo entry, named by its number; one undo restores the value.
    CHECK(b.edits.history().undoSize() == 1);
    CHECK(b.edits.history().undoLabel() == "Iteration 1: make it warmer, one change at a time");
    CHECK(b.param("scene/volumeDensity") == Catch::Approx(0.04));
    REQUIRE(b.edits.execute(app::EditAction::Undo, b.engine));
    CHECK(b.param("scene/volumeDensity") != Catch::Approx(0.04));
    CHECK(b.edits.lastReplayNote() == "undo: Iteration 1: make it warmer, one change at a time");
}

TEST_CASE("Create thread: Stop after the second call ends the task, rolls back and says what had been applied",
          "[ui][create][live][integration]") {
    Bridge b;
    const double before = b.param("scene/volumeDensity");
    b.rig.script(std::vector<fake::Turn>{
        turn("Sky first.", "c1", 0.02, 100),
        turn("Now the fog.", "c2", 0.03, 100),
        turn("Then the light.", "c3", 0.04, 4000),
        fake::Turn{"Never reached.", {}, {}, json{{"delayMs", 100}}},
    });
    REQUIRE(b.model.submit("make it warmer", std::chrono::system_clock::now()));
    const auto task = b.model.log().newest()->task;
    const auto began = std::chrono::steady_clock::now();
    while (task->toolCallsSoFar() < 2 && std::chrono::steady_clock::now() - began < std::chrono::seconds{20}) {
        b.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    REQUIRE(task->toolCallsSoFar() == 2);
    REQUIRE(stopGate(b.model.composerFacts(false)).enabled());
    const auto stopped = std::chrono::steady_clock::now();
    b.plane.cancelCurrentTask(); // what the Stop button runs
    while (!task->finished() && std::chrono::steady_clock::now() - stopped < std::chrono::seconds{15}) {
        b.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - stopped).count();
    REQUIRE(task->finished());
    CHECK(took < 6.0);
    b.frame();
    CHECK(b.param("scene/volumeDensity") == before);
    CHECK(b.edits.history().undoSize() == 0); // nothing was recorded: the iteration never committed
    const auto rows = b.thread();
    int calls = 0;
    int undone = 0;
    std::string stoppedCard;
    for (const ThreadRow& r : rows) {
        calls += r.kind == ThreadRowKind::Activity ? 1 : 0;
        undone += r.undone ? 1 : 0;
        if (r.kind == ThreadRowKind::Status && r.text.starts_with("Stopped")) {
            stoppedCard = r.text;
        }
    }
    CHECK(calls == 2);
    CHECK(undone == 2);
    CHECK(stoppedCard.find("Stopped after 2 steps.") == 0);
    CHECK(stoppedCard.find("All of it was rolled back.") != std::string::npos);
}

TEST_CASE("A refused dry run is no error card in the chat; a refused real call still is; both stay in the steps",
          "[ui][create][live][dryrun]") {
    // The owner's session: an agent checking document.patch edits with dryRun filled the chat with red cards.
    app::Engine engine(app::EngineMode::Offline);
    ai::ControlPlane plane(engine, nullptr);
    auto task = std::make_shared<ai::AgentTask>("make a forest");
    task->setState(ai::TaskState::ExecutingTools);
    plane.runner().begin(task);
    const api::AttachCallHook hook = plane.runner().hook();
    const auto through = [&](const std::string& role, const std::string& tool, json args) {
        std::atomic<bool> answered{false};
        json envelope;
        hook(api::AttachCall{role, json(1), tool, std::move(args), "", ai::CancelToken{}}, [&](json e) {
            envelope = std::move(e);
            answered = true;
        });
        for (int i = 0; i < 2000 && !answered; ++i) {
            plane.session().pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        REQUIRE(answered);
        return envelope;
    };
    const json badPatch = json::array({{{"op", "add"}, {"path", "/nodes/-/procedural/material/bogus"}, {"value", 1}}});
    // As the engine agent sent them: a dry run of a patch the engine refuses, twice.
    for (int i = 0; i < 2; ++i) {
        const json e = through("engine", "document.patch", json{{"document", "scene"}, {"patch", badPatch}, {"dryRun", true}});
        REQUIRE(e.at("success") == false);
    }
    Iteration it = iterationOf(task);
    for (const ThreadRow& c : systemCards(it, {})) {
        INFO(c.title << ": " << c.text);
        CHECK(c.kind != ThreadRowKind::Error);
        CHECK(c.text != "Recovered.");
    }
    // Still in the steps, as failed steps.
    std::size_t failedSteps = 0;
    for (const ai::Activity& a : task->activities()) {
        failedSteps += a.kind == ai::ActivityKind::ToolFailed && a.title == "document.patch" ? 1 : 0;
    }
    CHECK(failedSteps == 2);
    std::size_t stepRows = 0;
    for (const ThreadRow& r : liveRows(it, "")) {
        stepRows += r.kind == ThreadRowKind::Activity || r.kind == ThreadRowKind::Delegation ? 1 : 0;
    }
    CHECK(stepRows >= 1);

    // The same patch for real: refused, and a card.
    const json real = through("engine", "document.patch", json{{"document", "scene"}, {"patch", badPatch}});
    REQUIRE(real.at("success") == false);
    std::size_t errors = 0;
    for (const ThreadRow& c : systemCards(iterationOf(task), {})) {
        errors += c.kind == ThreadRowKind::Error ? 1 : 0;
    }
    CHECK(errors == 1);
}
