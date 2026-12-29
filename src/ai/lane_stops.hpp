#pragma once

// ADR-3382: a lane's cancelRunning() stops the whole call, not only the process that happens to be running. A call is
// often several processes (read the material, then render it); killing one and leaving the call's own `cancelled`
// flag false ended it as a failure of the application, and a stop that fell between two processes was lost.

#include <atomic>
#include <cstdint>
#include <functional>

namespace avgen::ai {

class LaneStops {
public:
    // Any thread: every call now in progress is cut off.
    void stop() { count_.fetch_add(1); }
    // Made once when a call begins: true once the caller cancels it, or stop() is called while it runs.
    [[nodiscard]] std::function<bool()> during(const std::function<bool()>& asked) const {
        return [this, asked, began = count_.load()] { return count_.load() != began || (asked && asked()); };
    }

private:
    std::atomic<std::uint64_t> count_{0};
};

} // namespace avgen::ai
