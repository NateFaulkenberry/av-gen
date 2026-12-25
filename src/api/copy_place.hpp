#pragma once

// Where a file that comes into a project goes (ADR-3278). Save As, an exported bundle and scene.create_node all ask here, so
// a copy never takes the place of a different file, and a model never finds a different file under a name it uses.

#include <filesystem>
#include <functional>
#include <vector>

namespace avgen::api {

// Something stands at `p`, a link that leads nowhere included.
[[nodiscard]] bool occupied(const std::filesystem::path& p);
[[nodiscard]] bool sameBytes(const std::filesystem::path& a, const std::filesystem::path& b);

// The file that is to be written at a place but is not there yet; empty for none.
using PlannedFile = std::function<std::filesystem::path(const std::filesystem::path& place)>;

// A place for `source` in `dir`: <name>, or <stem>-2, -3 ... until it is free or holds the same bytes. A model that names
// files (`beside`, relative to it), and every .gltf, gets a folder of its own, <stem>/ or <stem>-2/ ..., where each of them
// fits at the path the model names it by. One it names in a folder next to its own keeps that place, below the folder.
[[nodiscard]] std::filesystem::path placeForCopy(const std::filesystem::path& dir, const std::filesystem::path& source,
                                                 std::vector<std::filesystem::path> beside, const PlannedFile& planned = {});

} // namespace avgen::api
