#pragma once

// The roles of Studio's assistant (ADR-2413; the C2 plan, sections 2.2 and 2.3).
//
// One Claude Code session per project is the orchestrator. Studio defines two more roles as Claude Code SUBAGENTS in a
// `--agents` file it writes for each launch: `engine` (structural work: nodes, assets, routes, render setup) and `art`
// (makes and hands over assets). Each has its own MCP server entry, declared only inside its own agent definition, so
// only that agent can call its tools, and each server connects to Studio's attach endpoint with the role's own ticket:
// the role of a call is the connection's, never anything the model wrote.
//
//   role          MCP server        tools (through AttachOptions::offered)                       model, effort
//   orchestrator  avgen             today's set                                                  the Settings model
//   engine        avgen-engine      the engine catalogue (today's filter)                        sonnet, medium
//   art           avgen-art         asset.import, asset.get, render.capture and the reads only   opus, high
//
// No nesting and no background tasks are Claude Code settings Studio passes through the environment
// (claude_env::SessionVariables::subagents), so a turn's `result` comes after every agent it started has finished.
//
// Nothing here reads a file, the environment or a credential. The generated text is Studio's own, never the project's.

#include "ai/tool_api.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

struct AgentRole {
    std::string name;        // the ticket's role, and the `subagent_type`: "engine", "art"
    std::string description; // what Claude Code tells the orchestrator the agent is for
    std::string prompt;      // the agent's system prompt
    std::string model;       // an alias Claude Code resolves: "sonnet", "opus"
    std::string effort;
    int maxTurns = 30;
    [[nodiscard]] bool operator==(const AgentRole&) const = default;
    // The MCP server the agent's tools live on: "avgen-engine".
    [[nodiscard]] std::string server() const;
};

// The delegated roles, in order. Not the orchestrator.
[[nodiscard]] const std::vector<AgentRole>& defaultAgentRoles();

// May `role`'s connection call `tool`? The orchestrator and the engine agent: every tool (the attach endpoint's own
// base filter still applies on top: never `transaction.*`, the project lifecycle or the performance mode). The art agent:
// `asset.import`, `asset.get`, `render.capture` and the read-only tools; no other writes. An unknown role: nothing.
[[nodiscard]] bool roleMayCall(std::string_view role, std::string_view tool, const ToolRegistry& tools);

// The `agents.json` text: `{ "<name>": { description, prompt, tools: ["mcp__avgen-<name>__*", "Read"],
// mcpServers: [ { "avgen-<name>": {type, command, args, env: {AVGEN_ATTACH_TICKET}} } ], model, effort, maxTurns } }`.
// `tools` is a JSON ARRAY (Claude Code 2.1.330 refuses a string, found by Piece 0). `tickets` has one entry per role.
// Empty `roles`: "{}".
[[nodiscard]] std::string agentsFileText(const std::vector<AgentRole>& roles, const std::filesystem::path& relayExecutable,
                                         const std::vector<std::string>& relayArguments, const std::filesystem::path& socket,
                                         const std::map<std::string, std::string>& tickets);

// What the orchestrator is told about delegation (appended to the role text when agents are on).
[[nodiscard]] std::string delegationRoleText(const std::vector<AgentRole>& roles, int maxConcurrent);

} // namespace avgen::ai
