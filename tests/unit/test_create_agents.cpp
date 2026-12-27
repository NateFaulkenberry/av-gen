// ADR-2420 (C2 Piece 4): the journal and the Create thread for delegation, without a window. What is checked:
//   - the journal's `delegation` record, the agent `message` role and the outcome's `byAgent` round-trip through the fold,
//     supersede by id, keep fields they do not know, and a malformed one is counted, never fatal;
//   - an iteration that finishes writes its delegations, each agent's closing words and the outcome, copied from the
//     control plane's own list; reading them back gives the same delegations (the round trip across a restart);
//   - the thread shows one folded row per delegation, in place for a live iteration and from the journal for an earlier
//     run; the agent's words live inside its row, never as a row of their own;
//   - the header and the Working row name each running agent;
//   - the Steps filter has a chip per agent only when an agent worked, and filters by the connection that made the call;
//   - a result is authored by `provenance.actor`, and an agent's preview PNGs are result cards in their iteration.

#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include "ui/workspace/result_viewer_logic.hpp"

#include <fstream>
#include <memory>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;

namespace {

std::string line(const json& j) { return j.dump() + "\n"; }

json delegationJson(std::string id, std::string role, std::string description, std::string state, double started,
                    double ended, int calls, std::uint64_t tokens, std::string summary, json produced = json::array()) {
    return json{{"id", std::move(id)},
                {"role", std::move(role)},
                {"description", std::move(description)},
                {"state", std::move(state)},
                {"startedAt", started},
                {"endedAt", ended > 0.0 ? json(ended) : json(nullptr)},
                {"toolCalls", calls},
                {"tokens", tokens},
                {"rateLimited", false},
                {"summary", std::move(summary)},
                {"produced", std::move(produced)}};
}

ai::Activity toolStep(ai::ActivityKind kind, std::string title, std::string agent, std::string delegation,
                      std::string target = {}) {
    ai::Activity a;
    a.kind = kind;
    a.title = title;
    a.detail = title;
    a.agent = std::move(agent);
    a.delegation = std::move(delegation);
    a.target = std::move(target);
    a.mutates = true;
    return a;
}

ai::Activity delegationStep(ai::ActivityKind kind, const json& d) {
    ai::Activity a;
    a.kind = kind;
    a.title = d.value("description", std::string{});
    a.agent = d.value("role", std::string{});
    a.delegation = d.value("id", std::string{});
    a.data = d;
    return a;
}

// A finished two-agent iteration: art made a GLB and a preview, engine imported and routed.
std::shared_ptr<ai::AgentTask> twoAgentTask() {
    auto t = std::make_shared<ai::AgentTask>("An obelisk that answers the kick");
    ai::TaskOutcome o;
    o.success = true;
    o.summary = "The obelisk is in and answers the kick.";
    o.toolCalls = 5;
    o.iterations = 3;
    o.changedTargets = {"nodes/obelisk"};
    o.affected = json{{"nodes", {{"added", {"obelisk"}}}}};
    o.byAgent = json{{"avgen", {{"toolCalls", 1}}}, {"art", {{"toolCalls", 2}}}, {"engine", {{"toolCalls", 2}}}};
    o.delegations = json::array(
        {delegationJson("toolu_A", "art", "Carve the obelisk", "completed", 1.0, 40.0, 2, 18000, "Two parts: body and seams.",
                        json::array({{{"path", "art/preview/obelisk.png"}, {"bytes", 4800}, {"sha256", "abc"}},
                                     {{"path", "art/out/obelisk.glb"}, {"bytes", 91000}, {"sha256", "def"}}})),
         delegationJson("toolu_B", "engine", "Import the parts and route the kick", "completed", 41.0, 60.0, 2, 9000,
                        "Imported and routed.")});
    t->finish(o);
    return t;
}

} // namespace

