#pragma once

// The signal sources the control panel's Sources tab adds -- lfo, noise, random, envelope, timeline and macro -- as
// tools: signal.create_source, signal.set_source and signal.remove_source, and the read signal.list gives of them.
// A source publishes signals on the bus (`lfo.<name>`, `noise.<name>`, ...) that a modulation route reads, so a flicker,
// a pulse or a breath is a source plus a route, not keys written by hand.

#include "ai/tool_api.hpp"

#include <nlohmann/json_fwd.hpp>

#include <string_view>

namespace avgen::app {
class Engine;
}

namespace avgen::ai {

void registerSignalSourceTools(ToolRegistry& registry);

// Every source in the engine's rack whose kind, name or an output name contains `query` (case-insensitive; empty: all):
// {kind, name, editable, outputs, settings, parameters}. `editable` is true for the six kinds the tools make.
[[nodiscard]] nlohmann::json signalSourcesJson(app::Engine& engine, std::string_view query);

} // namespace avgen::ai
