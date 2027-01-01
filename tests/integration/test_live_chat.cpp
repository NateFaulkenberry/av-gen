// ADR-3272: the conversation goes on while a request runs. Through the real bridge with the fake `claude`
// (tests/tools/fake_claude.cpp), which plays Claude Code's background agents, its notices and its lines about messages.
//
// Every test sends the way Create does and reads what Claude Code was really given (the fake's log), so "read once" is
// counted there and not taken from Studio's own books.

#include "ai/control_plane.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "app/workspace_journal.hpp"
#include "assets/image.hpp"
#include "integration/fake_claude_rig.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"
#include "ui/workspace/drawing_export.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <csignal>
#include <filesystem>
#include <functional>
#include <thread>

#include <unistd.h>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

json call(const std::string& id, const std::string& tool, json args) {
    return json{{"id", id}, {"name", tool}, {"arguments", std::move(args)}};
}
json makes(const std::string& id, const std::string& node) {
    return call(id, "scene.create_node", json{{"name", node}, {"kind", "group"}});
}
json agent(const std::string& id, const std::string& role, json calls, int delayMs) {
    return json{{"id", id},           {"agent", role}, {"description", role + " work"}, {"toolCalls", std::move(calls)},
                {"text", role + " done"}, {"delayMs", delayMs}};
}
json said(const std::string& text) { return json{{"text", text}}; }

struct Studio {
    fs::path folder;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane{engine, &jobs};
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    ui::studio::StudioStore store;
    CreateModel model{"chat"};

    Studio() {
        static int n = 0;
        folder = fs::temp_directory_path() / ("avgen-livechat-" + std::to_string(::getpid()) + "-" + std::to_string(n++));
        fs::remove_all(folder);
        fs::create_directories(folder);
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        rig.apply(plane, "acc-chat");
        model.plane = &plane;
        model.store = &store;
        ui::session::SessionInfoView v;
        v.project.state = "open";
        v.project.file = (folder / "project.json").string();
        v.project.folder = folder.string();
        v.project.writable = true;
        v.revisions = {1, 1, 1, false};
        v.apiLevel = 2;
        store.applyInfo(v);
        frame();
    }
    ~Studio() {
        plane.shutdown();
        std::error_code ec;
        fs::remove_all(folder, ec);
    }
    void frame() {
        plane.pump();
        model.update(std::chrono::system_clock::now());
    }
    bool until(const std::function<bool()>& condition, double seconds = 60.0) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!condition()) {
            if (std::chrono::steady_clock::now() > deadline) {
                std::string trail;
                if (const auto t = plane.currentTask()) {
                    trail = std::string(ai::taskStateName(t->state())) + ": ";
                    for (const ai::Activity& a : t->activities()) {
                        trail += std::string(ai::activityKindName(a.kind)) + " " + a.title + " [" + a.detail.substr(0, 80) + "] | ";
                    }
                }
                UNSCOPED_INFO(trail);
                return false;
            }
            frame();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        frame();
        return true;
    }
    std::shared_ptr<ai::AgentTask> start(const std::string& words) {
        REQUIRE(model.submit(words, std::chrono::system_clock::now()));
        return plane.currentTask();
    }
    // What Send does while an iteration runs.
    void say(const std::string& words) {
        model.queue(words);
        frame();
    }
    bool working(std::size_t agents) {
        std::size_t running = 0;
        for (const ai::Delegation& d : plane.delegations()) {
            running += d.state == ai::Delegation::State::Running ? 1 : 0;
        }
        return running == agents;
    }
    // How often Claude Code read `words`, and the record of the last time.
    int reads(const std::string& words, json* last = nullptr) const {
        int n = 0;
        for (const json& r : rig.records("user")) {
            if (r.value("text", "").find(words) != std::string::npos) {
                ++n;
                if (last != nullptr) {
                    *last = r;
                }
            }
        }
        return n;
    }
    bool nodeExists(const std::string& name) { return plane.session().call("scene.get_node", json{{"name", name}}).success; }
    std::vector<ThreadRow> thread() const {
        ThreadInputs in;
        in.log = &model.log();
        in.waiting = &model.waiting();
        in.notes = &model.notes().all();
        return buildThread(in);
    }
    // The rows a person reads as conversation, in order: "You: ...", "Orchestrator: ...".
    static std::vector<std::string> talk(const std::vector<ThreadRow>& rows) {
        std::vector<std::string> out;
        for (const ThreadRow& r : rows) {
            if (r.kind == ThreadRowKind::Person) {
                out.push_back("You: " + r.text);
            } else if (r.kind == ThreadRowKind::Orchestrator) {
                out.push_back("Orchestrator: " + r.text);
            }
        }
        return out;
    }
};

} // namespace

