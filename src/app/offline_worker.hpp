#pragma once

// ADR-3356: work on a private copy of the project, off the thread that draws.
//
// A tool that has to look at the project at another moment (render.probe and render.coverage with a time) builds a whole
// offline engine from the project, replays it to that moment and reads it. That takes seconds on a large project, and
// on the host thread it holds the window and every other tool. Here the host thread only takes the copy; ONE worker
// thread builds the engine, reads it and hands the answer back to the caller that waited for it. One engine is kept
// between calls (a second look at the same moment of an unchanged project reads it again), because each one is a whole
// copy of the scene in memory.

#include "core/error.hpp"
#include "core/replay_control.hpp"
#include "core/time.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace avgen::app {

class Engine;

namespace offline {

// A pause at the start of the worker's work, for tests of a slow project (zero, off, in a build a person runs).
void setTestDelay(std::chrono::milliseconds delay);
[[nodiscard]] std::chrono::milliseconds testDelay();
// For tests that prove a fault is caught: run a look on the calling thread, as before the worker (off in a run).
void setRunInline(bool on);
[[nodiscard]] bool runInline();
// How long the kept engine is held with nothing asking for it (10 s; a test shortens it).
void setKeepFor(std::chrono::milliseconds keep);
[[nodiscard]] std::chrono::milliseconds keepFor();

} // namespace offline

// The engine a look needs: the project as a document, at a moment.
struct OfflineSpec {
    std::string text;            // the project document, as `Engine::writeProjectCopy` would write it
    std::filesystem::path copy;  // where it is written to load it (the document's relative paths are made against it)
    double seconds = 0.0;
    double fps = 24.0;
    double replayWindow = 0.0;
    std::uint32_t viewWidth = 0;  // the viewport the engine is updated at (0: the render size)
    std::uint32_t viewHeight = 0;
};

// Held by the worker thread alone: nothing here is shared, so nothing is locked.
class OfflineViews {
public:
    OfflineViews();
    ~OfflineViews();
    OfflineViews(const OfflineViews&) = delete;
    OfflineViews& operator=(const OfflineViews&) = delete;

    // The engine for `spec`: the one kept when it is the same document at the same moment, else a new one built,
    // replayed and positioned (the old one is freed first, so only one is ever alive). The engine is only read:
    // nothing asked of it may move or update it. An error when `control` stopped the replay.
    [[nodiscard]] Result<Engine*> acquire(const OfflineSpec& spec, core::ReplayControl& control, bool* reused = nullptr);
    void clear();
    [[nodiscard]] bool holding() const;
    // The frame time the engine returned by the last acquire() was updated at.
    [[nodiscard]] const FrameTime& frameTime() const { return frame_; }
    // How many engines were built since the start (a test counts them).
    [[nodiscard]] std::uint64_t built() const { return built_.load(std::memory_order_relaxed); }

private:
    struct Entry;
    std::unique_ptr<Entry> entry_;
    std::atomic<std::uint64_t> built_{0};
    FrameTime frame_{};
};

struct OfflineEnv {
    core::ReplayControl& control;
    OfflineViews& views;
};

// One piece of work for the worker, and what the caller that waits for it holds.
class OfflineJob {
public:
    explicit OfflineJob(std::function<void(OfflineEnv&)> work, std::string key, bool person)
        : work_(std::move(work)), key_(std::move(key)), person_(person) {}
    // Asks it to stop: a queued one never runs, a running one stops at its next replay step.
    void cancel();
    [[nodiscard]] bool cancelled() const { return cancelled_.load(std::memory_order_relaxed); }
    // True once it has ended (ran, or was cancelled before it ran).
    [[nodiscard]] bool wait(std::chrono::milliseconds limit);
    [[nodiscard]] bool ran() const { return ran_.load(std::memory_order_relaxed); }

private:
    friend class OfflineWorker;
    std::function<void(OfflineEnv&)> work_;
    std::string key_;
    bool person_ = false;
    core::ReplayControl control_;
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> ran_{false};
    std::mutex mutex_;
    std::condition_variable ended_;
    bool done_ = false;
};

class OfflineWorker {
public:
    OfflineWorker();
    // Stops what runs and waits for it a moment (200 ms at most); a step that is still inside a build goes on alone
    // and ends with the process, holding nothing of the engine that made it.
    ~OfflineWorker();
    OfflineWorker(const OfflineWorker&) = delete;
    OfflineWorker& operator=(const OfflineWorker&) = delete;

    // Queues `work`. The person's own looks go before an agent's; a queued or running job with the same non-empty
    // `supersedes` key (the same note field asking again) is cancelled.
    [[nodiscard]] std::shared_ptr<OfflineJob> submit(std::function<void(OfflineEnv&)> work, std::string supersedes,
                                                     bool person);
    // The project is closed or another is open: every job stops and the kept engine is freed.
    void retire();
    // The kept engine is freed as soon as no look is using it (a show has started). A look that runs is not stopped.
    void release();
    // Whether an engine is kept now: an atomic read, cheap enough for every frame.
    [[nodiscard]] bool kept() const;
    // How many jobs are waiting or running.
    [[nodiscard]] std::size_t pending() const;
    // The kept engine and the count of engines built (for tests), read when the worker is idle.
    [[nodiscard]] bool holding() const;
    [[nodiscard]] std::uint64_t built() const;

private:
    struct State;
    static void run(std::shared_ptr<State> state);
    static void finish(OfflineJob& job);
    std::shared_ptr<State> state_;
};

} // namespace avgen::app
