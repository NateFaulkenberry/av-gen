// ADR-3272: when a request is finished, and what became of each message in it, from the stream's lines alone.

#include "ai/claude_env.hpp"
#include "ai/claude_session.hpp"
#include "ai/claude_stream.hpp"
#include "ai/delegation.hpp"
#include "ai/request_flow.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <map>
#include <memory>
#include <string>

using namespace avgen;
using namespace std::chrono_literals;
using nlohmann::json;
using Status = ai::RequestFlow::Status;

namespace {

ai::StreamEvent line(const json& j) { return ai::parseStreamLine(j.dump()); }

json init() { return {{"type", "system"}, {"subtype", "init"}, {"session_id", "s"}}; }
json state(const char* s) { return {{"type", "system"}, {"subtype", "session_state_changed"}, {"state", s}}; }
json replayed(const char* uuid) {
    return {{"type", "user"}, {"isReplay", true}, {"uuid", uuid}, {"origin", {{"kind", "human"}}}, {"message", {{"role", "user"}, {"content", "x"}}}};
}
json lifecycle(const char* uuid, const char* what) { return {{"type", "command_lifecycle"}, {"command_uuid", uuid}, {"state", what}}; }
json agentCall(const char* id) {
    return {{"type", "assistant"}, {"parent_tool_use_id", nullptr},
            {"message", {{"id", "m"}, {"content", json::array({json{{"type", "tool_use"}, {"id", id}, {"name", "Agent"}, {"input", json::object()}}})}}}};
}
json launched(const char* id, const char* task) {
    return {{"type", "user"}, {"parent_tool_use_id", nullptr}, {"tool_use_result", {{"status", "async_launched"}, {"agentId", task}}},
            {"message", {{"role", "user"}, {"content", json::array({json{{"type", "tool_result"}, {"tool_use_id", id}, {"content", "ok"}}})}}}};
}
json started(const char* id, const char* task, const char* run) {
    return {{"type", "system"}, {"subtype", "task_started"}, {"tool_use_id", id}, {"task_id", task}, {"run_id", run},
            {"task_type", "local_agent"}, {"is_backgrounded", true}, {"subagent_type", "art"}};
}
json notice(const char* id, const char* task, const char* run, const char* status = "completed") {
    return {{"type", "system"}, {"subtype", "task_notification"}, {"tool_use_id", id}, {"task_id", task}, {"run_id", run},
            {"status", status}, {"summary", "s"}, {"usage", {{"total_tokens", 5}}}};
}
json tasks(json ids) {
    json list = json::array();
    for (const json& id : ids) {
        list.push_back({{"task_id", id}});
    }
    return {{"type", "system"}, {"subtype", "background_tasks_changed"}, {"tasks", list}};
}
json result(json uuids, json origin = {{"kind", "human"}}, int turns = 1) {
    json r{{"type", "result"}, {"subtype", "success"}, {"is_error", false}, {"result", turns > 0 ? "said" : ""}, {"num_turns", turns}};
    if (!uuids.is_null()) {
        r["user_message_uuids"] = std::move(uuids);
    }
    if (!origin.is_null()) {
        r["origin"] = std::move(origin);
    }
    return r;
}
json report(const char* run) { return {{"kind", "task-notification"}, {"runId", run}}; }

struct Told {
    ai::RequestFlow flow;
    ai::RequestFlow::Clock::time_point now{};
    void say(const json& j) { flow.observe(line(j), now); }
    [[nodiscard]] Status after(std::chrono::milliseconds wait) const { return flow.status(now + wait); }
    [[nodiscard]] Status status() const { return flow.status(now); }
};

} // namespace

TEST_CASE("A request ends at the word idle after its last reply; a slow start and a slow model never end it", "[ai][livechat][adr3272]") {
    Told t;
    t.flow.sent("u1", t.now);
    CHECK(t.after(60min) == Status::Turn); // the child is still starting
    t.say(state("running"));
    t.say(init());
    CHECK(t.after(60min) == Status::Turn);
    t.say(replayed("u1"));
    CHECK(t.flow.takeNews().read == std::vector<std::string>{"u1"});
    t.say(result(json::array({"u1"})));
    CHECK(t.status() == Status::Settling);
    CHECK(t.after(9s) == Status::Settling);
    CHECK(t.after(10s) == Status::Finished); // idle never came
    t.say(state("idle"));
    CHECK(t.status() == Status::Finished);
}