TEST_CASE("A question sent while an agent works is answered before the agent ends, inside the same request",
          "[integration][ai][claude][livechat][adr3272]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "The engine agent builds it."},
                                                      {"delegations", json::array({agent("toolu_E", "engine",
                                                                                         json::array({makes("e1", "boulder")}), 4000)})}},
                                                 said("The boulder is there.")})},
                          {"onMessage", json::array({json{{"contains", "how is it going"},
                                                          {"turns", json::array({said("It is still building.")})}}})}});
    const auto task = s.start("add a boulder");
    REQUIRE(s.until([&] { return s.working(1) && !s.rig.records("agent-relay").empty(); }));
    s.say("how is it going?");
    REQUIRE(s.until([&] { return s.reads("how is it going") == 1 || task->finished(); }));
    json when;
    REQUIRE(s.reads("how is it going", &when) == 1);
    CHECK(when.value("agents", 0) == 1); // Claude Code read it while the agent worked
    CHECK_FALSE(task->finished());
    REQUIRE(s.until([&] {
        const auto t = Studio::talk(s.thread());
        return std::find(t.begin(), t.end(), "Orchestrator: It is still building.") != t.end() || task->finished();
    }));
    CHECK_FALSE(task->finished());
    CHECK(s.edits.history().undoSize() == 0); // nothing is committed by an answer
    REQUIRE(s.until([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(task->outcome().summary == "The boulder is there.");
    CHECK(s.nodeExists("boulder"));
    // One request: one task, one iteration, one undo; the question was no iteration of its own.
    s.frame();
    CHECK(s.plane.history().size() == 1);
    CHECK(s.model.log().iterations().size() == 1);
    CHECK(s.edits.history().undoSize() == 1);
    CHECK(s.model.waiting().empty());
    const std::vector<std::string> expected{"You: add a boulder", "Orchestrator: The engine agent builds it.",
                                            "You: how is it going?", "Orchestrator: It is still building.",
                                            "Orchestrator: The boulder is there."};
    CHECK(Studio::talk(s.thread()) == expected);
    // Its tokens are the request's: three turns of the main thread, 11 in each, and the agent's two messages, 7 in each.
    CHECK(task->outcome().usage.inputTokens == 33 + 14);
    // And the reopened project reads the same conversation from its journal.
    auto journal = app::readJournal(app::journalPath(s.folder));
    REQUIRE(journal.has_value());
    IterationLog again;
    again.reset(std::move(*journal), "later");
    ThreadInputs in;
    in.log = &again;
    CHECK(Studio::talk(buildThread(in)) == expected);
}

TEST_CASE("A message sent during the orchestrator's own step is read in the turn that runs",
          "[integration][ai][claude][livechat][adr3272]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "Looking."}, {"toolCalls", json::array({makes("m1", "one")})}},
                                                 json{{"text", "Next."}, {"delayMs", 1500}, {"toolCalls", json::array({makes("m2", "two")})}},
                                                 said("Both are there.")})}});
    const auto task = s.start("two nodes");
    REQUIRE(s.until([&] { return s.rig.resultOf("m1").is_object(); }));
    s.say("make the second one tall");
    REQUIRE(s.until([&] { return task->finished(); }));
    json when;
    REQUIRE(s.reads("make the second one tall", &when) == 1);
    CHECK(when.value("during", "") == "turn");
    CHECK(s.plane.history().size() == 1);
    CHECK(task->outcome().summary == "Both are there.");
}

TEST_CASE("Two agents that end apart: the request goes on over both reports and ends once",
          "[integration][ai][claude][livechat][adr3272]") {
    Studio s;
    // A report's turn starts late, too: the silence before it is not the end of the request.
    s.rig.scriptJson(json{{"claude", json{{"initDelayMs", 1500}}},
                          {"turns", json::array({json{{"text", "Both agents work."},
                                                      {"delegations", json::array({agent("toolu_E", "engine", json::array({makes("e1", "near")}), 200),
                                                                                   agent("toolu_A", "art",
                                                                                         json::array({call("a1", "parameter.get", json{{"paths", json::array({"scene/volumeDensity"})}})}),
                                                                                         2500)})}},
                                                 said("Everything is done.")})},
                          {"onReport", json::array({json{{"id", "toolu_E"}, {"turns", json::array({said("The near one is there.")})}}})}});
    const auto task = s.start("near and far");
    REQUIRE(s.until([&] {
        const auto t = Studio::talk(s.thread());
        return std::find(t.begin(), t.end(), "Orchestrator: The near one is there.") != t.end() || task->finished();
    }));
    CHECK_FALSE(task->finished());
    CHECK(s.edits.history().undoSize() == 0);
    REQUIRE(s.until([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(task->outcome().summary == "Everything is done.");
    CHECK(s.edits.history().undoSize() == 1);
    CHECK(s.rig.records("report").size() == 2);
    for (const json& d : task->outcome().delegations) {
        CHECK(d.at("state") == "completed");
    }
}

TEST_CASE("Stop while two agents work ends all of it, undoes it, and gives an unread message back",
          "[integration][ai][claude][livechat][adr3272]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "Both agents work."}, {"goOn", true},
                                                      {"delegations", json::array({agent("toolu_E", "engine", json::array({makes("e1", "near"), makes("e2", "far")}), 700),
                                                                                   agent("toolu_A", "art",
                                                                                         json::array({call("a1", "parameter.get", json{{"paths", json::array({"scene/volumeDensity"})}})}),
                                                                                         30000)})}},
                                                 json{{"text", "Thinking."}, {"delayMs", 30000}}})}});
    const auto task = s.start("near and far");
    REQUIRE(s.until([&] { return s.nodeExists("near"); }));
    s.say("and make it blue"); // the orchestrator is in a long step: it cannot be read yet
    const pid_t child = s.plane.claudeSession()->pid();
    REQUIRE(child > 0);
    s.plane.cancelCurrentTask();
    REQUIRE(s.until([&] { return task->finished(); }, 15.0));
    CHECK(task->state() == ai::TaskState::Cancelled);
    CHECK_FALSE(s.nodeExists("near"));
    CHECK(s.edits.history().undoSize() == 0);
    CHECK(::killpg(child, 0) != 0); // nothing of its process group is left
    CHECK(s.working(0));
    // Not read, so it is the person's again, and is not sent on its own after a Stop.
    CHECK(s.reads("make it blue") == 0);
    CHECK(s.model.waiting() == std::vector<std::string>{"and make it blue"});
    for (int i = 0; i < 50; ++i) {
        s.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    CHECK(s.plane.history().size() == 1);
    // Sent with the next request, once.
    s.rig.scriptJson(json{{"turns", json::array({said("Blue.")})}});
    REQUIRE(s.model.sendWithWaiting("please", std::chrono::system_clock::now()));
    const auto next = s.plane.currentTask();
    REQUIRE(s.until([&] { return next->finished(); }));
    CHECK(s.reads("make it blue") == 1);
}