TEST_CASE("A delegation record, an agent message and byAgent round-trip through the fold", "[ui][create][journal][agents]") {
    app::JournalDelegation d;
    d.id = "s-1/task-1/toolu_A";
    d.iteration = "s-1/task-1";
    d.agent = "art";
    d.description = "Carve the obelisk";
    d.state = "completed";
    d.startedAt = 2.5;
    d.endedAt = 44.0;
    d.toolCalls = 3;
    d.tokens = 18000;
    d.produced = {{"art/preview/obelisk.png", 48213, "abc123"}};
    d.at = "2026-12-08T10:00:00Z";
    app::JournalMessage said;
    said.id = agentMessageId("s-1/task-1", "toolu_A");
    said.iteration = "s-1/task-1";
    said.role = "agent";
    said.agent = "art";
    said.delegation = d.id;
    said.text = "Two parts: body (matte basalt) and seams.";
    said.at = d.at;
    app::JournalOutcome o;
    o.iteration = "s-1/task-1";
    o.state = "completed";
    o.byAgent = json{{"art", {{"toolCalls", 3}, {"tokens", {{"in", 7}, {"out", 3}, {"cached", 0}}}}}};
    o.at = d.at;
    app::JournalIteration it;
    it.id = "s-1/task-1";
    it.n = 1;
    it.request = "An obelisk";
    it.at = d.at;

    const std::string text = line(app::iterationRecord(it)) + line(app::delegationRecord(d)) + line(app::messageRecord(said)) +
                             line(app::outcomeRecord(o));
    const app::JournalState s = app::foldJournal(text);
    REQUIRE(s.delegations.size() == 1);
    const app::JournalDelegation& r = s.delegations[0];
    CHECK(r.id == d.id);
    CHECK(r.agent == "art");
    CHECK(r.state == "completed");
    CHECK(r.startedAt == 2.5);
    CHECK(r.endedAt == 44.0);
    CHECK(r.toolCalls == 3);
    CHECK(r.tokens == 18000);
    REQUIRE(r.produced.size() == 1);
    CHECK(r.produced[0].path == "art/preview/obelisk.png");
    CHECK(r.produced[0].bytes == 48213);
    CHECK(r.produced[0].sha256 == "abc123");
    CHECK(app::delegationToolUseId(r) == "toolu_A");
    REQUIRE(s.messages.size() == 1);
    CHECK(s.messages[0].role == "agent");
    CHECK(s.messages[0].agent == "art");
    CHECK(s.messages[0].delegation == d.id);
    CHECK(s.messages[0].text == said.text);
    REQUIRE(s.iterations.size() == 1);
    REQUIRE(s.iterations[0].outcome);
    CHECK(s.iterations[0].outcome->byAgent["art"]["toolCalls"] == 3);
    CHECK(s.report.skipped() == 0); // a delegation is a known type now
}

TEST_CASE("A later delegation record supersedes, unknown fields stay, and a bad one is counted", "[ui][create][journal][agents]") {
    json first = json{{"v", 1}, {"type", "delegation"}, {"id", "i/t"}, {"iteration", "i"}, {"agent", "engine"},
                      {"description", "Wire it"}, {"state", "failed"}, {"startedAt", 1.0}, {"endedAt", 2.0},
                      {"toolCalls", 1}, {"tokens", 5}, {"later", {{"field", true}}}, {"at", "x"}};
    json second = first;
    second["state"] = "completed";
    json noAgent = first;
    noAgent["id"] = "i/u";
    noAgent["agent"] = "";
    json badState = first;
    badState["id"] = "i/v";
    badState["state"] = "dancing";
    json badAgentMessage = json{{"v", 1}, {"type", "message"}, {"id", "m"}, {"role", "agent"}, {"text", "x"}}; // no agent
    const app::JournalState s = app::foldJournal(line(first) + line(second) + line(noAgent) + line(badState) +
                                                 line(badAgentMessage));
    REQUIRE(s.delegations.size() == 1);
    CHECK(s.delegations[0].state == "completed");
    CHECK(app::delegationRecord(s.delegations[0])["later"] == json{{"field", true}}); // kept on the way back out
    CHECK(s.report.invalid == 3);
    CHECK(s.messages.empty());
    // A torn delegation record at the end is the torn line, not a failure.
    const app::JournalState torn = app::foldJournal(line(first) + R"({"v":1,"type":"delegation","id":"i/)");
    CHECK(torn.delegations.size() == 1);
    CHECK(torn.report.torn == 1);
}

