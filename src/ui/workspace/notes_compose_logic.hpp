#pragma once

// The inline note field's rules, without a window (ADR-2650: notes go straight onto the picture).
//
// A mark on a picture (a click pins, a drag boxes) opens a small field next to it, already focused; the person types and
// Enter adds the note. There is no Note button before it and no window after it. What is decided here:
//
//   - `InlineComposer`: one field at a time, for a new mark or for an existing note's words. Enter adds (or saves); Esc
//     drops; a blur (the person clicked elsewhere) keeps the words when there are any and drops an empty mark. Beginning
//     another mark ends the open one as a blur would, so a run of notes is click, type, click, type.
//   - `lateSnap`: adding never waits for the node under the mark. When the answer arrives after the add, it becomes a snap
//     record on the added note, unless the note is gone or already has a node by then.
//   - `markCorner` / `composerAnchor`: where the field goes (next to the mark, inside the pane), every frame, from the
//     mark's image coordinates, so it follows zoom and pan.
//   - `viewerPress` / `viewerKey` / `viewportKey`: what the result viewer and the viewport do with a press and a key.
//   - `editOutcome`: the notes list's in-place edit.
//
// ImGui-free: tests/unit/test_notes_compose_logic.cpp.

#include "ui/workspace/notes_model.hpp"
#include "ui/workspace/notes_viewer_logic.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace avgen::ui::workspace {

// How the field ended.
enum class ComposeEnd : std::uint8_t {
    Enter,  // the person pressed Enter
    Escape, // the person pressed Esc
    Blur,   // the person clicked elsewhere (or began another mark)
};

// What ending the field asks the caller to do.
struct ComposeOutcome {
    enum class Kind : std::uint8_t {
        None, // nothing was open
        Add,  // add `draft` as a new note (its `text` is set)
        Edit, // set the words of note `editId` to `text`
        Drop, // nothing to keep
    };
    Kind kind = Kind::None;
    NoteDraft draft;
    std::string editId;
    std::string text;
};

class InlineComposer {
public:
    [[nodiscard]] bool open() const { return open_; }
    // The field edits an existing note's words (not a new mark).
    [[nodiscard]] bool editing() const { return open_ && !editId_.empty(); }
    [[nodiscard]] const std::string& editId() const { return editId_; }
    [[nodiscard]] NoteDraft& draft() { return draft_; }
    [[nodiscard]] const NoteDraft& draft() const { return draft_; }
    [[nodiscard]] const std::string& text() const { return text_; }
    void setText(std::string text) { text_ = std::move(text); }

    // A new mark: the field opens for it, empty. Whatever was open first ends as a blur (its outcome is returned).
    ComposeOutcome begin(NoteDraft draft);
    // The field opens on `note`'s words. Whatever was open first ends as a blur.
    ComposeOutcome beginEdit(const Note& note);
    // Ends the field. Enter and blur keep words (a new note with no words is dropped; an edit to no words, or to the
    // same words, changes nothing); Esc drops.
    ComposeOutcome finish(ComposeEnd how);

private:
    bool open_ = false;
    NoteDraft draft_;
    std::string editId_;
    std::string original_;
    std::string text_;
};

// A node answer that came after the note was added: the node to snap `current` to, or nothing (no node was found, the
// note is gone or deleted, or it already has a node: the person snapped it themselves meanwhile).
[[nodiscard]] std::optional<std::string> lateSnap(const Note* current, const std::string& node);

// The in-place edit of a note's words in the list: the words to record, or nothing (Esc, no change, or no words).
[[nodiscard]] std::optional<std::string> editOutcome(const std::string& original, const std::string& edited,
                                                     ComposeEnd how);

// The point the field hangs from, in screen points: a pin's tip, a box's lower-right corner (a time note: the image's
// top-left).
[[nodiscard]] ScreenPoint markCorner(const ViewRect& image, const NoteDraft& draft);
[[nodiscard]] ScreenPoint markCorner(const ViewRect& image, const Note& note);
// The field's top-left: `gap` right of and below `at`, moved to stay inside `bounds` (flipped to the left / above when
// it would cross the right / bottom edge, then clamped). `w` x `h` is the field's size.
[[nodiscard]] ScreenPoint composerAnchor(const ViewRect& bounds, ScreenPoint at, float w, float h, float gap = 10.0f);

// ---- the result viewer and the viewport --------------------------------------------------------------------------------

enum class PointerButton : std::uint8_t { Left, Right, Middle };
enum class ViewerPress : std::uint8_t {
    None,    // the press is someone else's (a note's own click: select it)
    Mark,    // a pin or a box starts
    Pan,     // the picture is dragged
    Divider, // the wipe's divider is dragged
    Menu,    // the right button: the viewer's context menu
};
// What a press on the viewer's stage does. The left button pans the picture, except on the wipe's divider (within
// `grab` points of it: it moves that) and on an existing note (its own click); with Space held (`space`) it marks
// instead. The right button opens the context menu; the middle button does nothing.
[[nodiscard]] ViewerPress viewerPress(PointerButton button, bool wipe, float px, float dividerX, bool onNote,
                                      bool space = false, float grab = 8.0f);

enum class NoteKey : std::uint8_t { F, One, N, Delete, Backspace, Escape };
enum class KeyAction : std::uint8_t {
    None,
    Fit,            // F
    OneToOne,       // 1
    RemoveSelected, // Delete / Backspace with a note selected
    ClearSelection, // Esc with a note selected
    ToggleTool,     // N (the viewport's Note tool)
};
// A key while the pointer is over the result viewer. Nothing while the person is typing.
[[nodiscard]] KeyAction viewerKey(NoteKey key, bool typing, bool hasSelection);
// A key while the pointer is over the viewport (Inspect): N toggles the Note tool. Nothing while typing.
[[nodiscard]] KeyAction viewportKey(NoteKey key, bool typing);

} // namespace avgen::ui::workspace