TEST_CASE("The orchestrator stops one agent and the other finishes its work", "[integration][ai][claude][livechat][adr3272]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "Both agents work."},
                                                      {"delegations", json::array({agent("toolu_E", "engine", json::array({makes("e1", "near")}), 3000),
                                                                                   agent("toolu_A", "art",
                                                                                         json::array({call("a1", "parameter.get", json{{"paths", json::array({"scene/volumeDensity"})}})}),
                                                                                         60000)})}},
                                                 said("The near one is there.")})},
                          {"onMessage", json::array({json{{"contains", "stop the art"},
                                                          {"turns", json::array({json{{"text", "Stopping it."}, {"stop", json::array({"toolu_A"})}},
                                                                                 said("The art agent is stopped.")})}}})}});
    const auto task = s.start("near and a picture");
    REQUIRE(s.until([&] { return s.working(2) && s.rig.records("agent-relay").size() == 2; }));
    s.say("stop the art agent");
    REQUIRE(s.until([&] { return task->finished(); }, 45.0));
    CHECK(task->state() == ai::TaskState::Completed);
    const auto all = s.plane.delegations();
    REQUIRE(all.size() == 2);
    CHECK(all[0].state == ai::Delegation::State::Completed);
    CHECK(all[1].state == ai::Delegation::State::Stopped);
    CHECK(s.nodeExists("near"));
    CHECK(task->outcome().summary == "The near one is there.");
}

TEST_CASE("A usage limit in an agent pauses the request when no turn runs; the resume names what was stopped",
          "[integration][ai][claude][livechat][adr3272]") {
    Studio s;
    json limited = agent("toolu_A", "art", json::array(), 0);
    limited["rateLimit"] = true;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "Both agents work."},
                                                      {"delegations", json::array({agent("toolu_E", "engine", json::array({makes("e1", "near"), makes("e2", "far")}), 1500),
                                                                                   limited})}},
                                                 said("Never said.")})}});
    const auto task = s.start("near and far");
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }));
    REQUIRE(task->state() == ai::TaskState::Paused);
    CHECK(s.working(0));
    s.say("use the red one"); // paused: held, and read when it goes on
    CHECK(s.model.waiting().size() == 1);
    s.rig.scriptJson(json{{"turns", json::array({said("On it."), said("Red.")})}});
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.until([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(s.reads("These agents were stopped before they finished: engine (engine work), art (art work)") == 1);
    CHECK(s.reads("use the red one") == 1);
    CHECK(s.plane.history().size() == 1);
}

TEST_CASE("An agent ends and nothing says so: the request still finishes, keeps its work and says which did not report",
          "[integration][ai][claude][livechat][adr3272]") {
    Studio s;
    json lost = agent("toolu_E", "engine", json::array({makes("e1", "near")}), 300);
    lost["unreported"] = true;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "It works."}, {"delegations", json::array({lost})}}})},
                          {"onMessage", json::array({json{{"contains", "and then"}, {"turns", json::array({said("Next.")})}}})}});
    const auto task = s.start("near");
    REQUIRE(s.until([&] { return task->finished(); }, 40.0));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(s.nodeExists("near"));
    CHECK(s.edits.history().undoSize() == 1);
    REQUIRE(s.plane.delegations().size() == 1);
    CHECK(s.plane.delegations()[0].state == ai::Delegation::State::Stopped);
    const auto activities = task->activities();
    CHECK(std::count_if(activities.begin(), activities.end(), [](const ai::Activity& a) { return a.title == "An agent did not report back"; }) == 1);
    // Nothing of the old process is left to change the project; the conversation goes on.
    const auto next = s.start("and then");
    REQUIRE(s.until([&] { return next->finished(); }));
    CHECK(next->state() == ai::TaskState::Completed);
    CHECK(s.rig.records("start").size() == 2);
}