TEST_CASE("A finished iteration writes its delegations, the agents' words and byAgent, and they read back", "[ui][create][agents]") {
    IterationLog log;
    log.reset(app::JournalState{}, "s-1");
    const auto task = twoAgentTask();
    const auto records = log.sync({task}, "2026-12-08T10:00:00Z");
    // iteration, person message, then at the finish: two delegations, two agent messages, the orchestrator's words, outcome.
    std::vector<std::string> kinds;
    for (const json& r : records) {
        kinds.push_back(r["type"].get<std::string>() + (r["type"] == "message" ? ":" + r["role"].get<std::string>() : ""));
    }
    const std::vector<std::string> expected{"iteration",  "message:person", "delegation", "message:agent", "delegation",
                                            "message:agent", "outcome",       "message:orchestrator"};
    CHECK(kinds == expected);
    const json& outcome = records[6];
    CHECK(outcome["byAgent"]["art"]["toolCalls"] == 2); // copied verbatim
    const json& art = records[2];
    CHECK(art["id"] == "s-1/" + task->id() + "/toolu_A");
    CHECK(art["agent"] == "art");
    CHECK(art["produced"].size() == 2);
    CHECK(records[3]["id"] == "s-1/" + task->id() + "/a/toolu_A");
    CHECK(records[3]["delegation"] == art["id"]);

    // Across a restart: write them as lines, fold, and the thread says the same.
    std::string text;
    for (const json& r : records) {
        text += line(r);
    }
    IterationLog reopened;
    reopened.reset(app::foldJournal(text), "s-2");
    REQUIRE(reopened.iterations().size() == 1);
    const Iteration& it = reopened.iterations()[0];
    REQUIRE(it.delegations.size() == 2);
    CHECK(it.outcome->byAgent["engine"]["toolCalls"] == 2);
    const std::vector<DelegationView> views = delegationViews(it, reopened.messages());
    REQUIRE(views.size() == 2);
    CHECK(views[0].agent == "art");
    CHECK(views[0].description == "Carve the obelisk");
    CHECK(views[0].summary == "Two parts: body and seams.");
    CHECK(views[0].tokens == 18000);
    CHECK(views[0].produced.size() == 2);
    CHECK(views[1].agent == "engine");

    // The same views from the live task as from the journal, apart from the live-only ids.
    const std::vector<DelegationView> live = delegationViews(log.iterations()[0]);
    REQUIRE(live.size() == 2);
    CHECK(live[0].id == views[0].id);
    CHECK(live[1].summary == views[1].summary);
}

TEST_CASE("The thread shows a folded row per delegation from the journal, and the agent's words only inside it",
          "[ui][create][thread][agents]") {
    IterationLog log;
    log.reset(app::JournalState{}, "s-1");
    const auto task = twoAgentTask();
    std::string text;
    for (const json& r : log.sync({task}, "2026-12-08T10:00:00Z")) {
        text += line(r);
    }
    IterationLog reopened;
    reopened.reset(app::foldJournal(text), "s-2");
    ThreadInputs in;
    in.log = &reopened;
    const std::vector<ThreadRow> rows = buildThread(in);
    std::vector<const ThreadRow*> agents;
    std::size_t orchestrator = 0;
    for (const ThreadRow& r : rows) {
        if (r.kind == ThreadRowKind::Delegation) {
            agents.push_back(&r);
        }
        if (r.kind == ThreadRowKind::Orchestrator) {
            ++orchestrator;
        }
        CHECK(r.text.find("Two parts") == std::string::npos); // never a row of its own
    }
    REQUIRE(agents.size() == 2);
    CHECK(orchestrator == 1); // the closing message of the iteration
    const DelegationCard& art = agents[0]->delegation;
    CHECK(art.chip == "ART");
    CHECK(art.description == "Carve the obelisk");
    CHECK(art.state == "done");
    CHECK(art.headline == "Done \xc2\xb7 39 s");
    CHECK(art.stats == "2 calls \xc2\xb7 2 files \xc2\xb7 18k tokens");
    CHECK(art.closing == "Two parts: body and seams.");
    CHECK(art.produced == std::vector<std::string>{"art/preview/obelisk.png", "art/out/obelisk.glb"});
    CHECK(art.steps.empty()); // steps are kept only while the run that made them is open
    CHECK(agents[1]->delegation.chip == "ENGINE");
    CHECK(agents[1]->key != agents[0]->key);
    // Copy chat carries the agents' rows, verbatim.
    const std::string copied = conversationText(rows);
    CHECK(copied.find("Art agent: Carve the obelisk") != std::string::npos);
    CHECK(copied.find("Art agent: Two parts: body and seams.") != std::string::npos);
}

