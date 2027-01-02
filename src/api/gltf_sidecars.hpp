#pragma once

// The files a glTF model names beside itself -- its buffers and images -- each judged by the session's path policy
// (ADR-3192). A model is a list of paths somebody else wrote, so reading or copying one is reading every file it names:
// the engine's loader opens each URI as it stands, `..`, links and absolute paths included. Every tool that loads or
// copies a model from outside the project asks here first.

#include "ai/tool_api.hpp"
#include "api/path_policy.hpp"

#include <expected>
#include <filesystem>
#include <vector>

namespace avgen::api {

struct GltfSidecar {
    std::filesystem::path file; // the file to open, as the policy judged it
    std::filesystem::path uri;  // the path its URI names, relative to the model, decoded and normal
};

enum class SidecarUse {
    Look, // the model is read where it is: a URI may climb inside what the session reads, a missing file is left out
    Copy, // the model is copied: a URI stays below the model's folder and its file exists
};

// Each once, in the document's order (a GLB's JSON chunk is read too: it may name files outside itself). `Unsupported`
// when the document cannot be read, or names a file by an absolute path or another scheme (or, to copy, one above the
// model's folder); otherwise the policy's own refusal, with details.uri. Nothing is said about whether a refused file exists.
[[nodiscard]] std::expected<std::vector<GltfSidecar>, ai::ToolError> gltfSidecars(const std::filesystem::path& model,
                                                                                  const PathPolicy& paths, SidecarUse use);

// The model names a buffer or an image that is not in `folder`, links followed (ADR-3449). False when it does not read.
[[nodiscard]] bool modelLeavesFolder(const std::filesystem::path& model, const std::filesystem::path& folder);

} // namespace avgen::api