// Seen in use: the limit met the orchestrator and an agent together, and the person went on with another account.
TEST_CASE("A limit meets the orchestrator and an agent together; on another account no message is lost or read twice",
          "[integration][ai][claude][livechat][adr3272]") {
    Studio s;
    json limited = agent("toolu_A", "art", json::array(), 0);
    limited["rateLimit"] = true;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "Both agents work."},
                                                      {"goOn", true},
                                                      {"delegations", json::array({agent("toolu_E", "engine", json::array({makes("e1", "near"), makes("e2", "far"), makes("e3", "third")}), 1500),
                                                                                   limited})}},
                                                 json{{"delayMs", 3500}, {"limit", true}}})}});
    const auto task = s.start("near and far");
    REQUIRE(s.until([&] { return s.nodeExists("near"); }));
    s.say("use the red one");
    s.say("and the tall one");
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }));
    REQUIRE(task->state() == ai::TaskState::Paused);
    CHECK(s.working(0));
    s.say("no hurry"); // paused: held
    const std::vector<std::string> held = s.model.waiting();
    REQUIRE_FALSE(held.empty());
    CHECK(held.back() == "no hurry");

    s.rig.apply(s.plane, "acc-other");
    CHECK(s.model.waiting() == held);
    s.rig.scriptJson(json{{"turns", json::array({said("On it."), said("On it."), said("Red."), said("Tall."), said("Fine."), said("Fine.")})}});
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.until([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(s.model.waiting().empty());
    CHECK(s.reads("engine (engine work), art (art work)") == 1);
    // On the other account each was given once: by itself, or in the words that went on with the request.
    const auto starts = s.rig.records("start");
    REQUIRE(starts.size() == 2);
    CHECK(starts[1].at("configDir") == s.rig.account("acc-other").string());
    const std::vector<std::string> users = s.rig.userMessages();
    const auto resumed = std::find_if(users.begin(), users.end(), [](const std::string& u) { return u.find("continue the request") != std::string::npos; });
    REQUIRE(resumed != users.end());
    for (const char* words : {"use the red one", "and the tall one", "no hurry"}) {
        INFO(words);
        CHECK(std::count_if(resumed, users.end(), [&](const std::string& u) { return u.find(words) != std::string::npos; }) == 1);
    }
    for (const auto& m : task->messages()) {
        CHECK((m.state == ai::TaskMessage::State::Read || m.state == ai::TaskMessage::State::Returned));
    }
    CHECK(s.plane.history().size() == 1);
    CHECK(s.edits.history().undoSize() == 1);
    CHECK(s.nodeExists("near"));
}

// ---- an error is a pause (ADR-3273) ---------------------------------------------------------------------------------------

namespace {

bool paused(const std::shared_ptr<ai::AgentTask>& task, const char* reason = "error") {
    const auto p = task->pause();
    return task->state() == ai::TaskState::Paused && p && std::string(ai::taskPauseReasonName(p->reason)) == reason;
}
// One change, then an error in the same turn; what the resume message gets is `resumed`.
json failing(json resumed) {
    return json{{"turns", json::array({json{{"text", "Working."}, {"toolCalls", json::array({makes("c1", "near")})}},
                                       json{{"error", "API Error: 529 overloaded"}}})},
                {"onMessage", json::array({json{{"contains", "stopped with an error"}, {"turns", std::move(resumed)}}})}};
}

} // namespace

TEST_CASE("An error part-way pauses the request with its work kept; resumed, it is one undo", "[integration][ai][claude][livechat][adr3273]") {
    Studio s;
    s.rig.scriptJson(failing(json::array({json{{"text", "Going on."}, {"toolCalls", json::array({makes("c2", "far")})}}, said("Both are there.")})));
    const auto task = s.start("near and far");
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }));
    REQUIRE(paused(task));
    CHECK(task->pause()->message.find("529 overloaded") != std::string::npos);
    CHECK(s.nodeExists("near"));
    CHECK(s.edits.history().undoSize() == 0); // still open
    // Nothing is tried again by itself.
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
    s.until([&] { return std::chrono::steady_clock::now() > until; });
    CHECK(paused(task));
    CHECK(s.rig.records("start").size() == 1);
    CHECK(s.rig.records("user").size() == 1);

    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.until([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(task->outcome().summary == "Both are there.");
    CHECK(s.rig.records("start").back().at("configDir") == s.rig.records("start").front().at("configDir")); // the same account
    CHECK(s.plane.history().size() == 1);
    REQUIRE(s.edits.history().undoSize() == 1);
    REQUIRE(s.edits.execute(app::EditAction::Undo, s.engine));
    CHECK_FALSE(s.nodeExists("near"));
    CHECK_FALSE(s.nodeExists("far"));
}

TEST_CASE("An error again after Resume pauses again, also when Claude Code cannot start; the work stays", "[integration][ai][claude][livechat][adr3273]") {
    Studio s;
    s.rig.scriptJson(failing(json::array({json{{"error", "API Error: 500"}}})));
    const auto task = s.start("near");
    REQUIRE(s.until([&] { return paused(task) || task->finished(); }));
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.until([&] { return (paused(task) && task->pause()->message.find("500") != std::string::npos) || task->finished(); }));
    REQUIRE(paused(task));
    CHECK(s.nodeExists("near"));

    ai::ClaudeSetup broken = s.plane.claude();
    const ai::ClaudeSetup good = broken;
    broken.executable = s.folder / "no-such-claude";
    s.plane.setClaude(broken);
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.until([&] { return (paused(task) && task->pause()->message.find("500") == std::string::npos) || task->finished(); }));
    REQUIRE(paused(task));
    CHECK(s.nodeExists("near"));

    s.plane.setClaude(good);
    s.rig.scriptJson(failing(json::array({said("Done after all.")})));
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.until([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(s.edits.history().undoSize() == 1);
}

TEST_CASE("A pause names the account the request ran on, not one chosen meanwhile", "[integration][ai][claude][livechat][adr3273]") {
    Studio s;
    const char* reason = GENERATE("error", "usage-limit");
    json script = failing(json::array());
    script["turns"][1] = json{{"delayMs", 1500}, {std::string(reason) == "error" ? "error" : "limit", std::string(reason) == "error" ? json("API Error: 529") : json(true)}};
    s.rig.scriptJson(script);
    const auto task = s.start("near");
    REQUIRE(s.until([&] { return s.nodeExists("near"); }));
    s.rig.apply(s.plane, "acc-other");
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }));
    REQUIRE(paused(task, reason));
    CHECK(task->pause()->account == "acc-chat");
}

