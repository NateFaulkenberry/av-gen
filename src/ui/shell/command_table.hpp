#pragma once

// Studio's commands, declared once (ADR-2294; plan sections 3 and 5.7, A4 section 4.6).
//
// This is the menu bar, the palette's command source and the global keymap, as data: id, label, menu and section,
// keys, scope and whether it is live-safe. ImGui-free, so the Help validator reads the same table the application
// runs (`helpSurface`), and the overlap test checks every chord. The actions are bound at run time with
// `CommandRegistry::rebind` by whoever owns them: the shell (workspaces, the palette), `Application` (undo, redo, the
// edit actions, save), and `ControlPanel::contributeCommands` (the legacy menu items).
//
// Retired here, with no alias: the bare O, S and E file keys. Opening audio, a scene or an environment keeps its menu
// item and has no key; a single letter belongs to the viewport's tools.

#include "help/app_surface.hpp"
#include "ui/shell/commands.hpp"

#include <string>
#include <vector>

namespace avgen::ui::shell {

namespace cmd {
// Ids other code binds or tests by name.
inline constexpr const char* kNewProject = "file.new_project";
inline constexpr const char* kOpenProject = "file.open_project";
inline constexpr const char* kSaveProject = "file.save_project";
inline constexpr const char* kSaveProjectAs = "file.save_project_as";
inline constexpr const char* kExportProject = "file.export_project";
inline constexpr const char* kUndo = "edit.undo";
inline constexpr const char* kRedo = "edit.redo";
inline constexpr const char* kGoTo = "view.go_to";
inline constexpr const char* kPerform = "view.perform";
inline constexpr const char* kRecord = "perform.record"; // Record or Stop, in Perform
inline constexpr const char* kShowSetup = "view.show_setup"; // ADR-2426: the page before Perform
inline constexpr const char* kNotifications = "view.notifications";
inline constexpr const char* kResetWorkspace = "view.reset_workspace";
inline constexpr const char* kSettings = "studio.settings";
inline constexpr const char* kExit = "file.exit";
inline constexpr const char* kWhatsNew = "help.whats_new"; // ADR-3418
inline constexpr const char* kAbout = "help.about"; // ADR-3415
// ADR-3417. The last three are offered by a notice; "Restart to Update" is in the menu too, while an update is ready.
inline constexpr const char* kCheckForUpdates = "help.check_updates";
inline constexpr const char* kUpdateRestart = "help.update_restart";
inline constexpr const char* kUpdateFetch = "help.update_download";
inline constexpr const char* kUpdatePage = "help.update_page";
inline constexpr const char* kToggleTimelineGroup = "timeline.toggle_group"; // ADR-3012
inline constexpr const char* kRevealTimelineTrack = "timeline.reveal_selected"; // ADR-3012
} // namespace cmd

// The id of a workspace's switch command ("workspace.inspect") and of a legacy panel's toggle ("view.panel.World").
[[nodiscard]] std::string workspaceCommandId(std::string_view workspaceKey);
[[nodiscard]] std::string panelCommandId(std::string_view panelId);

// Every Studio command, unbound (no `run`), in menu order.
[[nodiscard]] std::vector<Command> studioCommands();

// Registers them all. Fails only on a table defect (a duplicate id or an overlapping chord), which a test rules out.
[[nodiscard]] Result<void> registerStudioCommands(CommandRegistry& registry);

// The menu commands and the key bindings the table declares, as the Help validator compares them with the
// documentation: "File > Save Project" with its shortcut, and each chord as a binding.
[[nodiscard]] help::RegisteredSurface helpSurface();

} // namespace avgen::ui::shell
