#pragma once

// The keyboard bindings this application actually has, named once.
//
// Why a table rather than a literal at each menu item: **a menu that advertises a shortcut the
// application does not have is worse than a menu that advertises none.** `Cmd+S` was printed beside
// "Save Project" while nothing was bound to it, because the key handling had no modifier-aware
// branch -- the menu was not lying on purpose, it was lying because the two facts lived in
// different files and only one of them changed. The context menus this pass adds multiply the
// number of places a shortcut is printed by about six, so the two facts are now one fact.
//
// Every string below was read off `Application::handleEditorShortcut`, `Application::handleTransportShortcut` or
// Studio's command table (ui/shell/command_table.cpp, ADR-2294), which binds the Cmd chords. **Adding a name here does not create a binding.** If you
// want a shortcut that does not exist, bind it first; a constant here is a claim about the
// keyboard, and `tests/unit/test_ui_logic.cpp` pins the ones that are only claims.
//
// The `Cmd` spelling is the macOS one because this is a macOS application (ADR-002); the handlers
// accept Control as well, so the binding works on a keyboard without a Command key, but the label
// names the one a person here is holding.

namespace avgen::ui::shortcut {

// ---- editing (Application::handleEditorShortcut, dispatched through app::EditSystem) -----------
inline constexpr const char* kUndo = "Cmd+Z";
inline constexpr const char* kRedo = "Cmd+Shift+Z";
inline constexpr const char* kCut = "Cmd+X";
inline constexpr const char* kCopy = "Cmd+C";
inline constexpr const char* kPaste = "Cmd+V";
inline constexpr const char* kDuplicate = "Cmd+D";
inline constexpr const char* kSelectAll = "Cmd+A";
inline constexpr const char* kSelectNone = "Cmd+Shift+A";
inline constexpr const char* kGroup = "Cmd+G";
inline constexpr const char* kUngroup = "Cmd+Shift+G";
// Both keys are bound and both reach EditAction::Delete. The label names Delete because that is
// what the key is called on the keyboard this ships for.
inline constexpr const char* kDelete = "Delete";

// ---- the world editor's tools ------------------------------------------------------------------
inline constexpr const char* kFrameSelection = "F";
inline constexpr const char* kSelectTool = "1";
inline constexpr const char* kPlaceTool = "B";
inline constexpr const char* kMoveTool = "2";
inline constexpr const char* kRotateTool = "3";
inline constexpr const char* kScaleTool = "4";
inline constexpr const char* kToggleLocalSpace = "X";

// ---- the transport (Application::handleTransportShortcut) ---------------------------------------
inline constexpr const char* kPlayPause = "Space";
inline constexpr const char* kGoToStart = "Return";
inline constexpr const char* kGoToEnd = "End";
// The arrows step by the sequencer's active snap unit and Shift by the next unit up (ADR-357), so
// these are no longer named for a frame and a beat: what they move by is a setting, and a constant
// that said "Step frame back" would be wrong in three of the four snap modes.
inline constexpr const char* kNudgeBack = "Left";
inline constexpr const char* kNudgeForward = "Right";
inline constexpr const char* kNudgeBackCoarse = "Shift+Left";
inline constexpr const char* kNudgeForwardCoarse = "Shift+Right";
inline constexpr const char* kPreviousMarker = "Up";
inline constexpr const char* kNextMarker = "Down";
inline constexpr const char* kToggleLoop = "L";

// ---- files ----------------------------------------------------------------------------------------
//
// ADR-2294: the file commands are Studio's command registry now (ui/shell/command_table.cpp), with the keys the menus
// show; the bare O, S and E that opened file dialogs are retired with no replacement key.
inline constexpr const char* kSaveProject = "Cmd+S";

// ---- the timeline's groups (ADR-3012) --------------------------------------------------------------
//
// Studio's command table binds it (`timeline.toggle_group`): fold or unfold the picked group in the Sequence panel.
inline constexpr const char* kToggleGroup = "Cmd+Shift+F";

// ---- the sequencer strip's tools (ADR-356) -------------------------------------------------------
//
// A mouse gesture rather than a key, and named here anyway, because the menu rows that perform the
// same operation advertise it in their shortcut column -- and a gesture nothing tells you about is
// one nobody finds. Cmd, not Ctrl: on macOS Ctrl+click is the system right-click, which the strip
// already spends on pan-or-menu.
inline constexpr const char* kSlice = "Cmd+Click";

// ---- deliberately absent -------------------------------------------------------------------------
//
// There is **no binding** for rename, mute, solo, lock, add track, or reveal-in-finder, and
// no constant is provided for them. (Split left this list when the slice tool gave it a gesture.) A menu item for one of those shows no shortcut column at all,
// which is the truthful presentation: the action exists, the key does not.

} // namespace avgen::ui::shortcut