TEST_CASE("After an error the person keeps the work, undoes it, or leaves Studio, which undoes it", "[integration][ai][claude][livechat][adr3273]") {
    const std::string way = GENERATE("keep", "undo", "leave", "leave at a usage limit");
    INFO(way);
    Studio s;
    json script = failing(json::array());
    const bool limit = way == "leave at a usage limit";
    if (limit) { // what leaving did before, to compare
        script["turns"][1] = json{{"limit", true}};
    }
    s.rig.scriptJson(script);
    const auto task = s.start("near");
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }));
    REQUIRE(paused(task, limit ? "usage-limit" : "error"));
    if (way == "keep") {
        REQUIRE(s.plane.stopCurrentTask(true));
        CHECK(task->state() == ai::TaskState::Completed);
        CHECK(s.nodeExists("near"));
        CHECK(s.edits.history().undoSize() == 1);
        CHECK(task->outcome().summary.find("usage limit") == std::string::npos);
        return;
    }
    if (way == "undo") {
        REQUIRE(s.plane.stopCurrentTask(false));
        CHECK_FALSE(s.nodeExists("near"));
        CHECK(task->outcome().error == "stopped and undone after an error");
    } else {
        s.plane.shutdown();
        CHECK(s.engine.composition()->findNode("near") == nullptr);
    }
    CHECK(task->state() == ai::TaskState::Cancelled);
    CHECK(task->outcome().rolledBack);
    CHECK(s.edits.history().undoSize() == 0);
}

TEST_CASE("An error in a short answer while an agent works keeps the agent's work", "[integration][ai][claude][livechat][adr3273]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "It works."},
                                                      {"delegations", json::array({agent("toolu_E", "engine", json::array({makes("e1", "near"), makes("e2", "far")}), 1500)})}}})},
                          {"onMessage", json::array({json{{"contains", "stopped with an error"}, {"turns", json::array({said("The near one is there.")})}},
                                                     json{{"contains", "how is it going"}, {"turns", json::array({json{{"error", "API Error: 529 overloaded"}}})}}})}});
    const auto task = s.start("near and far");
    REQUIRE(s.until([&] { return s.nodeExists("near"); }));
    s.say("how is it going?");
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }));
    REQUIRE(paused(task));
    CHECK(s.nodeExists("near"));
    CHECK(s.working(0));
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.until([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(s.nodeExists("near"));
    CHECK(s.edits.history().undoSize() == 1);
    json resumed;
    CHECK(s.reads("These agents were stopped before they finished: engine (engine work)", &resumed) == 1);
    CHECK(resumed.value("text", "").find("how is it going?") != std::string::npos); // it had no answer
    CHECK(s.model.waiting().empty());
}

TEST_CASE("The child dies while an agent works: the request pauses with the work kept, and an unread message goes with the resume",
          "[integration][ai][claude][livechat][adr3272][adr3273]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "It works."},
                                                      {"goOn", true},
                                                      {"delegations", json::array({agent("toolu_E", "engine", json::array({makes("e1", "near"), makes("e2", "far")}), 1200)})}},
                                                 json{{"delayMs", 20000}, {"text", "Never said."}}})},
                          {"onMessage", json::array({json{{"contains", "stopped with an error"}, {"turns", json::array({said("Going on.")})}},
                                                     json{{"contains", "make it blue"}, {"turns", json::array({said("Blue.")})}}})}});
    const auto task = s.start("near and far");
    REQUIRE(s.until([&] { return s.nodeExists("near"); }));
    s.say("make it blue");
    REQUIRE(s.until([&] { return !task->messages().empty() && task->messages()[0].state == ai::TaskMessage::State::Delivered; }));
    REQUIRE(::kill(s.plane.claudeSession()->pid(), SIGKILL) == 0);
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }, 20.0));
    REQUIRE(paused(task));
    CHECK(s.nodeExists("near"));
    CHECK(s.working(0));
    CHECK(s.model.waiting() == std::vector<std::string>{"make it blue"});
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(s.until([&] { return task->finished(); }));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(s.reads("make it blue") == 1);
    CHECK(s.edits.history().undoSize() == 1);
}

