// ADR-2450 (C2 Piece 5): per-agent usage, without a window. What is checked:
//   - the usage rows and Details > Usage's lines are copied from `byAgent` in the plan's order, with each role's model;
//   - the weekly share across an iteration is the two utilisation readings' difference, never negative, and silent when
//     either reading is missing; the journal keeps both and an old outcome without them reads back empty;
//   - the change list's chips count the rows each agent named from `affected.attribution`, filter the rows, and appear only
//     when an agent other than the orchestrator made a change ("Unattributed" only when a row has it);
//   - a decision raised by an agent's call names that agent on its card and in the journal, and an orchestrator's does not;
//   - the status bar's agent item names the running agents and its tooltip has one line per agent and the weekly share.

#include "ui/shell/status_logic.hpp"
#include "ui/workspace/change_set_logic.hpp"
#include "ui/workspace/create_decision_logic.hpp"
#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_usage_logic.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <memory>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;
namespace sh = avgen::ui::shell;

namespace {

json threeAgents() {
    return json{{"engine", {{"toolCalls", 2}, {"tokens", {{"in", 9800}, {"out", 900}, {"cached", 22000}}}, {"seconds", 30.0}}},
                {"avgen", {{"toolCalls", 4}, {"tokens", {{"in", 6100}, {"out", 1200}, {"cached", 40000}}}, {"seconds", 720.0}}},
                {"art", {{"toolCalls", 3}, {"tokens", {{"in", 31000}, {"out", 4400}, {"cached", 120000}}}, {"seconds", 41.0}}}};
}

ai::Activity step(ai::ActivityKind kind, std::string title, std::string agent, std::string delegation) {
    ai::Activity a;
    a.kind = kind;
    a.title = std::move(title);
    a.agent = std::move(agent);
    a.delegation = std::move(delegation);
    return a;
}

ai::Activity started(const std::string& id, const std::string& role, double at) {
    ai::Activity a;
    a.kind = ai::ActivityKind::DelegationStarted;
    a.title = "Do " + role;
    a.agent = role;
    a.delegation = id;
    a.data = json{{"id", id}, {"role", role}, {"description", "Do " + role}, {"state", "running"}, {"startedAt", at},
                  {"toolCalls", 0}, {"tokens", 0}, {"summary", ""}, {"produced", json::array()}};
    return a;
}

} // namespace

TEST_CASE("Usage rows come from byAgent in the plan's order with each role's model", "[ui][create][usage]") {
    CHECK(compactCount(340) == "340");
    CHECK(compactCount(6100) == "6.1k");
    CHECK(compactCount(31000) == "31.0k");
    CHECK(compactCount(120000) == "120k");
    CHECK(compactCount(2'500'000) == "2.5M");

    const std::vector<AgentUsage> rows = agentUsage(threeAgents(), "opus");
    REQUIRE(rows.size() == 3);
    CHECK(rows[0].label == "Orchestrator");
    CHECK(rows[0].model == "opus");
    CHECK(rows[1].label == "Art");
    CHECK(rows[2].label == "Engine");
    CHECK(rows[1].in == 31000);
    CHECK(rows[1].tokens() == 35400);
    CHECK(rows[2].toolCalls == 2);
    CHECK_FALSE(rows[1].model.empty()); // the role table's
    CHECK(agentUsage(json(nullptr)).empty());
    CHECK(agentUsage(json::array()).empty());

    const UsageSummary s = usageSummary(3, threeAgents(), 720.0, "Studio", {0.604, 0.619}, "opus");
    CHECK(s.heading == "Usage  #3  12 min  Account: Studio");
    REQUIRE(s.rows.size() == 3);
    CHECK(s.rows[0].tokens == "6.1k in \xc2\xb7 1.2k out");
    CHECK(s.rows[0].cache == "(cache 40.0k)");
    CHECK(s.weekly == "Weekly limit: 60.4% -> 61.9% across this iteration (from Claude Code's reports)");
    const UsageSummary none = usageSummary(1, json(nullptr), -1.0, "", {}, "");
    CHECK(none.heading == "Usage  #1");
    CHECK(none.rows.empty());
    CHECK_FALSE(none.note.empty());
    CHECK(none.weekly.empty());
}

TEST_CASE("The weekly share is the difference of the two readings and silent without both", "[ui][create][usage]") {
    CHECK(weeklyShareText({0.604, 0.618}) == "about 1.4% of the weekly limit");
    CHECK(weeklyShareText({0.5, 0.5}) == "less than 0.1% of the weekly limit");
    CHECK(weeklyShareText({0.9, 0.1}) == "less than 0.1% of the weekly limit"); // the week reset in between: never negative
    CHECK(weeklyShareText({0.5, std::nullopt}).empty());
    CHECK(weeklyShareText({std::nullopt, 0.5}).empty());
    CHECK_FALSE(WeeklyReading{}.share());
}

