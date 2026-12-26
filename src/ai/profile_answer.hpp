#pragma once

// The profiler's record is far longer than one tool answer carries. The `performance.*` tools that run it answer with
// a summary of it, and keep the whole record in a file.

#include "ai/tool_context.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <memory>
#include <string>

namespace avgen::ai {

// The verdict, the frame times, the dearest passes and candidates, and what an optimization or comparison decided.
[[nodiscard]] nlohmann::json summariseProfile(const nlohmann::json& record);

// `inner`, answering with the summary. The whole record goes to `recordDir/<kind>-<time>.json` (empty: not kept), and
// `inner->settle` is still given the whole record.
[[nodiscard]] std::shared_ptr<DeferredResult> shortProfileResult(std::shared_ptr<DeferredResult> inner,
                                                                 std::filesystem::path recordDir, std::string kind);

} // namespace avgen::ai
