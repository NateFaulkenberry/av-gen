#pragma once

// The application's editing model: one history, one clipboard, one way to ask for an edit.
//
// ## Why this exists
//
// Undo belonged to the world editor. That was right while the world editor was the only thing that
// edited anything, and it stops being right the moment a second editor appears: the user does not
// know or care which panel performed an operation, they know that Cmd+Z takes back the last thing
// they did. A history per editor cannot answer that, because neither editor knows which of them
// acted most recently.
//
// The alternative this deliberately avoids is a manager per editor with the menu choosing between
// them -- `if (world) world.undo() else if (timeline) timeline.undo()`. That reads fine with two
// editors and collapses at four, and every new editor has to be added to every call site that ever
// asks for an edit.
//
// So: the system owns the history; editors own their domain. An editor says what it *can* do
// (`canEdit`) and does it (`doEdit`), and records what it did in the one history. The menu, the
// keyboard, a context menu and any future command palette all arrive through `execute`, so they
// cannot drift apart -- that is the whole of ADR-101.
//
// ## What it does not own
//
// Undo and redo are the system's, because they act on the history rather than on a document, and
// no editor is entitled to a private answer about them. Everything else is contextual and belongs
// to whichever editor has the focus.
//
// ## Threading
//
// Editing happens on the UI thread, against the engine's parameter and composition state, exactly
// as the world editor already did. Nothing here touches GPU or audio state; commands write
// parameters and composition nodes, and the renderer picks the result up on its next frame the way
// it does for any other edit.

#include "ui/edit_history.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace avgen::app {

class Engine;
class EditSystem;

// What the application can be asked to do. Undo and Redo are answered by the system; the rest are
// asked of whichever editor has the focus.
enum class EditAction : std::uint8_t {
    Undo,
    Redo,
    Cut,
    Copy,
    Paste,
    Duplicate,
    Delete,
    SelectAll,
    SelectNone,
};

// Every action, for menus and for tests that must not miss one when a new action is added.
[[nodiscard]] const std::vector<EditAction>& editActions();
// "Undo", "Select All" -- the menu's wording, and the stem of a history label.
[[nodiscard]] const char* editActionName(EditAction action);
// The shortcut as a person reads it: "Cmd+Z". Shown in the menu, and the one place that spelling
// lives, so the menu cannot advertise a key the dispatcher does not answer to.
[[nodiscard]] const char* editActionShortcut(EditAction action);

// ---- the clipboard ------------------------------------------------------------------------------
//
// Structured, not text. A world node is a tree with materials, transforms and asset references; the
// operating system's text clipboard can carry a serialisation of one but cannot say what it is, and
// a paste that cannot tell a node from a timeline marker has to guess.
//
// `type` is what the payload holds and is what a context checks before offering Paste. `version`
// travels with it because a payload may outlive the build that wrote it once this is put on the
// system pasteboard, which is a thing to get right at the start rather than after the first
// mismatch.
struct ClipboardPayload {
    std::string type;    // "world/nodes"
    int version = 1;
    std::string source;  // the editor that produced it, for the UI
    std::size_t count = 0; // how many things it holds, so the UI can say "Paste 4 objects"

    // What it holds, read according to `type` and nothing else. Deliberately not JSON.
    //
    // Serialising a world node would lose exactly what a scene file does not write -- a loaded glTF
    // asset, a nested child composition, a terrain's built chunks -- and lose it in the situation
    // where the user is most certain nothing was lost. `EditCommand` already owns departing nodes
    // for that reason rather than describing them, and the clipboard has the same problem: a
    // clipboard is a place a thing waits, not a format it is written in.
    //
    // Putting it on the operating system's pasteboard *would* need a serialisation, and that is
    // when `version` starts earning its place. Until then it costs nothing to carry.
    std::shared_ptr<const void> data;

    [[nodiscard]] bool empty() const { return type.empty() || data == nullptr; }

    // Reads the payload back as what `type` says it is. Null when the type does not match, so a
    // caller cannot reinterpret a timeline's payload as a tree by asking confidently.
    template <typename T>
    [[nodiscard]] std::shared_ptr<const T> as(std::string_view expected) const {
        if (type != expected || data == nullptr) {
            return nullptr;
        }
        return std::static_pointer_cast<const T>(data);
    }
};

class Clipboard {
public:
    void set(ClipboardPayload payload);
    void clear();
    [[nodiscard]] bool empty() const { return payload_.empty(); }
    // True when the clipboard holds this kind of thing. A context asks before offering Paste, so
    // the menu never advertises a paste that would arrive as the wrong shape.
    [[nodiscard]] bool holds(std::string_view type) const;
    [[nodiscard]] const ClipboardPayload& payload() const { return payload_; }

private:
    ClipboardPayload payload_;
};

// ---- what an editor implements ------------------------------------------------------------------
//
// Deliberately small. An editor answers what it can do and does it; it does not own a history, a
// clipboard, or any part of how an action reached it.
class EditContext {
public:
    virtual ~EditContext() = default;

    // For the history's source column and for diagnostics: "World", "Timeline".
    [[nodiscard]] virtual std::string_view editContextName() const = 0;
    // Whether this action would do something *right now*. The menu asks this to decide whether to
    // grey an item, so an answer of true is a promise that `doEdit` will act.
    [[nodiscard]] virtual bool canEdit(EditAction action) const = 0;
    // Performs it. False means the editor declined after all, and the system moves on to the next
    // context rather than reporting an edit that did not happen.
    virtual bool doEdit(EditAction action, Engine& engine, EditSystem& edits) = 0;