TEST_CASE("An error before anything was done fails the request; there is nothing to keep", "[integration][ai][claude][livechat][adr3273]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({json{{"error", "API Error: 529 overloaded"}}})}});
    const auto task = s.start("near");
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }));
    CHECK(task->state() == ai::TaskState::Failed);
    CHECK(task->outcome().error.find("529 overloaded") != std::string::npos);
}

TEST_CASE("Whatever a Claude Code says or leaves out about a message, it is read once and never lost",
          "[integration][ai][claude][livechat][adr3272]") {
    // The "queued" line is not documented: gone, or said another way. Then the documented ones, and a version with nothing.
    const auto [name, claude] = GENERATE(table<std::string, json>({
        {"no queued line", json{{"lifecycle", false}}},
        {"another queued line", json{{"lifecycle", "changed"}}},
        {"no replayed messages", json{{"replay", false}}},
        {"no ids in a reply", json{{"uuids", false}}},
        {"no word when idle", json{{"state", false}}},
        {"the old way", json{{"lifecycle", false}, {"replay", false}, {"uuids", false}, {"origin", false}, {"state", false},
                             {"background", false}}},
    }));
    INFO(name);
    Studio s;
    s.rig.scriptJson(json{{"claude", claude},
                          {"turns", json::array({json{{"text", "It works."},
                                                      {"delegations", json::array({agent("toolu_E", "engine", json::array({makes("e1", "near")}), 1200)})}},
                                                 said("The near one is there.")})},
                          {"onMessage", json::array({json{{"contains", "how is it going"}, {"turns", json::array({said("Well.")})}}})}});
    const auto task = s.start("near");
    REQUIRE(s.until([&] { return s.working(1); }));
    s.say("how is it going?");
    REQUIRE(s.until([&] { return task->finished(); }, 60.0));
    CHECK(task->state() == ai::TaskState::Completed);
    CHECK(s.nodeExists("near"));
    CHECK(s.reads("how is it going") == 1);
    CHECK(s.plane.history().size() == 1);
    CHECK(s.model.waiting().empty());
    CHECK(task->outcome().success);
}

TEST_CASE("A message sent as the request ends is in that request or in the next, never in both or neither",
          "[integration][ai][claude][livechat][adr3272]") {
    Studio s;
    int inFirst = 0;
    for (int i = 0; i < 24; ++i) {
        s.rig.scriptJson(json{{"turns", json::array({said("Done.")})}, {"onMessage", json::array({json{{"contains", "late words"}, {"turns", json::array({said("Seen.")})}},
                                                                 json{{"contains", "request "}, {"turns", json::array({said("Done.")})}}})}});
        const std::size_t before = s.plane.history().size();
        const auto task = s.start("request " + std::to_string(i));
        const std::string words = "late words " + std::to_string(i) + ".";
        const auto at = std::chrono::steady_clock::now() + std::chrono::milliseconds(i == 0 ? 0 : 4 * i);
        REQUIRE(s.until([&] { return std::chrono::steady_clock::now() >= at || task->finished(); }));
        s.say(words);
        // One that came back is listed again in the next frame, and goes with the next request.
        REQUIRE(s.until([&] { return s.reads(words) > 0 && !s.model.composerFacts(false).taskRunning && s.model.waiting().empty(); }, 30.0));
        CHECK(task->state() == ai::TaskState::Completed);
        inFirst += s.plane.history().size() == before + 1 ? 1 : 0;
    }
    CHECK(inFirst > 0);
    for (int i = 0; i < 24; ++i) {
        INFO(i);
        CHECK(s.reads("late words " + std::to_string(i) + ".") == 1);
    }
}

// ---- a held message and its notes -----------------------------------------------------------------------------------

namespace {

std::string pinNote(Studio& s, const std::string& words) {
    NoteDraft d;
    d.x = 0.4;
    d.y = 0.6;
    d.time = 12.0;
    d.text = words;
    const std::string id = s.model.addNote(d, std::chrono::system_clock::now());
    REQUIRE_FALSE(id.empty());
    return id;
}
// The request ends, and Create has not seen it yet: what is typed now is held.
void endsUnseen(Studio& s, const std::shared_ptr<ai::AgentTask>& task) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!task->finished() && std::chrono::steady_clock::now() < deadline) {
        s.plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(task->finished());
}
bool idle(Studio& s) {
    return s.until([&] { return !s.model.composerFacts(false).taskRunning && s.model.waiting().empty(); });
}
// The note went once, with what carried `words`, and Studio says so.
void wentWith(Studio& s, const std::string& note, const std::string& noteWords, const std::string& words) {
    REQUIRE(s.model.log().newest() != nullptr);
    CHECK(statusOf(*s.model.log().newest()) == IterationStatus::Done); // one that failed gives its notes back
    json given;
    CHECK(s.reads(words, &given) == 1);
    CHECK(given.value("text", "").find(noteWords) != std::string::npos);
    CHECK(s.reads(noteWords) == 1);
    CHECK(s.model.notes().find(note)->status == "sent");
}

} // namespace

