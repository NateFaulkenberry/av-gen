#pragma once

// The property row (ADR-2406; plan Phase E, E-1): label, base value, modulated value, key dot, route badge, reset, the
// overridden warning and the row menu, as one kit component. Read-only in Inspect (no gesture), editable in Edit.
// The decisions are in property_row_logic.hpp and the Session halves in row_session.hpp; this file only draws them.
//
// A value widget is a slider, a drag, a colour edit or a checkbox by the parameter's kind, each bound to the one
// `RowGesture`: press opens a transaction, drag sends the latest value once per frame, release is one history entry,
// Esc puts the value back and commits nothing. A refused press snaps the widget back and shows a one-line notice under
// the row; there is no banner.

#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/row_session.hpp"

#include <imgui.h>

#include <optional>

namespace avgen::ui::kit {

struct PropertyRowEnv {
    RowGesture* gesture = nullptr; // null: the row is read-only
    RowReader* reader = nullptr;   // the committed value is shown at once
    session::Gate editGate;        // rowEditGate(availability)
    RowGates gates;                // the menu's
    RowGesture::Clock::time_point now{};
    float labelWidth = 0.0f; // 0: 38% of the width
    bool logarithmic = false; // a slider over a range of magnitudes (a light's intensity, a march distance)
};

struct PropertyRowResult {
    std::optional<RowAction> action; // chosen in the menu, or from the key dot, reset or route badge
    bool committed = false;          // a gesture ended this frame with one history entry
};

PropertyRowResult propertyRow(const char* id, const RowFacts& facts, PropertyRowEnv& env);

} // namespace avgen::ui::kit
