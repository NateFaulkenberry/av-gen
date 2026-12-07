// The Create live harness (ADR-2360, amendment "live"): drives Create on the REAL Claude Code, the way Studio does, with no
// person in the loop, and records what the thread would have shown and when.
//
// Hidden (`[.create-live]`), because it spends the person's Claude usage. It is opt-in twice: the tag, and
// AVGEN_CREATE_LIVE=<scenario.json>. The scenario:
//
//   { "label": "multi-change",
//     "project": "<abs path>/cel-dream.json",     a COPY: the harness changes it (the journal, the transcript key)
//     "out": "<abs folder>",                       <label>.timeline.json and <label>.summary.txt are written here
//     "prefs": "<abs folder>",                     optional: Studio's preferences folder (default: the person's own)
//     "steps": [ { "send": "text",                 the Enter path: composerSendText(draft) -> sendWithWaiting
//                  "stopAfterToolCalls": 2,        optional: press Stop (the Stop command's own call) at that many calls
//                  "undo": true,                   optional: Edit > Undo once the iteration finishes Done
//                  "maxSeconds": 240 } ] }
//
// What launches Claude Code is Studio's own path: ControlPlane::setClaude with `claude` found as Settings > Claude finds
// it, the active account's own CLAUDE_CONFIG_DIR under the preferences, the shared transcripts folder, the model, effort
// and limits from settings.json; the relay is the attach helper (`api::runAttachRelay`, what `avgen mcp --attach` runs).
// This file never opens, reads or passes a credential: Claude Code reads its own account folder.
//
// Per step the timeline holds, with seconds since Send: each state change, each new or changed thread row (what the thread
// builder returned, so what the view would draw), each tool call from the task's own steps, Stop, the end, Undo, and the
// parameters that moved (read back from the engine) after the iteration, after Stop and after Undo.

#include "ai/control_plane.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/claude_accounts.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "app/settings.hpp"
#include "ui/workspace/create_claude.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include <catch2/catch_test_macros.hpp>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <thread>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

using Snapshot = std::map<std::string, std::vector<float>>;

Snapshot snapshotOf(app::Engine& engine) {
    Snapshot s;
    for (const params::IParameter* p : engine.params().ordered()) {
        std::vector<float> v;
        for (std::size_t i = 0; i < p->componentCount(); ++i) {
            v.push_back(p->baseComponent(i));
        }
        s[p->path()] = std::move(v);
    }
    return s;
}

json diffOf(const Snapshot& a, const Snapshot& b) {
    json out = json::array();
    for (const auto& [path, value] : b) {
        const auto it = a.find(path);
        if (it == a.end() || it->second != value) {
            out.push_back(json{{"path", path}, {"was", it == a.end() ? json() : json(it->second)}, {"now", value}});
        }
    }
    return out;
}

std::string clip(const std::string& s, std::size_t n = 160) {
    std::string one = s.substr(0, s.find('\n'));
    return one.size() > n ? one.substr(0, n) + "..." : one;
}

const char* kindName(ThreadRowKind k) {
    switch (k) {
    case ThreadRowKind::Section: return "section";
    case ThreadRowKind::Person: return "person";
    case ThreadRowKind::Orchestrator: return "orchestrator";
    case ThreadRowKind::Error: return "error";
    case ThreadRowKind::Status: return "status";
    case ThreadRowKind::Waiting: return "waiting";
    case ThreadRowKind::Activity: return "step";
    case ThreadRowKind::Working: return "working";
    case ThreadRowKind::Decision: return "decision";
    case ThreadRowKind::Held: return "held";
    }
    return "?";
}

} // namespace

