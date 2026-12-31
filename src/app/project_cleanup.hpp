#pragma once

// Automatic project clean-up, the part that decides (ADR-3385).
//
// A project's folder fills with what agents make on the way: stills, clips, whole folders of frames, working files, old
// versions of a model's source. `planCleanup` says for each file whether it stays, goes, or stays as a small copy, and why.
// It is a pure function over lists: it opens nothing and removes nothing (project_cleanup_scan reads the folder,
// project_cleanup_run carries a plan out).
//
//   * A file can go only when a record says Studio or one of its agents made it and the file still has the recorded size;
//     the SHA-256 the record gives is checked just before it is removed. Everything else stays.
//   * Whatever the project names stays: its documents, history copies, the open project's own state, what Undo and Redo can
//     bring back, the person's marks and approvals, and what a source that stays links to.
//   * When something could not be read the plan is empty and says why: a file is never judged on half the facts.
//
// Paths are relative to the project folder, with '/' between their parts.

#include "assets/small_copies.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app::cleanup {

// How much of the past is kept. The person chooses it in Settings; no agent can.
enum class Level : std::uint8_t { Least, Balanced, More };
[[nodiscard]] const char* levelName(Level level);                       // "least", "balanced", "more"
[[nodiscard]] std::optional<Level> levelFromName(std::string_view name);

struct File {
    std::string path;
    std::uint64_t bytes = 0;
    std::int64_t modified = 0; // seconds since 1970
    bool plain = true;         // false: a symbolic link, one of several hard links, or not a regular file. Never touched.
};

enum class MadeKind : std::uint8_t { Still, Frame, Clip, Crop, AgentFile };
struct Made {
    std::string path;
    std::uint64_t bytes = 0;
    std::string sha256;
    int round = 0;
    MadeKind kind = MadeKind::Still;
    bool byStudio = false; // Studio or one of its agents; false: a person, or a program outside Studio
    std::string at;
    double seconds = 0.0;  // a clip's length, as it was rendered
    double fps = 0.0;      // ... its frames a second; 0: not known
    std::uint64_t pixels = 0; // ... in one of its frames
    bool final = false;    // ... rendered for keeps: not a draft, nor at the live picture's quality
    std::string record;    // the record beside it (…avgen-render.json), empty when the journal holds it
};

// A model or texture the project's asset list names.
struct Import {
    std::string path;
    std::string sha256;
    std::string source; // the file it was made from; may be empty
    bool byStudio = false;
    int round = 0;      // when it came in; 0: not known
};

struct Round {
    int n = 0;
    std::int64_t startedAt = 0; // seconds since 1970
};

// A person's mark on a result.
struct Mark {
    std::string file;
    std::optional<std::int64_t> frame;
    std::optional<double> clipTime;
    bool open = false; // not sent yet: the clip itself is still needed
};

// A text whose file names count: a document, or (with an empty path) the open project's state.
struct Text {
    std::string path;
    std::string text;
};

struct Facts {
    std::vector<File> files;
    std::vector<Made> made;
    std::vector<Import> imports;
    std::vector<Round> rounds; // oldest first
    std::vector<Mark> marks;
    std::vector<std::string> approvedPictures;
    std::vector<std::string> approvedTexts;             // may name a picture without its extension
    std::vector<Text> documents;
    std::vector<Text> scripts;                          // the project's scripts; the last two rounds' are read
    std::map<std::string, std::vector<std::string>> links; // a source (.blend, recipe) and every file it names
    std::set<std::string> unreadableSources; // sources whose links could not be read: while one stays, so does all of art/
    std::map<int, std::vector<std::string>> reviewPictures; // the review set's pictures, by round
    std::vector<std::string> problems;                  // what could not be read; any one empties the plan
};

enum class Action : std::uint8_t { Keep, Small, Go };
[[nodiscard]] const char* actionName(Action action);

struct Item {
    std::string path;
    std::uint64_t bytes = 0;
    std::int64_t modified = 0;
    Action action = Action::Keep;
    std::string reason;
    std::string sha256;             // what the file must still hash to; empty: its size and time must be unchanged
    std::vector<std::string> needs; // files that must still be there when it is removed: its twin, its model's source
    std::string twinSha256;         // when set, needs[0] must hash to it
    std::vector<std::string> after; // a record's renders: it goes only once all of them are gone
    std::vector<double> clipFrames; // the marked moments of a clip, saved as pictures before it goes
};

struct Plan {
    std::string refused; // why there is no plan; empty: there is one
    int round = 0;       // the current round
    Level level = Level::Balanced;
    std::vector<Item> items; // one for every file, in path order
    // Blender sources that stay and whose links were not given. The plan is not whole until there are none: read them,
    // add them to Facts::links and plan again.
    std::vector<std::string> unread;
    std::size_t folderLookups = 0; // how many folder names a written path was tried as: the work a test bounds
    [[nodiscard]] std::uint64_t bytesBefore() const;
    [[nodiscard]] std::uint64_t bytesAfter() const; // a small copy counted as kSmallCopyBytes
    [[nodiscard]] const Item* find(std::string_view path) const;
};
inline constexpr std::uint64_t kSmallCopyBytes = 200'000;
using assets::kSmallCopies;
using assets::markedCopyName;
using assets::smallCopyName;

// `stop` is asked all the way through; once it says true the plan is refused as "stopped" and names nothing.
[[nodiscard]] Plan planCleanup(const Facts& facts, Level level, const std::function<bool()>& stop = {});

// The round a moment falls in: the last one that had started; 0 before the first.
[[nodiscard]] int roundAt(const std::vector<Round>& rounds, std::int64_t seconds);

// The names of files in a text: tokens that end in a known extension, and in a JSON or Python text the quoted strings too
// (they may hold spaces). Python's and C's place-holders ({n}, %04d) become '*'.
[[nodiscard]] std::vector<std::string> fileNamesIn(std::string_view text);
// The quoted strings of a text.
[[nodiscard]] std::vector<std::string> quotedIn(std::string_view text);
[[nodiscard]] bool globMatch(std::string_view pattern, std::string_view text);

} // namespace avgen::app::cleanup