TEST_CASE("Agents keep a request open however long they work, and their reports must be read", "[ai][livechat][adr3272]") {
    Told t;
    t.flow.sent("u1", t.now);
    for (const json& j : {state("running"), init(), replayed("u1"), agentCall("A"), tasks({"ta"}), started("A", "ta", "r1"),
                          launched("A", "ta"), agentCall("B"), tasks({"ta", "tb"}), started("B", "tb", "r2"), launched("B", "tb"),
                          result(json::array({"u1"}))}) {
        t.say(j);
    }
    CHECK(t.after(5h) == Status::Agents);
    t.say(notice("A", "ta", "r1"));
    t.say(tasks({"tb"}));
    CHECK(t.status() == Status::Agents);
    t.say(init());
    t.say(result(json(), report("r1")));
    CHECK(t.after(5h) == Status::Agents);
    t.say(notice("B", "tb", "r2", "stopped"));
    t.say(tasks(json::array()));
    // The last agent has ended and its report's turn is slow to begin: well past the wait for "idle", still not finished.
    CHECK(t.after(2min) == Status::Settling);
    CHECK(t.after(3min) == Status::Quiet);
    t.say(init());
    CHECK(t.after(60min) == Status::Turn);
    t.say(result(json(), report("r2")));
    t.say(state("idle"));
    CHECK(t.status() == Status::Finished);
}

TEST_CASE("A report that joins the running turn needs no turn of its own", "[ai][livechat][adr3272]") {
    Told t;
    t.flow.sent("u1", t.now);
    for (const json& j : {state("running"), init(), replayed("u1"), agentCall("A"), started("A", "ta", "r1"), launched("A", "ta"),
                          notice("A", "ta", "r1")}) {
        t.say(j);
    }
    CHECK(t.flow.outstanding() == 1);
    t.say({{"type", "user"}, {"isReplay", true}, {"origin", report("r1")}, {"message", {{"role", "user"}, {"content", "x"}}}});
    CHECK(t.flow.outstanding() == 0);
    t.say(result(json::array({"u1"})));
    t.say(state("idle"));
    CHECK(t.status() == Status::Finished);
}

TEST_CASE("An agent that leaves the list of running ones has ended, whatever became of its notice", "[ai][livechat][adr3272]") {
    Told t;
    ai::DelegationLedger ledger;
    t.flow.sent("u1", t.now);
    // The list names it before its own first line does.
    for (const json& j : {init(), replayed("u1"), agentCall("A"), tasks({"ta"}), started("A", "ta", "r1"), launched("A", "ta"),
                          result(json::array({"u1"}))}) {
        t.say(j);
        ledger.observe(line(j));
    }
    CHECK(ledger.outstanding() == 1); // answered at once is not finished
    t.say(tasks(json::array()));
    ledger.observe(line(tasks(json::array())));
    CHECK(t.flow.outstanding() == 0);
    CHECK(ledger.outstanding() == 0);
    // An agent of an earlier process, told of after a resume, is nobody's.
    t.say(notice("", "gone", ""));
    ledger.observe(line(notice("", "gone", "")));
    CHECK(t.flow.outstanding() == 0);
    CHECK(ledger.delegations().size() == 1);
}

TEST_CASE("An agent a limit ended has failed, also when the request pauses before its notice; one that only retried was stopped", "[ai][livechat][adr3272]") {
    ai::DelegationLedger ledger;
    for (const json& j : {agentCall("A"), started("A", "ta", "r1"), launched("A", "ta"), agentCall("B"), started("B", "tb", "r2"), launched("B", "tb")}) {
        ledger.observe(line(j));
    }
    ledger.observe(line({{"type", "assistant"}, {"parent_tool_use_id", "A"}, {"error", "rate_limit"}, {"message", {{"id", "x"}, {"content", json::array()}}}}));
    CHECK(ledger.stopAll().size() == 2);
    CHECK(ledger.find("A")->state == ai::Delegation::State::Failed);
    CHECK(ledger.find("B")->state == ai::Delegation::State::Stopped);
}

