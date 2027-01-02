#pragma once

// The files a project that came from someone else may not read (ADR-3500).
//
// A fence belongs to one open project and lives as long as somebody holds it. While it lives, every reader of a file a
// project can name asks `admit` first -- on whatever thread, in whatever engine of this process, and however late the
// read comes. With no fence alive, which is every project that is the person's own, asking costs one atomic load and
// nothing is different.
//
// A fence refuses named files, not "everything else": the program's own files, and what the person adds themselves, are
// never in it. Which files those are is worked out once, on load, from every path the project's documents name
// (app/project_arrival.hpp).

#include "core/error.hpp"

#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace avgen::fence {

struct Fence {
    std::string of; // which opening of a project: a new fence of the same one takes the place of the last
    std::vector<std::filesystem::path> roots; // canonical: what came together, and where it has been saved since
    std::set<std::string> files;              // canonical: refused
    std::vector<std::filesystem::path> folders; // canonical: refused with everything in them
    std::set<std::string> allowed;            // canonical, of either: the person said yes, or added it
};
using Ref = std::shared_ptr<const Fence>;

// Puts a fence up. It comes down with the last reference to what this returns.
[[nodiscard]] Ref raise(Fence fence);

// The file's own name: links followed, `..` taken out. A file that is not there gets the name it would have.
[[nodiscard]] std::filesystem::path realName(const std::filesystem::path& path);
[[nodiscard]] bool within(const std::filesystem::path& file, const std::filesystem::path& folder); // both canonical

[[nodiscard]] bool any();
[[nodiscard]] bool refused(const std::filesystem::path& path);
// Fails, in plain words, for a file a living fence refuses.
[[nodiscard]] Result<void> admit(const std::filesystem::path& path);
// For a file that names others itself (a model and its pictures): fails when `file` came with a fenced project and
// `named` is outside it. A model the person added from elsewhere is not in a fence, and reads what it likes.
[[nodiscard]] Result<void> admitFrom(const std::filesystem::path& file, const std::filesystem::path& named);
// True when `file` came with a fenced project, so that what it names is worth reading ahead.
[[nodiscard]] bool fenced(const std::filesystem::path& file);

inline constexpr const char* kOutside = "outside the project it came with";

} // namespace avgen::fence
