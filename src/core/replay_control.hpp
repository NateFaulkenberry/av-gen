#pragma once

// ADR-3354: what a long replay is asked and says, from another thread. A replay plays the piece's CPU state forward to a
// moment, a step at a time, and may run on a worker while the window goes on drawing.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace avgen::core {

struct ReplayControl {
    std::atomic<bool> stop{false}; // stop where it is: what it replayed is about to be thrown away
    std::atomic<bool> hold{false}; // wait between two steps (a show runs), then go on
    // The pass now running and how far it is; a job makes several.
    std::atomic<std::uint32_t> pass{0};
    std::atomic<std::uint64_t> done{0};
    std::atomic<std::uint64_t> total{0};

    void begin(std::uint64_t steps) {
        done.store(0, std::memory_order_relaxed);
        total.store(steps, std::memory_order_relaxed);
        pass.fetch_add(1, std::memory_order_relaxed);
    }
    // Before each step: true to run it.
    [[nodiscard]] bool proceed() {
        while (hold.load(std::memory_order_relaxed) && !stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        done.fetch_add(1, std::memory_order_relaxed);
        return !stop.load(std::memory_order_relaxed);
    }
};

// The same with no control: a replay nobody watches runs to its end.
inline void replayBegins(ReplayControl* control, std::uint64_t steps) {
    if (control != nullptr) {
        control->begin(steps);
    }
}
[[nodiscard]] inline bool replayProceeds(ReplayControl* control) { return control == nullptr || control->proceed(); }

} // namespace avgen::core