TEST_CASE("A message held as the request ends goes as the next one with the open notes", "[integration][ai][claude][livechat][notes]") {
    const std::string when = GENERATE("note first", "note after the message", "held by a show");
    INFO(when);
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({said("Done.")})},
                          {"onMessage", json::array({json{{"contains", "adjust the background"}, {"turns", json::array({said("Adjusted.")})}}})}});
    const auto task = s.start("a valley");
    const std::string early = when == "note first" ? pinNote(s, "this hill is too bright") : std::string{};
    s.store.show.active = when == "held by a show";
    endsUnseen(s, task);
    s.model.queue("adjust the background");
    const std::string note = early.empty() ? pinNote(s, "this hill is too bright") : early;
    if (s.store.show.active) {
        s.frame();
        CHECK(s.model.waiting().size() == 1);
        CHECK(s.model.notes().find(note)->status == "open");
        s.store.show.active = false;
    }
    REQUIRE(idle(s));
    wentWith(s, note, "this hill is too bright", "adjust the background");
    REQUIRE(s.model.log().iterations().size() == 2);
    CHECK(s.model.notes().find(note)->sentIn == s.model.log().iterations().back().id);
    // The journal says the same: a reopened project does not offer the note again.
    const auto read = app::readJournal(app::journalPath(s.folder));
    REQUIRE(read);
    REQUIRE(read->notes.size() == 1);
    CHECK(read->notes.front().status == "sent");
}

TEST_CASE("Messages held through a pause go with the open notes when the request goes on, the notes once and with the first",
          "[integration][ai][claude][livechat][notes]") {
    Studio s;
    s.rig.scriptJson(failing(json::array({json{{"delayMs", 1500}, {"text", "Going on."}, {"toolCalls", json::array({makes("c2", "far")})}}, said("Both are there.")})));
    const auto task = s.start("near and far");
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }));
    REQUIRE(paused(task));
    const std::string note = pinNote(s, "this hill is too bright");
    s.say("adjust the background");
    s.say("and the sky");
    CHECK(s.model.waiting().size() == 2);
    CHECK(s.model.notes().find(note)->status == "open");
    REQUIRE(s.plane.resumeCurrentTask());
    REQUIRE(idle(s));
    wentWith(s, note, "this hill is too bright", "adjust the background");
    CHECK(s.reads("and the sky") == 1);
}

TEST_CASE("A message that comes back unread with its note goes again with it, into the request or as the next one",
          "[integration][ai][claude][livechat][notes]") {
    const std::string way = GENERATE("resume", "keep", "undo, then Send");
    INFO(way);
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({json{{"text", "It works."},
                                                      {"goOn", true},
                                                      {"delegations", json::array({agent("toolu_E", "engine", json::array({makes("e1", "near"), makes("e2", "far")}), 1200)})}},
                                                 json{{"delayMs", 20000}, {"text", "Never said."}}})},
                          {"onMessage", json::array({json{{"contains", "stopped with an error"}, {"turns", json::array({said("Going on.")})}},
                                                     json{{"contains", "make it blue"}, {"turns", json::array({said("Blue.")})}}})}});
    const auto task = s.start("near and far");
    REQUIRE(s.until([&] { return s.nodeExists("near"); }));
    const std::string note = pinNote(s, "this hill is too bright");
    REQUIRE(s.model.deliver("make it blue"));
    CHECK(s.model.notes().find(note)->status == "sent");
    REQUIRE(s.until([&] { return !task->messages().empty() && task->messages()[0].state == ai::TaskMessage::State::Delivered; }));
    REQUIRE(::kill(s.plane.claudeSession()->pid(), SIGKILL) == 0);
    REQUIRE(s.until([&] { return task->state() == ai::TaskState::Paused || task->finished(); }, 20.0));
    REQUIRE(paused(task));
    CHECK(s.model.waiting() == std::vector<std::string>{"make it blue"});
    CHECK(s.model.notes().find(note)->status == "open");
    if (way == "resume") {
        REQUIRE(s.plane.resumeCurrentTask());
    } else {
        REQUIRE(s.plane.stopCurrentTask(way == "keep"));
        s.frame();
        if (way != "keep") { // after an undo nothing goes by itself
            CHECK(s.model.waiting().size() == 1);
            REQUIRE(s.model.sendWithWaiting("please", std::chrono::system_clock::now()));
        }
    }
    REQUIRE(idle(s));
    wentWith(s, note, "this hill is too bright", "make it blue");
}

