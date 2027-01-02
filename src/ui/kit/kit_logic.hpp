#pragma once

// The kit's decisions, ImGui-free (ADR-2292; A4 sections 4.3 to 4.5): the region plan per window size, which status
// items fit, and how a toast fades. The drawing halves (ui/kit/widgets.cpp, ui/shell/shell.cpp) only apply these.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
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
//
// ADR-2661: a dialog opened FROM the open dialog (Settings from New Project's link, say) is nested: it is drawn inside the
// open dialog's scope (kit::endDialog draws the nested ones just before the open dialog ends), so Dear ImGui stacks it
// on top and gives it the input. A window drawn anywhere else while a modal is up is behind the modal's dim and cannot
// be clicked, which was the owner's bug (2026-12-13). Nesting is one level deep per open dialog and is undone by
// `unnest`, or by the open dialog's release (its nested dialogs close with it).
class ModalPolicy {
public:
    // True when `id` may be (or already is) the open modal.
    [[nodiscard]] bool request(const std::string& id);
    // The modal closed. Whatever was nested over it goes too.
    void release(const std::string& id);
    void setPerform(bool on) { perform_ = on; }
    [[nodiscard]] bool perform() const { return perform_; }
    [[nodiscard]] const std::string& active() const { return active_; }
    [[nodiscard]] bool any() const { return !active_.empty(); }

    // Draw `id` over the open modal, every frame until `unnest(id)`. False (and nothing kept) when no modal is open:
    // then the caller draws it as it usually would. Asking again replaces the draw function.
    bool nest(const std::string& id, std::function<void()> draw);
    void unnest(const std::string& id);
    [[nodiscard]] bool nested(const std::string& id) const;
    [[nodiscard]] bool anyNested() const { return !nested_.empty(); }
    // Runs the nested draw functions, in the order they were nested. kit::endDialog calls it inside the open modal.
    void drawNested();

private:
    std::string active_;
    bool perform_ = false;
    std::vector<std::pair<std::string, std::function<void()>>> nested_;
};

// ---- dialog buttons (ADR-2663) --------------------------------------------------------------------------------------

// What a dialog button does, which decides where it goes and how it looks. Auxiliary buttons ("Don't Save", "Copy
// Details") are on the left edge; on the right, secondary actions, then Cancel, then the one that does it, rightmost: the
// primary, or a destructive one, which is red and only for what can't be undone. Return presses the primary and never a
// destructive one; Escape and the close mark press Cancel.
enum class ButtonRole : std::uint8_t { Primary, Cancel, Secondary, Destructive, Auxiliary };

// The draw order, left to right, as indices into `roles` (stable within a role).
[[nodiscard]] std::vector<std::size_t> footerOrder(const std::vector<ButtonRole>& roles);

struct FooterPlacement {
    std::vector<float> x;     // per button (indexed as `roles`), from the footer's left edge
    std::vector<float> width; // per button: at least `minWidth`
};
// Auxiliary buttons from the left edge, the rest packed against the right edge of `available`, `gap` between any two
// neighbours. When the row does not fit, everything packs from the left and the caller's region scrolls or clips.
[[nodiscard]] FooterPlacement footerLayout(const std::vector<ButtonRole>& roles, const std::vector<float>& natural,
                                           float available, float gap, float minWidth);


// ---- responsive form rows (ADR-2672) --------------------------------------------------------------------------------

// Where a form row's label and control go in `available` points. Side by side while the region holds the label column,
// the spacing and at least `minControl` of control; otherwise STACKED: the label on its own line, the control under it
// at the region's full width. The control is `want` wide, never wider than its room and at least 1 pt. -1: fill. Below
// that: fill but for that much, which the buttons after it take.
// `labelClipped`: the label's natural width (`labelText`) does not fit its space (the drawing half ellipsizes it and
// names it in a tooltip).
struct FormRowLayout {
    bool stacked = false;
    float labelWidth = 0.0f;   // the space the label has
    float controlX = 0.0f;     // the control's left, from the row's left
    float controlWidth = 0.0f;
    bool labelClipped = false;
};
[[nodiscard]] FormRowLayout formRowLayout(float available, float column, float labelText, float want, float minControl,
                                          float spacing);

// `text` cut to fit `maxWidth` with "..." on the end, at a UTF-8 character boundary; `text` itself when it fits. Measured
// by `measure` (the drawing half passes the font's).
[[nodiscard]] std::string ellipsize(std::string_view text, float maxWidth,
                                    const std::function<float(std::string_view)>& measure);

// Whether an item `width` wide fits after the last item on a line that ends at `lineEnd` (screen x), the last item ending
// at `lastEnd`, `spacing` between: the drawing half then puts it on the same line, else on the next.
[[nodiscard]] bool fitsOnLine(float lastEnd, float spacing, float width, float lineEnd);

} // namespace avgen::ui::kit
