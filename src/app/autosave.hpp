#pragma once

// ADR-3351: Studio's own saves between the person's. This file is the part with no engine and no window in it: when to
// write, what is kept, and how a project file and its scene file are replaced together. Every write is a temporary file
// then a rename, and only folders this code made are ever deleted.

#include "core/error.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::app::autosave {

// ---- when ----------------------------------------------------------------------------------------------------------

// How long a due write waits for a quiet moment before it happens anyway.
inline constexpr double kQuietWaitSeconds = 120.0;

struct Facts {
    bool enabled = true;
    double now = 0.0;             // seconds on a monotonic clock
    double lastWrite = 0.0;       // when this last wrote (or when the project opened)
    double intervalSeconds = 300.0;
    std::uint64_t revision = 0;   // the project's change counter
    std::uint64_t written = 0;    // the counter's value at the last write
    bool edited = false;          // changed since the last write without moving the counter: inside a transaction
    bool dirty = false;           // the person has unsaved changes
    bool hasFile = false;         // the project has a file of its own
    bool writable = false;        // ... in a folder that can be written
    bool example = false;         // a bundled example, or a file under the repository's examples
    bool changedOnDisk = false;   // the project or scene file is not what was last read or written
    bool sceneRewrite = false;    // saving would rewrite the scene file
    bool request = false;         // an agent request is running
    bool show = false;            // a live show is running
    bool held = false;            // a mouse button is down: a click or a drag under the person's hand
    bool editing = false;         // an edit is open: its values are in the project and may yet be taken back
    bool busy = false;            // playing, or input in the last moments: taking the copy would be felt
};

enum class Action : std::uint8_t {
    Nothing,  // nothing to write, or not yet
    Save,     // write the project's own files
    Recovery, // write the recovery copy, and leave the project's files alone
};

[[nodiscard]] Action decide(const Facts& facts);
// Why `decide` answers Nothing while there are unsaved changes, for the log. Null when it does write, or has no cause to.
[[nodiscard]] const char* whyNothing(const Facts& facts);

// ---- the files as they were ----------------------------------------------------------------------------------------

struct Stamp {
    bool exists = false;
    std::uint64_t size = 0;
    std::filesystem::file_time_type written{};
    bool operator==(const Stamp&) const = default;
};
[[nodiscard]] Stamp stampOf(const std::filesystem::path& file);

// ---- earlier versions ----------------------------------------------------------------------------------------------

enum class Kind : std::uint8_t {
    Saved,    // what the person's own last save left
    Autosave, // what an autosave left
};

struct Version {
    std::filesystem::path folder;
    Kind kind = Kind::Autosave;
    std::string name; // the folder's name: its date and time, then its kind
    std::vector<std::filesystem::path> files;
    std::uint64_t bytes = 0;
};

inline constexpr std::size_t kKeptAutosaves = 5;
inline constexpr std::uint64_t kHistoryCap = 2ULL * 1024 * 1024 * 1024;

[[nodiscard]] std::filesystem::path historyFolder(const std::filesystem::path& projectFolder);

// Where a test stops a replace, as a crash would.
enum class Stop : std::uint8_t { Never, AfterTemporaries, AfterFirstRename, AfterRenames };

// Copies `files` (those that exist) into a new version. A file system that can share a file's blocks does. Fails whole:
// a version that could not be completed is not left behind.
[[nodiscard]] Result<Version> keepVersion(const std::filesystem::path& projectFolder, Kind kind,
                                          const std::vector<std::filesystem::path>& files);
// Newest first. Only folders this code made.
[[nodiscard]] std::vector<Version> versions(const std::filesystem::path& projectFolder);
// The newest `Saved` version is never removed, nor is `also` (what Don't Save would put back); of the rest, the newest
// kKeptAutosaves autosaves stay, within `cap` bytes.
void prune(const std::filesystem::path& projectFolder, std::uint64_t cap = kHistoryCap,
           std::size_t autosaves = kKeptAutosaves, const std::filesystem::path& also = {});
// Puts a version's files back into the project folder, all of them or none.
[[nodiscard]] Result<void> restore(const std::filesystem::path& projectFolder, const Version& version,
                                   Stop stop = Stop::Never);

// ---- replacing the project's files together -------------------------------------------------------------------------

struct Write {
    std::filesystem::path target;
    std::string text;
};


// Where a file's new text waits until it takes the file's place.
[[nodiscard]] std::filesystem::path temporaryFor(const std::filesystem::path& target);
// The first half of a replace, which touches no file anyone reads: each text is written to its temporary. It takes as
// long as the files are large, so it needs no lock. `abandoned` is asked between pieces.
[[nodiscard]] Result<void> stage(const std::vector<Write>& writes, const std::function<bool()>& abandoned = {});
// The second half, quick: keeps the files as they are and renames the temporaries over them. `replace` is both.
[[nodiscard]] Result<Version> commit(const std::filesystem::path& projectFolder,
                                     const std::vector<std::filesystem::path>& targets, Kind keepAs,
                                     Stop stop = Stop::Never);
void discardStaged(const std::vector<std::filesystem::path>& targets);

// Keeps the files as they are now as a version of kind `keepAs` (and writes nothing if that fails), then replaces all of
// them. A journal written first lets `finishInterrupted` put the old files back if it did not get to the end.
[[nodiscard]] Result<Version> replace(const std::filesystem::path& projectFolder, const std::vector<Write>& writes,
                                      Kind keepAs, Stop stop = Stop::Never);
// Before a project is read: true when a replace had been cut short and the files were put back as they were before it.
[[nodiscard]] Result<bool> finishInterrupted(const std::filesystem::path& projectFolder);

// ---- the recovery copy ---------------------------------------------------------------------------------------------

// `<Name>.recovery.json` beside the project; in `elsewhere` when there is no project file or its folder is not ours to
// write (an example, a read-only folder).
[[nodiscard]] std::filesystem::path recoveryFile(const std::filesystem::path& project, bool besideProject,
                                                 const std::filesystem::path& elsewhere);
[[nodiscard]] bool isRecoveryFile(const std::filesystem::path& file);
// The copy exists and is newer than the project's own files.
[[nodiscard]] bool offerRecovery(const std::filesystem::path& recovery, const std::filesystem::path& project);

} // namespace avgen::app::autosave
