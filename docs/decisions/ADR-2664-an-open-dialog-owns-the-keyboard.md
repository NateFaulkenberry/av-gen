# ADR-2664: an open dialog owns the keyboard

Status: accepted

## Context

The click-through audit (61-ui-polish AUDIT.md, "Overlays and z-order") found that an app-modal dialog blocked the mouse but not the keyboard:

- `StudioShell::dispatch` ran any global command whatever was open. With the New Project sheet up, Cmd+N, Cmd+O, Cmd+S, Cmd+Shift+W and Cmd+1..6 acted on the window behind the sheet (switching workspace under it, opening a second sheet request, saving).
- Cmd+K, the account menu and a programmatic menu open call `ImGui::OpenPopup` from the root of the frame. ImGui opens a popup at the current begin-stack depth, which is zero there, so it replaces whatever popup stack is open: the dialog closed itself while `kit::ModalPolicy` still believed it was up.

macOS's rule for an app-modal sheet is that it takes the keyboard; only editing keys in its own fields, and Quit, still work.

## Decision

- `runsUnderModal(command)` (ui/shell/commands): true for text-scope commands and for Settings, which nests over the dialog (ADR-2661). `dispatch` refuses every other command while `ModalPolicy::any()`; a modified chord is still swallowed so it cannot fall through to a panel.
- The palette, the menu-bar opener and the account menu do not open while a dialog is up.

## Consequences

A unit test fixes which commands run under a dialog. Quit is the window's own event (SDL), not a command, so it is unaffected.
