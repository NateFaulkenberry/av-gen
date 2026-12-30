#include "ui/shell/command_table.hpp"

#include "api/version.hpp"
#include "ui/editor_layout.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/shell/workspaces.hpp"

namespace avgen::ui::shell {

namespace {

struct Row {
    const char* id;
    const char* label;
    const char* menu;
    int section;
    std::vector<const char*> keys;
    bool liveSafe = false;
    const char* help = "";
};

Command make(const Row& r) {
    Command c;
    c.id = r.id;
    c.label = r.label;
    c.menu = r.menu;
    c.category = r.menu[0] != '\0' ? r.menu : "Studio";
    c.section = r.section;
    for (const char* k : r.keys) {
        c.keys.push_back(*KeyChord::parse(k)); // the table's spellings are checked by a test
    }
    c.liveSafe = r.liveSafe;
    c.help = r.help;
    return c;
}

} // namespace

std::string workspaceCommandId(std::string_view key) { return "workspace." + std::string(key); }
std::string panelCommandId(std::string_view panelId) { return "view.panel." + std::string(panelId); }

std::vector<Command> studioCommands() {
    std::vector<Command> out;
    const auto add = [&out](const Row& r) { out.push_back(make(r)); };

    // ---- File ----
    add({cmd::kNewProject, "New Project", "File", 0, {"Cmd+N"}, false, "start a new project"});
    add({cmd::kOpenProject, "Open Project...", "File", 0, {"Cmd+O"}, false, "open a project file"});
    // (Open Recent, Examples and Engineering Labs are lists, drawn in this section by their owner.)
    add({cmd::kSaveProject, "Save Project", "File", 1, {"Cmd+S"}, false,
         "save to the project's file; Save As when it has none"});
    add({cmd::kSaveProjectAs, "Save Project As...", "File", 1, {"Cmd+Shift+S"}, false, "save a copy at a new path"});
    add({cmd::kExportProject, "Export for Sharing...", "File", 1, {}, false, "a copy of the project with the files it uses"});
    add({"file.open_audio", "Open Audio...", "File", 2, {}, false, "load a music file into this project"});
    add({"file.open_scene", "Open Scene (glTF)...", "File", 2, {}, false, "open a glTF scene"});
    add({"file.open_environment", "Open Environment (HDR)...", "File", 2, {}, false, "an HDR environment map"});
    add({"file.add_background_shader", "Add Background Shader...", "File", 2, {}, false, ""});
    add({"file.add_post_shader", "Add Post Shader...", "File", 2, {}, false, ""});
    add({"file.orb_scene", "Built-in Orb Scene", "File", 2, {}, false, ""});
    add({"file.save_scene_as", "Save Scene As...", "File", 2, {}, false, ""});
    add({"file.auto_director_settings", "Auto-Director Settings...", "File", 3, {}, false, ""});
    add({cmd::kSettings, "Settings...", "File", 3, {"Cmd+,"}, false,
         "appearance, rendering, Claude and Gemini"});
    add({cmd::kExit, "Exit", "File", 4, {}, false, "close AV Gen; asks first when there are unsaved changes"});

    // ---- Edit (labels come from the edit system: "Undo Move 3 objects") ----
    add({cmd::kUndo, "Undo", "Edit", 0, {"Cmd+Z"}, false, "take back the last edit, whoever made it"});
    add({cmd::kRedo, "Redo", "Edit", 0, {"Cmd+Shift+Z", "Cmd+Y"}, false, ""});
    add({"edit.cut", "Cut", "Edit", 1, {"Cmd+X"}, false, ""});
    add({"edit.copy", "Copy", "Edit", 1, {"Cmd+C"}, false, ""});
    add({"edit.paste", "Paste", "Edit", 1, {"Cmd+V"}, false, ""});
    add({"edit.duplicate", "Duplicate", "Edit", 1, {"Cmd+D"}, false, ""});
    add({"edit.delete", "Delete", "Edit", 1, {"Delete"}, false, ""});
    add({"edit.select_all", "Select All", "Edit", 2, {"Cmd+A"}, false, ""});
    add({"edit.select_none", "Select None", "Edit", 2, {"Cmd+Shift+A"}, false, ""});

    // ---- Camera ----
    add({"camera.enable_director", "Enable Auto-director", "Camera", 0, {}, false, ""});
    add({"camera.disable_director", "Disable Auto-director", "Camera", 0, {}, false, ""});
    add({"camera.resume_director", "Resume Director", "Camera", 0, {}, false, ""});
    add({"camera.add_camera", "Add Camera at the Viewpoint", "Camera", 1, {}, false, "a new camera where the viewport looks"});
    add({"camera.discard_cut", "Discard Director's Cut...", "Camera", 1, {}, false,
         "delete the director's cut; Resume Director cannot bring it back"});

    // ---- View: the workspaces, Go to Anything, Perform, notifications ----
    for (const WorkspaceDef& w : workspaces()) {
        if (w.kind != WorkspaceKind::Workspace) {
            continue;
        }
        Command c;
        c.id = workspaceCommandId(w.key);
        c.label = std::string(w.label);
        c.menu = "View";
        c.category = "Workspace";
        c.section = 0;
        c.keys = {*KeyChord::parse("Cmd+" + std::to_string(w.shortcutDigit))};
        c.liveSafe = w.id != WorkspaceId::Advanced;
        c.help = std::string(w.purpose);
        out.push_back(std::move(c));
    }
    add({cmd::kPerform, "Perform", "View", 1, {"Cmd+Shift+L"}, true, "enter performance mode"});
    add({cmd::kRecord, "Record / Stop Recording", "View", 1, {"Cmd+Shift+R"}, true, "record the performance as a take, in Perform"});
    // Live-safe: it only opens the page, which is where a projection or an output is closed, and the page holds back what
    // a show may not change. Inside a show it is still refused ("Leave Perform first", the gate the application binds).
    add({cmd::kShowSetup, "Show Setup...", "View", 1, {}, true, "devices, outputs, projection, live quality and the set list"});
    add({cmd::kGoTo, "Go to Anything...", "View", 2, {"Cmd+K"}, true,
         "commands, workspaces, recent projects and help"});
    add({cmd::kNotifications, "Notifications", "View", 2, {}, true, "everything Studio has told you"});
    add({cmd::kResetWorkspace, "Reset This Workspace", "View", 2, {}, false, "rebuild this workspace's layout"});
    // The legacy panels, under View in the Advanced workspace (generated from the panel registry).
    for (const EditorPanel& p : editorPanels()) {
        Command c;
        c.id = panelCommandId(p.id);
        c.label = std::string(p.label);
        c.menu = "View";
        c.category = "Advanced panel";
        c.section = 3;
        c.help = std::string(p.hint);
        c.whyItStays = std::string(p.whyItStays); // G-2: the reason it is still an Advanced panel
        out.push_back(std::move(c));
    }
    add({"view.restore_layout", "Restore Default Layout", "View", 4, {}, false,
         "rebuild the Advanced dock tree and reopen its default panels"});
    add({"view.save_layout", "Save Layout Now", "View", 4, {}, true, ""});
    // ADR-3012: the Sequence panel's picked group (or the group of its selected track) folds or unfolds; the panel's
    // menus show the key beside Collapse and Expand.
    add({cmd::kToggleTimelineGroup, "Fold or Unfold Timeline Group", "View", 4, {"Cmd+Shift+F"}, false,
         "fold or unfold the Sequence panel's group"});
    add({cmd::kRevealTimelineTrack, "Reveal Selected Track", "View", 4, {}, false,
         "open the groups above the Sequence panel's selected track and scroll to it"});

    // ---- Help ----
    add({"help.contents", "Help Contents", "Help", 0, {}, true, "the documentation, from the beginning"});
    add({"help.how_it_works", "How AV Gen Works", "Help", 1, {}, true, ""});
    add({"help.interface", "The Interface", "Help", 1, {}, true, ""});
    add({"help.shortcuts", "Keyboard Shortcuts", "Help", 1, {}, true, "every key this build binds"});
    add({"help.modulation", "Modulation Recipes", "Help", 1, {}, true, ""});
    add({"help.troubleshooting", "Troubleshooting", "Help", 1, {}, true, ""});
    add({"help.performance", "Performance Guide", "Help", 1, {}, true, ""});

    // Not live-safe: their dialogs would cover a show.
    add({cmd::kWhatsNew, "What's New", "Help", 2, {}, false, "what changed in the last versions"});
    add({cmd::kAbout, "About AV Gen", "Help", 2, {}, false, "which version this is"});
    add({cmd::kCheckForUpdates, "Check for Updates...", "Help", 2, {}, false, "look for a newer AV Gen now"});
    add({cmd::kUpdateRestart, "Restart to Update", "Help", 2, {}, false, "install the newer version now and open this project again"});
    add({cmd::kUpdateFetch, "Download", "", 0, {}, false, "download the newer version"});
    add({cmd::kUpdatePage, "How to Install It", "", 0, {}, false, "the install page"});

    // Tools the gates read.
    for (Command& c : out) {
        if (c.id == cmd::kSaveProject) {
            c.tools = {session::tool::project_save};
            c.sayWhenRefused = true;
        } else if (c.id == cmd::kSaveProjectAs) {
            c.tools = {session::tool::project_save_as};
            c.sayWhenRefused = true;
        } else if (c.id == cmd::kOpenProject) {
            c.tools = {session::tool::project_open};
        } else if (c.id == cmd::kNewProject) {
            c.tools = {session::tool::project_create};
        } else if (c.id == cmd::kAbout) {
            c.labelFn = [] { return "About AV Gen " + api::version().engine; }; // the version, without opening it
        } else if (c.id == cmd::kUpdateRestart || c.id == cmd::kUpdateFetch || c.id == cmd::kUpdatePage) {
            c.gate = [] { return session::Gate{session::GateState::Hidden, "There is no newer version ready", {}}; }; // until there is one (initUpdates)
        }
    }
    return out;
}

Result<void> registerStudioCommands(CommandRegistry& registry) {
    for (Command& c : studioCommands()) {
        if (auto r = registry.add(std::move(c)); !r) {
            return r;
        }
    }
    return {};
}

help::RegisteredSurface helpSurface() {
    help::RegisteredSurface out;
    out.source = "src/ui/shell/command_table.cpp";
    for (const Command& c : studioCommands()) {
        if (!c.menu.empty()) {
            help::AppCommand a;
            a.label = c.label;
            a.menuPath = c.menu + " > " + c.label;
            a.shortcut = c.keysLabel();
            a.sourceRef = out.source + " (" + c.id + ")";
            out.commands.push_back(std::move(a));
        }
        for (const KeyChord& k : c.keys) {
            help::AppShortcut s;
            s.keys = k.label();
            s.action = c.id;
            s.sourceRef = out.source + " (" + c.id + ")";
            s.modified = (k.mods & (kModCmd | kModAlt | kModCtrl)) != 0;
            out.shortcuts.push_back(std::move(s));
        }
    }
    return out;
}

} // namespace avgen::ui::shell
