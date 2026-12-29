#pragma once

// The roles of Studio's assistant (ADR-2413; the C2 plan, sections 2.2 and 2.3).
//
// One Claude Code session per project is the orchestrator. Studio defines three more roles as Claude Code SUBAGENTS in a
// `--agents` file it writes for each launch: `engine` (structural work: nodes, assets, routes, render setup) and `art`
// (makes and hands over assets) and `reviewer` (looks at the pictures and
// changes nothing; ADR-3371). Each has its own MCP server entry, declared only inside its own agent definition, so
// only that agent can call its tools, and each server connects to Studio's attach endpoint with the role's own ticket:
// the role of a call is the connection's, never anything the model wrote.
//
//   role          MCP server        tools (through AttachOptions::offered)                       model, effort
//   orchestrator  avgen             today's set                                                  the Settings model
//   engine        avgen-engine      the engine catalogue (today's filter)                        sonnet, medium
//   art           avgen-art         asset.import, asset.get, render.capture, the reads and the   opus, high
//                                   application tools of the art lane (Blender, Houdini: ADR-2419, ADR-3091)
//   reviewer      avgen-reviewer    a fixed list of reads, render.capture into its own folder    opus, high
//                                   (api/picture_tools.hpp) and picture.crop
//
// No nesting is a Claude Code setting Studio passes through the environment (claude_env::SessionVariables::subagents).
// Every agent works in the background (its definition says so; ADR-3272), so the orchestrator can answer the person
// meanwhile: a turn's `result` does not mean its agents have finished (ai/request_flow).
//
// Nothing here reads a file, the environment or a credential. The generated text is Studio's own, never the project's.

#include "ai/art_apps.hpp"
#include "ai/tool_api.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

// ADR-3371: looks at the pictures and says what is wrong with them. It changes nothing.
inline constexpr std::string_view kReviewerRole = "reviewer";

struct AgentRole {
    std::string name;        // the ticket's role, and the `subagent_type`: "engine", "art", "reviewer"
    std::string description; // what Claude Code tells the orchestrator the agent is for
    std::string prompt;      // the agent's system prompt
    std::string model;       // an alias Claude Code resolves: "sonnet", "opus"
    std::string effort;
    // ADR-2452: Claude Code skills preloaded into the agent (`skills` in its definition); empty: none.
    std::vector<std::string> skills;
    [[nodiscard]] bool operator==(const AgentRole&) const = default;
    // The MCP server the agent's tools live on: "avgen-engine".
    [[nodiscard]] std::string server() const;
};

// ADR-2451: what Settings > Claude > Agents says about the delegated roles. An empty model or effort keeps the role's
// own. `maxConcurrent` is CLAUDE_CODE_MAX_CONCURRENT_SUBAGENTS.
struct AgentChoice {
    bool enabled = true;
    std::string model;
    std::string effort;
    [[nodiscard]] bool operator==(const AgentChoice&) const = default;
};
struct AgentPlan {
    AgentChoice engine;
    AgentChoice art;
    int maxConcurrent = 2;
    AgentChoice reviewer; // ADR-3371
    [[nodiscard]] bool operator==(const AgentPlan&) const = default;
};

// The delegated roles, in order. Not the orchestrator. The art agent without any application (the art lane off).
[[nodiscard]] const std::vector<AgentRole>& defaultAgentRoles();
// ADR-2419, ADR-3091: the same, with the art agent's text for the applications `apps` says can run (their tools are
// offered).
// ADR-2451: `plan` switches a role off (it is left out: no server, no ticket) and overrides its model and effort.
// ADR-2452: `studioSkills` preloads Studio's skills (studio_plugin.hpp) on the engine and art agents: each role the
// ones for its work, the art agent's for the applications it has.
[[nodiscard]] std::vector<AgentRole> agentRoles(const ArtApps& apps, const AgentPlan& plan = {}, bool studioSkills = false);

// May `role`'s connection call `tool`? The orchestrator and the engine agent: every tool (the attach endpoint's own
// base filter still applies on top: never `transaction.*`, the project lifecycle or the performance mode). The art agent:
// `asset.import`, `asset.get`, `render.capture`, `reference.fetch_image` and `reference.fetch_file` (ADR-3102) and the
// read-only tools; no other
// writes. The application tools
// (`blender.*` and every other application's; ADR-2419, ADR-3091): the art agent only. The reviewer: the list in the
// source and nothing else. The approval tools: the orchestrator only (ADR-3371). An unknown role: nothing.
[[nodiscard]] bool roleMayCall(std::string_view role, std::string_view tool, const ToolRegistry& tools);

// The `agents.json` text: `{ "<name>": { description, prompt, tools: ["mcp__avgen-<name>__*", "Read", ("Glob", "Grep" for
// the engine agent: ADR-3086) "WebSearch", "WebFetch"],
// mcpServers: [ { "avgen-<name>": {type, command, args, env: {AVGEN_ATTACH_TICKET}} } ], model, effort } }` (no maxTurns: ADR-2652).
// `skills` (an array of names) only for a role that has some. `tools` is a JSON ARRAY (Claude Code 2.1.330 refuses a string, found by Piece 0). `tickets` has one entry per role.
// Empty `roles`: "{}". `artReadGuard` (ADR-3087): the art agent's and the reviewer's PreToolUse hook command for Read, Glob and Grep
// (read_guard.hpp); empty: none.
[[nodiscard]] std::string agentsFileText(const std::vector<AgentRole>& roles, const std::filesystem::path& relayExecutable,
                                         const std::vector<std::string>& relayArguments, const std::filesystem::path& socket,
                                         const std::map<std::string, std::string>& tickets,
                                         const std::string& artReadGuard = {});

// What the orchestrator is told about delegation (appended to the role text when agents are on).
[[nodiscard]] std::string delegationRoleText(const std::vector<AgentRole>& roles, int maxConcurrent);

// ADR-3082: the short lines the chat shows when the model or effort that will be used changed ("Model: Opus -> Sonnet",
// "Effort: High -> Medium", "Engine agent model: ..."). Names as Settings shows them ("opus" is "Opus", empty is
// "Default", "xhigh" is "Extra high"). Empty when nothing the person chose differs.
[[nodiscard]] std::string modelDisplayName(std::string_view model);
[[nodiscard]] std::string effortDisplayName(std::string_view effort);
[[nodiscard]] std::vector<std::string> configChangeNotices(std::string_view oldModel, std::string_view oldEffort,
                                                           const std::vector<AgentRole>& oldAgents,
                                                           std::string_view newModel, std::string_view newEffort,
                                                           const std::vector<AgentRole>& newAgents);

} // namespace avgen::ai
