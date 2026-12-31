#pragma once

// No agy process outlives Studio, however Studio ends (ADR-3400).
//
// agy goes on with its turn when nobody reads it any more, and that turn uses the person's allowance. So the first launch
// starts one small process of Studio's own, `<studio> agent-gemini-watch`, and tells it the mark of every run
// (run_processes.hpp). Its input ends when Studio does, by a quit, a crash or a kill: then it ends every process that carries
// one of those marks, and itself. It touches no process without one.

#include <mutex>
#include <string>

#include <filesystem>

#include <sys/types.h>

namespace avgen::ai {

inline constexpr const char* kGeminiWatchCommand = "agent-gemini-watch";

class GeminiWatch {
public:
    GeminiWatch() = default;
    ~GeminiWatch(); // the runs it still knows are ended
    GeminiWatch(const GeminiWatch&) = delete;
    GeminiWatch& operator=(const GeminiWatch&) = delete;

    // Before the run's first process starts. False when there is no watcher and none can be started: then nothing may start.
    [[nodiscard]] bool add(const std::filesystem::path& helper, const std::string& mark);
    // The run is over and has been ended by whoever started it.
    void remove(const std::string& mark);
    [[nodiscard]] pid_t pid() const;

private:
    [[nodiscard]] bool say(char what, const std::string& mark);
    mutable std::mutex mutex_;
    pid_t pid_ = -1;
    int in_ = -1;
};

// The watcher itself: "+<mark>" and "-<mark>" lines on stdin until it ends.
int runGeminiWatch();

} // namespace avgen::ai
