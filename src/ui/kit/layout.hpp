#pragma once

// The kit's layout layer (ADR-2663, the polish pass): rows whose text sits on the controls' baseline, named gaps, the
// one type scale, and the one dialog (padding, title, buttons, stacking). Every Studio dialog and form row goes through
// these, so a fix to how a row or a dialog looks is made once.
//
//   - A line that STARTS with plain text sits 3 pt above the controls after it unless the text is aligned to the frame
//     padding (polish audit R1). `label` and `formLabel` align it; `row()` aligns whatever comes next.
//   - Gaps are the tokens' (gapGroup, gapSection), never a literal Dummy.
//   - Type: `caption` 11, body 13 (`label`, `strong`), `mono` 13, `title` 16. No other size.
//   - A dialog is `beginDialog` ... `dialogFooter` ... `endDialog`: 20 x 16 pt padding, the buttons right-aligned in
//     macOS order with one height and a common minimum width, Return for the primary and Escape for Cancel, and any
//     dialog opened from it nested on top (ModalPolicy::nest).

#include "ui/kit/kit_logic.hpp"
#include "ui/session/gates.hpp"

#include <imgui.h>

#include <span>
#include <string_view>

namespace avgen::ui::kit {

enum class Gap : std::uint8_t { Group, Section };
// Vertical space of the token's size, item spacing included (so a gap is exactly the token, whatever precedes it).
void gap(Gap g);

// The next item's text sits on the control baseline of the line it starts.
void row();
// Body text that starts a row (aligned to the controls after it).
void label(std::string_view text);
// Muted body text. `wrap` wraps at the region's edge.
void muted(std::string_view text, bool wrap = false);
// 11 pt muted: metadata, timestamps, the hint under a field.
void caption(std::string_view text, bool wrap = false);
// 13 pt SemiBold.
void strong(std::string_view text);
// 16 pt SemiBold: a dialog's or an empty state's title.
void title(std::string_view text);

// A form row's label, right-aligned in a column `column` points wide from the region's left, on the control baseline;
// the cursor is left where the control goes, its width set to fill the row (`controlWidth` < 0) or to `controlWidth`.
void formLabel(std::string_view text, float column, float controlWidth = -1.0f);
// Indents the next item to a form's control column (a hint, a checkbox, under the field above).
void formIndent(float column);

// A button in the dialog style: at least the tokens' minimum width and padded. `primary` is filled with the accent.
bool dialogButton(const char* label, bool primary = false, const session::Gate& gate = session::Gate::ok());

struct DialogButton {
    const char* label = "OK";
    ButtonRole role = ButtonRole::Secondary;
    session::Gate gate = session::Gate::ok();
};
// The dialog's button row, gapSection below the content: auxiliary buttons on the left, the rest right-aligned in
// macOS order (kit_logic's footerLayout), each the same height and at least the minimum width. Return presses the
// primary (when it is enabled and no multi-line field or child popup has the keys), Escape the Cancel. Returns the index
// (into `buttons`) pressed, or -1.
int dialogFooter(std::span<const DialogButton> buttons);

// A dialog (an app-modal popup), centred, with the tokens' padding. `policyId` is the slot it holds in the policy
// (several sheets may share one); `id` is ImGui's popup id (its title before "##"). Opens when `wanted` and the policy
// allows; returns true while it is open (then call endDialog). `width` 0 sizes to the content.
bool beginDialog(ModalPolicy* policy, const char* policyId, const char* id, bool wanted, float width = 0.0f);
// Ends the dialog: draws whatever is nested over it (a dialog opened from this one), then closes it when `close`.
void endDialog(ModalPolicy* policy, const char* policyId, bool close);

} // namespace avgen::ui::kit
