#pragma once

// The kit's decisions, ImGui-free (ADR-2292; A4 sections 4.3 to 4.5): the region plan per window size, which status
// items fit, and how a toast fades. The drawing halves (ui/kit/widgets.cpp, ui/shell/shell.cpp) only apply these.

#include <cstddef>
#include <string>
#include <vector>

namespace avgen::ui::kit {

// ---- regions per window size (A4 4.5) ----------------------------------------------------------------------------

enum class SizeClass { Compact, Regular, Wide }; // under 1600 pt, 1600 to 2200 pt, over 2200 pt
[[nodiscard]] SizeClass sizeClassFor(float dockspaceWidthPt);
[[nodiscard]] const char* sizeClassName(SizeClass c);

struct RegionPlan {
    SizeClass sizeClass = SizeClass::Compact;
    float left = 0.0f;   // points
    float right = 0.0f;
    float bottom = 0.0f; // points
    bool leftCollapsed = false;  // the canvas would fall below its minimum: the left region goes first
    bool rightCollapsed = false; // and then the right
    float canvasWidth = 0.0f;
    float canvasHeight = 0.0f;
};

inline constexpr float kRailWidth = 36.0f;

// Point widths with fractional caps, never shrinking the canvas below its minimum width (720 pt) while a region can
// still collapse to its 36 pt rail. `hasCanvas`: a workspace with no 3D canvas keeps its regions as they are.
[[nodiscard]] RegionPlan regionPlan(float widthPt, float heightPt, bool hasCanvas = true);

// The same plan as fractions of the dockspace, for the dock builder. A collapsed region keeps a usable minimum (220 pt)
// in the dock tree, because a docked ImGui node cannot become a rail; the shell draws the rail over it.
struct RegionFractions {
    float left = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
};
[[nodiscard]] RegionFractions regionFractions(const RegionPlan& plan, float widthPt, float heightPt);

// ---- status bar fitting -------------------------------------------------------------------------------------------

struct StatusItemSize {
    int priority = 0; // lower is more important; the highest number drops first
    float width = 0.0f;
    bool present = true; // an item with nothing to say takes no room
};
// Which items are drawn in `available` points with `spacing` between them: the lowest-priority items drop first.
[[nodiscard]] std::vector<bool> fitStatusItems(const std::vector<StatusItemSize>& items, float available,
                                               float spacing);

// ---- toasts --------------------------------------------------------------------------------------------------------

inline constexpr float kToastFadeMs = 120.0f; // the only motion in Studio (spec 2.4)
// 0..1: fades in over the first 120 ms and out over the last 120 ms of `lifeMs`.
[[nodiscard]] float toastAlpha(float ageMs, float lifeMs);

// ---- the one app-modal policy (A4 4.4) -----------------------------------------------------------------------------

// At most one app-modal at a time, and none over Perform: there, a refused modal becomes a toast (the caller's job,
// told by the `false`). A modal that asks while another is up waits its turn: it is refused now and asks again.
class ModalPolicy {
public:
    // True when `id` may be (or already is) the open modal.
    [[nodiscard]] bool request(const std::string& id);
    // The modal closed.
    void release(const std::string& id);
    void setPerform(bool on) { perform_ = on; }
    [[nodiscard]] bool perform() const { return perform_; }
    [[nodiscard]] const std::string& active() const { return active_; }
    [[nodiscard]] bool any() const { return !active_.empty(); }

private:
    std::string active_;
    bool perform_ = false;
};

} // namespace avgen::ui::kit
