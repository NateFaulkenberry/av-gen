#pragma once

// ADR-3354: a job's private engine, positioned on a worker thread while the window goes on drawing.
//
// The thread that owns this (the one that draws) starts the work, polls it and destroys it. Between the start and the
// poll that says it is done, the engine and whatever the work touches belong to the worker: the owner keeps them alive
// and does not look at them. Destroying the worker stops the replay at its next step and waits for that step.

#include "app/engine.hpp"
#include "core/error.hpp"
#include "core/replay_control.hpp"

#include <functional>
#include <future>
#include <string>

namespace avgen::app {

class ReplayWorker {
public:
    using Work = std::function<Result<void>()>;
    // Runs the work on the worker thread, around it whatever the caller collects there (a job's warnings).
    using Scope = std::function<void(const std::function<void()>&)>;

    ReplayWorker() = default;
    ReplayWorker(const ReplayWorker&) = delete;
    ReplayWorker& operator=(const ReplayWorker&) = delete;
    ~ReplayWorker();

    // Handed to the engine and the loops the work runs.
    [[nodiscard]] core::ReplayControl& control() { return control_; }
    void setScope(Scope scope) { scope_ = std::move(scope); }

    // The first call starts `work` over `engine`; each call after says whether it is done: false while it runs, true once
    // it has finished (the next call starts another), or its error.
    [[nodiscard]] Result<bool> run(Engine& engine, Work work);
    // The worker has the engine now.
    [[nodiscard]] bool working() const;
    [[nodiscard]] bool started() const { return running_.valid(); }
    void stop() { control_.stop.store(true, std::memory_order_relaxed); }
    void hold(bool on) { control_.hold.store(on, std::memory_order_relaxed); }
    // "replaying to 9:42 (pass 2, 41%)", for the job's status.
    [[nodiscard]] std::string describe(double seconds) const;

private:
    core::ReplayControl control_;
    Scope scope_;
    std::future<Result<void>> running_;
};

} // namespace avgen::app
