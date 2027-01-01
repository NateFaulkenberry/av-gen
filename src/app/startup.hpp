#pragma once

// ADR-3454: the loading splash of one start of Studio, and the one-time preparation `avgen --prepare` does for it. What
// is said, when it appears and how far the bar has got are decided in core/startup_state and core/startup_progress; the
// window is platform/splash. This puts them together.

#include "core/startup_progress.hpp"
#include "core/startup_state.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace avgen::platform {
class Splash;
}

namespace avgen::app {

// Seconds since macOS started this process (0 when it cannot say): what a start's times are counted from.
[[nodiscard]] double processAge();
// main() says when it was reached: before that it is macOS loading and checking the program.
void noteMainReached();

// Where the marks, the lock and the share are kept; empty when there is no caches folder.
[[nodiscard]] std::filesystem::path startupDirectory();
// This build on this macOS on this Mac: what a finished preparation is good for.
[[nodiscard]] std::string startupKey();

class StartSplash {
public:
    // Null for a run that is not a person opening Studio. Starts the video system, puts the splash up and, when another
    // process is preparing (the installer's `--prepare`), waits for it while showing how far it is.
    [[nodiscard]] static std::unique_ptr<StartSplash> begin(const startup::StartKind& kind);
    ~StartSplash();

    StartSplash(const StartSplash&) = delete;
    StartSplash& operator=(const StartSplash&) = delete;

    void pipelines(std::uint64_t started, std::uint64_t landed); // from the pipeline wait hook
    void reached(double fraction);                               // a step of the start is done
    // Call each frame once Studio could be shown: fills the bar, and says yes when the splash has been up long enough
    // (or was never seen). The marks are written then.
    [[nodiscard]] bool finished();
    // The start failed: the splash goes and a plain message offers the log.
    void failed(const std::string& why);

private:
    StartSplash() = default;
    void show(double fraction);

    std::unique_ptr<platform::Splash> splash_;
    std::optional<startup::Lock> lock_;
    std::optional<startup::LoadingProgress> progress_;
    std::filesystem::path directory_;
    std::filesystem::path logFile_;
    std::chrono::steady_clock::time_point began_ = std::chrono::steady_clock::now();
    bool marked_ = false;
};

// `avgen --prepare`: builds the renderer once on a GPU device with no window, so macOS has its shaders compiled before
// the first start. It reads no settings, opens no audio, MIDI, network or keychain, and is not a start of Studio.
// Returns the exit code; nothing that calls it may treat a failure as one of its own.
[[nodiscard]] int runPrepare(const std::filesystem::path& executable);

} // namespace avgen::app
