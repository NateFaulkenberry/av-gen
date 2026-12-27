#pragma once

// The reader of filmed takes (ADR-3296): GEM-X, which turns video of one person into body motion. It is NOT part of AV Gen:
// a person agrees to its licences and installs it, or shows where it is (ADR-3288), and this runs it there.
//
// A read is one process of the person's own machine, in a sandbox: no network, no graphics card, nothing readable in the
// home folder but the installation, nothing writable but a temporary folder of its own (and the folder its compiler
// keeps its work in). The pictures it works on are in that temporary folder, which is deleted however the read ends:
// finished, failed, stopped, or with Studio itself gone (the process watches a pipe Studio holds, and cleans up when it closes).

#include "core/error.hpp"
#include "footage/footage.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::footage {

inline constexpr double kShortestClip = 0.5; // seconds
inline constexpr double kLongestClip = 60.0;
inline constexpr double kReadRate = 30.0;

struct Reader {
    std::filesystem::path python;  // the environment's own
    std::filesystem::path weights;
    std::filesystem::path body;
};

// One file an installation must hold, and the published file it must be.
struct ReaderFile {
    std::string name;
    std::string sha256;
    std::uint64_t bytes;
    bool body; // beside the body, not the weights
};
[[nodiscard]] std::vector<ReaderFile> readerFiles();

struct ReaderCheck {
    bool ready = false;
    Reader reader;
    std::vector<std::string> problems; // in words, one for each thing that is missing or is not the file it should be
};
// `folder` as the installer lays it out, or with the downloads and the environment apart (downloads/, envs/gemx).
// `contents` also reads every file and compares it with the published one: seconds, and remembered while the file does
// not change. Without it, only whether they are there and the right size.
[[nodiscard]] ReaderCheck checkReader(const std::filesystem::path& folder, bool contents, const std::function<bool()>& cancelled = {});

// The installation this process uses: what the person chose in Settings, or AVGEN_FILM_READER for a session with no window.
void setReaderFolder(std::filesystem::path folder);
[[nodiscard]] std::filesystem::path readerFolder();

// The reader's work folder, one that may be deleted at any time: ~/Library/Caches/avgen/film-reader, or AVGEN_FILM_CACHE.
[[nodiscard]] std::filesystem::path readerCache();

// While a live show runs, a read stands still (the process is stopped, not ended) and goes on after it. Any thread.
void holdReading(bool hold);
[[nodiscard]] bool readingHeld();

struct ReadRequest {
    std::filesystem::path video;
    double from = 0.0;
    double to = 0.0;
    std::filesystem::path cache; // a folder of the app's own that may be deleted at any time
};
struct ReadMotion {
    std::string bvh;          // the file's text
    std::size_t frames = 0;
    std::size_t unseen = 0;   // frames nobody was found in
    std::size_t crowded = 0;  // frames with a second person in them
    double seconds = 0.0;     // what it took, without waiting for another read
};
struct ReadFailure {
    bool cancelled = false;
    std::string message;
};
using ReadProgress = std::function<void(double, const std::string&)>; // 0..1 of this clip
// Any thread but the UI's: minutes. One read at a time on this machine; a second waits its turn.
[[nodiscard]] std::expected<ReadMotion, ReadFailure> readClip(const Reader& reader, const ReadRequest& request,
                                                              const std::function<bool()>& cancelled, const ReadProgress& progress);

// How long a read takes, in seconds of work for each second of footage: from the reads done here, or a cautious guess.
[[nodiscard]] double expectedRate(const std::filesystem::path& cache);

// For the tests alone: small files in the place of the real ones, and scripts of their own. Only the tests set it.
struct ReaderStandIn {
    std::vector<ReaderFile> files;
    std::string install;
    std::string readTake;
    std::string toBvh;
};
void setReaderStandIn(std::optional<ReaderStandIn> standIn);
[[nodiscard]] std::optional<ReaderStandIn> readerStandIn();

// The scripts it runs, compiled in (cmake/EmbedFilmScripts.cmake).
[[nodiscard]] const char* readTakeScript();
[[nodiscard]] const char* toBvhScript();
[[nodiscard]] const char* installScript();
[[nodiscard]] const char* licencesText();
[[nodiscard]] const char* packagesText();

} // namespace avgen::footage