TEST_CASE("An agent whose end is lost does not hold a request once Claude Code says it is idle", "[ai][livechat][adr3272]") {
    Told t;
    t.flow.sent("u1", t.now);
    // Never in the list of running agents, and its notice names another run.
    for (const json& j : {state("running"), init(), replayed("u1"), agentCall("A"), started("A", "ta", "r1"), launched("A", "ta"),
                          result(json::array({"u1"})), notice("A", "ta", "r9")}) {
        t.say(j);
    }
    CHECK(t.after(5h) == Status::Agents); // not idle: it works, for as long as it takes
    t.say(state("idle"));
    CHECK(t.after(9s) == Status::Agents);
    CHECK(t.after(10s) == Status::Finished);
    t.now += 9s;
    t.say({{"type", "assistant"}, {"parent_tool_use_id", "A"}, {"message", {{"id", "m2"}, {"content", json::array()}}}});
    CHECK(t.after(9s) == Status::Agents); // something was heard
    // A message still unread is waited for as ever.
    t.flow.sent("u2", t.now);
    CHECK(t.after(10s) == Status::Settling);
    CHECK(t.after(3min) == Status::Quiet);
    t.say(init());
    CHECK(t.after(5h) == Status::Turn);
    t.say(result(json::array({"u2"})));
    CHECK(t.after(5h) == Status::Agents);
    t.say(state("idle"));
    CHECK(t.after(10s) == Status::Finished);
}

TEST_CASE("The queued line says Delivered and decides nothing else", "[ai][livechat][adr3272]") {
    Told t;
    t.flow.sent("u1", t.now);
    for (const json& j : {state("running"), init(), replayed("u1")}) {
        t.say(j);
    }
    (void)t.flow.takeNews();
    t.flow.sent("u2", t.now);
    t.flow.sent("u3", t.now);
    t.say(lifecycle("u2", "queued"));
    t.say(lifecycle("someone-else", "queued"));
    t.say(lifecycle("u3", "a word nobody knows"));
    t.say({{"type", "command_lifecycle"}, {"command", {{"id", "u3"}}}});
    const auto news = t.flow.takeNews();
    CHECK(news.delivered == std::vector<std::string>{"u2"});
    CHECK(news.read.empty());
    // "completed" is not Read either: only the documented lines are.
    t.say(lifecycle("u2", "completed"));
    CHECK(t.flow.unread().size() == 2);
    t.say(result(json::array({"u1", "u2"})));
    CHECK(t.flow.unread() == std::vector<std::string>{"u3"}); // a reply that names its messages says nothing about the others
    CHECK(t.after(2min) == Status::Settling);
    CHECK(t.after(3min) == Status::Quiet);
    t.flow.allRead();
    CHECK(t.flow.takeNews().read == std::vector<std::string>{"u2", "u3"});
}

TEST_CASE("A Claude Code that names no messages: each reply answers the oldest", "[ai][livechat][adr3272]") {
    Told t;
    t.flow.sent("u1", t.now);
    t.say(init());
    t.flow.sent("u2", t.now);
    t.say(result(json(), json()));
    CHECK(t.flow.takeNews().read == std::vector<std::string>{"u1"});
    CHECK(t.after(9s) == Status::Settling);
    CHECK(t.after(10s) == Status::Quiet);
    t.say(init());
    t.say(result(json(), json()));
    CHECK(t.flow.takeNews().read == std::vector<std::string>{"u2"});
    CHECK(t.status() == Status::Finished); // it never says idle, so nothing outstanding is the end
}

