#include "ui/shell/workspaces.hpp"

#include "ui/editor_layout.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace avgen::ui::shell {

namespace {

constexpr std::array<WorkspaceDef, 8> kWorkspaces = {{
    {WorkspaceId::Home, "home", "Home", WorkspaceKind::State, ViewportRole::None, "", 0, 1,
     "Start or reopen a project", "No project open", "Create a project or open one.", "A1"},
    {WorkspaceId::Overview, "overview", "Overview", WorkspaceKind::Workspace, ViewportRole::None, "ws/overview", 1, 1,
     "What this project is, what needs attention, the latest results", "Overview",
     "The project's status, its latest results and the next actions appear here.", "A1"},
    {WorkspaceId::Create, "create", "Create", WorkspaceKind::Workspace, ViewportRole::Secondary, "ws/create", 2, 1,
     "Ask for changes, review iterations and results, write notes", "Create",
     "Requests, iterations, results and notes appear here.", "A2"},
    // Layout version 2: Edit's panels came into Inspect, so this tree has a new dockspace id and every saved Inspect
    // layout is rebuilt once (a window the old tree never held would otherwise float). Version 3: a wider inspector,
    // in which a value's whole name fits.
    {WorkspaceId::Inspect, "inspect", "Inspect", WorkspaceKind::Workspace, ViewportRole::Primary, "ws/inspect-3", 3, 3,
     "Look at the scene and change it: the outline, the inspector, layers, assets, stems, problems and history", "Inspect",
     "The scene outline, the inspector and the project's assets appear here.", "A3"},
    {WorkspaceId::Render, "render", "Render", WorkspaceKind::Workspace, ViewportRole::Framed, "ws/render", 4, 1,
     "Output settings, the jobs list and the project's outputs", "Render",
     "Output settings, one jobs list and the project's outputs appear here.", "A5"},
    {WorkspaceId::Advanced, "advanced", "Advanced", WorkspaceKind::Workspace, ViewportRole::Primary, "ws/advanced", 5,
     1, "Every panel: world building, sequencing, graph, MIDI and diagnostics", "Advanced",
     "Every panel.", "A4"},
    {WorkspaceId::Setup, "setup", "Show setup", WorkspaceKind::Page, ViewportRole::None, "ws/setup", 0, 1,
     "Devices, outputs, projection, live quality and the set list for a show", "Show setup",
     "Devices, outputs and shares, the projection, live quality and the set list.", "A5"},
    {WorkspaceId::Perform, "perform", "Perform", WorkspaceKind::Mode, ViewportRole::OutputPreview, "ws/perform", 0, 1,
     "Run a show: performance mode, the set list and the monitor", "Perform",
     "Performance mode, the output preview, the set list and the monitor.", "A5"},
}};

std::vector<std::string_view> advancedPanels() {
    std::vector<std::string_view> out;
    for (const EditorPanel& p : editorPanels()) {
        out.push_back(p.id);
    }
    return out;
}

} // namespace

std::span<const WorkspaceDef> workspaces() { return kWorkspaces; }

const WorkspaceDef& workspace(WorkspaceId id) {
    for (const WorkspaceDef& w : kWorkspaces) {
        if (w.id == id) {
            return w;
        }
    }
    return kWorkspaces.front();
}

const WorkspaceDef* findWorkspace(std::string_view key) {
    for (const WorkspaceDef& w : kWorkspaces) {
        if (w.key == key) {
            return &w;
        }
    }
    return nullptr;
}

std::span<const std::string_view> legacyPanelsIn(WorkspaceId id) {
    static const std::vector<std::string_view> advanced = advancedPanels();
    if (id == WorkspaceId::Advanced) {
        return advanced;
    }
    return {};
}

WorkspaceAvailability workspaceAvailability(WorkspaceId id, const WorkspaceContext& ctx) {
    WorkspaceAvailability a;
    switch (id) {
    case WorkspaceId::Home:
        a.visible = false; // never in the switcher: it is where Studio is when nothing is open
        a.enabled = !ctx.projectOpen;
        if (ctx.projectOpen) {
            a.reason = "Close the project to return Home";
        }
        return a;
    case WorkspaceId::Setup:
        // Gated like Inspect: a project, and never inside performance mode (Perform is left on purpose first). A running
        // show (an output, say) does not close the page: closing that output is done here.
        a.visible = false; // a page, not a switcher segment
        a.enabled = ctx.projectOpen && !ctx.performanceMode;
        a.reason = !ctx.projectOpen ? "Open a project first" : ctx.performanceMode ? "Leave Perform first" : "";
        return a;
    case WorkspaceId::Perform:
        a.enabled = ctx.projectOpen;
        a.reason = ctx.projectOpen ? "" : "Open a project first";
        return a;
    case WorkspaceId::Create:
        a.visible = !ctx.manualOnly;
        break;
    case WorkspaceId::Advanced:
        // Its panels write the engine directly and bypass every gate, so during a show it is closed (plan 12.2).
        if (ctx.showActive && ctx.projectOpen) {
            a.enabled = false;
            a.reason = "Not during a show: the Advanced panels bypass the live rules";
            return a;
        }
        break;
    default:
        break;
    }
    if (!ctx.projectOpen) {
        a.enabled = false;
        a.reason = "Open a project first";
    }
    return a;
}

WorkspaceId defaultLanding(const LandingContext& ctx) {
    switch (ctx.event) {
    case LandingEvent::NewProject: return ctx.manualOnly ? WorkspaceId::Inspect : WorkspaceId::Create;
    case LandingEvent::OpenedExisting: {
        if (ctx.lastForProject && workspace(*ctx.lastForProject).kind == WorkspaceKind::Workspace &&
            !(ctx.manualOnly && *ctx.lastForProject == WorkspaceId::Create)) {
            return *ctx.lastForProject;
        }
        return WorkspaceId::Overview;
    }
    case LandingEvent::ReturnedFromPerform:
        return ctx.leftForPerform && (workspace(*ctx.leftForPerform).kind == WorkspaceKind::Workspace ||
                                      workspace(*ctx.leftForPerform).kind == WorkspaceKind::Page)
                   ? *ctx.leftForPerform
                   : WorkspaceId::Overview;
    case LandingEvent::ProjectClosed: return WorkspaceId::Home;
    }
    return WorkspaceId::Overview;
}

WorkspaceId LandingRules::land(const LandingContext& ctx) const {
    if (rule_) {
        if (const auto chosen = rule_(ctx)) {
            return *chosen;
        }
    }
    return defaultLanding(ctx);
}

} // namespace avgen::ui::shell
