#pragma once

// Where a project's own files are (ADR-3457). A project file may lie loose in the home folder, Downloads or another folder
// that holds far more than one project. Its folder is then not the project's to walk: that would go through everything the
// person has, and macOS asks about Photos, Music or the Desktop as soon as one of them is opened.

#include <filesystem>
#include <vector>

namespace avgen::api {

// A folder that holds more than one project: the disk's own, the home folder, or one macOS makes in it. By its name and
// its entry only; nothing in it is opened.
[[nodiscard]] bool sharedPlace(const std::filesystem::path& folder);

// The folders to walk for what belongs to the project whose folder this is: the folder itself, or, in a shared place, those
// of the folders AV Gen makes in a project that are there. A link is never one of them.
[[nodiscard]] std::vector<std::filesystem::path> projectPlaces(const std::filesystem::path& folder);

} // namespace avgen::api