TEST_CASE("The journal keeps the weekly readings and an outcome without them reads back empty", "[ui][create][usage][journal]") {
    app::JournalOutcome o;
    o.iteration = "s-1/task-1";
    o.state = "completed";
    o.weeklyBefore = 0.604;
    o.weeklyAfter = 0.619;
    o.byAgent = threeAgents();
    o.at = "2026-12-09T10:00:00Z";
    app::JournalIteration it;
    it.id = o.iteration;
    it.n = 1;
    it.at = o.at;
    const std::string text = app::iterationRecord(it).dump() + "\n" + app::outcomeRecord(o).dump() + "\n";
    const app::JournalState s = app::foldJournal(text);
    REQUIRE(s.iterations.size() == 1);
    REQUIRE(s.iterations[0].outcome);
    CHECK_THAT(*s.iterations[0].outcome->weeklyBefore, Catch::Matchers::WithinAbs(0.604, 1e-9));
    CHECK_THAT(*s.iterations[0].outcome->weeklyAfter, Catch::Matchers::WithinAbs(0.619, 1e-9));
    CHECK(s.iterations[0].outcome->byAgent == threeAgents());

    o.weeklyBefore.reset();
    o.weeklyAfter.reset();
    const app::JournalState old = app::foldJournal(app::iterationRecord(it).dump() + "\n" + app::outcomeRecord(o).dump() + "\n");
    REQUIRE(old.iterations[0].outcome);
    CHECK_FALSE(old.iterations[0].outcome->weeklyBefore);
    CHECK_FALSE(old.iterations[0].outcome->weeklyAfter);
}

TEST_CASE("The change list's chips count what each agent named and filter the rows", "[ui][create][changes][agents]") {
    const json affected{
        {"nodes", {{"added", json::array({"obelisk_body", "obelisk_seams"})}}},
        {"parameters", {{"changed", json::array({"nodes/obelisk_seams/emissiveBoost", "scene/fogDensity"})}}},
        {"routes", {{"added", json::array({{{"source", "audio.kick"}, {"target", "nodes/obelisk_seams/emissiveBoost"}}})}}},
        {"files", {{"created", json::array({"art/out/obelisk_body.glb"})}}},
        {"jobs", json::array({"job-41"})},
        {"attribution",
         {{"nodes", {{"obelisk_body", {"art"}}, {"obelisk_seams", {"art"}}}},
          {"parameters", {{"nodes/obelisk_seams/emissiveBoost", {"engine"}}, {"scene/fogDensity", {"avgen"}}}},
          {"routes", json::array({{{"route", {{"source", "audio.kick"}, {"target", "nodes/obelisk_seams/emissiveBoost"}}},
                                   {"actors", {"engine"}}}})},
          {"files", {{"art/out/obelisk_body.glb", {"art"}}}},
          {"jobs", {{"job-41", {"avgen"}}}}}}};
    const std::vector<ChangeGroup> groups = groupAffected(affected);
    const std::vector<AgentChip> chips = agentChips(groups);
    REQUIRE(chips.size() == 4);
    CHECK(chips[0].label == "All");
    CHECK(chips[0].count == 7);
    CHECK(chips[1].label == "Art");
    CHECK(chips[1].count == 3);
    CHECK(chips[2].label == "Engine");
    CHECK(chips[2].count == 2);
    CHECK(chips[3].label == "Orchestrator");
    CHECK(chips[3].count == 2);

    const std::vector<ChangeGroup> art = filterByAgent(groups, "art");
    std::size_t rows = 0;
    for (const ChangeGroup& g : art) {
        rows += g.rows.size();
        for (const ChangeRow& r : g.rows) {
            CHECK(actorWords(r.actors) == "ART");
        }
    }
    CHECK(rows == 3);
    CHECK(filterByAgent(groups, "").size() == groups.size());
    CHECK(filterByAgent(groups, "avgen").size() == 2); // the fog value and the job
    CHECK(filterByAgent(groups, "nobody").empty());

    // Only the orchestrator, or no attribution at all: nothing to filter.
    json orchestrated = affected;
    for (auto& [k, v] : orchestrated["attribution"]["nodes"].items()) {
        v = json::array({"avgen"});
    }
    orchestrated["attribution"]["parameters"]["nodes/obelisk_seams/emissiveBoost"] = json::array({"avgen"});
    orchestrated["attribution"]["routes"][0]["actors"] = json::array({"avgen"});
    orchestrated["attribution"]["files"]["art/out/obelisk_body.glb"] = json::array({"avgen"});
    CHECK(agentChips(groupAffected(orchestrated)).empty());
    json bare = affected;
    bare.erase("attribution");
    CHECK(agentChips(groupAffected(bare)).empty());

    // "Unattributed" appears only when a row has it, and last.
    json unknown = affected;
    unknown["attribution"]["jobs"]["job-41"] = json::array({"unattributed"});
    const std::vector<AgentChip> withUnknown = agentChips(groupAffected(unknown));
    CHECK(withUnknown.back().label == "Unattributed");
    CHECK(withUnknown.back().count == 1);
    CHECK(actorWords({"art", "engine"}) == "ART + ENGINE");
}

