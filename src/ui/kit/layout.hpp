#pragma once

// The kit's layout layer (ADR-2663, the polish pass): rows whose text sits on the controls' baseline, named gaps, the
// one type scale, and the one dialog (padding, title, buttons, stacking). Every Studio dialog and form row goes through
// these, so a fix to how a row or a dialog looks is made once.
//
//   - A line that STARTS with plain text sits 3 pt above the controls after it unless the text is aligned to the frame
//     padding (polish audit R1). `label` and `formLabel` align it; `row()` aligns whatever comes next.
//   - Gaps are the tokens' (gapGroup, gapSection), never a literal Dummy.
//   - Type: `caption` 11, body 13 (`label`, `strong`), `mono` 13, `title` 16. No other size.
//   - A dialog is `beginDialog` ... `dialogFooter` ... `endDialog`: its title and a close mark, its content in a card of
//     rows, its buttons at the bottom right (ADR-3453), Return for the primary and Escape for Cancel, and any dialog opened
//     from it nested on top (ModalPolicy::nest).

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

// In a locked card only what can't be used is faint: what is read there (labels, values, meters, notes, names in a list) is as
// strong as ever, since it is what a person watches during a show. The kit's own rows use this; a page needs it only for
// readings that it draws itself. Outside a locked card it does nothing.
class ReadingScope {
public:
    ReadingScope();
    ~ReadingScope();
    ReadingScope(const ReadingScope&) = delete;
    ReadingScope& operator=(const ReadingScope&) = delete;

private:
    float kept_;
};
// How strong readings are from here on; 0: as everything else. Returns what it was. beginCard and endCard call it.
float readingStrength(float alpha);

// A form row's label, right-aligned in a column `column` points wide from the region's left, on the control baseline;
// the cursor is left where the control goes, its width set to fill the row (`controlWidth` < 0) or to `controlWidth`.
void formLabel(std::string_view text, float column, float controlWidth = -1.0f);
// Indents the next item to a form's control column (a hint, a checkbox, under the field above).
void formIndent(float column);

// ---- responsive rows (ADR-2672) ---------------------------------------------------------------------------------------
// Every form row degrades the same way when its panel is dragged narrow: side by side while there is room for the label
// column and `minControl` of control, else the label goes ABOVE the control and the control takes the full width. A
// label wider than its space is ellipsized and named in a tooltip; a control is never wider than its room.
//
// A form row: the muted `text` in a `column`-wide label column (left-aligned), then the cursor where the control goes,
// its width set (`controlWidth` < 0 fills the row). Returns true when the row is stacked.
bool formRow(std::string_view text, float controlWidth = -1.0f, float column = -1.0f, float minControl = -1.0f);
// A further line of the last form row (a second control, a checkbox under the first): indents to its control column
// when the row is side by side; `controlWidth` as in formRow.
void formNext(float controlWidth = -1.0f);
// Puts the next item, `width` wide, on the current line when it fits before the region's right edge, else on the next
// line (under the last form row's controls when it follows one of them). Call after an item, in place of SameLine.
void flow(float width);
// Puts the next item, `width` wide, against the region's right edge (`reserve` points short of it) on the current line
// when the line has room, else at the start of the next line.
void sameLineRight(float width, float reserve = 0.0f);
// The width of a plain button for `label`.
[[nodiscard]] float buttonWidth(const char* label);
// `want` points, or what is left of the line when less (never under `minimum`).
[[nodiscard]] float fit(float want, float minimum = 40.0f);
// One line of text cut with "..." to the room left on the line; the full text in a tooltip when it was cut. `colour` 0:
// the text colour.
void fitText(std::string_view text, ImU32 colour = 0);

// A button in the dialog style: at least the tokens' minimum width and padded. `primary` is filled with the accent.
bool dialogButton(const char* label, bool primary = false, const session::Gate& gate = session::Gate::ok());

struct DialogButton {
    const char* label = "OK";
    ButtonRole role = ButtonRole::Secondary;
    session::Gate gate = session::Gate::ok();
    bool dismisses = false; // the close mark and Escape press this one, as they do a Cancel
};
// The dialog's button row, gapSection below the content: auxiliary buttons on the left, the rest right-aligned in
// macOS order (kit_logic's footerLayout), each the same height and at least the minimum width. Return presses the
// primary (when it is enabled and no multi-line field or child popup has the keys), Escape the Cancel. Returns the index
// (into `buttons`) pressed, or -1.
int dialogFooter(std::span<const DialogButton> buttons);

// A dialog (an app-modal popup), centred, with its title at the top. `policyId` is the slot it holds in the policy
// (several sheets may share one); `id` is ImGui's popup id (its title before "##"). Opens when `wanted` and the policy
// allows; returns true while it is open (then call endDialog). `width` 0 sizes to the content. `words`: the title, when it
// is not the id's.
bool beginDialog(ModalPolicy* policy, const char* policyId, const char* id, bool wanted, float width = 0.0f,
                 std::string_view words = {});
// The same look for a popup that is opened elsewhere: before ImGui::BeginPopupModal(id, nullptr, kDialogFlags), and after
// it whether it opened or not; then the title.
inline constexpr ImGuiWindowFlags kDialogFlags =
    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar;
void pushDialogLook(float width = 0.0f);
void popDialogLook();
void dialogTitle(std::string_view text);

// A dialog's content in a card: rows of a form (fieldRow), or answers.
void beginDialogCard();
void endDialogCard();
// One line of such a card that says how something stands: a mark, a sentence, and under it a shortened quote (the whole of
// it in the tooltip). What is drawn until `endAnswer` (its buttons) is under the words.
enum class Answer : std::uint8_t { Good, Asks, Stops, Says }; // done; needs an answer; can't go on; just so
void beginAnswer(Answer kind, std::string_view text, std::string_view under = {});
void endAnswer();
// Ends the dialog: draws whatever is nested over it (a dialog opened from this one), then closes it when `close`.
void endDialog(ModalPolicy* policy, const char* policyId, bool close);

} // namespace avgen::ui::kit