TEST_CASE("A live iteration puts each delegation's row where it began, with its calls inside it", "[ui][create][thread][agents]") {
    auto task = std::make_shared<ai::AgentTask>("An obelisk");
    task->setState(ai::TaskState::WaitingForModel);
    const json art = delegationJson("toolu_A", "art", "Carve the obelisk", "running", 1.0, 0.0, 0, 0, "");
    const json engine = delegationJson("toolu_B", "engine", "Wire it", "running", 1.5, 0.0, 0, 0, "");
    ai::Activity said;
    said.kind = ai::ActivityKind::ModelText;
    said.detail = "I'll have the art agent carve it and the engine agent wire it up.";
    task->append(said);
    task->append(delegationStep(ai::ActivityKind::DelegationStarted, art));
    task->append(delegationStep(ai::ActivityKind::DelegationStarted, engine));
    task->append(toolStep(ai::ActivityKind::ToolStarted, "asset.import", "art", "toolu_A", "art/out/body.glb"));
    task->append(toolStep(ai::ActivityKind::ToolCompleted, "asset.import", "art", "toolu_A", "art/out/body.glb"));
    task->append(toolStep(ai::ActivityKind::ToolStarted, "route.add", "engine", "toolu_B", "audio.kick"));
    task->append(toolStep(ai::ActivityKind::ToolStarted, "scene.get", "avgen", ""));

    IterationLog log;
    log.reset(app::JournalState{}, "s-1");
    (void)log.sync({task}, "2026-12-08T10:00:00Z");
    ThreadInputs in;
    in.log = &log;
    const std::vector<ThreadRow> rows = buildThread(in);
    std::vector<ThreadRowKind> order;
    for (const ThreadRow& r : rows) {
        order.push_back(r.kind);
    }
    // Section, You, the orchestrator's words, the two agents, the orchestrator's own step, Working.
    const std::vector<ThreadRowKind> expected{ThreadRowKind::Section,      ThreadRowKind::Person,     ThreadRowKind::Orchestrator,
                                              ThreadRowKind::Delegation,   ThreadRowKind::Delegation, ThreadRowKind::Activity,
                                              ThreadRowKind::Working};
    CHECK(order == expected);
    const DelegationCard& a = rows[3].delegation;
    CHECK(a.state == "working");
    REQUIRE(a.steps.size() == 1);
    CHECK(a.steps[0].title == "asset.import");
    CHECK_FALSE(a.steps[0].running);
    CHECK(a.stats == "1 call");
    CHECK(rows[4].delegation.steps[0].running);
    CHECK(rows[4].delegation.headline.find("Working \xc2\xb7 route.add") == 0);
    CHECK(rows[5].title == "scene.get"); // the orchestrator's call is still its own row
    const std::string& working = rows[6].text;
    CHECK(working.find("Art: working") != std::string::npos);
    CHECK(working.find("Engine: route.add") != std::string::npos);
    CHECK(working.find("2 agents") != std::string::npos);

    // The header names each running agent and what it is doing.
    HeaderFacts f;
    f.configured = true;
    f.projectOpen = true;
    f.newest = log.newest();
    const HeaderState h = headerFor(f);
    CHECK(h.chip == "Iteration 1 \xc2\xb7 Working");
    CHECK(h.activity.find("Art: working") == 0);
    CHECK(h.activity.find("Engine: route.add") != std::string::npos);
    CHECK(h.agents.empty());
}

