#pragma once

// The project's creative direction (ADR-3203): the two tools that write it, and nothing else does.
//
//   project.set_creative_direction    an agent's drafts: fills an empty field or replaces its own draft; the person's
//                                     text is refused, per field, with the reason
//   project.write_creative_direction  the person's own typing and Keep. Only Studio's operator session may call it
//                                     (api::Session refuses every other client kind before the tool runs), and it is
//                                     never offered over attach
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
