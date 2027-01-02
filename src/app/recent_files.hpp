#pragma once

// The person's recent projects (milestone 0.9; ADR-2270). Studio preferences, never the project: newest first, each
// with when it was last opened, plus the workspace each project was last left in (plan Q-N8, keyed by path).
// Persisted as a small JSON file beside the other preferences:
//   { "format": "avgen-recent", "version": 2,
//     "entries": [ { "path": "/abs/a.json", "lastOpened": 1764200000 }, ... ],
//     "workspaces": [ { "path": "/abs/a.json", "workspace": "create" }, ... ] }
//
// ADR-2270: an entry whose file is missing is KEPT and reported missing (`presence`), never pruned on its own. A
// project on an unplugged drive or a renamed folder used to vanish from the list at the next launch; now Home shows
// it marked, and the person chooses Locate (`relocate`) or Remove. A version 1 list (paths only) still loads, with
// no times, and is written back as version 2.

#include "core/error.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace avgen::app {

struct RecentEntry {
    std::filesystem::path path;             // absolute and lexically normal
    std::optional<std::int64_t> lastOpened; // seconds since the Unix epoch; absent for an entry from a version 1 list
};

// Whether a recent entry's file is on this machine now. Asked when the list is drawn (one stat per entry), never
// cached: a drive that comes back makes its entries present again without a restart.
enum class RecentPresence : std::uint8_t { Present, Missing };

class RecentFiles {
public:
    // How many projects remember a last workspace. Larger than the list itself, so a project that drops off Recent
    // still lands where it was left when it is opened from Finder.
    static constexpr std::size_t kMaxWorkspaces = 100;

    // How many projects Home shows.
    static constexpr std::size_t kOnHome = 50;
    explicit RecentFiles(std::filesystem::path storeFile, std::size_t maxEntries = 10);

    // A missing store file yields an empty list (not an error). A malformed file is an error and
    // leaves the current entries untouched.
    Result<void> load();
    // Creates the parent directories of the store file when needed.
    Result<void> save() const;

    // A project was opened (or created) at `when`: it moves to the front with that time, and the list is trimmed to
    // the maximum. An empty path is ignored.
    void opened(const std::filesystem::path& path, std::int64_t when);
    // Returns true when the (normalised) path was present. Its remembered workspace goes with it.
    bool remove(const std::filesystem::path& path);
    // Locate: the entry at `from` now lives at `to`. It keeps its place and its last-opened time, and its workspace
    // memory moves with it. An entry already at `to` is merged into this one. Returns false when `from` is not listed.
    bool relocate(const std::filesystem::path& from, const std::filesystem::path& to);
    void clear();

    [[nodiscard]] static RecentPresence presence(const RecentEntry& entry);
    [[nodiscard]] const std::vector<RecentEntry>& entries() const { return entries_; }
    // The entries whose file is present now, in order (the legacy File > Open Recent menu, which has no Locate).
    // `most`: no more than this many, and no more are looked for.
    static constexpr std::size_t kInMenu = 10;
    [[nodiscard]] std::vector<std::filesystem::path> presentPaths(std::size_t most = kInMenu) const;

    // The workspace a project was last left in (a workspace id, e.g. "create"), by project path.
    void setLastWorkspace(const std::filesystem::path& project, const std::string& workspace);
    [[nodiscard]] std::optional<std::string> lastWorkspace(const std::filesystem::path& project) const;

    [[nodiscard]] const std::filesystem::path& storeFile() const { return storeFile_; }
    [[nodiscard]] std::size_t maxEntries() const { return maxEntries_; }

    // Absolute and lexically normal; empty in, empty out.
    [[nodiscard]] static std::filesystem::path normalise(const std::filesystem::path& path);

private:
    struct WorkspaceMemory {
        std::filesystem::path path;
        std::string workspace;
    };

    void trim();

    std::filesystem::path storeFile_;
    std::size_t maxEntries_;
    std::vector<RecentEntry> entries_;
    std::vector<WorkspaceMemory> workspaces_; // newest first
};

} // namespace avgen::app
