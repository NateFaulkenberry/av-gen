#pragma once

// The property row (ADR-2406, redrawn in ADR-3443): one value of the project on one line, the same three columns on every
// row of a panel whatever its depth.
//
//   Intensity      r 0.42 | [====|======] | reset  key
//   label          badges   control         buttons
//
// The label names the value and nothing its headings already say; the full path is in its tooltip and "Copy path". What
// moves the value sits at the label's end: a route or a MIDI mark, and the value in effect now where there is room for it
// (a tick on the slider marks it too). Reset is bright when the value is not its default. The key mark is the diamond of
// animation tools (widgets.hpp). A panel too narrow for the columns puts the control under the label.
//
// `propertyHeading` is the heading of a group in the same columns, with the group's switch in the control column.
//
// The decisions are in property_row_logic.hpp and the Session halves in row_session.hpp; this file only draws them. A
// value widget is a slider, a drag, a colour edit, a list or a checkbox by the parameter's kind, each bound to the one
// `RowGesture`: press opens a transaction, drag sends the latest value once per frame, release is one history entry, Esc
// puts the value back and commits nothing. A refused press snaps the widget back and shows a one-line notice under the
// row; there is no banner.

#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/row_session.hpp"

#include <imgui.h>

#include <functional>
#include <optional>
#include <string>

namespace avgen::ui::kit {

struct PropertyRowEnv {
    RowGesture* gesture = nullptr; // null: the row is read-only
    RowReader* reader = nullptr;   // the committed value is shown at once
    session::Gate editGate;        // rowEditGate(availability)
    RowGates gates;                // the menu's
    RowGesture::Clock::time_point now{};
    // The columns every row lines up on: the panel's left edge in window coordinates, and its width. Width 0: the row's
    // own cursor and the room it has.
    float left = 0.0f;
    float width = 0.0f;
    bool logarithmic = false; // a slider over a range of magnitudes (a light's intensity, a march distance)
    bool off = false;         // the group's switch is off: the row is dimmed and its control disabled
    std::string note;         // one more line for the label's tooltip
    // What MIDI moves this path ("Launchkey, CC 21"); "" or null: nothing.
    std::function<std::string(const std::string& path)> midiOf;
};

struct PropertyRowResult {
    std::optional<RowAction> action; // chosen in the menu, or from the key mark or a badge
    bool committed = false;          // a gesture ended this frame with one history entry
};

// Leaves the cursor at the start of the next row.
PropertyRowResult propertyRow(const char* id, const RowFacts& facts, PropertyRowEnv& env);

struct HeadingSpec {
    const char* id = "";
    std::string title;
    bool open = false;
    bool strong = false;           // the panel's first level
    std::size_t count = 0;         // muted beside the title; 0 = none
    bool gated = false;            // the group has a switch: its place is kept while its value is not known yet
    const RowFacts* gate = nullptr; // the switch, drawn in the control column; too narrow for that, at the line's end
    std::string select;            // the tooltip of its select button ("Select Fern"); "" = none
};
struct HeadingResult {
    bool toggled = false;
    bool selected = false;
    PropertyRowResult gate; // what the switch's own buttons and menu asked
};
HeadingResult propertyHeading(const HeadingSpec& spec, PropertyRowEnv& env);
[[nodiscard]] float headingHeight(bool strong); // without the gap under it
[[nodiscard]] float headingPitch(bool strong, bool open); // with it


} // namespace avgen::ui::kit
