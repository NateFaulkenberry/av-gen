#pragma once

// The Routes list in Advanced > Modulation: the parts that are decisions rather than drawing (ADR-2980).
// ImGui-free so the CPU suite can hold them; control_panel.cpp draws them.
//
//   - a path filter: the routes aimed at one parameter path, and the words that say so
//   - a twin: a route copied as a new route the person made
//   - the two-click remove: the first click arms, the second confirms; it disarms when the pointer leaves the
//     button or after a few seconds
//   - the edit recorder: what the list's widgets changed, as one history entry per edit (one slider drag, one
//     checkbox, one combo choice), with the routes as they were before it
//
// These are the four things Edit's Modulation tab did that the Routes list did not (the tab went with the Edit
// workspace); they live here once, for the one list.

#include "params/modulation.hpp"
#include "ui/edit_history.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui {

// ---- the path filter -----------------------------------------------------------------------------------------------

// The indices of the routes aimed at exactly `path`; every index when `path` is empty.
[[nodiscard]] std::vector<std::size_t> routesForPath(const std::vector<params::ModRoute>& routes, const std::string& path);

// "Routes for fx/bloom/intensity", or "" when there is no filter.
[[nodiscard]] std::string routesFilterTitle(const std::string& path);
// "2 of 40 routes", "1 of 1 route".
[[nodiscard]] std::string routesCountText(std::size_t shown, std::size_t total);

// ---- a twin --------------------------------------------------------------------------------------------------------

// "audio.bass -> nodes/fog/density"
[[nodiscard]] std::string routeTitle(const params::ModRoute& route);
// The route copied as a route the person made: what it does is the same, what installed it (a graph, an entity, a
// macro, a Director plan) is not carried over, and nothing bound is.
[[nodiscard]] params::ModRoute twinOf(const params::ModRoute& route);

// ---- the two-click remove ------------------------------------------------------------------------------------------

class TwoClickRemove {
public:
    static constexpr double kLifeSeconds = 3.0;
    // The remove button on route `index` (whose content is `identity`) was clicked at `now`. True when this click
    // confirms an armed button; false when it only arms (or re-arms another route).
    bool click(std::size_t index, std::uint64_t identity, double now);
    [[nodiscard]] bool armedFor(std::size_t index, std::uint64_t identity) const;
    [[nodiscard]] bool armed() const { return armed_; }
    // Once a frame: the armed button times out.
    void tick(double now);
    // The armed button was drawn this frame: the pointer left it, so it disarms.
    void pointerLeft() { armed_ = false; }
    void disarm() { armed_ = false; }

private:
    bool armed_ = false;
    std::size_t index_ = 0;
    std::uint64_t identity_ = 0;
    double since_ = 0.0;
};

// ---- one edit, one history entry -----------------------------------------------------------------------------------

class RouteEditRecorder {
public:
    struct Edit {
        std::string label;
        std::vector<params::ModRoute> before;
        std::vector<params::ModRoute> after;
    };
    // Start of a frame. `pressed`: a pointer button went down this frame. `held`: a button is down or a widget is
    // being edited. The routes as they are now are the "before" of whatever this frame's widgets change.
    void begin(const std::vector<params::ModRoute>& routes, bool pressed, bool held);
    // End of the frame, after the list drew. Returns the finished edit once the gesture is over (a drag released, a
    // click or a choice made); nothing while it is still going or when nothing changed.
    [[nodiscard]] std::optional<Edit> end(const std::vector<params::ModRoute>& routes, bool held);
    // A structural change (add, copy, remove) recorded its own entry: forget what was being watched.
    void reset();
    [[nodiscard]] bool watching() const { return baseline_.has_value(); }

private:
    std::optional<std::vector<params::ModRoute>> baseline_;
    bool changed_ = false;
};

// "Edit route a -> b" for the first route that differs, "Edit routes" when the list changed shape.
[[nodiscard]] std::string routeEditLabel(const std::vector<params::ModRoute>& before,
                                         const std::vector<params::ModRoute>& after);

// The history command for a change to the route list: the routes either side, with the timeline as it is (it is
// part of the same record, unchanged).
[[nodiscard]] EditCommand routeEditCommand(std::string label, std::vector<params::ModRoute> before,
                                           std::vector<params::ModRoute> after, const params::Timeline& timeline);

} // namespace avgen::ui