TEST_CASE("An iteration only the orchestrator changed shows no chips, yet every change is named (ADR-2620)",
          "[ui][create][agents]") {
    // The real run's iteration 2: the art agent's import was refused, so only the orchestrator changed the scene.
    const json affected = {
        {"parameters", {{"changed", json::array({"nodes/obelisk_body/emissiveBoost"})}}},
        {"routes", {{"changed", json::array({{{"source", "beat.pulse"}, {"target", "nodes/obelisk_body/emissiveBoost"}, {"component", -1}}})}}},
        {"nodes", {{"changed", json::array({"obelisk_body"})}}},
        {"attribution",
         {{"parameters", {{"nodes/obelisk_body/emissiveBoost", {"avgen"}}}},
          {"nodes", {{"obelisk_body", {"avgen"}}}},
          {"routes", json::array({{{"route", {{"source", "beat.pulse"}, {"target", "nodes/obelisk_body/emissiveBoost"}, {"component", -1}}}, {"actors", {"avgen"}}}})}}}};
    const std::vector<ChangeGroup> groups = groupAffected(affected);
    CHECK(agentChips(groups).empty());
    const AttributionTally tally = attributionTally(groups);
    CHECK(tally.rows > 0);
    CHECK(tally.unattributed == 0);

    json bare = affected;
    bare.erase("attribution");
    const AttributionTally none = attributionTally(groupAffected(bare));
    CHECK(none.rows > 0);
    CHECK(none.unattributed == none.rows);
    CHECK(attributionTally({}).rows == 0);
}

TEST_CASE("A decision names the agent whose call raised it", "[ui][create][decision][agents]") {
    ai::Decision d;
    d.id = "task-1/d1";
    d.kind = ai::DecisionKind::YesNo;
    d.prompt = "models/obelisk_body.glb exists. Import it beside the old one?";
    d.options = {{"yes", "Yes, as a version", false}, {"no", "No", false}};
    d.defaultOption = "no";
    d.tool = "asset.import";
    d.agent = "art";
    ai::TaskHold hold;
    hold.reason = ai::TaskHold::Reason::Decision;
    hold.decision = d;
    const auto card = heldCardFor(std::optional<ai::TaskHold>(hold));
    REQUIRE(card);
    CHECK(card->title == "Art agent asks");
    CHECK(card->agent == "art");
    CHECK(card->options.size() == 2);
    CHECK(heldChip(std::optional<ai::TaskHold>(hold)) == "Waiting for you");

    d.agent = "avgen";
    hold.decision = d;
    CHECK(heldCardFor(std::optional<ai::TaskHold>(hold))->title == "Waiting for you");
    d.agent.clear();
    hold.decision = d;
    CHECK(heldCardFor(std::optional<ai::TaskHold>(hold))->title == "Waiting for you");
    CHECK(d.toJson()["agent"] == "");

    // The journal keeps who asked, and the closed row says so; an older record has no agent and reads as before.
    d.agent = "engine";
    ai::DecisionRecord rec;
    rec.decision = d;
    rec.answer = "yes";
    rec.answeredBy = "person";
    rec.applied = true;
    const app::JournalDecision j = journalDecisionFrom(rec, "s-1/task-1", "s-1", "2026-12-09T10:00:00Z");
    CHECK(j.agent == "engine");
    const auto back = app::parseDecision(app::decisionRecord(j));
    REQUIRE(back);
    CHECK(back->agent == "engine");
    CHECK(closedDecisionText(*back).starts_with("Engine agent asked: "));
    app::JournalDecision plain = *back;
    plain.agent.clear();
    CHECK_FALSE(closedDecisionText(plain).starts_with("Engine agent"));
}