TEST_CASE("A held iteration says why on the agent's row, and a rolled-back one says so", "[ui][create][thread][agents]") {
    auto task = std::make_shared<ai::AgentTask>("x");
    task->append(delegationStep(ai::ActivityKind::DelegationStarted,
                                delegationJson("toolu_A", "art", "Carve", "running", 1.0, 0.0, 0, 0, "")));
    ai::TaskHold hold;
    hold.reason = ai::TaskHold::Reason::Show;
    hold.showReasons = {"output"};
    task->setState(ai::TaskState::Held);
    task->setHold(hold);
    IterationLog log;
    log.reset(app::JournalState{}, "s-1");
    (void)log.sync({task}, "2026-12-08T10:00:00Z");
    ThreadInputs in;
    in.log = &log;
    const std::vector<ThreadRow> rows = buildThread(in);
    const ThreadRow* d = nullptr;
    for (const ThreadRow& r : rows) {
        if (r.kind == ThreadRowKind::Delegation) {
            d = &r;
        }
    }
    REQUIRE(d != nullptr);
    CHECK(d->delegation.state == "held");
    CHECK(d->delegation.headline == "Held: show");

    // Stopped: the iteration is rolled back, so what the agent did is too.
    auto stopped = std::make_shared<ai::AgentTask>("y");
    ai::TaskOutcome o;
    o.cancelled = true;
    o.rolledBack = true;
    o.summary = "Stopped.";
    o.delegations = json::array({delegationJson("toolu_S", "art", "Carve", "stopped", 1.0, 5.0, 1, 0, "")});
    stopped->finish(o);
    stopped->setState(ai::TaskState::Cancelled);
    IterationLog log2;
    log2.reset(app::JournalState{}, "s-1");
    (void)log2.sync({stopped}, "2026-12-08T10:00:00Z");
    in.log = &log2;
    const std::vector<ThreadRow> rows2 = buildThread(in);
    const auto it = std::find_if(rows2.begin(), rows2.end(), [](const ThreadRow& r) { return r.kind == ThreadRowKind::Delegation; });
    REQUIRE(it != rows2.end());
    CHECK(it->delegation.state == "rolledback");
    CHECK(it->delegation.headline == "Rolled back \xc2\xb7 4 s");
}

TEST_CASE("Details > Steps offers a chip per agent only when an agent worked", "[ui][create][agents]") {
    std::vector<ai::Activity> steps{toolStep(ai::ActivityKind::ToolStarted, "scene.get", "avgen", ""),
                                    toolStep(ai::ActivityKind::ToolStarted, "scene.set", "", "")};
    CHECK(stepFilterChips(steps).empty()); // nobody but the orchestrator: no filter, nothing changes
    steps.push_back(delegationStep(ai::ActivityKind::DelegationStarted, delegationJson("toolu_A", "art", "Carve", "running", 1, 0, 0, 0, "")));
    steps.push_back(toolStep(ai::ActivityKind::ToolStarted, "asset.import", "art", "toolu_A"));
    steps.push_back(toolStep(ai::ActivityKind::ToolStarted, "route.add", "engine", "toolu_B"));
    steps.push_back(toolStep(ai::ActivityKind::ToolStarted, "asset.get", "art", "toolu_A"));
    const std::vector<StepFilterChip> chips = stepFilterChips(steps);
    REQUIRE(chips.size() == 4);
    CHECK(chips[0].label == "All");
    CHECK(chips[0].count == 6);
    CHECK(chips[1].role == "avgen");
    CHECK(chips[1].count == 3); // the two calls and the hand-off itself
    CHECK(chips[2].role == "art");
    CHECK(chips[2].count == 2);
    CHECK(chips[3].role == "engine");
    CHECK(chips[3].count == 1);
    CHECK(filterSteps(steps, "").size() == 6);
    CHECK(filterSteps(steps, "art").size() == 2);
    CHECK(filterSteps(steps, "engine").front().title == "route.add");
    CHECK(filterSteps(steps, "avgen").size() == 3);
    CHECK(agentChip("art") == "ART");
    CHECK(agentChip("avgen") == "ORCH");
    CHECK(agentLabel("engine") == "Engine");
}