TEST_CASE("The empty result after a resume answers nobody", "[ai][livechat][adr3272]") {
    Told t;
    t.flow.sent("u1", t.now);
    t.say(notice("", "old", "", "stopped"));
    t.say(init());
    t.say(result(json(), json(), 0));
    CHECK(t.flow.unread().size() == 1);
    CHECK(t.status() == Status::Settling);
}

TEST_CASE("The line for a message carries its id and says it is the person's, as typed", "[ai][livechat][adr3272]") {
    const json m = json::parse(ai::userMessageLine("/help @file", "u-1"));
    CHECK(m.at("uuid") == "u-1");
    CHECK(m.at("priority") == "next");
    CHECK(m.at("origin").at("kind") == "human");
    CHECK(m.at("client_composed") == true);
    CHECK(m.at("message").at("content")[0].at("text") == "/help @file");
}

TEST_CASE("The launch lets the orchestrator stop an agent, and lets no session of the person's in or out", "[ai][livechat][adr3272][security]") {
    ai::ClaudeSessionConfig c;
    c.projectDir = "/p";
    c.roleText = "role";
    const auto value = [](const std::vector<std::string>& a, const char* flag) {
        const auto it = std::find(a.begin(), a.end(), flag);
        return it == a.end() ? std::string{} : *(it + 1);
    };
    const auto alone = ai::claudeArguments(c, "/run/mcp.json", "s", std::nullopt, std::nullopt, "/run/settings.json");
    CHECK(value(alone, "--tools").find("TaskStop") == std::string::npos);
    CHECK(value(alone, "--settings") == "/run/settings.json");
    CHECK(std::find(alone.begin(), alone.end(), "--replay-user-messages") != alone.end());
    CHECK(json::parse(ai::claudeSettings()).at("crossSessionInbound") == "refuse");
    c.agents = ai::defaultAgentRoles();
    const auto agents = ai::claudeArguments(c, "/run/mcp.json", "s", std::nullopt, std::filesystem::path("/run/agents.json"), "/run/settings.json");
    CHECK(value(agents, "--tools").ends_with(",TaskStop"));
    CHECK(value(agents, "--allowedTools").find(",TaskStop") != std::string::npos);
    for (const auto& argv : {alone, agents}) {
        CHECK(value(argv, "--tools").find("SendMessage") == std::string::npos);
        CHECK(value(argv, "--allowedTools").find("SendMessage") == std::string::npos);
    }
    const std::string role = ai::delegationRoleText(c.agents, 2);
    CHECK(role.find("SendMessage") == std::string::npos);
    CHECK(role.find("Tell the person that you restarted it") != std::string::npos);
}

// ---- Create -------------------------------------------------------------------------------------------------------------

using namespace avgen::ui::workspace;

TEST_CASE("Send delivers into a request that reads now, and holds the words for one that does not", "[ui][create][livechat][adr3272]") {
    ComposerFacts f;
    f.configured = true;
    f.projectOpen = true;
    f.taskRunning = true;
    f.hasText = true;
    CHECK(sendAction(f) == SendAction::Queue);
    f.takesMessages = true;
    CHECK(sendAction(f) == SendAction::Deliver);
    CHECK(sendGate(f).enabled());
    f.hasText = false;
    CHECK_FALSE(sendGate(f).enabled());
    f.openNotes = 1; // notes alone can go to one that reads now
    CHECK(sendGate(f).enabled());
    CHECK(revisionGate(f, 1).enabled());
    f.takesMessages = false;
    CHECK_FALSE(sendGate(f).enabled());
    CHECK_FALSE(revisionGate(f, 1).enabled());
}

