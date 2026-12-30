// ADR-2451 (C2 Piece 6): Settings > Claude > Agents and the limits that follow it, without a window. What is checked:
//   - the agents' switches, models, effort, agents-at-once and Blender paths round-trip through the settings file, an
//     unusable value falls back to its default, and nothing token-shaped is accepted;
//   - a plan leaves a disabled role out and overrides a role's model and effort;
//   - runs have no caps (ADR-2652): an old file's "limits" load and are dropped; an agent definition has no maxTurns;
//   - the weekly guard speaks at 90% and above, in whole percents, and is silent below it or without a reading.

#include "ai/agent_roles.hpp"
#include "ai/agent_task.hpp"
#include "ai/control_plane.hpp"
#include "app/claude_accounts.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "ui/workspace/create_logic.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen;
using nlohmann::json;
namespace cl = avgen::app::claude;

TEST_CASE("Agent settings: the defaults are the plan's and a round trip keeps every field", "[app][claude][agents][adr2451]") {
    const cl::ClaudeSettings fresh;
    CHECK(fresh.agents.engine == cl::AgentChoice{true, "sonnet", "medium"});
    CHECK(fresh.agents.art == cl::AgentChoice{true, "opus", "high"});
    CHECK(fresh.agents.atOnce == 3);

    cl::ClaudeSettings s;
    s.agents.engine = {false, "haiku", "low"};
    s.agents.art = {true, "claude-opus-4-1", "max"};
    s.agents.atOnce = 3;
    s.agents.blender = "/Applications/Blender.app";
    s.agents.blenderMcp = "/opt/blender-mcp/bin/blender-mcp";
    const auto back = cl::ClaudeSettings::fromJson(s.toJson());
    REQUIRE(back.has_value());
    CHECK(back->agents == s.agents);
}

TEST_CASE("Agent settings: an unusable value falls back, the cap is clamped, a relative path is dropped",
          "[app][claude][agents][adr2451]") {
    const json doc{{"agents",
                    {{"engine", {{"enabled", "yes"}, {"model", "a b"}, {"effort", "extreme"}}},
                     {"art", {{"enabled", false}, {"model", "sonnet"}}},
                     {"atOnce", 9},
                     {"blender", "relative/Blender"}}}};
    const auto s = cl::ClaudeSettings::fromJson(doc);
    REQUIRE(s.has_value());
    CHECK(s->agents.engine == cl::AgentChoice{true, "sonnet", "medium"}); // each bad field keeps its default
    CHECK(s->agents.art == cl::AgentChoice{false, "sonnet", "high"});
    CHECK(s->agents.atOnce == 3);
    CHECK(s->agents.blender.empty());

    const auto low = cl::ClaudeSettings::fromJson(json{{"agents", {{"atOnce", 0}}}});
    REQUIRE(low.has_value());
    CHECK(low->agents.atOnce == 1);
    // A settings file from before this piece (only the Blender paths) reads with the defaults for the rest.
    const auto old = cl::ClaudeSettings::fromJson(json{{"agents", {{"blender", "/Applications/Blender.app"}}}});
    REQUIRE(old.has_value());
    CHECK(old->agents.engine.enabled);
    CHECK(old->agents.atOnce == 3);
    // A credential-shaped value is refused outright, as everywhere in this section.
    CHECK_FALSE(cl::ClaudeSettings::fromJson(json{{"agents", {{"art", {{"model", "sk-ant-api03-AAAAAAAAAAAAAAAAAAAAAAAA"}}}}}})
                    .has_value());
}

TEST_CASE("Agent settings: names Studio passes to claude are checked", "[app][claude][agents][adr2451]") {
    for (const char* ok : {"fable", "opus", "sonnet", "haiku", "claude-sonnet-4-5", "opus[1m]"}) CHECK(cl::validModelName(ok));
    for (const char* bad : {"", "a b", "--model", "x;y", "a/b"}) CHECK_FALSE(cl::validModelName(bad));
    for (std::string_view e : cl::kAgentEfforts) CHECK(cl::validEffort(e));
    CHECK_FALSE(cl::validEffort("ultra"));
}

TEST_CASE("A plan switches a role off and overrides a role's model and effort", "[ai][agents][adr2451]") {
    const auto defaults = ai::agentRoles(ai::ArtApps{});
    CHECK(defaults == ai::defaultAgentRoles());

    ai::AgentPlan plan;
    plan.engine = {false, "", ""};
    plan.art = {true, "sonnet", "low"};
    const auto roles = ai::agentRoles(ai::ArtApps{}, plan);
    REQUIRE(roles.size() == 2); // and the reviewer (ADR-3371)
    CHECK(roles[0].name == "art");
    CHECK(roles[0].model == "sonnet");
    CHECK(roles[0].effort == "low");
    CHECK(roles[0].prompt == defaults[1].prompt); // the text is Studio's, never the settings'

    plan.art.enabled = false;
    plan.reviewer.enabled = false;
    CHECK(ai::agentRoles(ai::ArtApps::blenderOnly(true), plan).empty());
    CHECK(ai::delegationRoleText({}, 2).empty()); // no roles: the orchestrator is told nothing about delegation
    // An empty model or effort keeps the role's own.
    plan = {};
    CHECK(ai::agentRoles(ai::ArtApps{}, plan) == defaults);
}

TEST_CASE("Runs have no caps: an old settings file's limits are ignored and nothing caps a turn", "[ai][agents][limits][adr2652]") {
    // ADR-2652: no time, tool-call or turn cap. A settings file written before still loads, and its "limits" are dropped.
    const json old = json{{"model", "sonnet"},
                          {"limits", json{{"maxIterations", 3}, {"maxToolCalls", 2}, {"maxSeconds", 10.0}}}};
    const auto loaded = cl::ClaudeSettings::fromJson(old);
    REQUIRE(loaded);
    CHECK(loaded->model == "sonnet");
    CHECK_FALSE(loaded->toJson().contains("limits"));
    // The agents' definitions carry no maxTurns.
    const std::vector<ai::AgentRole> roles = ai::agentRoles(ai::ArtApps::blenderOnly(true), ai::AgentPlan{});
    std::map<std::string, std::string> tickets;
    for (const ai::AgentRole& r : roles) {
        tickets[r.name] = "ticket";
    }
    const json defs = json::parse(ai::agentsFileText(roles, "/bin/avgen", {"mcp", "--attach"}, "/tmp/s.sock", tickets));
    REQUIRE_FALSE(roles.empty());
    for (const ai::AgentRole& r : roles) {
        REQUIRE(defs.contains(r.name));
        CHECK_FALSE(defs[r.name].contains("maxTurns"));
    }
}

TEST_CASE("The weekly guard speaks at 90% and above and names the percent", "[ui][create][weekly][adr2451]") {
    using ui::workspace::weeklyGuardText;
    CHECK(weeklyGuardText(0.91) == "This account is at 91% of its weekly limit.");
    CHECK(weeklyGuardText(0.90) == "This account is at 90% of its weekly limit.");
    CHECK(weeklyGuardText(1.0) == "This account is at 100% of its weekly limit.");
    CHECK(weeklyGuardText(1.07) == "This account is at 107% of its weekly limit.");
    CHECK(weeklyGuardText(0.899).empty());
    CHECK(weeklyGuardText(0.0).empty());
    CHECK(weeklyGuardText(std::nullopt).empty()); // no reading: nothing to warn about
}