TEST_CASE("The status bar's agent item names the running agents and its tooltip has a line for each", "[ui][create][usage][agents]") {
    auto task = std::make_shared<ai::AgentTask>("An obelisk that answers the kick");
    task->setState(ai::TaskState::WaitingForModel);
    task->append(started("toolu_A", "art", 1.0));
    task->append(started("toolu_B", "engine", 1.5));
    task->append(step(ai::ActivityKind::ToolStarted, "blender.run", "art", "toolu_A"));
    task->append(step(ai::ActivityKind::ToolStarted, "route.add", "engine", "toolu_B"));
    task->append(step(ai::ActivityKind::ToolStarted, "scene.get", "avgen", ""));

    IterationLog log;
    log.reset(app::JournalState{}, "s-1");
    log.setWeeklyProbe([] { return std::optional<double>(0.604); });
    (void)log.sync({task}, "2026-12-09T10:00:00Z");
    REQUIRE(log.newest() != nullptr);
    CHECK(log.newest()->weeklyBefore == 0.604);

    LiveAgents live;
    live.byAgent = json{{"avgen", {{"toolCalls", 1}, {"tokens", {{"in", 5000}, {"out", 1000}, {"cached", 0}}}, {"seconds", 50.0}}},
                        {"art", {{"toolCalls", 3}, {"tokens", {{"in", 16000}, {"out", 2000}, {"cached", 0}}}, {"seconds", 41.0}}},
                        {"engine", {{"toolCalls", 0}, {"tokens", {{"in", 1800}, {"out", 200}, {"cached", 0}}}, {"seconds", 10.0}}}};
    live.orchestratorModel = "opus";
    log.setWeeklyProbe([] { return std::optional<double>(0.618); });
    const std::vector<ui::studio::AgentTask> tasks = agentsProjection(log, &live);
    REQUIRE(tasks.size() == 1);
    REQUIRE(tasks[0].lines.size() == 3);
    CHECK(tasks[0].lines[0].label == "Orchestrator");
    CHECK(tasks[0].lines[0].waiting);
    CHECK(tasks[0].lines[0].step == "scene.get");
    CHECK(tasks[0].lines[1].label == "Art");
    CHECK(tasks[0].lines[1].running);
    CHECK(tasks[0].lines[1].step == "blender.run");
    CHECK(tasks[0].lines[1].tokens == 18000);
    CHECK(tasks[0].lines[2].label == "Engine");
    REQUIRE(tasks[0].weeklyShare);
    CHECK_THAT(*tasks[0].weeklyShare, Catch::Matchers::WithinAbs(1.4, 1e-6));

    ui::studio::AgentsSlice slice;
    slice.tasks = tasks;
    const std::string text = sh::agentText(slice);
    CHECK(text.starts_with("Claude \xc2\xb7 2 agents: Art blender.run "));
    CHECK(text.find("Engine route.add") != std::string::npos);
    const std::string tip = sh::agentTip(slice);
    CHECK(tip.find("Orchestrator  \xc2\xb7  waiting for agents  \xc2\xb7  1 call  \xc2\xb7  6.0k tokens") != std::string::npos);
    CHECK(tip.find("Art  \xc2\xb7  blender.run (") != std::string::npos);
    CHECK(tip.find("3 calls  \xc2\xb7  18.0k tokens") != std::string::npos);
    CHECK(tip.find("This iteration so far: about 1.4% of the weekly limit") != std::string::npos);

    // Held reads as it does today, not as a list of agents.
    slice.tasks[0].phase = ui::studio::AgentTask::Phase::Held;
    CHECK(sh::agentText(slice).starts_with("Claude held: "));

    // An iteration with no delegation reads exactly as before.
    auto plain = std::make_shared<ai::AgentTask>("Brighter fog");
    plain->setState(ai::TaskState::WaitingForModel);
    plain->append(step(ai::ActivityKind::ToolStarted, "scene.set_parameter", "avgen", ""));
    IterationLog one;
    one.reset(app::JournalState{}, "s-2");
    (void)one.sync({plain}, "2026-12-09T10:00:00Z");
    ui::studio::AgentsSlice single;
    single.tasks = agentsProjection(one, &live);
    CHECK(single.tasks[0].lines.empty());
    CHECK(sh::agentText(single) == "Claude working: scene.set_parameter");
}

TEST_CASE("What was new to the model is counted as in, its cache apart; a share says about", "[ui][create][usage][adr3275]") {
    // The first real live chat request (Claude Code 2.1.357, Haiku), as its transcript counts it.
    const json by{{"avgen", {{"toolCalls", 1}, {"tokens", {{"in", 16}, {"out", 1828}, {"cached", 95126}, {"cacheWrite", 22102}}}}},
                  {"engine", {{"toolCalls", 12}, {"tokens", {{"in", 26}, {"out", 1307}, {"cached", 924954}, {"cacheWrite", 78803}, {"outShared", true}}}}}};
    const UsageSummary s = usageSummary(1, by, 23.0, "", {});
    REQUIRE(s.rows.size() == 2);
    CHECK(s.rows[0].tokens == "22.1k in \xc2\xb7 1.8k out");
    CHECK(s.rows[0].cache == "(cache 95.1k)");
    CHECK(s.rows[1].tokens == "78.8k in \xc2\xb7 about 1.3k out");
    CHECK(agentUsage(by)[1].tokens() == 26 + 78803 + 1307);
}
