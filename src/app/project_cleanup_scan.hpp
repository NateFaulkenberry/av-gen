#pragma once

// Reads a project folder into the facts planCleanup judges (ADR-3385). It only reads: no file of the project is opened for
// writing, a symbolic link is never followed, and nothing outside the folder is looked at.

#include "app/project_cleanup.hpp"
#include "core/error.hpp"

#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace avgen::app::cleanup {

// What Studio appends for files it makes without a render record (the reviewer's cut-outs): one JSON object a line.
[[nodiscard]] std::filesystem::path madeListPath(const std::filesystem::path& project); // .avgen/studio/made.jsonl

// The names in Blender files already read, by path, size and time, so the next clean-up does not read them again.
struct LinkCache {
    struct Entry {
        std::uint64_t bytes = 0;
        std::int64_t modified = 0;
        bool readable = false;
        std::vector<std::string> names;
    };
    std::map<std::string, Entry> entries;
};

using StopFn = std::function<bool()>; // true: give up as soon as possible

// `openState`: texts that name files and are not on disk -- the open project with its unsaved changes, and what Undo and
// Redo can bring back. A thing that cannot be read is in Facts::problems. An error only when stopped or not a project.
[[nodiscard]] Result<Facts> scanProject(const std::filesystem::path& project, const std::vector<std::string>& openState,
                                        const StopFn& stop = {});
// planCleanup with the Blender files' links read as they are needed. Errors: stopped.
[[nodiscard]] Result<Plan> planProject(const std::filesystem::path& project, Facts& facts, Level level, LinkCache& cache,
                                       const StopFn& stop = {});

// One line a file: action, bytes, reason, path. For a person to check a plan.
[[nodiscard]] std::string planText(const Plan& plan);

} // namespace avgen::app::cleanup
