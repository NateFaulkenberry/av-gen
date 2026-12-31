#pragma once

// files.list and files.search (ADR-3400): the names in a folder, and the lines of text files that hold some words. For an
// assistant whose own program has no way to look around (agy). Claude Code has Glob and Grep, so its roles are not offered
// these; they are handed to a session as `SessionOptions::extraTools` and are in no catalogue.
//
// They reach what the session's path policy lets it read (api/path_policy.hpp), and less: no link is followed, a file with a
// second name is passed over, and a recording's audio and every closed place are neither listed nor opened. Each file is
// judged again once it is open, so one swapped for a link in between is not read.
//
// They run on the engine's thread, so a call looks for a moment at most and says where to go on (`next`).

#include "ai/tool_api.hpp"

#include <string_view>
#include <vector>

namespace avgen::ai {

inline constexpr std::string_view kFilesListTool = "files.list";
inline constexpr std::string_view kFilesSearchTool = "files.search";

[[nodiscard]] bool isFileTool(std::string_view tool);
[[nodiscard]] std::vector<Tool> fileTools();

} // namespace avgen::ai
