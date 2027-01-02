#pragma once

// Context assembly (ADR-094, spec §29-§30, addendum §13).
//
// The rule §29 sets is: do not send the entire project on every request. The layering it asks for
// is implemented here as two functions with different lifetimes:
//
//   - **`claudeRoleText`** is *static product knowledge*: what AV Gen is, how its pipeline is
//     arranged, what a parameter is, how modulation and the timeline relate, what the agent is
//     expected to do and not do. U-20: it is Claude Code's --append-system-prompt, which Claude
//     Code records on a session's first request and reuses on resume, so it never changes; the
//     tools themselves reach the model through MCP's tools/list.
//
//   - **`ambientContext`** is *dynamic state provided automatically*: the handful of facts the
//     agent would otherwise waste a turn asking for -- scene kind, node count, parameter count,
//     playhead, tempo, whether audio is loaded, what the renderer costs. Addendum §13's
//     distinction, drawn at a specific line: anything that is O(1) and would be needed on almost
//     every task is pushed; anything O(n) in the size of the project -- the list of 300 vegetation
//     parameters -- is pulled through a tool.
//
// Everything else the agent needs, it asks for. That is not a limitation being worked around; it
// is what makes the context cost of a large scene the same as a small one.

#include "ai/agent_task.hpp"
#include "ai/tool_api.hpp"

#include <nlohmann/json.hpp>

#include <string>

namespace avgen::app {
class Engine;
} // namespace avgen::app

namespace avgen::ai {

// The stable half: AV Gen's role text for Claude Code's --append-system-prompt. Fixed (the tool
// descriptions come from the registry through MCP, so there is no second copy to drift, section 24).
[[nodiscard]] std::string claudeRoleText();

// The project's song while a live input has set it aside (`Engine::songSetAside`), as every state read reports it:
// {file, why}. Null when no song is set aside.
[[nodiscard]] nlohmann::json songNotInUse(const app::Engine& engine);

// The volatile half, small and bounded. Sent with every user message (U-20: the briefing).
[[nodiscard]] nlohmann::json ambientContext(const app::Engine& engine);

// The words of `source` as the assistant gets them. Claude Code can run a message that begins with "/" as its own command, so
// what did not come from the person's own typing begins with a line AV Gen wrote, whatever the words or the name begin with.
// So do the person's typed words when they begin with "/" (ADR-3480); otherwise those are unchanged.
[[nodiscard]] std::string sourcedText(const TurnSource& source, const std::string& text);

// A user message: the request (and its briefing), plus the ambient context as a compact block.
[[nodiscard]] std::string composeUserTurn(const TurnSource& source, const std::string& prompt, const nlohmann::json& ambient);

} // namespace avgen::ai
