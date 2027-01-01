#pragma once

// The result viewer's decisions, without a window (C1; ADR-2360; plan section 5.2, A2 report section 4.4).
//
// The viewer compares two stills, A and B: single (A alone), A|B wipe (a draggable divider: A left of it, B right),
// side by side, and flip (A and B in place; Space toggles). One zoom and pan is shared by both images, so a detail
// stays under the same pixel in A and in B. Every fact about a result comes from its card (`output.list`); nothing
// here reads a file or draws.
//
//   - DEFAULT PAIR: the newest iteration's first result against the previous iteration's result of the same moment, so
//     "what did this iteration change here" opens ready. A card the person picked is never replaced by a default; a
//     new iteration clears the picks.
//   - THE MODE is the person's alone. It starts Single and no result changes it: a default only chooses A and B, so the
//     previous version is ready when the person presses Wipe, Side by side or Flip. Only choosing B (a comparison
//     asked for) takes Single to Wipe.
//   - TRANSFORM: zoom 1 fits the pane; the centre is the point of the image (0..1) shown at the pane's centre. Wheel
//     zoom keeps the point under the cursor still; a drag pans; the image is never lost off the pane.
//
// ImGui-free: tests/unit/test_result_viewer_logic.cpp.

#include "ui/workspace/create_results_logic.hpp"

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::workspace {

enum class ViewMode : std::uint8_t { Single, Wipe, SideBySide, Flip };
[[nodiscard]] const char* modeLabel(ViewMode mode);
// "single", "wipe", "side", "flip" (the capture flag's names, and the settings file's).
[[nodiscard]] const char* modeName(ViewMode mode);
[[nodiscard]] std::optional<ViewMode> modeFromName(std::string_view name);

struct ViewRect {
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
    [[nodiscard]] bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

struct ViewTransform {
    float zoom = 1.0f; // 1: the picture as fitted (its own size, or shrunk to the pane)
    float cx = 0.5f;   // the image point (0..1) at the pane's centre
    float cy = 0.5f;
    friend bool operator==(const ViewTransform&, const ViewTransform&) = default;
};
inline constexpr float kMaxZoom = 32.0f;

// A picture's size for the layout, in screen points: its own pixel size (ADR-3447).
struct PictureSize {
    float w = 0.0f, h = 0.0f;
    [[nodiscard]] bool known() const { return w > 0.0f && h > 0.0f; }
    friend bool operator==(const PictureSize&, const PictureSize&) = default;
};
// Before a picture's size is known: a 16:9 that fills any pane.
inline constexpr PictureSize kUnknownPicture{16000.0f, 9000.0f};
// The size a result is laid out at: its own. Compared with a result of the same shape, the larger of the two, so that
// they line up (`other`: unknown when nothing is compared).
[[nodiscard]] PictureSize layoutSize(PictureSize own, PictureSize other);
// Where the whole image lies in `pane` under `t`: fitted (letterboxed), scaled by the zoom about the centre point.
[[nodiscard]] ViewRect imageRect(const ViewRect& pane, float imageW, float imageH, const ViewTransform& t);
// The fitted size alone (zoom 1), centred: never larger than imageW x imageH, shrunk to the pane when bigger.
[[nodiscard]] ViewRect fitRect(const ViewRect& pane, float imageW, float imageH);
// `t` zoomed by `factor` with the image point under (px, py) kept under it.
[[nodiscard]] ViewTransform zoomAt(const ViewTransform& t, const ViewRect& pane, float imageW, float imageH, float px,
                                   float py, float factor);
// `t` panned by a drag of (dx, dy) screen pixels.
[[nodiscard]] ViewTransform panBy(const ViewTransform& t, const ViewRect& pane, float imageW, float imageH, float dx,
                                  float dy);
// The zoom at which one source pixel is one screen pixel (`sourceW` the file's own width, `pixelScale` the screen's
// pixels per point), centred. Under 1 for a picture that is shown smaller at 1:1 than fitted.
[[nodiscard]] ViewTransform oneToOne(const ViewRect& pane, float imageW, float imageH, float sourceW,
                                     float pixelScale = 1.0f);
// An image point (0..1) for a screen point, and back: the notes' coordinates. Points off the image clamp to its edge.
[[nodiscard]] std::pair<float, float> toImagePoint(const ViewRect& image, float px, float py);
[[nodiscard]] std::pair<float, float> fromImagePoint(const ViewRect& image, float u, float v);

struct ViewerState {
    ViewMode mode = ViewMode::Single;
    std::string a; // job ids of the two results; "" for none
    std::string b;
    ViewTransform view;
    float wipe = 0.5f;  // the divider, as a fraction of the pane's width
    bool flipB = false; // flip mode shows B
    bool picked = false; // the person chose A or B since the last default
    std::string defaultFor; // the newest iteration the default was made for
    bool behind = false;    // a new default was passed over while the person was at work: the next new result brings it
    std::set<std::string> seen; // the results there were then (job ids)
};

// The results the viewer can show: present stills with an image and present clips that are a video file, in the groups'
// order (newest iteration first). The default pair is still made of stills.
[[nodiscard]] std::vector<const ResultCard*> pickable(const std::vector<ResultGroup>& groups);
[[nodiscard]] const ResultCard* findCard(const std::vector<ResultGroup>& groups, std::string_view job);
// The card points into the groups: a temporary's would dangle at the end of the statement (ADR-2600).
const ResultCard* findCard(std::vector<ResultGroup>&&, std::string_view) = delete;

struct PairChoice {
    std::string a;
    std::string b;
    std::string iteration; // the newest iteration the pair was made for ("" when from Other results)
};
// The newest iteration's result (the first review moment, or its newest still) against the previous iteration's result
// of the same moment (or its first of the same kind). `moment` asks for that moment instead. B is empty with one
// iteration only. With no iteration at all: the newest two in Other results.
[[nodiscard]] PairChoice defaultPair(const std::vector<ResultGroup>& groups, std::string_view moment = {});

// Every frame, with the groups as they are now: applies the default when there is no pair yet, when another iteration
// became the newest, or when a chosen result is gone. Never replaces a pick otherwise, and never changes the mode.
// `hold`: the person is at work on what is shown (a note, a stroke, a zoom, a playing clip, a comparison), so nothing
// shown changes unless it is gone. Afterwards nothing moves until another result arrives.
void reconcile(ViewerState& state, const std::vector<ResultGroup>& groups, bool hold = false);
// The person set up a comparison: two results compared, and a result chosen, the divider moved or Flip left on B.
[[nodiscard]] bool personComparing(const ViewerState& state);
void pickA(ViewerState& state, std::string job);
void pickB(ViewerState& state, std::string job);
// Swaps A and B.
void swapAB(ViewerState& state);
void setMode(ViewerState& state, ViewMode mode);
void toggleFlip(ViewerState& state);
// Opens the newest iteration against the previous at `moment` (the revision flow's entry point, and the notes').
void showMoment(ViewerState& state, const std::vector<ResultGroup>& groups, std::string_view moment);
// A key held over the viewer: D (the pencil), and Space, whose tap (press and release with no left press between) flips,
// or plays and pauses.
struct SpaceGesture {
    bool held = false;    // the key is down over the viewer
    bool pressed = false; // the left button went down while it was held: the key was held for that press, not tapped
};
// One frame. `spaceDown`: the key is down (no modifier). `inScope`: the pointer or keyboard is on the viewer and
// nobody is typing. `leftDown`: the left button is down. True on the frame a tap completes (the key released without a
// left press in between). Leaving the viewer or typing drops the gesture without a tap.
[[nodiscard]] bool spaceStep(SpaceGesture& g, bool spaceDown, bool inScope, bool leftDown);
[[nodiscard]] bool spaceHeld(const SpaceGesture& g);
// The mode the viewer draws: the comparing modes need a B; without one it is Single.
[[nodiscard]] ViewMode effectiveMode(const ViewerState& state);
// A card's one-line label for the A/B pickers: "#2 chorus", "#1 frame_000", "Other: name".
[[nodiscard]] std::string cardLabel(const ResultCard& card);

// What to say about a result besides its picture: "older version", "file missing", "" for none.
[[nodiscard]] std::string cardNote(const ResultCard& card);

} // namespace avgen::ui::workspace
