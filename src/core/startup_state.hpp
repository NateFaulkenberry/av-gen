#pragma once

// ADR-3454: what a start knows before it has done anything -- whether this Mac user has ever finished the one-time
// preparation, whether this build has, and who is preparing right now -- and what follows from it: what the splash says,
// whether it appears at once, and which starts have a splash at all. Files in the user's caches only: no settings.

#include <filesystem>
#include <optional>
#include <string>

namespace avgen::startup {

// The marks, in `dir` (~/Library/Caches/avgen/startup): `done` holds the key of the last build that got ready, `started`
// says that a preparation began.
struct Marks {
    bool everDone = false;    // some build got ready for this user once
    bool doneHere = false;    // ... this one, on this macOS and this Mac
    bool begun = false;       // a preparation was started and may not have finished
};
[[nodiscard]] Marks readMarks(const std::filesystem::path& dir, const std::string& key);
void markStarted(const std::filesystem::path& dir);
void markDone(const std::filesystem::path& dir, const std::string& key);

// "Finishing installation" only when this user's first start really has the one-time preparation to do: nothing was ever
// finished, and either a preparation was cut short (or runs now) or nothing is cached at all. A copy that was in use
// before these marks existed has a pipeline cache, and says Loading.
[[nodiscard]] const char* splashWords(const Marks& marks, bool havePipelineCache);

// Seconds before the splash appears: a start that has everything prepared is often done before it would.
[[nodiscard]] double splashDelay(const Marks& marks);
inline constexpr double kSplashDelayPrepared = 0.4;
inline constexpr double kSplashLeast = 1.0; // once seen, it stays this long

// The kind of run, from the command line. A splash belongs only to a person opening Studio.
struct StartKind {
    bool headless = false;
    bool render = false;      // --render or --queue
    bool frameCount = false;  // --frames
    bool scripted = false;    // --ui-script, --ui-ab, --capture-ui, the end-to-end suite
    bool measuring = false;   // --live-profile
    bool assistant = false;   // --ai-prompt or --ai-script
};
[[nodiscard]] bool showsSplash(const StartKind& kind);

// What the "could not start" box says for a failure: one plain sentence and what to do. The error itself, with its
// files and folders, goes to the log only.
[[nodiscard]] std::string failureSentence(const std::string& error);

// One preparation at a time (flock, so a process that dies lets go by itself).
class Lock {
public:
    [[nodiscard]] static std::optional<Lock> tryAcquire(const std::filesystem::path& dir);
    Lock(Lock&& other) noexcept;
    Lock& operator=(Lock&& other) noexcept;
    Lock(const Lock&) = delete;
    ~Lock();

private:
    explicit Lock(int file) : file_(file) {}
    int file_ = -1;
};

// What `avgen --prepare` says of itself while it holds the lock, for a start that waits for it.
void writeShare(const std::filesystem::path& dir, double share);
[[nodiscard]] std::optional<double> readShare(const std::filesystem::path& dir); // empty: nobody is preparing
void clearShare(const std::filesystem::path& dir);

} // namespace avgen::startup
