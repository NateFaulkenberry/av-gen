#pragma once

// ADR-3200 package K: the shared shape of an optional provider.
//
// A provider is a function a CPU job can call once: audio in, an answer or "not available, <reason>" out. It keeps no
// state between calls, does nothing at start-up and never runs while a song plays. Every way it can fail is an
// `Unavailable` with a reason fit for a log line; none of them is a dialog, and none stops the engine's own analysis.

#include <atomic>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace avgen::music::providers {

struct Unavailable {
    std::string reason;
    bool cancelled = false; // the caller asked it to stop; not a fault
};

template <typename T>
using Outcome = std::expected<T, Unavailable>;

[[nodiscard]] inline std::unexpected<Unavailable> unavailable(std::string reason) {
    return std::unexpected(Unavailable{std::move(reason), false});
}
[[nodiscard]] inline std::unexpected<Unavailable> cancelledOutcome() {
    return std::unexpected(Unavailable{"cancelled", true});
}

// What a job passes in: a flag it may set from any thread, and a progress callback (0..1 and plain words).
struct RunControl {
    const std::atomic<bool>* cancel = nullptr;
    std::function<void(double fraction, std::string_view phase)> progress;

    [[nodiscard]] bool cancelled() const { return cancel != nullptr && cancel->load(std::memory_order_relaxed); }
    void report(double fraction, std::string_view phase) const {
        if (progress) {
            progress(fraction, phase);
        }
    }
};

} // namespace avgen::music::providers
