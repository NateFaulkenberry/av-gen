#pragma once

// The visual system's tokens (ADR-2291; plan section 6, A4 sections 4.1 and 4.2). ImGui-free, so the CPU suite checks
// them: every colour role's contrast against the surfaces it is drawn on, and the metrics that set a row's pitch.
//
// `ui/theme.cpp` turns these into Dear ImGui's style and the `ui::Palette` panels read; nothing else holds a colour
// value. A role says what a colour MEANS. The roles added for the overhaul:
//
//   live     the only red FILL in Studio: a show is running (never "the transport is playing")
//   draft    the Draft view's badge and anything labelled Draft
//   agent    work an agent is doing or did
//   dirty    unsaved changes
//   held     a job or task that is held or paused (a state, never a failure)
//   waiting  waiting for something outside (the GPU lock, another process)
//   focus    the keyboard focus ring
//
// Metrics are in points on a 4 pt grid: Inter 13 with 3 pt of frame padding is a 19 pt control, and 4 pt between rows
// makes a 23 pt row pitch.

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
    Rgba accent, accentMuted, processing, warning, error, success;
    Rgba playhead;
    // Added for the overhaul.
    Rgba live, draft, agent, dirty, held, waiting, focus;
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

struct Metrics {
    float fontUi = 13.0f;   // Inter
    float fontMono = 12.0f; // JetBrains Mono: values, times, hashes, the playhead
    float fontHeading = 13.0f;
    float framePadX = 6.0f;
    float framePadY = 3.0f;
    float itemSpacingX = 8.0f;
    float itemSpacingY = 4.0f;
    float itemInnerX = 4.0f;
    float itemInnerY = 4.0f;
    float windowPadX = 8.0f;
    float windowPadY = 8.0f;
    float radiusPanel = 0.0f; // panels and docks
    float radiusFrame = 2.0f; // frames, buttons
    float radiusPopup = 3.0f; // popups, menus, tooltips
    float scrollbar = 12.0f;
    float grid = 4.0f;
    float projectBarHeight = 32.0f;
    float statusBarHeight = 24.0f;
    float minWindowWidth = 1280.0f;
    float minWindowHeight = 720.0f;
    float minCanvasWidth = 720.0f;

    [[nodiscard]] float controlHeight() const { return fontUi + 2.0f * framePadY; }
    [[nodiscard]] float rowPitch() const { return controlHeight() + itemSpacingY; }
};
[[nodiscard]] const Metrics& metrics();

} // namespace avgen::ui::kit
