#include "api/picture_tools.hpp"

namespace avgen::api {

std::optional<ai::ToolError> reviewerPictureRefusal(const ai::ToolContext&, const std::filesystem::path&) { return std::nullopt; }
void registerPictureTools(ai::ToolRegistry&) {}

} // namespace avgen::api
