#pragma once

// ADR-3364: when each picture of a window went up on the display, as the display reports it.
//
// The loop knows when it handed a picture over; whether that was one refresh or three before it was seen, only the
// system knows. On macOS every Metal drawable can say (`presentedTime`), a composited window's too. Dawn owns the
// drawables, so the window's layer is asked: each one it hands out carries a handler that stores its time. The handler
// runs on the system's thread and takes a lock for one push; nothing waits for it and nothing is drawn differently.

#include <cstdint>
#include <memory>
#include <vector>

namespace avgen::platform {

class PresentTimes {
public:
    // `metalLayer`: the window's CAMetalLayer. Null when its drawables cannot be asked (another platform, or a layer
    // class that is not the plain one).
    static std::unique_ptr<PresentTimes> watch(void* metalLayer);
    ~PresentTimes();
    PresentTimes(const PresentTimes&) = delete;
    PresentTimes& operator=(const PresentTimes&) = delete;

    // `number`: which of the pictures handed out it was, from 1 (`Counts::given` when it was the newest), so a picture
    // can be told from the others when one is never reported. `seconds`: host seconds (mach_absolute_time's); 0 = that
    // picture was never shown.
    struct Shown {
        std::uint64_t number = 0;
        double seconds = 0.0;
    };
    // Those reported since the last call, oldest first. At most the last few hundred when nobody asks.
    [[nodiscard]] std::vector<Shown> take();
    // Since the watch began: pictures handed out to be drawn into, how many of them the system has reported on, and how
    // many of those as never shown. Given and nothing reported: the handlers do not run. Reported and all never shown:
    // they do, and the window is covered.
    struct Counts {
        std::uint64_t given = 0, reported = 0, neverShown = 0;
    };
    [[nodiscard]] Counts counts() const;

private:
    struct State;
    PresentTimes() = default;
    std::shared_ptr<State> state_;
    void* layer_ = nullptr;
};

} // namespace avgen::platform
