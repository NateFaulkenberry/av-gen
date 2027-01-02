#pragma once

// The result viewer's window half (C1; ADR-2360): draws `ResultViewer`'s state (result_viewer_logic.hpp) into the
// current ImGui window. Single, A|B wipe (a draggable divider), side by side and flip (Space), with one zoom and pan
// shared by A and B (wheel zooms at the cursor, drag pans, double-click fits). A clip (a result that is a video file)
// shows in the same panes, with a transport bar under the stage (ADR-2730): play and pause, a frame back and forward,
// and a slider that scrubs. Space plays and pauses, Left and Right step a frame (Shift: ten), while the pointer is over
// the viewer or the Results panel has the keyboard; in Flip mode Space keeps flipping and the button plays. With two
// clips shown, the second follows the first's frame. A clip with sound plays it (ADR-3379, kit::ClipSound): only the
// clip the transport drives, while it plays; a speaker button in the bar turns it off and on.
//
// THE PENCIL (ADR-3271). With D held over the picture the left button draws: a freehand line, or with Shift a straight
// arrow. The viewer only decides when a press is a stroke's (`ViewerPane::drawing`, `drawArrow`, a pencil cursor, no
// panning); the drawing itself is the notes' (notes_panel.hpp), through the same `overlay`.
//
// THE NOTES' HOOK. Notes are pinned to what the viewer shows, drawn over each image it shows:
//   - `overlay` is called once per pane, after the image and before the viewer's own captions, with a `ViewerPane`:
//     the card (its job id, path, moment and manifest facts), the pane's screen rectangle (the clip) and the screen
//     rectangle of the WHOLE image, which may extend past the pane when zoomed. `toImagePoint` / `fromImagePoint`
//     (result_viewer_logic.hpp) turn a screen point into the image's 0..1 coordinates and back, so a note stored in
//     image coordinates stays on its detail through every mode, zoom and pan.
//   - ADR-2650: the left button on the picture is the notes' (a click pins, a drag boxes); each pane says so in
//     `ViewerPane::marking`. The viewer keeps the left button only on the wipe's divider; the right or middle button
//     pans, the wheel zooms, F fits and 1 is 1:1 (a double-click no longer fits: its first click is a pin).
//   - `panes()` is what the last `draw` showed, for hit tests in the notes' own input handling (the pane under the
//     pointer, and whether that image is A or B).
//   - `state().a` / `.b` name the shown results; `showMoment` (logic) opens the newest iteration against the previous
//     at a named moment: the revision flow's entry.
//
// Image textures come from a kit ImageCache sized for the viewer (large slots), never one texture per image.

#include "ui/kit/clip_player.hpp"
#include "ui/kit/clip_sound.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <filesystem>

#include <imgui.h>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace avgen::ui::workspace {

struct ViewerPane {
    char role = 'A';              // 'A' or 'B'
    const ResultCard* card = nullptr;
    ViewRect pane;                // the pane's screen rectangle (what the image is clipped to)
    ViewRect image;               // the whole image's screen rectangle (may extend past `pane`)
    ViewRect frame;               // the rectangle the image is fitted and zoomed in (the whole stage under a wipe)
    PictureSize layout;           // the size it is fitted as, in screen points (ADR-3447: its own, or a larger twin's)
    std::uint32_t sourceWidth = 0;  // the file's own pixel size (0 until its image is ready)
    std::uint32_t sourceHeight = 0;
    bool ready = false;           // the image is drawn (false: loading, or it failed)
    bool marking = false;         // a left press on the picture this frame is the notes' (not the divider's)
    // ADR-3271: a left press on the picture this frame is a pencil stroke's (D held, or a stroke begun with D still down),
    // and `drawArrow`: it is a straight arrow (Shift was held when it began).
    bool drawing = false;
    bool drawArrow = false;
    // The pointer is on the viewer's stage. Asked of the stage item, not the window: the stage is a button, so it is the
    // ACTIVE item from the frame it is pressed, and `IsWindowHovered()` answers false then (ADR-2670).
    bool hovered = false;
    // A clip's frame (ADR-2730): the picture is frame `clipFrame` of `clipFrames` at `clipFps`. Notes made on it carry
    // that frame, and show only while it is the playhead's.
    bool clip = false;
    std::uint64_t clipFrame = 0;
    std::uint64_t clipFrames = 0;
    double clipFps = 0.0;
    std::string label; // "Final" or "Preview: why", as drawn under the name; "" when it is not known
    ViewRect labelRect;
    ViewRect nameRect; // the result's name, above it
    std::string facts; // its size, speed and history, in one line: the picture's menu says them
};

