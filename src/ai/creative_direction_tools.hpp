#pragma once

// The project's creative direction (ADR-3203): project.set_creative_direction writes it, and nothing else does. An agent
// fills an empty field or replaces an earlier draft; a text that is the person's own is refused, per field, with the reason,
// unless the call carries the words in which they asked for the change.
//
// The reads are project.get_state (every field, with its status) and the assistant's project context.

#include "ai/tool_api.hpp"

#include <nlohmann/json.hpp>

namespace avgen::app {
class Engine;
}

namespace avgen::ai {

void registerCreativeDirectionTools(ToolRegistry& registry);

// The direction as the assistant's project context carries it: {"world": "yours: text", "look": "draft: text"}, only the
// fields with text; null when there is none (the context then says nothing).
[[nodiscard]] nlohmann::json creativeDirectionContext(const app::Engine& engine);

} // namespace avgen::ai
