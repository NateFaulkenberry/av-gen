#pragma once

// The workspace registry (ADR-2269; plan section 3, orchestrator decision O3, A4 section 4.4).
//
// Studio is in exactly one place at a time:
//   - HOME is a state, not a workspace: what Studio shows while `session.info.project.state` is "none".
//   - The six development WORKSPACES -- Overview, Create, Inspect, Edit, Render, Advanced -- are named panel sets over
//     one open project. Switching one changes only Studio's panels and the viewport's role: no engine call, no undo,
//     one frame. Each has its own dock tree (`dockspace`), kept alive while another is shown.
//   - SHOW SETUP (ADR-2426) is a page: the development side of a show. It is not in the switcher; the Perform button's
//     menu and the palette reach it, and it is not entered during performance mode.
//   - PERFORM is a mode: entering it turns on the engine's performance mode, which makes a show. It is in the
//     registry so the switcher and the palette can name it. Entering it goes through the Go-live gate; it is left only by
//     turning performance mode off (ADR-2416), so no other workspace change is accepted while it is on.
//
// Landing (which workspace a project opens in) is A1's rule. The shell asks `LandingRules`; the default below is
// plan section 3's, and A1 installs its own with `setRule`.
//
// ImGui-free. The dock trees and the drawing are the shell's (M2).

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace avgen::ui::shell {

enum class WorkspaceId : std::uint8_t { Home, Overview, Create, Inspect, Edit, Render, Advanced, Setup, Perform };

// What the one shared viewport is for in a workspace (plan section 3's table).
enum class ViewportRole : std::uint8_t {
    None,          // no 3D canvas (Home, Overview)
    Secondary,     // a pausable preview tile (Create)
    Primary,       // the canvas (Inspect, Edit, Advanced)
    Framed,        // the output frame, always Full (Render)
    OutputPreview, // a downscaled copy of the live target (Perform)
};

// A Page is a place that is not in the switcher: it is reached from a menu or the palette (Show setup).
enum class WorkspaceKind : std::uint8_t { State, Workspace, Page, Mode };

struct WorkspaceDef {
    WorkspaceId id;
    std::string_view key;       // "overview": the preferences key and the command id stem
    std::string_view label;     // "Overview": the switcher and the menus
    WorkspaceKind kind;
    ViewportRole viewport;
    std::string_view dockspace; // ImGui dockspace id, "ws/overview"; empty for Home
    int shortcutDigit;          // Cmd+<digit>, 0 for none
    int layoutVersion;          // bump to rebuild this workspace's default dock tree once
    std::string_view purpose;   // one line: the tooltip and the palette's description
    // The labelled empty state shown until the workspace's owner fills it (Phase B: A1, A2, A3, A5).
    std::string_view emptyTitle;
    std::string_view emptyBody;
    std::string_view owner;     // "A1": who fills it (for the registry test and the inventory)
};

// Every place, in switcher order: Home, the six workspaces, Show setup, Perform.
[[nodiscard]] std::span<const WorkspaceDef> workspaces();
[[nodiscard]] const WorkspaceDef& workspace(WorkspaceId id);
[[nodiscard]] const WorkspaceDef* findWorkspace(std::string_view key);

// The legacy panels a workspace hosts (`editorPanels()` ids). Only Advanced hosts legacy panels in Phase B; a new
// panel and a legacy panel for the same domain must never share a workspace (tests/unit/test_ui_shell.cpp).
[[nodiscard]] std::span<const std::string_view> legacyPanelsIn(WorkspaceId id);

// Whether a workspace can be entered now, and why not.
struct WorkspaceContext {
    bool projectOpen = false;
    bool showActive = false;
    bool performanceMode = false; // Show setup is not entered inside a show made by performance mode
    bool manualOnly = false;      // agents off (Settings): Create leaves the bar
};
struct WorkspaceAvailability {
    bool visible = true;
    bool enabled = true;
    std::string reason;
};
[[nodiscard]] WorkspaceAvailability workspaceAvailability(WorkspaceId id, const WorkspaceContext& ctx);

// ---- landing (A1's rules; the hook is the shell's) ----

enum class LandingEvent : std::uint8_t { NewProject, OpenedExisting, ReturnedFromPerform, ProjectClosed };

struct LandingContext {
    LandingEvent event = LandingEvent::OpenedExisting;
    bool manualOnly = false;
    std::optional<WorkspaceId> lastForProject; // preferences: the workspace this project was left in
    std::optional<WorkspaceId> leftForPerform; // where the person was when they entered Perform
};

// A rule returns the workspace to land in, or nullopt to use the default.
using LandingRule = std::function<std::optional<WorkspaceId>(const LandingContext&)>;

// Plan section 3: a new project lands in Create (Edit in manual-only mode); an existing one in its last workspace,
// else Overview; returning from Perform lands where the person left; closing goes Home.
[[nodiscard]] WorkspaceId defaultLanding(const LandingContext& ctx);

class LandingRules {
public:
    void setRule(LandingRule rule) { rule_ = std::move(rule); }
    [[nodiscard]] WorkspaceId land(const LandingContext& ctx) const;

private:
    LandingRule rule_;
};

} // namespace avgen::ui::shell
