#pragma once

// The list of files Studio makes that have no render record of their own (the reviewer's cut-outs), so the automatic
// clean-up can tell them from a person's (ADR-3385). One JSON object a line, {path, bytes, sha256, at}, in
// `.avgen/studio/made.jsonl`.

#include "core/error.hpp"

#include <filesystem>

namespace avgen::assets {

[[nodiscard]] std::filesystem::path madeListPath(const std::filesystem::path& project);
// Adds `file`, just written inside the project. Any thread, and any number of running copies: a line is one append.
[[nodiscard]] Result<void> noteStudioFile(const std::filesystem::path& project, const std::filesystem::path& file);

} // namespace avgen::assets