TEST_CASE("The thread shows a message where it was sent and what became of it", "[ui][create][livechat][adr3272]") {
    auto task = std::make_shared<ai::AgentTask>("a boulder");
    task->setState(ai::TaskState::WaitingForModel);
    ai::Activity text;
    text.kind = ai::ActivityKind::ModelText;
    text.detail = "On it.";
    task->append(text);
    task->addMessage("u1", "how is it going?");
    Iteration it;
    it.id = "r/1";
    it.n = 1;
    it.at = "2026-11-27T10:15:02Z";
    it.task = task;
    const auto states = [&] {
        std::vector<std::string> out;
        for (const ThreadRow& r : liveRows(it, "")) {
            if (r.kind == ThreadRowKind::Person) {
                CHECK(r.text == "how is it going?");
                CHECK(r.at.starts_with("2026-11-27T10:15:"));
                out.push_back(r.state);
            }
        }
        return out;
    };
    CHECK(states() == std::vector<std::string>{"Sending"});
    task->setMessageState("u1", ai::TaskMessage::State::Delivered);
    CHECK(states() == std::vector<std::string>{"Delivered"});
    task->setMessageState("u1", ai::TaskMessage::State::Read);
    CHECK(states() == std::vector<std::string>{"Read"});
    task->setMessageState("u1", ai::TaskMessage::State::Delivered); // a late line takes nothing back
    task->setMessageState("u1", ai::TaskMessage::State::Returned);
    CHECK(states() == std::vector<std::string>{"Read"});
    task->addMessage("u2", "how is it going?");
    task->setMessageState("u2", ai::TaskMessage::State::Returned);
    CHECK(states().size() == 1); // it came back: it is not said here
    CHECK(visibleSteps(task->activities()).size() == 1); // and a message is no step
}

TEST_CASE("The journal takes the conversation in its order, the closing words last and once", "[ui][create][livechat][adr3272]") {
    auto task = std::make_shared<ai::AgentTask>("a boulder");
    IterationLog log;
    log.reset({}, "run");
    std::vector<std::string> ids;
    const auto sync = [&] {
        for (const json& r : log.sync({task}, "2026-11-27T10:15:02Z")) {
            if (r.at("type") == "message") {
                ids.push_back(r.at("id").get<std::string>().substr(4 + task->id().size()) + "=" + r.at("text").get<std::string>());
            }
        }
    };
    task->setState(ai::TaskState::WaitingForModel);
    sync();
    task->addReply("On it.");
    sync();
    CHECK(ids == std::vector<std::string>{"/p1=a boulder"}); // it may be the closing one
    task->addMessage("u1", "how is it going?");
    task->addMessage("u2", "never read");
    sync();
    CHECK(ids.size() == 1);
    task->setMessageState("u1", ai::TaskMessage::State::Read);
    task->addReply("Well.");
    sync();
    task->setMessageState("u2", ai::TaskMessage::State::Returned);
    task->addReply("Done.");
    ai::TaskOutcome o;
    o.success = true;
    o.summary = "Done.";
    task->finish(o);
    sync();
    CHECK(ids == std::vector<std::string>{"/p1=a boulder", "/o1=On it.", "/p2=how is it going?", "/o2=Well.", "/o=Done."});
    const auto back = log.takeReturned();
    REQUIRE(back.size() == 1);
    CHECK(back[0].second == "never read");
    CHECK(log.takeReturned().empty());
}

TEST_CASE("Notes go back with the message they went with, and not with the others", "[ui][create][livechat][notes][adr3272]") {
    NotesModel notes;
    NoteDraft d;
    d.text = "too white";
    std::vector<std::string> ids;
    for (int i = 0; i < 2; ++i) {
        const auto r = notes.add(d, "run", "run/1", "at");
        REQUIRE(r);
        ids.push_back((*r)["id"].get<std::string>());
    }
    (void)notes.markSent({ids[0]}, "run/1");
    const auto sent = notes.markSent({ids[1]}, "run/1", "run/1/p2");
    REQUIRE(sent.size() == 1);
    CHECK(app::parseNote(sent[0])->sentMessage == "run/1/p2");
    CHECK(notes.reopenSentWithMessage("run/1/p2").size() == 1);
    CHECK(notes.find(ids[1])->status == "open");
    CHECK(notes.find(ids[1])->sentMessage.empty());
    CHECK(notes.find(ids[0])->status == "sent");
}

