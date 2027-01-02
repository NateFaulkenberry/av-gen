#pragma once

// The visual system's tokens (ADR-2291; plan section 6, A4 sections 4.1 and 4.2). ImGui-free, so the CPU suite checks
// them: every colour role's contrast against the surfaces it is drawn on, and the metrics that set a row's pitch.
//
// `ui/theme.cpp` turns these into Dear ImGui's style and the `ui::Palette` panels read; nothing else holds a colour
// value. A role says what a colour MEANS. The roles added for the overhaul:
//
//   live     the only red FILL in Studio: a show is running (never "the transport is playing")
//   draft    the Draft view's badge and anything labelled Draft
//   agent    the orchestrator and the engine agent, and work an agent is doing or did; agentFill is its fill under white words
//   art      the art agent
//   dirty    unsaved changes
//   held     a job or task that is held or paused (a state, never a failure)
//   waiting  waiting for something outside (the GPU lock, another process)
//   focus    the keyboard focus ring
//
// Metrics are in points on a 4 pt grid: Inter 16 with 4 pt of frame padding is a 24 pt control, and 4 pt between rows
// makes a 28 pt row pitch.

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

namespace avgen::ui::kit {

struct Rgba {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 255;
    friend bool operator==(const Rgba&, const Rgba&) = default;
};

struct PaletteTokens {
    // Surfaces, darkest first (light: lightest first).
    Rgba ground, panel, lane, raised, control;
    Rgba border, borderStrong;
    Rgba text, textMuted, textDisabled;
    Rgba hover, selected, active, playing;
    Rgba primary, onPrimary; // the fill of the one button that goes on with the work, and the words on it
    // A page (ADR-3453): a section's card on the panel, the thin line round it and between its rows, the empty part of a
    // slider or a meter, a pop-up and the card in it, the tab that is open and the words on it.
    Rgba bar;        // a bar of buttons over the picture
    Rgba topBar;     // the bar with the project's name and the pages
    Rgba performBar; // the bar at the top of Perform, which has no menus over it
    Rgba divider;  // between panels, columns and bars, everywhere: the one line for all of them
    Rgba menuLine; // the same under the row of menus where it has the top bar's own color; clear where the two colors part them
    Rgba card, line, track, dialog, dialogCard, picked, onPicked;
    Rgba scroll; // a scroll bar's handle
    Rgba danger; // the fill of a button that does what can't be undone
    Rgba accent, accentMuted, processing, warning, error, success;
    Rgba playhead;
    // Added for the overhaul.
    Rgba live, draft, agent, agentFill, art, dirty, held, waiting, focus;
    Rgba pen, penOutline; // the review picture's pencil: bright red, and the dark line round it (the same in both themes)
};

[[nodiscard]] PaletteTokens darkTokens();
[[nodiscard]] PaletteTokens lightTokens();

// WCAG 2.x: relative luminance, `fg` composited over an opaque `bg`, and the contrast ratio (1 to 21).
[[nodiscard]] double relativeLuminance(Rgba c);
[[nodiscard]] Rgba over(Rgba fg, Rgba bg);
[[nodiscard]] double contrast(Rgba fg, Rgba bg);

// A pair the UI actually draws, with the contrast it must reach.
struct ContrastRule {
    std::string_view what; // "text on panel"
    Rgba fg;
    Rgba bg;
    double minimum;
};
// Every pair in use, for one palette. The test checks each one against its minimum.
[[nodiscard]] std::vector<ContrastRule> contrastRules(const PaletteTokens& p);

// ADR-2663 (the polish pass): one type scale and named gaps. Four type sizes and no others: caption 14 (metadata,
// timestamps, hints under a field), body 16 (everything else; SemiBold for names and headings), mono 16 (values, paths,
// hashes, code, the playhead; never a time-ago), title 19 (dialog and empty-state titles), and 24 for the few numbers that
// are read from a distance. They are the sizes of the drawings that the owner chose, where the body is 13 px: ImGui counts a
// face from its top to its bottom, a drawing counts its em, and Inter is 1.21 em high (13 px = 15.7), JetBrains Mono 1.32
// (12 px = 15.8). ImGui draws whole sizes only. Gaps, on the 4 pt grid:
//   gapGroup   8   between related blocks: a label and its content, cards in one group
//   gapSection 20  before a section header, and above a dialog's buttons
//   inset      12  inside every card, banner and decision box, all four sides
//   dialogPad  20 x 20  inside every dialog
struct Metrics {
    float fontUi = 16.0f;   // Inter
    float fontMono = 16.0f; // JetBrains Mono: values, paths, hashes, the playhead
    float fontHeading = 16.0f;
    float fontCaption = 14.0f; // Inter: timestamps, metadata, the hint under a field
    float fontTitle = 19.0f;   // Inter SemiBold: page, dialog and empty-state titles
    float fontFigure = 24.0f;  // Inter SemiBold: Perform's numbers
    float gapGroup = 8.0f;
    float gapSection = 20.0f;
    float inset = 12.0f;
    float dialogPadX = 20.0f;
    float dialogPadY = 20.0f;
    float dialogButtonMinWidth = 88.0f; // every dialog button at least this wide, so a row of them reads as a row
    float dialogButtonPadX = 16.0f;     // a dialog button's text inset (a toolbar button keeps framePadX)
    float formLabelColumn = 96.0f;      // a dialog form's label column (labels right-aligned in it)
    float formMinControl = 120.0f;      // ADR-2672: narrower than the column plus this, a form row puts its label above
    float framePadX = 8.0f;
    float framePadY = 4.0f;
    float lowPadY = 2.0f; // in a working surface (the timeline, the graph), where the room belongs to the work
    float itemSpacingX = 8.0f;
    float itemSpacingY = 4.0f;
    float itemInnerX = 4.0f;
    float itemInnerY = 4.0f;
    float windowPadX = 8.0f;
    float windowPadY = 8.0f;
    float radiusPanel = 0.0f; // panels and docks
    float radiusFrame = 4.0f; // frames, buttons
    float radiusMark = 2.0f;  // small marks: a tick box, a bar, a slider's handle
    float radiusPopup = 6.0f; // popups, menus, tooltips
    float menuPadX = 10.0f;   // from a menu's edge to its rows
    float menuPadY = 9.0f;
    float menuGap = 9.0f;     // between two rows of a menu, half of it in each one's highlight
    float scrollbar = 12.0f;
    // ADR-3443: a row of values in an inspector: its controls' height, the space under it, one step of indent, and a
    // square button at its end.
    float valueRowHeight = 24.0f;
    float valueRowGap = 2.0f;
    float valueIndent = 12.0f;
    float valueAction = 22.0f;
    // A field with its controls inside it (Create's message box): its corners, theirs, and the controls' height.
    float radiusField = 8.0f;
    float radiusFieldControl = 4.0f;
    float fieldControl = 29.0f;
    // A page of section cards (ADR-3453; ui/kit/page.hpp).
    float pageMargin = 20.0f;
    float pageTop = 16.0f;
    float pageBarPad = 12.0f;
    float columnGap = 16.0f;
    float cardGap = 12.0f;
    float cardPad = 14.0f;
    float cardHead = 36.0f;
    float partHead = 32.0f;
    float fieldHeight = 24.0f;
    float fieldLabel = 104.0f;
    float numberField = 68.0f;
    float listRow = 28.0f;
    float pageButton = 28.0f;
    float barButton = 32.0f;
    float footButton = 20.0f;
    float radiusCard = 4.0f;
    float radiusButton = 4.0f;
    float radiusBar = 6.0f;
    float radiusDialog = 10.0f;
    float radiusDialogCard = 6.0f;
    float grid = 4.0f;
    float projectBarHeight = 48.0f;
    float statusBarHeight = 24.0f;
    float minWindowWidth = 1280.0f;
    float minWindowHeight = 720.0f;
    float minCanvasWidth = 720.0f;

    [[nodiscard]] float controlHeight() const { return fontUi + 2.0f * framePadY; }
    [[nodiscard]] float valueRowPitch() const { return valueRowHeight + valueRowGap; }
    [[nodiscard]] float rowPitch() const { return controlHeight() + itemSpacingY; }
};
[[nodiscard]] const Metrics& metrics();

} // namespace avgen::ui::kit
