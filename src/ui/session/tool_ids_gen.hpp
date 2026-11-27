#pragma once

// The generator behind `src/ui/session/tool_ids.gen.hpp` (ADR-2261). ImGui-free and engine-free: it reads the tool
// catalogue as JSON (`api::toolCatalogue`, the same document `schemas/tool-catalogue.json` holds) and writes C++.
//
// `avgen --describe-ui --out <root>` runs it (src/app/main.cpp), and `tools/gen_api.sh` calls that after the engine's
// own artefacts, so one command regenerates every published contract. The CPU suite renders it in-process and
// compares it with the committed file byte for byte.

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <string_view>

namespace avgen::ui::session {

// Where the header lives, relative to the source root.
inline constexpr std::string_view kToolIdsHeaderPath = "src/ui/session/tool_ids.gen.hpp";

// "parameter.set" -> "parameter_set": the C++ name of a tool's constant. The catalogue's names are lower-case dotted
// words, so this is unique; the generator refuses (throws) a catalogue where it would not be.
[[nodiscard]] std::string toolConstantName(std::string_view toolName);

// The whole header for a catalogue (`{api, tools: [{name, domain, since, annotations, outputSchema?}]}`).
[[nodiscard]] std::string renderToolIdsHeader(const nlohmann::json& catalogue);

// `avgen --describe-ui [--out <root>]`: prints the header, or writes it under <root>. Exit 0, or 2 on bad usage.
[[nodiscard]] int runDescribeUiCommand(int argc, char** argv);

} // namespace avgen::ui::session