    // After an undo or redo, the selection the command recorded for the side just restored.
    //
    // Not pure: an editor with no selection of its own ignores it. Undoing a delete that gave you
    // back five objects and left nothing selected is the case this exists for -- the objects are
    // there and the user has no idea which ones came back.
    virtual void editSelectionRestored(const std::vector<std::string>& /*names*/) {}
};

// ---- the system ---------------------------------------------------------------------------------

class EditSystem {
public:
    // Observes its own history (the observer holds `this`), so it stays where it was made.
    EditSystem();
    EditSystem(const EditSystem&) = delete;
    EditSystem& operator=(const EditSystem&) = delete;
    EditSystem(EditSystem&&) = delete;
    EditSystem& operator=(EditSystem&&) = delete;

    [[nodiscard]] ui::EditHistory& history() { return history_; }
    [[nodiscard]] const ui::EditHistory& history() const { return history_; }
    [[nodiscard]] Clipboard& clipboard() { return clipboard_; }
    [[nodiscard]] const Clipboard& clipboard() const { return clipboard_; }

    // Editors register once. Registration order is the fallback order, used when nothing has the
    // focus or the focused editor declines.
    void addContext(EditContext& context);
    void removeContext(const EditContext& context);
    // Which editor the user is working in. Null means "no particular one", and the system falls back
    // to registration order.
    void setFocus(EditContext* context);
    [[nodiscard]] EditContext* focus() const { return focus_; }

    // C1, the one-writer guard (Studio's side of rule W1; ui/studio/write_guard.hpp). While the gate returns a reason,
    // every action that WRITES the project is refused here: Undo, Redo, Cut, Paste, Duplicate, Delete, whichever editor
    // or key or menu asked, and `jumpTo`, which is built from them. Copy, Select All and Select None never write and
    // are never refused. The gate is asked on every call (it reads the live agents slice); an empty string means free.
    void setWriteGate(std::function<std::string()> gate) { writeGate_ = std::move(gate); }
    // Why writing is refused right now; empty when it is not.
    [[nodiscard]] std::string writeRefusal() const { return writeGate_ ? writeGate_() : std::string{}; }
    // How many calls to `execute` the gate has refused (the host raises one notice when this moves).
    [[nodiscard]] std::uint64_t refusedWrites() const { return refusedWrites_; }
    [[nodiscard]] static bool writesProject(EditAction action);
    // `writesProject`, except that an undo or redo of an external-only entry (a pencil drawing) writes nothing.
    [[nodiscard]] bool writesProjectNow(EditAction action) const;

    // Would this do something? (About the history and the editors, not the write gate: see `writeRefusal`.) The menu greys an item on a false, and the keyboard ignores it, so
    // the two cannot disagree about what is available.
    [[nodiscard]] bool canExecute(EditAction action) const;
    // Does it. False when nothing could.
    bool execute(EditAction action, Engine& engine);

    // Moves the document to a chosen point in the history: `depth` is how many commands should be
    // applied, so 0 is "before everything the history still holds" and `undoSize()` is now.
    //
    // Undo and redo repeatedly rather than by any other route. A jump is not a new kind of
    // operation -- it is the operations the user could have performed by hand, done for them -- so
    // it cannot get the document into a state that stepping could not, and it cannot need its own
    // correctness argument. Returns how many steps it took.
    std::size_t jumpTo(std::size_t depth, Engine& engine);

    // What the menu should say: "Undo Move 3 objects", or plain "Undo" with nothing to undo. The
    // description comes from the command, so the menu says what will actually happen.
    [[nodiscard]] std::string menuLabel(EditAction action) const;
    // The line the last undo or redo logged ("undo: Iteration 3: ..."), empty before one happened.
    [[nodiscard]] const std::string& lastReplayNote() const { return lastReplayNote_; }

    // ---- project revisions (ADR-2154) ----------------------------------------------------------
    // The engine whose revisions this history bumps; null (the default, and every test that only
    // checks dispatch) bumps nothing. Every push, undo and redo bumps `Engine::revisions().project`
    // (and `scene` for a command that changes the composition's structure), whoever pushed it.
    //
    // Undo back to the saved state is clean again. Each history state remembers the project revision
    // it was reached at; an undo or redo that lands on a remembered state puts that revision back, so
    // when it is the one the last save recorded, `dirty()` is false -- however the save was asked for
    // (Cmd-S, a Session call, a load). The memory is dropped whenever something changed the project
    // outside this history (`Engine::unrecordedEpoch` moved): the states it describes no longer
    // include that change, and restoring their revisions would call a changed project clean.
    void attach(Engine* engine);
    // A project boundary: the old history describes a document that is gone, and undoing into it
    // would edit the new one. Changes no revision: the load that caused it already reset them.
    void clearHistory();
    // The history state whose project revision is the one the last save recorded (ADR-2406: the history list's saved
    // marker), or nullopt when none of the states this history remembers is the saved document (a save that came
    // after an edit this history cannot vouch for, or no engine attached).
    [[nodiscard]] std::optional<std::uint64_t> savedState() const;

private:
    [[nodiscard]] EditContext* contextFor(EditAction action) const;
    void announceSelection(const std::vector<std::string>& names);
    static void report(const ui::EditApply& applied, const char* what);

    void historyChanged(ui::EditHistory::Change change, const ui::EditCommand* command, bool applied);

    ui::EditHistory history_;
    Clipboard clipboard_;
    std::vector<EditContext*> contexts_;
    EditContext* focus_ = nullptr;
    Engine* engine_ = nullptr;
    // ADR-2154: history state id -> the project revision it was reached at, valid for `epoch_`.
    std::unordered_map<std::uint64_t, std::uint64_t> stateRevisions_;
    std::uint64_t epoch_ = 0;
    std::string lastReplayNote_;
    std::function<std::string()> writeGate_;
    std::uint64_t refusedWrites_ = 0;
};

} // namespace avgen::app