TEST_CASE("A held message that cannot be sent stays held with its note open, and both go when it can", "[integration][ai][claude][livechat][notes]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({said("Done.")})},
                          {"onMessage", json::array({json{{"contains", "adjust the background"}, {"turns", json::array({said("Adjusted.")})}}})}});
    const auto task = s.start("a valley");
    endsUnseen(s, task);
    s.frame();
    ai::ControlPlane refuses{s.engine, nullptr}; // configured, and starts nothing
    s.rig.apply(refuses, "acc-chat");
    s.model.plane = &refuses;
    const std::string note = pinNote(s, "this hill is too bright");
    s.model.queue("adjust the background");
    for (int i = 0; i < 3; ++i) {
        s.model.update(std::chrono::system_clock::now());
    }
    CHECK_FALSE(s.model.sendWithWaiting("now", std::chrono::system_clock::now()));
    CHECK(s.model.waiting() == std::vector<std::string>{"adjust the background"});
    CHECK(s.model.notes().find(note)->status == "open");
    s.model.plane = &s.plane;
    REQUIRE(idle(s));
    wentWith(s, note, "this hill is too bright", "adjust the background");
}

TEST_CASE("What only the workspace knows of a note is asked when a held message goes, and it waits for a note being typed",
          "[integration][ai][claude][livechat][notes]") {
    Studio s;
    s.rig.scriptJson(json{{"turns", json::array({said("Done.")})},
                          {"onMessage", json::array({json{{"contains", "adjust the background"}, {"turns", json::array({said("Adjusted.")})}}})}});
    bool typing = true;
    int asked = 0;
    int told = 0;
    s.model.host.facts = [&] {
        ++asked;
        BriefingFacts f;
        f.nodeExists = [](const std::string& node) { return node != "Old_Hill"; };
        return f;
    };
    s.model.host.typingNote = [&] { return typing; };
    s.model.host.notesSent = [&] {
        ++told;
        CHECK(s.model.notes().openCount() == 0); // already marked
    };
    const auto task = s.start("a valley");
    endsUnseen(s, task);
    NoteDraft d;
    d.node = "Old_Hill";
    d.text = "this hill is too bright";
    const std::string note = s.model.addNote(d, std::chrono::system_clock::now());
    s.model.queue("adjust the background");
    s.frame();
    s.frame();
    CHECK(s.model.waiting().size() == 1);
    CHECK(asked == 0);
    s.model.record(s.model.notes().setText(note, "this hill is too bright and too wide"));
    typing = false;
    REQUIRE(idle(s));
    wentWith(s, note, "too bright and too wide", "adjust the background");
    json given;
    CHECK(s.reads("adjust the background", &given) == 1);
    CHECK(given.value("text", "").find("removed from the scene") != std::string::npos);
    CHECK(asked == 1);
    CHECK(told == 1);
}

TEST_CASE("A drawing goes with a held message, its marked picture made then", "[integration][ai][claude][livechat][notes][drawing][adr3271]") {
    const std::string way = GENERATE("as the next request", "when the request goes on");
    INFO(way);
    const bool next = way == "as the next request";
    Studio s;
    json script = next ? json{{"turns", json::array({said("Done.")})}, {"onMessage", json::array()}}
                       : failing(json::array({json{{"delayMs", 1500}, {"text", "Going on."}}, said("Done.")}));
    script["onMessage"].push_back(json{{"contains", "adjust the background"}, {"turns", json::array({said("Adjusted.")})}});
    s.rig.scriptJson(script);
    const fs::path still = s.folder / "still.png";
    REQUIRE(assets::writePng(still, 64, 64, std::vector<std::uint8_t>(64 * 64 * 4, 200)).has_value());
    const auto task = s.start("near");
    if (next) {
        endsUnseen(s, task);
    } else {
        REQUIRE(s.until([&] { return paused(task) || task->finished(); }));
        REQUIRE(paused(task));
    }
    NoteDraft d;
    d.kind = "drawing";
    d.shape = "arrow";
    d.points = {0.1f, 0.2f, 0.8f, 0.9f};
    d.source = "result";
    d.outputJob = "job-1";
    d.outputFile = still.string();
    const std::string drawing = s.model.addNote(d, std::chrono::system_clock::now());
    REQUIRE_FALSE(drawing.empty());
    // As the workspace does: the marked picture is written when the briefing is asked for.
    s.model.host.facts = [&] {
        BriefingFacts f;
        for (const Note* n : s.model.notes().openDrawings()) {
            const auto made = writeMarkedPicture(n->outputFile, n->outputFrame, {StrokeData{n->shape, n->points}}, s.folder / "references",
                                                 drawingStem(n->id));
            REQUIRE(made.has_value());
            f.drawingFiles[n->id] = DrawingFiles{fs::relative(made->marked, s.folder).generic_string(), "still.png"};
        }
        for (const auto& [id, files] : f.drawingFiles) {
            s.model.record(s.model.notes().setMarked(id, files.marked));
        }
        return f;
    };
    s.model.queue("adjust the background");
    if (!next) {
        s.frame();
        CHECK(s.model.notes().find(drawing)->status == "open");
        CHECK_FALSE(fs::exists(s.folder / "references"));
        REQUIRE(s.plane.resumeCurrentTask());
    }
    REQUIRE(idle(s));
    wentWith(s, drawing, "[drawing]", "adjust the background");
    const std::string marked = s.model.notes().find(drawing)->marked;
    REQUIRE_FALSE(marked.empty());
    CHECK(fs::exists(s.folder / marked));
    CHECK(s.reads("marked picture " + marked) == 1);
}
