#pragma once

// Whether another running copy of AV Gen of this person's uses a project's folder (ADR-3385): a window, a render or a
// command that has it open, or has another project open that reads from it, by a link or by a full path in its documents.
// A copy says itself which folders it has open (core/project_use.hpp). One that does not, an older build, is judged by its
// command line; when that does not tell either, it counts as using it. Relays and commands that open no project do not.

#include "core/project_use.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace avgen::app::cleanup {

// What can be seen of one other copy.
struct CopyFacts {
    std::optional<std::vector<std::filesystem::path>> open; // what it says; none: it says nothing
    std::vector<std::string> arguments;                     // without the program's own name
    std::filesystem::path folder;                           // the folder it was started in
};
enum class Uses : std::uint8_t { No, Yes, Unknown };
// `project`: a folder's real path.
[[nodiscard]] Uses usesProject(const CopyFacts& copy, const std::filesystem::path& project);
// Whether something in `folder` leads into `project`: it is in it, a link in it points there, or a document names it.
[[nodiscard]] bool leadsInto(const std::filesystem::path& folder, const std::filesystem::path& project);

// The other running copies of this person's, whatever they do.
[[nodiscard]] std::vector<int> runningCopies();

class ProjectUsers {
public:
    // `countUnknown` false: only copies that say they use it count (the Studio click tests, on their own made-up project).
    explicit ProjectUsers(const std::filesystem::path& project, bool countUnknown = true,
                          std::filesystem::path records = project_use::recordFolder(),
                          std::function<std::vector<int>()> copies = runningCopies);
    // Cheap enough to ask before every file: a copy that says what it opens is seen at once, any other within a quarter of a
    // second.
    [[nodiscard]] bool any();

private:
    [[nodiscard]] bool judge(int pid);
    struct Known {
        std::uint64_t started = 0;
        std::optional<std::vector<std::filesystem::path>> open;
        Uses uses = Uses::No;
    };
    std::filesystem::path project_, records_;
    bool countUnknown_;
    std::function<std::vector<int>()> copies_;
    std::map<int, Known> known_;
    std::uint64_t lookedAt_ = 0; // when nothing was last found, in microseconds
    std::filesystem::file_time_type written_{}; // the records' folder as it was then
};

} // namespace avgen::app::cleanup
