#pragma once

#include "app/settings.hpp"

#include <imgui.h>

namespace avgen::ui {

enum class ResolvedTheme { Dark, Light };

[[nodiscard]] ResolvedTheme resolveTheme(app::AppearanceTheme preference);
[[nodiscard]] const char* appearanceThemeName(app::AppearanceTheme theme);
[[nodiscard]] bool appearanceThemeFromName(const std::string& name, app::AppearanceTheme& out);

// ---- the semantic palette ----------------------------------------------------------------------
//
// Colour in this application means something or it is not used. Before this struct every panel
// picked its own literals -- `IM_COL32(33, 48, 70, 235)` for an audio clip, `IM_COL32(96, 150, 110,
// 220)` for a selected actor, `IM_COL32(255, 220, 120, 230)` for the playhead -- so "selected" was
// a different colour in each of the four lanes of one strip, and none of them moved when the theme
// did. A reader cannot learn a language whose words change per speaker.
//
// The roles below are the whole vocabulary. A panel that needs a colour picks the role that says
// what it means; if no role says it, the answer is usually that the thing did not need a colour.
//
// Two deliberate omissions. There is **no per-track or per-kind hue ramp** here: the strip's lanes
// are told apart by position and label, which is what a professional editor does, and a rainbow of
// lanes is decoration pretending to be information. And there is no `disabled` background -- a
// disabled control is the normal one with `textDisabled` on it, because a control that changes
// shape when it is unavailable is harder to find again when it is not.
struct Palette {
    // Surfaces, darkest first. Four is enough to express depth; a fifth would be a shade nobody
    // could name.
    ImU32 ground = 0;    // behind everything: the dockspace, the empty canvas
    ImU32 panel = 0;     // a panel's own background
    ImU32 lane = 0;      // a timeline lane, a list's alternate row: inset from the panel
    ImU32 raised = 0;    // a block sitting on a lane, a button
    // The inside of a control -- a checkbox's box, a slider's trough, a text field. A separate role
    // from `lane` because the two have different jobs: a lane recedes behind what sits on it, and a
    // control has to be *findable* against the panel it sits on. They were the same colour once and
    // a rasterised shot of the World panel settled it -- a column of unchecked checkboxes was five
    // levels of grey away from its background and read as empty space.
    ImU32 control = 0;

    ImU32 border = 0;    // a divider that must be found rather than seen
    ImU32 borderStrong = 0; // the outline of something selected or being dragged

    ImU32 text = 0;
    ImU32 textMuted = 0;     // a label that is context rather than content
    ImU32 textDisabled = 0;

    // The interaction states, in the order a pointer meets them. Each is a *fill*; the text on it
    // stays `text` in every one, which is what keeps a row from jumping as the pointer crosses it.
    ImU32 hover = 0;
    ImU32 selected = 0;
    ImU32 active = 0;   // pressed, or being dragged
    ImU32 playing = 0;  // under the playhead right now: a wash, not an outline

    // Meaning, not decoration.
    ImU32 primary = 0;   // the fill of the one button that goes on with the work ...
    ImU32 onPrimary = 0; // ... and the words on it
    ImU32 bar = 0;        // a bar of buttons over the picture
    ImU32 topBar = 0;     // the bar with the project's name and the pages
    ImU32 performBar = 0; // the bar at the top of Perform
    ImU32 card = 0;      // a section's card on a page (ADR-3453) ...
    ImU32 line = 0;      // ... the thin line round it and between its rows
    ImU32 menuLine = 0;  // the line between the row of menus and the top bar; clear in light, where their colors differ
    ImU32 barLine = 0;   // the quiet line under the top bar
    ImU32 scroll = 0;    // a scroll bar's handle
    ImU32 track = 0;     // the empty part of a slider or a meter
    ImU32 dialog = 0;
    ImU32 dialogCard = 0;
    ImU32 picked = 0;    // the tab that is open ...
    ImU32 onPicked = 0;  // ... and the words on it
    ImU32 danger = 0;    // the fill of a button that does what can't be undone
    ImU32 accent = 0;
    ImU32 accentMuted = 0;
    ImU32 processing = 0;
    ImU32 warning = 0;
    ImU32 error = 0;
    ImU32 success = 0;

    // The playhead is its own role because it is the one thing on the strip that must never be
    // mistaken for a clip boundary, a section edge or a marker -- and all three of those are
    // vertical lines too.
    ImU32 playhead = 0;

    // ADR-2291: the overhaul's roles (ui/kit/tokens.hpp says what each one means).
    ImU32 live = 0;    // the only red fill: a show is running
    ImU32 draft = 0;
    ImU32 agent = 0;
    ImU32 agentFill = 0;
    ImU32 art = 0;
    ImU32 dirty = 0;
    ImU32 held = 0;
    ImU32 waiting = 0;
    ImU32 focus = 0;
    ImU32 pen = 0;        // the review picture's pencil
    ImU32 penOutline = 0; // the thin dark line that keeps it readable on a red or light picture
};

// ADR-2291: every value comes from `ui/kit/tokens.cpp` (ImGui-free and contrast-tested); this struct is those tokens
// as ImGui colours.
//
// The palette `applyTheme` last installed. Valid from the first `applyTheme` call; before that it
// is the dark palette, so a panel drawn by a tool that never applied a theme still gets coherent
// colours rather than zeroes.
[[nodiscard]] const Palette& palette();

// While one lives, `palette()` is the dark one: what is drawn over the picture is dark in both themes.
class OverPicture {
public:
    OverPicture();
    ~OverPicture();
    OverPicture(const OverPicture&) = delete;
    OverPicture& operator=(const OverPicture&) = delete;

private:
    Palette was_;
};

// Applies the complete global palette and metrics. Call after ImGui::CreateContext and again only
// when the preference or resolved system appearance changes.
void applyTheme(app::AppearanceTheme preference);

} // namespace avgen::ui