// Where the clip transport's controls were drawn (screen rectangles; w == 0 for a control not drawn). For the real-input
// tests and the E2E driver, which click where a person would.
struct TransportRects {
    ViewRect back, play, forward, speaker, scrub;
};

// Where the comparing controls were drawn (w == 0 while one result is shown), for the same readers.
struct CompareRects {
    ViewRect a, swap, b, zoom;
};

class ResultViewer {
public:
    kit::ImageCache* images = nullptr; // the viewer's cache; null: the pictures stay placeholders
    // Makes the texture a clip is shown through (one per clip, the clip's size); null: clips stay placeholders.
    std::function<std::unique_ptr<kit::TextureSink>()> clipSink;
    // ---- the clip's sound (ADR-3379); the output is `sound().makeOutput` (null: clips are silent) ----
    bool soundOn = true;                      // the speaker button (the host keeps it between sessions)
    std::function<void(bool)> soundChanged;   // the person pressed it
    std::function<bool()> mayBeHeard;         // false in a show or a recording; null: always
    std::function<bool()> songPlaying;        // the project's song is playing
    std::function<void(bool)> hushSong;       // silences the song's output (nothing else of it) while a clip sounds
    [[nodiscard]] kit::ClipSound& sound() { return sound_; }
    // Once a frame before anything is drawn: a viewer that was not drawn last frame pauses its clips and their sound.
    void beginFrame();
    // The frames the notes on a clip are on, for the slider's ticks.
    std::function<std::vector<std::uint64_t>(const ResultCard&)> noteFrames;
    // The right-click menu's hooks: a pin on a result at a screen point, and the host revealing a result's file.
    std::function<void(const std::string& job, float x, float y)> addNote;
    // The transport row's Time note: a note on the moment shown (set by the host; the button shows only when it is).
    std::function<void()> timeNote;
    std::function<void(const std::filesystem::path& file)> reveal;
    // ADR-3271: the right-click menu's "Erase drawings": whether result `job`'s picture (as shown now) has drawings, and
    // taking them off it. Null: the item is disabled.
    std::function<bool(const std::string& job)> hasDrawings;
    std::function<void(const std::string& job)> eraseDrawings;
    // Whether the person is at work on result `job`'s picture (a note being written on it, a box or a stroke being
    // drawn): while it is shown, new results do not change what is shown.
    std::function<bool(const std::string& job)> holds;
    // The notes' hook (see the top of this file).
    std::function<void(ImDrawList&, const ViewerPane&)> overlay;

    [[nodiscard]] ViewerState& state() { return state_; }
    [[nodiscard]] const ViewerState& state() const { return state_; }
    [[nodiscard]] const std::vector<ViewerPane>& panes() const { return panes_; }
    // The pointer was over the viewer's stage in the last `draw` (the notes' keys, Delete and Esc, are the viewer's then).
    [[nodiscard]] bool hovered() const { return hovered_; }
    // D is held over the viewer (the pencil is in hand): the app's own D shortcuts, if any, leave it.
    [[nodiscard]] bool pencilHeld() const { return pencilHeld_; }
    [[nodiscard]] const ViewRect& pencilRect() const { return pencilRect_; } // its button (w == 0: not drawn)
    // The result in the first pane of the last `draw` ("" for none). A job, not a card: the cards are the caller's per frame.
    [[nodiscard]] const std::string& shownJob() const { return shownJob_; }
    // A project switch: forget the pair, the view and the clips.
    void reset() {
        const ViewMode mode = state_.mode; // the person's, not the project's
        state_ = {};
        state_.mode = mode;
        panes_.clear();
        players_.clear();
        pendingSeek_.clear();
        sound_.clear();
        hush(false);
    }
    // The clip the transport drives: A's, or B's when only B is a clip (null when no clip is shown).
    [[nodiscard]] kit::ClipPlayer* clip() const;
    // A clip is shown and its keys (Space, Left, Right) are the viewer's now (the app's transport leaves them).
    [[nodiscard]] bool clipKeys() const { return clipKeys_; }
    [[nodiscard]] const TransportRects& transportRects() const { return transportRects_; }
    [[nodiscard]] const CompareRects& compareRects() const { return compareRects_; }
    // Shows `job` as A and puts its playhead on `frame` (the notes' go-to). Applied once the clip has opened.
    void seekClip(const std::string& job, std::uint64_t frame);

