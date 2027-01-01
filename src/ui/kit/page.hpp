#pragma once

// The parts every page is made of (ADR-3453): the page bar, section cards in columns, rows, buttons, sliders with their
// number, meters, list rows. A page uses these and keeps no private copies, so how a page looks is changed once.
//
//   if (kit::pageBar("##bar", "Show setup", "Studio Display", actions) == 0) ...
//   kit::beginPageBody("##body");
//   if (kit::beginColumns("##columns", shares)) {       // kit::columnsFor(width) says how many fit
//       if (kit::beginCard({.id = "Stage", .title = "Stage", .state = {.text = "Studio Display"}})) {
//           kit::fieldRow("Display");
//           if (kit::beginCombo("##display", name)) { ...; ImGui::EndCombo(); }
//       }
//       kit::endCard();                                 // always, open or not
//       kit::nextColumn(); ...
//       kit::endColumns();
//   }
//   kit::endPageBody();                                 // always
//
// Inside a card every ImGui control is `metrics().fieldHeight` tall, and -1 as a width ends at the card's padding.

#include "ui/session/gates.hpp"
#include "ui/theme.hpp"

#include <imgui.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>

namespace avgen::ui::kit {

enum class Tone : std::uint8_t { Plain, Muted, Good, Warning, Bad };
[[nodiscard]] ImU32 toneColour(Tone t);

// ---- drawing on a line: the marks and the capitals share one middle ----------------------------------------------------

// A mark with the middle of what is drawn of it at `middle` (not the middle of its box). `size` 0: the interface size.
void markAt(ImDrawList* dl, ImVec2 middle, const char* glyph, ImU32 colour, float size = 0.0f);
// Text in the current font from `x`, its capitals centred on `midY`.
void textAt(ImDrawList* dl, float x, float midY, std::string_view text, ImU32 colour);
// The same in the small size: what stands in a clip, on a ruler and beside a pin. And how wide that is.
void captionAt(ImDrawList* dl, float x, float midY, std::string_view text, ImU32 colour);
[[nodiscard]] float captionWidth(std::string_view text);

// The line that parts two panels, columns or bars, from `from`, one point thick and on whole points. Lines between rows
// and round cards are `Palette::line`. `colour` 0: the divider's own.
void divider(ImDrawList* dl, ImVec2 from, float length, bool upright = false, ImU32 colour = 0);

// The thin upright line between two things on a bar, from `x` to a point after it, its middle on `midY`.
void barLine(ImDrawList* dl, float x, float midY);

// Words on a line of fields and buttons, as tall as they are. An item, so a tooltip can hang on it. `colour` 0: muted.
void words(std::string_view text, ImU32 colour = 0);

// A line of controls, one after another, that goes on under itself when the window is too narrow.
class Line {
public:
    static constexpr float kGap = 14.0f; // what `gap` adds between two groups
    explicit Line(bool first = true);    // false: it goes on after what was just drawn
    void next(float width);              // before each control: on this line when `width` fits
    void gap() { gap_ = kGap; }
    // Before the last group, `width` wide: at the right end when it fits. Its first control needs no `next`.
    void end(float width);
    [[nodiscard]] float room() const;    // what is left from the cursor on
    const float space;

private:
    bool first_;
    float right_;
    float gap_ = 0.0f;
};

// ---- buttons -----------------------------------------------------------------------------------------------------------

// Primary: the one that goes on with the work. Danger: only what can't be undone. Quiet: no box until the pointer is on it.
enum class ButtonKind : std::uint8_t { Normal, Primary, Danger, Quiet };
// Row: in a card (24). Page: in the page bar and a pop-up (28). Bar: in the top bar (32). Foot: in the footer (20).
// View: in a group over the picture (24).
enum class ButtonSize : std::uint8_t { Row, Page, Bar, Foot, View };
enum class Join : std::uint8_t { None, Left, Right }; // two buttons as one: square where they meet

struct ButtonLook {
    ButtonKind kind = ButtonKind::Normal;
    ButtonSize size = ButtonSize::Row;
    const char* icon = nullptr;
    const char* after = nullptr;   // a muted word or mark at the end: a shortcut, a chevron
    const char* tooltip = nullptr;
    bool wordless = false;         // its words are its id and name only: there is no room for them
    bool on = false;               // the one chosen, or open now
    ImU32 dot = 0;                 // a small dot before the words
    ImU32 ink = 0;                 // the words' colour (0: the kind's)
    float width = 0.0f;            // 0: as wide as its words
    Join join = Join::None;
};
// `label` is the id and the words, as ImGui::Button's ("Words###id").
bool button(const char* label, const ButtonLook& look = {}, const session::Gate& gate = session::Gate::ok());
[[nodiscard]] ImVec2 buttonSize(const char* label, const ButtonLook& look = {});

// ---- over the picture ---------------------------------------------------------------------------------------------------

// A dark group of controls over the picture, in both themes: Quiet buttons of the size View, one after another with
// SameLine(0, 2). Its height is `overHeight()`. `end` draws the ground behind them and returns its bottom right corner.
class Over {
public:
    explicit Over(ImVec2 at);
    ~Over();
    ImVec2 end();
    Over(const Over&) = delete;
    Over& operator=(const Over&) = delete;

private:
    OverPicture dark_;
    ImDrawListSplitter split_;
    ImVec2 at_;
    bool open_ = true;
};
[[nodiscard]] float overHeight();

// ---- the page -----------------------------------------------------------------------------------------------------------

struct PageAction {
    const char* label = "";
    ButtonKind kind = ButtonKind::Normal;
    const char* icon = nullptr;
    const char* tooltip = nullptr;
    session::Gate gate = session::Gate::ok();
    float width = 0.0f; // 0: as wide as its words; a button whose words change says the widest, so nothing moves
    bool on = false;    // what it opens is open
    bool wordless = false; // where the bar is short of room it is its mark alone
    bool* refused = nullptr; // set when it was pressed while it is greyed: the page says why
};
// The bar at the top of a page: its title, a muted summary that is cut when there is no room, and its buttons at the
// right. Returns the button pressed, or -1. `dot`: the colour of a dot before the title, when the title is a state.
int pageBar(const char* id, std::string_view title, std::string_view summary, std::span<const PageAction> actions = {}, ImU32 dot = 0);
// The same with a thing that runs in place of the summary: its mark, its words, how far it is, what else waits, and what
// stops it. Short of room, what waits goes first and then the words are cut. kRunStopped: its stop mark was pressed.
struct RowMark;
struct PageRun {
    const char* icon = nullptr;
    std::string_view text;
    float fraction = 0.0f;
    std::string_view rest;
    const RowMark* stop = nullptr;
};
inline constexpr int kRunStopped = -2;
int pageBar(const char* id, std::string_view title, const PageRun& run, std::span<const PageAction> actions = {});
// A line that needs reading, in a box under the page bar. Returns the button pressed, or -1.
int pageNotice(const char* id, Tone tone, std::string_view text, std::span<const PageAction> actions = {});

// The top of a window that is no page (Settings): its title and its close mark, over a line. True when it is to close. The
// window has no title bar and no padding; it is moved by this.
bool windowHeader(const char* title);
// A field to search in, with its mark; `width` -1 fills the row. True when the words changed.
// `page`: as tall as a page's buttons, not a row's.
bool searchBox(const char* id, const char* hint, char* text, std::size_t size, float width = -1.0f, bool page = false);

// The rest of the page: it scrolls, with the page's margins.
bool beginPageBody(const char* id);
void endPageBody();

// How many columns of cards fit in `width`: 1 to 4.
[[nodiscard]] int columnsFor(float width);
// One share of the width per column.
bool beginColumns(const char* id, std::span<const float> shares);
void nextColumn();
void endColumns();

// ---- section cards -------------------------------------------------------------------------------------------------------

// What a section says at the right of its heading, so a closed one still tells.
struct Heading {
    std::string text;
    Tone tone = Tone::Muted;
    int dot = -1;        // 1: a green dot, 0: a grey one, -1: none
    std::string tooltip; // the whole of it, when `text` is short for something
};
struct Card {
    const char* id = "";
    std::string_view title; // empty, and it does not fold: no heading
    Heading state;
    bool folds = true;
    bool startsOpen = true;
    bool locked = false; // a lock in the heading, and nothing in it can be changed; what is read in it stays bright
};
// True when it is open. `endCard` always.
bool beginCard(const Card& card);
void endCard();
// A part of a card that opens in place, under a line. Its rows follow when it is open; there is nothing to end.
// `mark`: a button at the end of its heading; `marked` says it was pressed.
bool cardPart(const char* id, std::string_view title, const Heading& state = {}, bool startsOpen = false,
              const RowMark* mark = nullptr, bool* marked = nullptr);
// Opens or closes a card or a part from outside (a test, a link to it). Call where it is drawn.
void setOpen(const char* id, bool open);

// ---- rows -----------------------------------------------------------------------------------------------------------------

// A muted label in the card's label column, and the cursor where the control goes, its width set. True when the row is
// too narrow and the control went under its label. `controlWidth` below -1 leaves that much of the row for what follows.
bool fieldRow(std::string_view label, float controlWidth = -1.0f);
// A value that is only read.
void textRow(std::string_view label, std::string_view value, Tone tone = Tone::Plain);

// How far the number beside a slider goes, when that is further than the slider's own ends.
struct Reach {
    float low = 0.0f;
    float high = 0.0f; // the same: as the slider
};
// What a row is for, when its words don't say it all: a tooltip on its label and on the control just drawn.
void rowTip(const char* tip);
// A label and its slider; the label is the id. `tip` as rowTip.
bool sliderRow(const char* label, float* value, float low, float high, const char* format = "%.2f", const char* tip = nullptr,
               ImGuiSliderFlags flags = 0, Reach reach = {});
// A label and a box to tick.
bool checkRow(const char* label, bool* on, const char* tip = nullptr);

// A sentence that needs reading, across the card, with its mark. It wraps.
void cardNote(Tone tone, std::string_view text);

// A box to tick, in the height of a row.
bool check(const char* label, bool* on);
// One of several, in the same look.
bool radio(const char* label, bool on);
// ImGui::BeginCombo with a plain chevron at its end; ImGui::EndCombo when true.
// How wide a list to choose from is, so that none of `items` is cut in it.
[[nodiscard]] float comboWidth(std::span<const char* const> items);
[[nodiscard]] inline float comboWidth(std::initializer_list<const char*> items) { return comboWidth(std::span(items.begin(), items.size())); }
bool beginCombo(const char* id, std::string_view preview, ImGuiComboFlags flags = 0);
// A slider and its number, which can be dragged or typed in. One item for IsItemActive and IsItemDeactivatedAfterEdit.
// `numberWidth` 0: a field's usual one.
bool slider(const char* id, float* value, float low, float high, const char* format, ImGuiSliderFlags flags = 0, Reach reach = {},
            float numberWidth = 0.0f);
// A number in its field, to drag or to type; `width` 0: a field's usual one, -1: the rest of the row. `speed` 0: by the range.
bool number(const char* id, float* value, float low, float high, const char* format, float width = 0.0f, float speed = 0.0f);
bool number(const char* id, int* value, int low, int high, const char* format = "%d", float width = 0.0f);
// A number in its field, to type only: in the middle of the field as every number is, until it is being typed.
bool typed(const char* id, int* value, ImGuiInputTextFlags flags = 0);
// Two of them side by side: a width and a height.
bool typedPair(const char* label, int* values);
bool typed(const char* id, double* value, const char* format, ImGuiInputTextFlags flags = 0);
// Two to four of them side by side, over the row.
bool numbers(const char* id, float* values, int count, float low, float high, const char* format, float speed);
// A colour: its code and a square of it that opens the picker. `alpha`: four parts.
bool colour(const char* id, float* rgba, bool alpha = true, float most = 1.0f);
// One of a few named steps on a line, the names under it.
bool stops(const char* id, int* value, std::span<const char* const> names);
// A level, and its number in a fixed place (empty: the bar alone). `colour` 0: the meter's.
void meter(float fraction, std::string_view number = {}, ImU32 colour = 0);

struct RowMark {
    const char* id = "";
    const char* glyph = "";
    const char* tooltip = nullptr;
    session::Gate gate = session::Gate::ok();
    ImU32 ink = 0; // 0: muted, as the others
};
struct ListRow {
    std::string_view name;
    int number = 0;          // 0: none
    std::string_view detail; // right of the name, muted, or as detailTone says: with a warning sign
    bool chosen = false;
    bool first = false;      // no line above it
    const char* tooltip = nullptr;
    Tone tone = Tone::Plain;
    const char* icon = nullptr; // before the name, muted
    bool* ticked = nullptr;     // a box before it, whose id is "##ticked"
    Tone detailTone = Tone::Muted;
};
inline constexpr int kRowPressed = -2;
inline constexpr int kRowTicked = -3;
// One line of a list with its buttons at the end. -1: nothing; kRowPressed: the row itself; kRowTicked: its box; else the
// button pressed. The last item is the row, so a menu or a drag can hang on it.
int listRow(const char* id, const ListRow& row, std::span<const RowMark> marks = {});

// Around the rows of a long list: as tall as they are up to `most`, and then it scrolls. ImGui::EndChild always.
bool beginRows(const char* id, float most);

// The names over a table's columns, in the muted words of a heading. After TableSetupColumn, for TableHeadersRow.
void headersRow();

} // namespace avgen::ui::kit
