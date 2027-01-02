#pragma once

// The files a document names, judged by the session's path policy (ADR-3449). The engine opens whatever a scene names, so
// a scene an assistant writes is a list of files it asks to see. Only what is new is judged: a name the scene had already
// is the person's, and goes on loading and saving as it is.
//
// Every function answers nothing for a session that is not Studio's assistant.

#include "ai/tool_api.hpp"
#include "api/path_policy.hpp"
#include "assets/asset_registry.hpp"

#include <nlohmann/json_fwd.hpp>

#include <filesystem>
#include <optional>

namespace avgen::api {

// A text new in `patched` that is the name of a file: a full path, one that climbs with "..", or one that is there. The
// model, scene, graph, material or list it names is read, and what that names is judged too. Nothing is said about whether
// a refused file exists.
[[nodiscard]] std::optional<ai::ToolError> refusedSceneFiles(const nlohmann::json& before, const nlohmann::json& patched,
                                                             const assets::AssetRegistry& registry, const PathPolicy& paths);
// The files a model beside the project's own names (a script may have written it).
[[nodiscard]] std::optional<ai::ToolError> refusedModelFiles(const std::filesystem::path& model, const PathPolicy& paths);
// The library a world recipe names, and every model in it.
[[nodiscard]] std::optional<ai::ToolError> refusedRecipeFiles(const std::filesystem::path& recipe, const PathPolicy& paths);
// A project file in the open project's art folder: that is where the art programs' scripts write, so what such a file names
// is no choice of the person's. It is not opened or checked for an assistant.
[[nodiscard]] std::optional<ai::ToolError> refusedProjectFile(const std::filesystem::path& file, const PathPolicy& paths);

} // namespace avgen::api