    // The viewer's controls, on the caller's line (ADR-2671): the mode, the A and B pickers while comparing, and the zoom
    // button right-aligned, `reserveRight` points short of the region's right edge (room the caller keeps there).
    void drawControls(const std::vector<ResultGroup>& groups);
    float reserveRight = 0.0f;
    // Draws the picture into the current window at the cursor, `size` big. `groups` are the rail's groups as drawn now.
    void draw(const std::vector<ResultGroup>& groups, ImVec2 size);

private:
    // The person is at work on what is shown: new results do not change it.
    [[nodiscard]] bool atWork() const;
    void oneToOneView();
    // The result's own pixel size ({} until it is known), and the size it is laid out at beside `other`.
    [[nodiscard]] PictureSize pictureSize(const ResultCard* card);
    [[nodiscard]] PictureSize layoutFor(const ResultCard* card, const ResultCard* other);
    kit::ClipPlayer* playerFor(const ResultCard& card);
    void serviceSound(kit::ClipPlayer* active);
    void hush(bool on) {
        hushing_ = on;
        if (hushSong) {
            hushSong(on);
        }
    }
    void drawTransport(kit::ClipPlayer& player, const ResultCard& card, float width);
    // The card the transport drives for the mode now shown: A, or the one the flip shows, or B when A is not a clip.
    const ResultCard* activeClipCard(const ResultCard* a, const ResultCard* b, ViewMode mode) const;
    [[nodiscard]] static ViewRect captionArea(const ViewRect& pane, const ViewRect& image);
    void drawPane(ImDrawList& dl, const ViewRect& pane, const ViewRect& visible, const ResultCard* card,
                  const ResultCard* other, char role,
                  bool rightAlign);
    void picker(const char* id, char role, const std::vector<ResultGroup>& groups, const std::string& current,
                float width);

    ViewerState state_;
    std::vector<ViewerPane> panes_;
    std::map<std::string, std::unique_ptr<kit::ClipPlayer>> players_; // by video file
    std::map<std::string, std::uint64_t> pendingSeek_;                 // by video file: a go-to waiting for its clip to open
    const ResultCard* clipCard_ = nullptr; // valid only while drawing: the cards belong to the caller's frame
    std::string clipVideo_;                // the clip shown, kept past the frame
    bool clipKeys_ = false;
    kit::ClipSound sound_;
    bool drawn_ = false;          // `draw` ran since the last `beginFrame`
    bool hushing_ = false;        // the clip's sound has the speakers
    bool songWasPlaying_ = false; // at the last `draw`
    TransportRects transportRects_;
    CompareRects compareRects_;
    bool scrubbing_ = false;
    bool scrubResume_ = false;
    bool hovered_ = false;
    bool marking_ = false;
    SpaceGesture pencil_; // D held over the viewer: a stroke with a press, nothing on a tap (ADR-3271)
    bool pencilHeld_ = false;
    bool pencilOn_ = false; // by its button: a drag draws until it is pressed again
    ViewRect pencilRect_;
    std::string menuFacts_;
    std::string shownJob_;
    bool drawLatched_ = false; // a stroke began on a left press and the button is still down
    bool drawing_ = false;
    bool arrow_ = false;       // the stroke is an arrow (Shift at its press)
    SpaceGesture space_; // Space held over the viewer: a tap (flip, play) on release, unless the button went down
    std::string menuJob_;                // the result the right-click menu is on, its file, and where it was opened
    std::filesystem::path menuFile_;
    ImVec2 menuAt_{};
    bool markLatched_ = false; // a mark began on a left press and the button is still down
    enum class Drag : std::uint8_t { None, Pan, Divider } drag_ = Drag::None;
    int dragButton_ = 0; // the ImGuiMouseButton the drag is on
};

} // namespace avgen::ui::workspace
