#pragma once

// The tools that write what the person has approved (ADR-3371; params/approved_list.hpp):
//
//   project.approve            records one approval, in the person's words
//   project.withdraw_approval  takes one away
//
// The orchestrator alone has them among Studio's agents (agent_roles.cpp): it is the one the person talks to. Overview's
// Remove uses the second. The list is read from project.get_state, and the assistant's
// project context has {id, thing, at} of each entry.
//
// Neither belongs to a transaction: an undo or a stopped request leaves the list as it is.

#include "ai/tool_api.hpp"

#include <nlohmann/json.hpp>

#include <string_view>

namespace avgen::app {
class Engine;
}

namespace avgen::ai {

inline constexpr std::string_view kApproveTool = "project.approve";
inline constexpr std::string_view kWithdrawApprovalTool = "project.withdraw_approval";
[[nodiscard]] constexpr bool isApprovalTool(std::string_view tool) {
    return tool == kApproveTool || tool == kWithdrawApprovalTool;
}

void registerApprovalTools(ToolRegistry& registry);

// [{id, thing, at}] as the assistant's project context carries them; null when there is none.
[[nodiscard]] nlohmann::json approvedContext(const app::Engine& engine);

} // namespace avgen::ai
