#pragma once

// The command registry and its scoped keymaps (ADR-2269; plan sections 3 and 5.7, A4 section 4.6).
//
// Every action a person can take from a menu, the palette, a toolbar or the keyboard is ONE `Command`, registered
// once, and every surface binds it by id. So the shortcut a menu shows is the shortcut that is bound, by
// construction, and a command disabled in one place is disabled, with the same reason, everywhere.
//
//   Command {id, label, category, keys, scope, tools, gate, liveSafe, run}
//
//   - `id` is stable and dotted ("file.open", "workspace.inspect", "edit.undo"). Labels follow "Category: Verb
//     object" in the palette (VS Code's rule).
//   - `keys`: zero or more chords. A bare letter or digit is only allowed outside Global scope (a single-letter tool
//     key works in the viewport only); file commands always carry a modifier. Named keys (Space, the arrows, Return,
//     Delete, Escape, F1-F12) may be bare in Global scope: they are the transport's and the editor's today.
//   - `scope`: Global, Viewport (the canvas has focus), Panel:<id> (that panel has focus) or Text (a text field is
//     being typed into). Two commands may not share a chord in overlapping scopes (`conflicts()`, checked by a test):
//     scopes overlap when they are equal or either is Global. The most specific scope wins at dispatch.
//   - `tools` and `gate`: what decides whether it can run now (the Session gates of the tools it calls, and/or a
//     predicate). `liveSafe`: whether it may run during a show (Perform lists only these).
//   - `run`: what it does.
//
// ImGui-free: keys are named strings ("K", "1", "Space"); the shell maps ImGui keys onto them (M2).

#include "ui/session/gates.hpp"
#include "ui/session/tool_id.hpp"

#include "core/error.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::shell {

enum Modifier : std::uint8_t { kModNone = 0, kModCmd = 1, kModShift = 2, kModAlt = 4, kModCtrl = 8 };

struct KeyChord {
    std::uint8_t mods = kModNone;
    std::string key; // "A".."Z", "0".."9", "Space", "Return", "Escape", "Delete", "Left", "F1", ",", ...

    // "Cmd+Shift+Z", "Space", "Cmd+K". Modifier names: Cmd, Shift, Alt (or Opt), Ctrl. Case-insensitive.
    [[nodiscard]] static std::optional<KeyChord> parse(std::string_view text);
    // The label menus print, in Cmd, Shift, Alt, Ctrl order: "Cmd+Shift+Z".
    [[nodiscard]] std::string label() const;
    // A bare letter or digit (a typing key) with no Cmd, Alt or Ctrl.
    [[nodiscard]] bool typingKey() const;
    friend bool operator==(const KeyChord&, const KeyChord&) = default;
    friend auto operator<=>(const KeyChord&, const KeyChord&) = default;
};

enum class ScopeKind : std::uint8_t { Global, Viewport, Panel, Text };
struct Scope {
    ScopeKind kind = ScopeKind::Global;
    std::string panel; // Panel scope only: the panel's id
    [[nodiscard]] static Scope global() { return {}; }
    [[nodiscard]] static Scope viewport() { return {ScopeKind::Viewport, {}}; }
    [[nodiscard]] static Scope inPanel(std::string id) { return {ScopeKind::Panel, std::move(id)}; }
    [[nodiscard]] static Scope text() { return {ScopeKind::Text, {}}; }
    [[nodiscard]] std::string name() const; // "global", "viewport", "panel:Sequence", "text"
    friend bool operator==(const Scope&, const Scope&) = default;
};
[[nodiscard]] bool scopesOverlap(const Scope& a, const Scope& b);

struct Command {
    std::string id;
    std::string label;
    std::string category;              // "File", "Edit", "View", "Workspace", "Help", ...
    std::vector<KeyChord> keys;
    Scope scope;
    std::vector<session::ToolId> tools; // gated through the availability cache
    std::function<session::Gate()> gate; // and/or a predicate; empty: Enabled
    bool liveSafe = false;
    // A refusal of this command is said out loud (`CommandRegistry::onRefused`): a Save that did not happen must not
    // look like one that did.
    bool sayWhenRefused = false;
    std::function<void()> run; // empty: declared but not bound yet (its gate is Disabled "not available")
    std::string help; // one line for the palette
    // G-2 (ADR-2398): for an Advanced panel, why it is still one. The View menu's tooltip and the palette show it.
    std::string whyItStays;
    // ADR-2294: where the menu bar shows it. `menu` is the top-level menu ("File"), empty for a palette-only command;
    // a change of `section` within a menu draws a separator.
    std::string menu;
    int section = 0;
    std::function<std::string()> labelFn; // a label that says what will happen ("Undo Move 3 objects")
    std::function<bool()> checked;        // a toggle's state (a panel's visibility), or empty

