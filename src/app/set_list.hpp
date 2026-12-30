#pragma once

// The set list (ADR-2425; Studio UI overhaul plan Phase F, piece F-6): the projects a performer steps through in a show.
//
// What it is: the performer's OWN projects, in the order they play them (plan Q4, owner 2026-12-07). The built-in Live
// examples are no longer the list ADR-1341 made them; they will leave the app. The list is this machine's, kept in the
// settings beside the devices (it is not in any project).
//
// Who may cue: only the person, at Studio. A cue is a project load (`Application::switchLiveScene`), the one load a show
// allows (plan RF1), so it must never be reachable from an agent or from another session. `CueSource` names every way
// a cue can arrive; `cueRefusal` says no to the two that are not the person (an assistant's tool call, an external
// session), and the live policy already refuses `project.open` during a show, so there is no second door.
//
// A cue can hitch: a scene that was never opened on this machine compiles its shaders on first use (seconds, cold).
// The list shows which entries are cold. "Warm" is a ledger of loads this machine has done, stamped with the project
// file's and the executable's modification times (a rebuilt app or an edited project is cold again, which is
// conservative on purpose).
//
// GPU-free and engine-free: decisions here, wiring in Application.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::app {

struct SetListEntry {
    std::filesystem::path file; // the project file, absolute
    std::string name;           // what the list shows: the file's stem
};

class SetList {
public:
    SetList() = default;
    // From the saved paths: each made absolute and normal, a path already present dropped, an empty one dropped.
    [[nodiscard]] static SetList fromPaths(const std::vector<std::string>& paths);
    [[nodiscard]] std::vector<std::string> toPaths() const;

    [[nodiscard]] const std::vector<SetListEntry>& entries() const { return entries_; }
    [[nodiscard]] std::size_t size() const { return entries_.size(); }
    [[nodiscard]] bool empty() const { return entries_.empty(); }
    // The entry for `project` (compared as absolute, normal paths), or -1.
    [[nodiscard]] int indexOf(const std::filesystem::path& project) const;

    // Appends; false (nothing changes) for an empty path or one already listed.
    bool add(const std::filesystem::path& project);
    bool remove(std::size_t index);
    // A listed project was renamed or moved (ADR-3414): its entry keeps its place. False when it is not listed.
    bool relocate(const std::filesystem::path& from, const std::filesystem::path& to);
    // Moves the entry `delta` places (clamped to the ends); returns its new index, or -1 for a bad index.
    int move(std::size_t index, int delta);

private:
    std::vector<SetListEntry> entries_;
};

// The name an entry shows: the file's stem.
[[nodiscard]] std::string setListName(const std::filesystem::path& project);

// ---- who may cue ------------------------------------------------------------------------------------------------------

enum class CueSource : std::uint8_t {
    Button,   // the set list's cue, prev or next button
    Key,      // Page Up / Page Down
    Midi,     // a program change from a device
    Mapped,   // a mapped Next / Previous scene action (ADR-1705)
    Agent,    // the assistant's tool call
    External, // another session (the control plane's remote clients)
};
[[nodiscard]] const char* cueSourceName(CueSource source);
// Empty when `source` may cue; otherwise why not.
[[nodiscard]] std::string cueRefusal(CueSource source);

// The entry a cue asks for, and who asked.
struct CueRequest {
    CueSource source = CueSource::Button;
    int index = -1;
};

// What the control surface asked for since the last frame (the hub's `takeProgramChange` and `takeLiveSceneSteps`), as a
// cue into a list of `count` entries. `current` is the open project's entry (or -1); `liveInput` is whether live input
// runs (a mapped step from a project that is not listed needs it, as Page Up always did). A program change is entry
// (program mod count); a mapped step walks from `current`. Nothing when nothing was asked or there is no list.
[[nodiscard]] std::optional<CueRequest> controlCue(std::optional<int> program, int steps, int current, int count,
                                                   bool liveInput);
// Page Up (-1) / Page Down (+1): the entry `delta` steps on, under the same rule; nothing for no list.
[[nodiscard]] std::optional<CueRequest> keyCue(int delta, int current, int count, bool liveInput);

// ---- cold or warm -----------------------------------------------------------------------------------------------------

struct WarmRecord {
    std::filesystem::path file;
    std::int64_t projectStamp = 0; // the project file's modification time, in file_time ticks
    std::int64_t exeStamp = 0;     // the executable's
};

class WarmLedger {
public:
    WarmLedger() = default;
    explicit WarmLedger(std::vector<WarmRecord> records) : records_(std::move(records)) {}
    [[nodiscard]] const std::vector<WarmRecord>& records() const { return records_; }
    // This machine has loaded `file` as it is now, with this executable.
    void record(const std::filesystem::path& file, std::int64_t projectStamp, std::int64_t exeStamp);
    [[nodiscard]] bool warm(const std::filesystem::path& file, std::int64_t projectStamp, std::int64_t exeStamp) const;

private:
    std::vector<WarmRecord> records_;
};

// A file's modification time as a number (0 when it cannot be read).
[[nodiscard]] std::int64_t fileStamp(const std::filesystem::path& file);

enum class EntryHealth : std::uint8_t { Ready, Cold, Missing };
struct EntryStatus {
    EntryHealth health = EntryHealth::Ready;
    std::string text; // "", "cold: may hitch on its first cue", "file not found"
};
[[nodiscard]] EntryStatus entryStatus(const SetListEntry& entry, const WarmLedger& ledger, std::int64_t exeStamp);

inline constexpr const char* kColdWarning = "cold: the first cue may hitch while shaders compile";
inline constexpr const char* kMissingText = "file not found";

} // namespace avgen::app
