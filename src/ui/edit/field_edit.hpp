#pragma once

// A numeric field being dragged or typed into, ImGui-free (ADR-2427; plan Phase E, E-7 and E-8).
//
// A field commits ONCE, when the drag ends (one history entry), not once per frame. While it is dragged it shows the
// dragged value; after the commit it keeps showing that value until the read catches up (a refetch is debounced, so the
// field would otherwise snap back to the old number for a moment), and lets go when the read agrees or 1.5 s pass (a
// refused commit then shows the engine's value again). Esc cancels: nothing is committed.

#include <chrono>
#include <map>
#include <optional>
#include <string>

namespace avgen::ui::edit {

// An edit in progress on one numeric field, and the value held after the commit until the read catches up (a refetch
// is debounced, so the field would otherwise snap back for a moment).
class FieldEdit {
public:
    using Clock = std::chrono::steady_clock;
    // The value to show for `id` now (the drag, the held commit, else `current`).
    [[nodiscard]] double shown(const std::string& id, double current, Clock::time_point now);
    void begin(const std::string& id, double current);
    void move(const std::string& id, double value);
    void cancel(const std::string& id);
    // The committed value when the drag ended on a different value, else nothing; holds it for the read to catch up.
    [[nodiscard]] std::optional<double> end(const std::string& id, double current, Clock::time_point now);
    [[nodiscard]] bool active() const { return !editing_.empty(); }
    [[nodiscard]] const std::string& editing() const { return editing_; }

private:
    struct Held {
        double value = 0.0;
        double before = 0.0;
        bool dragging = false;
        Clock::time_point until{};
    };
    std::map<std::string, Held, std::less<>> held_;
    std::string editing_;
};

} // namespace avgen::ui::edit