    [[nodiscard]] std::string displayLabel() const { return labelFn ? labelFn() : label; }
    // The shortcut column: the first chord's label, or empty.
    [[nodiscard]] std::string keysLabel() const { return keys.empty() ? std::string() : keys.front().label(); }
};
// ADR-2664: while a dialog is up it owns the keyboard, as an app-modal sheet does on macOS. Only text editing inside
// the dialog's fields and Settings (drawn over the dialog, ADR-2661) still run; Cmd+N, Cmd+S, Cmd+1 and the rest wait
// until it closes instead of acting on the window behind it.
[[nodiscard]] bool runsUnderModal(const Command& command);


// What is focused, for dispatch.
struct FocusState {
    bool textEditing = false;
    bool viewportFocused = false;
    std::string panel; // the focused panel's id, or empty
};

// What decides the gate beyond the command itself.
struct GateContext {
    // The tools' gates (the availability cache). Empty: tools are taken as Enabled.
    std::function<session::Gate(const session::ToolId&)> toolGate;
    bool showActive = false;
};

struct KeyConflict {
    KeyChord chord;
    std::string first;
    std::string second;
};

struct PaletteMatch {
    const Command* command = nullptr;
    int score = 0;
};

class CommandRegistry {
public:
    // Refuses a duplicate or empty id, an empty label, a typing key in Global scope, and a chord another command
    // already has in an overlapping scope. A command with no `run` is declared, not bound: `rebind` binds it.
    Result<void> add(Command command);
    // Replaces a command's `run`/`gate` (a workspace that owns the action installs it later). False when unknown.
    bool rebind(std::string_view id, std::function<void()> run, std::function<session::Gate()> gate = {});
    void remove(std::string_view id);

    [[nodiscard]] const Command* find(std::string_view id) const;
    [[nodiscard]] std::vector<const Command*> all() const;              // registration order
    [[nodiscard]] std::vector<const Command*> inCategory(std::string_view category) const;
    [[nodiscard]] std::size_t size() const { return order_.size(); }
    // The top-level menus, in the order their first command was registered.
    [[nodiscard]] std::vector<std::string> menus() const;
    [[nodiscard]] std::vector<const Command*> inMenu(std::string_view menu) const;

    // Every pair sharing a chord in overlapping scopes. `add` refuses these, so this is the test's double check.
    [[nodiscard]] std::vector<KeyConflict> conflicts() const;
    // The command a chord runs with this focus: Text, then the focused Panel, then Viewport, then Global. While text
    // is being typed, a Global chord that is a typing key never fires (there are none: `add` refuses them), and a
    // Global chord with only Shift or no modifier is left to the text field too.
    [[nodiscard]] const Command* resolve(const KeyChord& chord, const FocusState& focus) const;

    // Whether it can run now: during a show a command that is not live-safe is Busy; then its tools' gates and its
    // predicate, the worst of them.
    [[nodiscard]] session::Gate gateOf(const Command& command, const GateContext& ctx) const;
    // Runs it when its gate is Enabled. Returns the gate it was refused with otherwise.
    session::Gate invoke(std::string_view id, const GateContext& ctx) const;
    // Told when a command marked `sayWhenRefused` was asked for (key, menu or palette) and could not run.
    std::function<void(const Command&, const session::Gate&)> onRefused;
    void refused(const Command& command, const session::Gate& gate) const {
        if (command.sayWhenRefused && onRefused) {
            onRefused(command, gate);
        }
    }

    // The palette's command source: case-insensitive subsequence match on "category: label" and the id; better
    // matches first (prefix, then word start, then subsequence). `liveOnly`: only live-safe commands (Perform).
    [[nodiscard]] std::vector<PaletteMatch> search(std::string_view query, bool liveOnly = false,
                                                   std::size_t limit = 50) const;

private:
    std::map<std::string, Command, std::less<>> commands_;
    std::vector<std::string> order_;
};

} // namespace avgen::ui::shell