TEST_CASE("A drawing sent into a running request goes with its message and comes back with it, as a note does",
          "[ui][create][livechat][notes][drawing][adr3272][adr3271]") {
    NotesModel notes;
    NoteDraft note;
    note.text = "too white";
    NoteDraft drawing;
    drawing.kind = "drawing";
    drawing.shape = "arrow";
    drawing.points = {0.1f, 0.2f, 0.8f, 0.9f};
    drawing.source = "result";
    drawing.outputJob = "job-1";
    drawing.outputFile = "/pictures/a.png";
    std::vector<std::string> ids;
    for (const NoteDraft& d : {note, drawing, drawing}) {
        const auto r = notes.add(d, "run", "run/1", "at");
        REQUIRE(r);
        ids.push_back((*r)["id"].get<std::string>());
    }
    // The first drawing and the note go with message p2, the second drawing with p3.
    (void)notes.markSent({ids[0], ids[1]}, "run/1", "run/1/p2");
    (void)notes.markSent({ids[2]}, "run/1", "run/1/p3");
    CHECK(notes.find(ids[1])->sentMessage == "run/1/p2");
    CHECK(notes.find(ids[1])->kind == "drawing");

    // The thread lists the drawing under the message it went with, the other under the other.
    auto task = std::make_shared<ai::AgentTask>("a boulder");
    IterationLog log;
    log.reset({}, "run");
    task->setState(ai::TaskState::WaitingForModel);
    task->addReply("On it.");
    task->addMessage("u1", "see this");
    task->addMessage("u2", "and this");
    task->setMessageState("u1", ai::TaskMessage::State::Read);
    task->setMessageState("u2", ai::TaskMessage::State::Read);
    std::string text;
    std::map<std::string, std::string> messageIds; // message text -> journal id
    std::string iteration;
    for (const json& r : log.sync({task}, "2026-11-27T10:15:02Z")) {
        text += r.dump() + "\n";
        if (r.at("type") == "message") {
            messageIds[r.at("text").get<std::string>()] = r.at("id").get<std::string>();
            iteration = r.value("iteration", iteration);
        }
    }
    REQUIRE(messageIds.contains("see this"));
    REQUIRE(messageIds.contains("and this"));
    IterationLog reopened;
    reopened.reset(app::foldJournal(text), "s-2");
    std::vector<app::JournalNote> sentNotes;
    const auto addSent = [&](const std::string& id, const std::string& message, const std::string& marked) {
        app::JournalNote j;
        j.id = id;
        j.kind = id == ids[0] ? "pin" : "drawing";
        j.text = id == ids[0] ? "too white" : "";
        j.marked = marked;
        j.status = "sent";
        j.sentIn = iteration;
        j.sentMessage = message;
        sentNotes.push_back(j);
    };
    addSent(ids[0], messageIds["see this"], "");
    addSent(ids[1], messageIds["see this"], "references/m1.png");
    addSent(ids[2], messageIds["and this"], "references/m2.png");
    ThreadInputs in;
    in.log = &reopened;
    in.notes = &sentNotes;
    std::size_t seen = 0;
    for (const ThreadRow& r : buildThread(in)) {
        if (r.kind != ThreadRowKind::Person) {
            continue;
        }
        if (r.text == "see this") {
            CHECK(r.feedback == 1);
            CHECK(r.drawings == 1);
            CHECK(r.feedbackImages == std::vector<std::string>{"references/m1.png"});
            ++seen;
        } else if (r.text == "and this") {
            CHECK(r.feedback == 0);
            CHECK(r.drawings == 1);
            CHECK(r.feedbackImages == std::vector<std::string>{"references/m2.png"});
            ++seen;
        }
    }
    CHECK(seen == 2);

    // A message that came back unread gives back its drawing and its note, and only those.
    CHECK(notes.reopenSentWithMessage("run/1/p2").size() == 2);
    CHECK(notes.find(ids[0])->status == "open");
    CHECK(notes.find(ids[1])->status == "open");
    CHECK(notes.find(ids[1])->sentMessage.empty());
    CHECK(notes.find(ids[2])->status == "sent");
    CHECK(notes.openDrawings().size() == 1);
}
