#pragma once

// Record and Stop, as the app offers them (ADR-3335, ADR-3336): when Record may be pressed, what a take is called, and
// what ends one by itself (a write that failed, a disk that is filling). No UI here; Perform draws what this says.
//
// Only a person records. Nothing but the app's own controls may call `start`.

#include "app/take_recorder.hpp"
#include "core/error.hpp"

#include <cstdint>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace avgen::app {

class Engine;

inline constexpr std::uint64_t kTakeBytesToStart = 1024ull * 1024 * 1024; // free space below this: not started
inline constexpr std::uint64_t kTakeBytesToRun = 200ull * 1024 * 1024;    // below this: stopped, while it can be kept

struct TakeControlOptions {
    // Test seams. Unset: the disk's free space, the wall clock (names), the MIDI host clock and a writer thread.
    std::function<std::uint64_t(const std::filesystem::path&)> freeBytes;
    std::function<std::time_t()> wallClock;
    std::function<std::uint64_t()> now;
    bool startThread = true;
    double countInSeconds = 3.0;
};

class TakeControl {
public:
    explicit TakeControl(Engine& engine, TakeControlOptions options = {});
    ~TakeControl(); // stops and keeps
    TakeControl(const TakeControl&) = delete;
    TakeControl& operator=(const TakeControl&) = delete;

    // Why Record cannot be pressed now, in words for the person; empty when it can.
    [[nodiscard]] std::string refusal() const;
    [[nodiscard]] Result<void> start();
    // Ends the take and keeps it. `why` is said before "Saved ..." when something other than the person ended it.
    void stop(const std::string& why = {});
    void service(); // once a frame

    [[nodiscard]] bool recording() const { return recorder_ != nullptr; }
    [[nodiscard]] double seconds() const;
    // Seconds of count-in left; 0 once the performance has started.
    [[nodiscard]] double countIn() const;
    [[nodiscard]] bool hasAudio() const { return recorder_ != nullptr && recorder_->hasAudio(); }
    [[nodiscard]] std::uint64_t bytes() const { return bytes_; }
    [[nodiscard]] std::uint64_t freeBytes() const { return free_; }
    // What the last take came to: "Saved Take 2026-12-28 2114 (4:12)", or why it could not be kept.
    [[nodiscard]] const std::string& notice() const { return notice_; }
    void clearNotice() { notice_.clear(); }
    // The folder of the take being recorded, or of the last one.
    [[nodiscard]] const std::filesystem::path& directory() const { return directory_; }

private:
    [[nodiscard]] std::filesystem::path takesDir() const;
    [[nodiscard]] std::uint64_t freeNow() const;
    [[nodiscard]] std::uint64_t now() const;
    [[nodiscard]] std::string nextName(const std::filesystem::path& dir) const;
    void measure();

    Engine& engine_;
    TakeControlOptions options_;
    std::unique_ptr<TakeRecorder> recorder_;
    std::filesystem::path directory_;
    std::string notice_;
    std::uint64_t bytes_ = 0;
    std::uint64_t free_ = 0;
    std::uint64_t measuredNs_ = 0;
};

// "4:12", "1:02:07".
[[nodiscard]] std::string takeTimeText(double seconds);

} // namespace avgen::app
