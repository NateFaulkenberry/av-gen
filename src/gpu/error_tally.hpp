#pragma once

// ADR-3274: the device's GPU errors, and the errors one piece of work raised.
//
// A `gpu::Context` outlives any one render: Studio's window and every render an agent asks for share one device, so its
// error count is a lifetime total. Work that asks "did I raise an error" compares against where the count stood when it
// began (`ErrorWindow`), never against zero: one frame of the window that macOS discarded otherwise failed every later
// render of the process at start ("renderer initialisation raised 1 GPU error(s)"), with a GPU that was drawing normally.
//
// A window frame the GPU did not run is counted apart (`windowAborts`): it is an error of the run and of its exit code,
// and it says nothing about a render that was going on beside it.

#include <cstdint>

namespace avgen::gpu {

struct ErrorTally {
    std::uint64_t total = 0;        // every error the device reported, and every buffer the GPU did not run
    std::uint64_t windowAborts = 0; // ... of which frames of the live window that did not run

    // What a render may have raised: everything but the window's own frames.
    [[nodiscard]] std::uint64_t renderErrors() const { return total - windowAborts; }
};

// The errors raised since this was made, the window's own frames apart. Default-made, it has seen none.
class ErrorWindow {
public:
    ErrorWindow() = default;
    explicit ErrorWindow(const ErrorTally& tally) : tally_(&tally), before_(tally.renderErrors()) {}

    [[nodiscard]] std::uint64_t raised() const {
        if (tally_ == nullptr) {
            return 0;
        }
        const std::uint64_t now = tally_->renderErrors();
        return now >= before_ ? now - before_ : now; // below it, the count was cleared meanwhile
    }
    [[nodiscard]] bool clean() const { return raised() == 0; }

private:
    const ErrorTally* tally_ = nullptr;
    std::uint64_t before_ = 0;
};

} // namespace avgen::gpu
