#pragma once

// Carries out a clean-up plan (ADR-3385). It removes what `planCleanup` said may go, and nothing it was not given.
//
// Before each file is removed it is looked at again: it is reached from the project's own folder one part at a time
// without following a link, it must be an ordinary file with one name, of the planned size and time, and its content must
// still be what the record says. What the plan says it depends on (its twin, its model's source) must be there too.
// Anything that does not agree is left alone and reported.
//
// A removal cannot be taken back. A small copy is on the disk before its original goes. A run that is stopped or cut off
// leaves whole files, some of them already gone; the next run plans again from what is there.

#include "app/project_cleanup.hpp"
#include "core/error.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace avgen::app::cleanup {

struct RunHooks {
    std::function<bool()> stop; // asked before every file
    // Writes a small JPEG of a picture, and of one moment of a clip. `to` does not exist yet.
    std::function<Result<void>(const std::filesystem::path& picture, const std::filesystem::path& to)> smallCopy;
    std::function<Result<void>(const std::filesystem::path& clip, double seconds, const std::filesystem::path& to)> clipFrame;
    std::function<void(const std::string& path)> beforeRemoveForTest; // between the last look and the removal's own check
};

struct Skipped {
    std::string path;
    std::string why;
};
struct RunReport {
    std::vector<std::string> removed;
    std::uint64_t bytes = 0;
    std::size_t smallCopies = 0;
    std::vector<Skipped> skipped;
    bool stopped = false;
};

// An error, with nothing removed: the plan is refused or not whole, or the project's folder cannot be opened.
[[nodiscard]] Result<RunReport> runCleanup(const std::filesystem::path& project, const Plan& plan, const RunHooks& hooks);

// An imported model or texture has an entry in the project's asset list, and it goes with its file. The files a plan takes
// from assets/ are noted before the first is removed; `settleAssetList` then drops the entries of the noted files that are
// gone, and the note. A run that was cut off in between is settled the next time. Nothing noted: does nothing.
[[nodiscard]] Result<void> noteLeavingAssets(const std::filesystem::path& project, const Plan& plan);
[[nodiscard]] Result<void> settleAssetList(const std::filesystem::path& project);

} // namespace avgen::app::cleanup
