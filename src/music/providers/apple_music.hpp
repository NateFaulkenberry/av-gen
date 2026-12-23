#pragma once

// Apple's MusicUnderstanding (macOS 27 and later) as an optional provider: sections, key changes and, with low
// confidence, beats.
//
// The framework is reached through a small separate program (`avgen_apple_music`, src/music/providers/apple/), run as a
// child process with the audio path as its one argument and JSON on its standard output. A separate process keeps the
// framework's memory (up to about 940 MB measured) out of the app and lets a hung analysis be killed. Every failure is
// an `Unavailable` with a reason meant for a log line. Nothing here trains or tunes on the framework's output.

#include "core/error.hpp"
#include "music/providers/provider.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::music::providers::apple {

inline constexpr const char* kHelperName = "avgen_apple_music";
inline constexpr int kMinimumMacOsMajor = 27;

struct ChildResult {
    int exitCode = -1;
    bool timedOut = false;
    bool cancelled = false;
    std::string out;
    std::string err;
};
// How a child is run: `argv[0]` is a path; stdin closed; killed after `timeoutSeconds` or when `cancel` is set. The app
// has this already (`app::runProcess`, src/app/directing_evaluate.hpp); the engine passes it in, so this folder, which
// belongs to the library, needs nothing from the app. Fails only when the child cannot be started.
using ChildRunner = std::function<Result<ChildResult>(const std::vector<std::string>& argv,
                                                      const std::filesystem::path& workDir,
                                                      const std::atomic<bool>* cancel, double timeoutSeconds)>;

struct Section {
    double start = 0.0;
    double end = 0.0;
};
struct KeyRange {
    double start = 0.0;
    double end = 0.0;
    std::string tonic; // "C", "C#", ... "B"
    std::string mode;  // "major" or "minor"
};

struct AppleAnalysis {
    std::vector<Section> sections;
    std::vector<KeyRange> keys; // one range per key; several mean the key changes
    std::vector<double> beats;  // seconds
    std::vector<double> bars;   // seconds
    std::optional<double> bpm;
    // The framework's beats were no better than ours in the lab, and on music with no beat they are invented. They are
    // returned so a reader can see them, and marked so nothing builds on them by default.
    std::string beatsConfidence = "low";
    std::string beatsNote = "Apple's beats are low confidence and must not be used for beatless music";
    std::vector<std::string> unavailable; // "keys: the framework gave no key result"
    std::string osVersion;
    double seconds = 0.0;       // the helper's own time for the analysis
    double peakMemoryMb = 0.0;
};

struct Options {
    std::filesystem::path helper;   // `locateHelper`'s answer
    int osMajorVersion = 0;         // 0: ask the machine
    double timeoutSeconds = 120.0;  // `timeoutFor(duration)`
    std::filesystem::path workDir;  // where the runner may keep its two small files; empty: the system temp folder
    ChildRunner runner;             // required
};

// 60 s plus half the song's length, held between 120 s and 1800 s. Measured over 1070 runs: median 3 s, worst 41 s (a
// 12 minute song), at most 0.10 s per second of song; one run with the machine busy took 0.13 s per second. The limit is
// ten times the worst measured on a long song and still ends a hung run; it only ever runs in a background job that
// can be cancelled.
[[nodiscard]] double timeoutFor(double songSeconds);

// The helper beside the app: `<dir>/avgen_apple_music` if it is an executable file.
[[nodiscard]] std::optional<std::filesystem::path> locateHelper(const std::filesystem::path& dir);

[[nodiscard]] int macOsMajorVersion();

// The pure half: the helper's JSON to a result. Anything else is unavailable.
[[nodiscard]] Outcome<AppleAnalysis> parseHelperOutput(const std::string& text);

[[nodiscard]] Outcome<AppleAnalysis> analyse(const std::filesystem::path& audio, const Options& options,
                                       const RunControl& control = {});

} // namespace avgen::music::providers::apple
