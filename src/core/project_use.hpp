#pragma once

// Which project folders this running copy of AV Gen has open, said where every other copy of this person's can read it
// (ADR-3385): the automatic clean-up asks before it removes a file. A copy writes one small record, named by its process,
// in the system's own temporary folder for the person (not TMPDIR or HOME, which a test or an agent may point elsewhere),
// before it reads the project. A process that has not announced itself writes nothing.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <utility>
#include <vector>

namespace avgen::project_use {

[[nodiscard]] std::filesystem::path recordFolder(); // empty when there is none
// When a process started, in microseconds since 1970; 0 when it cannot be told or there is none. With the process id it
// names one process for good.
[[nodiscard]] std::uint64_t processStart(int pid);

// Writes this process's record, and keeps it right from now on. Called first thing by a copy that may open a project.
// Records of processes that have ended are removed.
void announce(const std::filesystem::path& folder = recordFolder());

// The folders another process says it has open. None: it said nothing, or the record is another process's.
[[nodiscard]] std::optional<std::vector<std::filesystem::path>> recordOf(int pid, const std::filesystem::path& folder = recordFolder());

// This process has `folder` open for as long as the hold lives. Any thread; the same folder may be held more than once.
class Hold {
public:
    Hold() = default;
    explicit Hold(const std::filesystem::path& folder); // empty: holds nothing
    ~Hold() { release(); }
    Hold(Hold&& o) noexcept : folder_(std::move(o.folder_)) { o.folder_.clear(); }
    Hold& operator=(Hold&& o) noexcept;
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;

private:
    void release();
    std::filesystem::path folder_;
};

// The path of a document that is open: whatever it is set to, its folder is held.
class OpenPath : public std::filesystem::path {
public:
    OpenPath& operator=(std::filesystem::path p) {
        Hold hold(p.empty() ? std::filesystem::path{} : std::filesystem::absolute(p).parent_path());
        std::filesystem::path::operator=(std::move(p));
        hold_ = std::move(hold);
        return *this;
    }
    void clear() { *this = std::filesystem::path{}; }

private:
    Hold hold_;
};

} // namespace avgen::project_use
