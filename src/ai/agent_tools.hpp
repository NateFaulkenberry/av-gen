#pragma once

// agent.start, agent.stop and agent.list (ADR-3400): how the orchestrator of an assistant without subagents of its own hands
// work to Studio's roles. Claude Code has its Agent tool, so its roles are not offered these; they are in no catalogue.
//
// The definitions only. GeminiSession answers the calls, before they reach the engine: an agent is a process, not a change to
// the project.

#include "ai/tool_api.hpp"

#include <string_view>
#include <vector>

namespace avgen::ai {

inline constexpr std::string_view kAgentStartTool = "agent.start";
inline constexpr std::string_view kAgentStopTool = "agent.stop";
inline constexpr std::string_view kAgentListTool = "agent.list";

[[nodiscard]] bool isAgentTool(std::string_view tool);
[[nodiscard]] std::vector<Tool> agentTools();

} // namespace avgen::ai