TEST_CASE("Create on the real Claude Code, driven without a person", "[.create-live]") {
    const char* env = std::getenv("AVGEN_CREATE_LIVE");
    if (env == nullptr || *env == '\0') {
        SKIP("set AVGEN_CREATE_LIVE=<scenario.json>");
    }
    std::ifstream in(env);
    REQUIRE(in.good());
    const json scenario = json::parse(in);
    const std::string label = scenario.value("label", "run");
    const fs::path out = scenario.at("out").get<std::string>();
    fs::create_directories(out);

    // ---- Studio's own launch setup -----------------------------------------------------------------------------
    fs::path prefs;
    if (scenario.contains("prefs")) {
        prefs = scenario["prefs"].get<std::string>();
    } else {
        const char* home = std::getenv("HOME");
        REQUIRE(home != nullptr);
        prefs = fs::path(home) / "Library" / "Application Support" / "avgen" / "avgen";
    }
    auto loaded = app::AppSettings::load(app::AppSettings::pathIn(prefs));
    REQUIRE(loaded);
    const app::claude::ClaudeSettings& c = loaded->claude;
    REQUIRE_FALSE(c.activeAccount.empty());
    REQUIRE(c.find(c.activeAccount) != nullptr);
    ai::ClaudeSetup setup;
    const char* path = std::getenv("PATH");
    const char* home = std::getenv("HOME");
    setup.executable = app::claude::locateClaude(c.executable, path != nullptr ? path : "",
                                            home != nullptr ? fs::path(home) : fs::path{})
                           .path;
    REQUIRE_FALSE(setup.executable.empty());
    setup.configDir = app::claude::accountDir(prefs, c.activeAccount);
    setup.account = c.activeAccount;
    setup.transcriptsDir = app::claude::transcriptsDir(prefs);
    setup.model = c.model;
    setup.effort = c.effort;

    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadProject(scenario.at("project").get<std::string>()).has_value());
    const fs::path folder = fs::path(scenario.at("project").get<std::string>()).parent_path();
    app::JobSystem jobs{2};
    ai::ControlPlane plane(engine, &jobs);
    app::EditSystem edits;
    auto sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
    plane.setTransactionSink(sink.get());
    plane.setClaude(std::move(setup));
    plane.setLimits(ai::TaskLimits{c.limits.maxIterations, c.limits.maxToolCalls, c.limits.maxSeconds});
    plane.setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
    REQUIRE(plane.configured());

    auto ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(256);
    spdlog::default_logger()->sinks().push_back(ring);

    ui::studio::StudioStore store;
    CreateModel model("live-" + label);
    model.plane = &plane;
    model.store = &store;
    ui::session::SessionInfoView info;
    info.project.state = "open";
    info.project.file = scenario.at("project").get<std::string>();
    info.project.folder = folder.string();
    info.project.writable = true;
    info.revisions = {1, 1, 1, false};
    info.apiLevel = 2;
    store.applyInfo(info);
    model.update(std::chrono::system_clock::now());

    json timeline = json::object();
    timeline["label"] = label;
    timeline["claude"] = json{{"model", c.model}, {"effort", c.effort}};
    timeline["steps"] = json::array();
    std::set<std::string> named;
    std::map<std::string, std::string> shown; // row key -> what was last recorded for it

    for (const json& stepSpec : scenario.at("steps")) {
        json step = json::object();
        const std::string draft = stepSpec.at("send").get<std::string>() + "\n"; // a draft with a trailing newline
        const std::string text = composerSendText(draft);
        const int stopAfter = stepSpec.value("stopAfterToolCalls", 0);
        const double maxSeconds = stepSpec.value("maxSeconds", 240.0);
        step["request"] = text;
        step["enterSendText"] = text;
        json events = json::array();
        const Snapshot before = snapshotOf(engine);
        {
            // What the thread already shows is the baseline, not an event of this step.
            ThreadInputs seed;
            seed.log = &model.log();
            seed.waiting = &model.waiting();
            for (const ThreadRow& r : buildThread(seed)) {
                shown[r.key] = r.kind == ThreadRowKind::Working
                                   ? "working"
                                   : std::string(r.running ? "running|" : "") + (r.failed ? "failed|" : "") +
                                         (r.undone ? "undone|" : "") + r.text + "|" + r.title;
            }
        }

        REQUIRE(sendGate(model.composerFacts(true)).enabled());
        const auto began = Clock::now();
        const auto at = [&] { return std::chrono::duration<double>(Clock::now() - began).count(); };
        REQUIRE(model.sendWithWaiting(text, std::chrono::system_clock::now()));
        events.push_back(json{{"t", at()}, {"event", "send"}});
        const auto task = model.log().newest()->task;
        REQUIRE(task != nullptr);

        ai::TaskState lastState = task->state();
        std::size_t seenActivities = 0;
        bool stopPressed = false;
        double stopAt = -1.0;
        double endedAt = -1.0;
        bool sawWorkingRow = false;
        bool stopEnabledThroughout = true;
        while (at() < maxSeconds + 30.0) {
            plane.pump();
            model.update(std::chrono::system_clock::now());
            nameIterationEdits(model.log(), edits.history(), named);
            if (const auto s = task->state(); s != lastState) {
                lastState = s;
                events.push_back(json{{"t", at()}, {"event", "state"}, {"state", ai::taskStateName(s)}});
            }
            const auto acts = task->activities();
            for (; seenActivities < acts.size(); ++seenActivities) {
                const ai::Activity& a = acts[seenActivities];
                if (a.kind == ai::ActivityKind::StateChanged) {
                    continue;
                }
                events.push_back(json{{"t", at()},
                                      {"event", "activity"},
                                      {"kind", ai::activityKindName(a.kind)},
                                      {"title", a.title},
                                      {"target", a.target},
                                      {"detail", clip(a.detail, 200)},
                                      {"success", a.success}});
            }
            ThreadInputs ti;
            ti.log = &model.log();
            ti.waiting = &model.waiting();
            for (const ThreadRow& r : buildThread(ti)) {
                if (r.kind == ThreadRowKind::Section) {
                    continue;
                }
                sawWorkingRow = sawWorkingRow || r.kind == ThreadRowKind::Working;
                const std::string sig = r.kind == ThreadRowKind::Working
                                            ? "working"
                                            : std::string(r.running ? "running|" : "") + (r.failed ? "failed|" : "") +
                                                  (r.undone ? "undone|" : "") + r.text + "|" + r.title;
                const auto prev = shown.find(r.key);
                if (prev == shown.end() || prev->second != sig) {
                    shown[r.key] = sig;
                    events.push_back(json{{"t", at()}, {"event", "thread-row"}, {"kind", kindName(r.kind)}, {"key", r.key},
                                          {"title", r.title}, {"text", clip(r.text)}, {"running", r.running},
                                          {"undone", r.undone}});
                }
            }
            if (!task->finished()) {
                stopEnabledThroughout = stopEnabledThroughout && stopGate(model.composerFacts(false)).enabled();
            }
            if (stopAfter > 0 && !stopPressed && task->toolCallsSoFar() >= stopAfter && !task->finished()) {
                REQUIRE(stopGate(model.composerFacts(false)).enabled());
                stopPressed = true;
                stopAt = at();
                plane.cancelCurrentTask(); // CreateWorkspace::stop()
                events.push_back(json{{"t", stopAt}, {"event", "stop-pressed"}, {"toolCalls", task->toolCallsSoFar()}});
            }
            if (task->finished()) {
                endedAt = at();
                events.push_back(json{{"t", endedAt}, {"event", "ended"}, {"state", ai::taskStateName(task->state())}});
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        if (!task->finished()) {
            plane.cancelCurrentTask();
            events.push_back(json{{"t", at()}, {"event", "TIMEOUT-cancelled"}});
            for (int i = 0; i < 600 && !task->finished(); ++i) {
                plane.pump();
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
        }
        // One more frame, so the thread holds the finished iteration.
        plane.pump();
        model.update(std::chrono::system_clock::now());
        nameIterationEdits(model.log(), edits.history(), named);

        const ai::TaskOutcome outcome = task->outcome();
        step["state"] = ai::taskStateName(task->state());
        step["secondsToEnd"] = endedAt;
        step["stopPressedAt"] = stopAt;
        step["secondsFromStopToEnd"] = stopPressed && endedAt >= 0 ? endedAt - stopAt : -1.0;
        step["toolCalls"] = task->toolCallsSoFar();
        step["rolledBack"] = outcome.rolledBack;
        step["error"] = outcome.error;
        step["changedTargets"] = outcome.changedTargets;
        step["sawWorkingRow"] = sawWorkingRow;
        step["stopEnabledThroughout"] = stopEnabledThroughout;
        step["parametersMovedByIteration"] = diffOf(before, snapshotOf(engine));
        step["undoEntries"] = edits.history().undoSize();
        step["undoLabel"] = edits.history().canUndo() ? edits.history().undoLabel() : std::string{};

        // The finished thread, the closing message once, and what Copy would put on the clipboard.
        ThreadInputs ti;
        ti.log = &model.log();
        ti.waiting = &model.waiting();
        const std::vector<ThreadRow> rows = buildThread(ti);
        json threadOut = json::array();
        int closingCopies = 0;
        std::string lastText;
        for (const ThreadRow& r : rows) {
            if (r.kind == ThreadRowKind::Section) {
                continue;
            }
            threadOut.push_back(json{{"kind", kindName(r.kind)}, {"title", r.title}, {"text", r.text}, {"undone", r.undone}});
            if (r.kind == ThreadRowKind::Orchestrator) {
                closingCopies += !lastText.empty() && r.text == lastText ? 1 : 0;
                lastText = r.text;
            }
        }
        step["thread"] = threadOut;
        step["duplicateOrchestratorMessages"] = closingCopies;
        bool copyOk = true;
        for (const ThreadRow& r : rows) {
            if (r.kind == ThreadRowKind::Person || r.kind == ThreadRowKind::Orchestrator) {
                copyOk = copyOk && rowCopyable(r) && rowText(r) == r.text && !r.text.empty();
            }
        }
        const std::string chat = conversationText(rows);
        step["copyVerbatim"] = copyOk;
        step["copyChatHasRequest"] = chat.find("You: " + text) != std::string::npos;

        if (stepSpec.value("undo", false)) {
            const Iteration* it = model.log().newest();
            const bool offered = undoIterationGate(it, edits.history().stateId(), edits.history().canUndo()).enabled();
            step["undoOffered"] = offered;
            const Snapshot beforeUndo = snapshotOf(engine);
            if (offered) {
                const double t0 = at();
                REQUIRE(edits.execute(app::EditAction::Undo, engine));
                events.push_back(json{{"t", at()}, {"event", "undo"}, {"note", edits.lastReplayNote()}});
                step["undoNote"] = edits.lastReplayNote();
                step["undoAppliedInSeconds"] = at() - t0;
                const Snapshot afterUndo = snapshotOf(engine);
                step["parametersStillDifferentFromBeforeAfterUndo"] = diffOf(before, afterUndo);
                step["parametersRestoredByUndo"] = diffOf(beforeUndo, afterUndo);
                json lines = json::array();
                for (const std::string& l : ring->last_formatted()) {
                    if (l.find("undo: ") != std::string::npos) {
                        lines.push_back(l.substr(0, l.find('\n')));
                    }
                }
                step["undoLogLines"] = lines;
                step["isUndoneInHistory"] = outcome.editState != 0 && edits.history().isUndone(outcome.editState);
            }
        }
        step["events"] = std::move(events);
        timeline["steps"].push_back(std::move(step));
    }

    plane.shutdown();
    {
        std::ofstream f(out / (label + ".timeline.json"));
        f << timeline.dump(2);
    }
    {
        std::ofstream f(out / (label + ".summary.txt"));
        for (const json& s : timeline["steps"]) {
            f << "request: " << clip(s["request"].get<std::string>(), 120) << "\n";
            f << "  state " << s["state"].get<std::string>() << " after " << s["secondsToEnd"] << " s, "
              << s["toolCalls"] << " tool calls, rolledBack " << s["rolledBack"] << ", undo entries " << s["undoEntries"] << "\n";
            std::vector<double> rowTimes;
            for (const json& e : s["events"]) {
                if (e["event"] == "thread-row" && e["kind"] != "working") {
                    rowTimes.push_back(e["t"].get<double>());
                }
            }
            f << "  thread events (excluding Working): " << rowTimes.size();
            if (!rowTimes.empty()) {
                f << ", first at " << rowTimes.front() << " s, last at " << rowTimes.back() << " s";
            }
            f << "\n";
            if (s["stopPressedAt"].get<double>() >= 0) {
                f << "  Stop pressed at " << s["stopPressedAt"] << " s, ended " << s["secondsFromStopToEnd"] << " s later\n";
            }
            f << "  parameters moved: " << s["parametersMovedByIteration"].size() << "\n";
            if (s.contains("undoNote")) {
                f << "  undo: " << s["undoNote"].get<std::string>() << ", restored " << s["parametersRestoredByUndo"].size()
                  << " parameters, still different from before: " << s["parametersStillDifferentFromBeforeAfterUndo"].size() << "\n";
            }
        }
    }
    SUCCEED("timeline written");
}

// Lists the parameters a project opens with (path, kind, components, base value), so a request in a scenario can be
// checked against names that exist. Hidden; AVGEN_CREATE_LIVE_PARAMS=<project.json>, AVGEN_CREATE_LIVE_PARAMS_OUT=<file>.
TEST_CASE("Create live: the parameters of a project", "[.create-live-params]") {
    const char* project = std::getenv("AVGEN_CREATE_LIVE_PARAMS");
    const char* outFile = std::getenv("AVGEN_CREATE_LIVE_PARAMS_OUT");
    if (project == nullptr || outFile == nullptr) {
        SKIP("set AVGEN_CREATE_LIVE_PARAMS and AVGEN_CREATE_LIVE_PARAMS_OUT");
    }
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadProject(project).has_value());
    json list = json::array();
    for (const params::IParameter* p : engine.params().ordered()) {
        json base = json::array();
        for (std::size_t i = 0; i < p->componentCount(); ++i) {
            base.push_back(p->baseComponent(i));
        }
        list.push_back(json{{"path", p->path()}, {"label", p->label()}, {"group", p->group()}, {"components", p->componentCount()},
                            {"base", base}});
    }
    std::ofstream(outFile) << list.dump(1);
    SUCCEED();
}
