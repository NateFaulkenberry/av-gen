#pragma once

// ADR-3364: when each picture of a window went up on the display, as the display reports it.
//
// The loop knows when it handed a picture over; whether that was one refresh or three before it was seen, only the
// system knows. On macOS every Metal drawable can say (`presentedTime`), a composited window's too. Dawn owns the
// drawables, so the window's layer is asked: each one it hands out carries a handler that stores its time. The handler
// runs on the system's thread and takes a lock for one push; nothing waits for it and nothing is drawn differently.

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

    // The times since the last call, in host seconds (mach_absolute_time's), oldest first; 0 = that picture was never
    // shown. At most the last few hundred when nobody asks.
    [[nodiscard]] std::vector<double> take();

private:
    struct State;
    PresentTimes() = default;
    std::shared_ptr<State> state_;
    void* layer_ = nullptr;
};

} // namespace avgen::platform
