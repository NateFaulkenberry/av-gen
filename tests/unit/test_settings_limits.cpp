// ADR-2451 (C2 Piece 6): Settings > Claude > Agents and the limits that follow it, without a window. What is checked:
//   - the agents' switches, models, effort, agents-at-once and Blender paths round-trip through the settings file, an
//     unusable value falls back to its default, and nothing token-shaped is accepted;
//   - a plan leaves a disabled role out and overrides a role's model and effort;
//   - an iteration's caps rise with agents on (120 tool calls) and with the art agent able to run (20 minutes), and a
//     person's higher setting is kept;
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
    CHECK(fresh.agents.atOnce == 2);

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
    CHECK(old->agents.atOnce == 2);
    // A credential-shaped value is refused outright, as everywhere in this section.
    CHECK_FALSE(cl::ClaudeSettings::fromJson(json{{"agents", {{"art", {{"model", "sk-ant-api03-AAAAAAAAAAAAAAAAAAAAAAAA"}}}}}})
                    .has_value());
}

TEST_CASE("Agent settings: names Studio passes to claude are checked", "[app][claude][agents][adr2451]") {
    for (const char* ok : {"opus", "sonnet", "haiku", "claude-sonnet-4-5", "opus[1m]"}) CHECK(cl::validModelName(ok));
    for (const char* bad : {"", "a b", "--model", "x;y", "a/b"}) CHECK_FALSE(cl::validModelName(bad));
    for (std::string_view e : cl::kAgentEfforts) CHECK(cl::validEffort(e));
    CHECK_FALSE(cl::validEffort("ultra"));
}

TEST_CASE("A plan switches a role off and overrides a role's model and effort", "[ai][agents][adr2451]") {
    const auto defaults = ai::agentRoles(false);
    CHECK(defaults == ai::defaultAgentRoles());

    ai::AgentPlan plan;
    plan.engine = {false, "", ""};
    plan.art = {true, "sonnet", "low"};
    const auto roles = ai::agentRoles(false, plan);
    REQUIRE(roles.size() == 1);
    CHECK(roles[0].name == "art");
    CHECK(roles[0].model == "sonnet");
    CHECK(roles[0].effort == "low");
    CHECK(roles[0].prompt == defaults[1].prompt); // the text is Studio's, never the settings'

    plan.art.enabled = false;
    CHECK(ai::agentRoles(true, plan).empty());
    CHECK(ai::delegationRoleText({}, 2).empty()); // no roles: the orchestrator is told nothing about delegation
    // An empty model or effort keeps the role's own.
    plan = {};
    CHECK(ai::agentRoles(false, plan) == defaults);
}

TEST_CASE("Iteration caps rise with agents on and with art able to run, and never fall", "[ai][agents][limits][adr2451]") {
    const ai::TaskLimits base;
    CHECK(base.maxToolCalls == 64);
    CHECK(base.maxSeconds == 300.0);
    CHECK(base.forAgents(false, false).maxToolCalls == 64);
    CHECK(base.forAgents(false, true).maxSeconds == 300.0); // art needs agents
    CHECK(base.forAgents(true, false).maxToolCalls == 120);
    CHECK(base.forAgents(true, false).maxSeconds == 300.0);
    CHECK(base.forAgents(true, true).maxToolCalls == 120);
    CHECK(base.forAgents(true, true).maxSeconds == 1200.0);

    ai::TaskLimits generous = base;
    generous.maxToolCalls = 400;
    generous.maxSeconds = 3000.0;
    CHECK(generous.forAgents(true, true).maxToolCalls == 400);
    CHECK(generous.forAgents(true, true).maxSeconds == 3000.0);
    CHECK(generous.forAgents(false, false).maxToolCalls == 400);

    // An explicit lower budget is kept with agents on (a person's or a test's), as is any other value.
    ai::TaskLimits tight = base;
    tight.maxToolCalls = 3;
    tight.maxSeconds = 20.0;
    CHECK(tight.forAgents(true, true).maxToolCalls == 3);
    CHECK(tight.forAgents(true, true).maxSeconds == 20.0);
}

TEST_CASE("The control plane's limits follow its agent plan", "[ai][agents][limits][adr2451]") {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{1};
    ai::ControlPlane plane(engine, &jobs);
    plane.setLimits(ai::TaskLimits{});
    CHECK(plane.limits().maxToolCalls == 120); // agents are on by default
    CHECK(plane.limits().maxSeconds == 300.0); // no Blender here: the art agent cannot run
    ai::TaskLimits small;
    small.maxToolCalls = 3;
    plane.setLimits(small);
    CHECK(plane.limits().maxToolCalls == 3); // an explicit budget stands with agents on
    plane.setLimits(ai::TaskLimits{});

    ai::AgentPlan plan;
    plan.engine.enabled = false;
    plane.setAgents(plan);
    CHECK(plane.limits().maxToolCalls == 120); // art alone is still an agent
    CHECK(plane.agentRolesNow().size() == 1);

    plan.art.enabled = false;
    plane.setAgents(plan);
    CHECK(plane.limits().maxToolCalls == 64);
    CHECK(plane.agentRolesNow().empty());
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
