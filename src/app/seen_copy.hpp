#pragma once

// ADR-3342: the second evaluation an agent reads while live playing is heard (app::Engine::seenByAgent). It is loaded
// and advanced on a worker, because a load of a large scene takes seconds and the person is playing: the frame thread
// only takes the document it is built from, and collects the finished engine.

#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace avgen::app {

class Engine;

struct SeenCopy {
    // The worker's until `done` is ready.
    struct Job {
        std::unique_ptr<Engine> engine;
        std::string error;
        std::promise<void> done;
    };

    SeenCopy();
    ~SeenCopy(); // waits for the worker
    SeenCopy(const SeenCopy&) = delete;
    SeenCopy& operator=(const SeenCopy&) = delete;

    // Takes a finished job's engine. The error, when its load failed; empty otherwise.
    [[nodiscard]] std::string collect();
    // Destroys an engine away from this thread: taking a large scene down costs frames too.
    void retire(std::unique_ptr<Engine> engine);

    // The frame thread's.
    std::unique_ptr<Engine> engine;
    std::uint64_t project = 0;
    std::uint64_t scene = 0;
    std::chrono::steady_clock::time_point at{};
    std::uint64_t serial = 0; // of the build or advance that made it, counted from 1

    std::shared_ptr<Job> job;
    std::shared_future<void> building;
    std::uint64_t jobProject = 0;
    std::uint64_t jobScene = 0;
    std::uint64_t jobSerial = 0;
    std::uint64_t started = 0;
    std::thread worker;

    std::vector<std::future<void>> retiring;
};

} // namespace avgen::app