TEST_CASE("A result is authored by provenance.actor, and an agent's previews are cards in their iteration",
          "[ui][create][results][agents]") {
    const auto output = [](std::string job, json actor) {
        json prov = json::object();
        if (!actor.is_null()) {
            prov["actor"] = std::move(actor);
        }
        return json{{"job", job},
                    {"kind", "capture"},
                    {"created", "2026-12-08T10:00:20Z"},
                    {"files", json::array({{{"path", "/p/renders/" + job + ".png"}, {"present", true}, {"sha256", "h"}}})},
                    {"provenance", prov},
                    {"current", true}};
    };
    const json result{{"outputs", json::array({output("job-1", {{"role", "avgen"}}), output("job-2", {{"role", "art"}}),
                                               output("job-3", {{"role", "engine"}, {"delegation", "toolu_B"}}),
                                               output("job-4", {{"role", "person"}}), output("job-5", {{"role", "mcp:tool"}}),
                                               output("job-6", nullptr)})}};
    const std::vector<ResultCard> cards = parseOutputs(result);
    REQUIRE(cards.size() == 6);
    CHECK(cards[0].author == "Orchestrator");
    CHECK(cards[1].author == "Art agent");
    CHECK(cards[2].author == "Engine agent");
    CHECK(cards[3].author.empty()); // the person: the job feed's source ("Render panel") says more
    CHECK(cards[4].author.empty());
    CHECK(cards[5].author.empty());
    CHECK(cards[1].actor == "art");

    // The job feed fills only what the engine's actor did not name.
    IterationLog log;
    log.reset(app::foldJournal([] {
                  app::JournalIteration it;
                  it.id = "s-1/task-1";
                  it.n = 1;
                  it.at = "2026-12-08T10:00:00Z";
                  app::JournalOutcome o;
                  o.iteration = it.id;
                  o.state = "completed";
                  o.at = "2026-12-08T10:01:00Z";
                  app::JournalDelegation d;
                  d.id = "s-1/task-1/toolu_A";
                  d.iteration = it.id;
                  d.agent = "art";
                  d.state = "completed";
                  d.at = o.at;
                  d.produced = {{"art/preview/obelisk.png", 10, "abc"}, {"art/out/obelisk.glb", 20, "def"},
                                {"art/scratch/notes.png", 5, "ghi"}, {"art/preview/wave.mp4", 9, "jkl"}, {"art/out/wave.mp4", 9, "mno"}};
                  return line(app::iterationRecord(it)) + line(app::delegationRecord(d)) + line(app::outcomeRecord(o));
              }()),
              "s-2");
    const std::vector<ResultCard> previews =
        agentPreviewCards(log, "/project", [](const std::filesystem::path& f) { return f.filename() != "gone.png"; });
    REQUIRE(previews.size() == 2); // only the picture and the film under a preview folder
    CHECK(previews[1].kind == ResultKind::Clip);
    CHECK(previews[1].video == "/project/art/preview/wave.mp4");
    CHECK(previews[1].image.empty());
    CHECK(previews[1].present);
    CHECK(previews[0].author == "Art agent");
    CHECK(previews[0].art);
    CHECK(previews[0].image == "/project/art/preview/obelisk.png");
    CHECK(previews[0].imageHash == "abc");
    CHECK(previews[0].present);
    CHECK(previews[0].iteration == "s-1/task-1");
    CHECK(previews[0].job.starts_with("agent:"));

    const std::map<std::string, std::string> sources{{"job-1", "Assistant"}, {"job-2", "Assistant"}, {"job-4", "Render panel"}};
    const std::vector<ResultGroup> groups =
        groupResults(cards, iterationWindows(log), ResultFilter::Everything, sources, {}, previews);
    const ResultGroup* g = nullptr;
    for (const ResultGroup& e : groups) {
        if (e.iteration == "s-1/task-1") {
            g = &e;
        }
    }
    REQUIRE(g != nullptr);
    bool found = false;
    for (const ResultCard& c : g->cards) {
        found = found || (c.art && c.author == "Art agent");
        if (c.job == "job-2") {
            CHECK(c.author == "Art agent"); // the engine's actor, not the job feed's "Assistant"
        }
        if (c.job == "job-4") {
            CHECK(c.author == "Render panel");
        }
    }
    CHECK(found);
    // Clips leave the stills out.
    CHECK(groupResults(cards, iterationWindows(log), ResultFilter::Clips, sources, {}, previews).empty());
}

TEST_CASE("a row measured at another width keeps its measured height until it is drawn again", "[create][thread]") {
    // An expanded delegation row is much taller than its estimate; a width change (the scrollbar appearing) must not
    // send it back to the estimate, or the next rows draw over it.
    CHECK(rowLayoutHeight(true, 240.0f, 62.0f) == 240.0f);
    CHECK(rowLayoutHeight(true, 240.0f, 62.0f) == 240.0f);
    CHECK(rowLayoutHeight(false, 0.0f, 62.0f) == 62.0f);
    CHECK(rowLayoutHeight(false, 55.0f, 62.0f) == 62.0f);
}
