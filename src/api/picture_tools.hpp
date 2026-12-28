#pragma once

// Looking closely at a picture (ADR-3371): `picture.crop` enlarges a part of one, and the reviewer's own pictures have one
// folder of their own.

#include "ai/tool_api.hpp"

#include <filesystem>
#include <optional>
#include <string_view>

namespace avgen::ai {
class ToolContext;
}

namespace avgen::api {

// Where the reviewer's captures go, and every crop, relative to the project. output.list leaves this folder out unless it
// is asked for by name, so what a reviewer looked at never joins (or crowds out) the person's results.
inline constexpr std::string_view kReviewPictures = "renders/visual-review";
inline constexpr std::string_view kReviewPicturesFolder = "visual-review";

// Why the calling agent may not write a picture at `target` (as PathPolicy::forWrite resolved it), or nothing. The
// reviewer may only make a new .png under kReviewPictures; every other caller is unaffected.
[[nodiscard]] std::optional<ai::ToolError> reviewerPictureRefusal(const ai::ToolContext& ctx,
                                                                  const std::filesystem::path& target);

void registerPictureTools(ai::ToolRegistry& registry);

} // namespace avgen::api
