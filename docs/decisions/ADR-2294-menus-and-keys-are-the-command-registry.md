# ADR-2294: the menus and the global keys are the command registry; the Help scan reads it

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M2; plan sections 3, 5.7 and 12.4)
- Code: `ui/shell/command_table.*`, `ui/shell/commands.*`, `ui/shell/keys.*`, `ui/control_panel.*`
  (`contributeCommands`, `drawMenuExtension`, `drawAdvanced`), `app/application.cpp` (key dispatch),
  `help/app_surface.*`, `tools/help_lint.cpp`, `docs/help/`

## Context

The menus were inline ImGui in `ControlPanel`, the keys were SDL comparisons in `Application`, and the Help validator
scraped both. Bare O, S and E opened file dialogs, and E was also Rotate.

## Decision

1. **`ui/shell/command_table`** declares every Studio command once: id, label, menu and section, keys, scope,
   live-safe and the tools it gates on. The menu bar, Go to Anything and the global keymap are built from it.
2. **Owners bind** what each does: `ControlPanel::contributeCommands` (its former menu items, Edit bound to the one
   `EditSystem` with labels like "Undo Move 3 objects"), `Application::initStudioShell` (workspaces, Go to Anything,
   notifications). A command left unbound is listed and disabled with "Not available in this build" (Perform).
3. **`ControlPanel::draw` is split**: `contributeCommands`, `drawMenuExtension` (the File menu's lists: Open Recent,
   Examples, Engineering Labs) and `drawAdvanced` (the canvas and the panels). Its menu bar and status bar are gone.
4. **Keys:** the registry resolves a chord before the editor's and the transport's handlers. Cmd chords are the
   registry's (file, edit, workspaces Cmd+1..6, Cmd+K, Cmd+Shift+L); the viewport's tool letters and the transport stay
   where they were. **Bare O, S and E are retired**, with no alias; opening audio, a scene or an environment keeps its
   menu item.
5. **The Help scan is repointed** in the same change: `scanApplicationSource(dir, registry)` takes the table's menus
   and keys (`ui::shell::helpSurface()`), and scans only the panel registry and the SDL handlers that remain.
   `docs/help` (features.json, the shortcut and menu references, the interface page) is updated to match.

## Consequences

- A shortcut shown in a menu is the shortcut bound, by construction, and a test checks the table has no overlapping
  chord and no bare letter in Global scope.

## Revisit triggers

- Panel-scoped commands (each panel contributing its own) as the legacy panels are migrated.
