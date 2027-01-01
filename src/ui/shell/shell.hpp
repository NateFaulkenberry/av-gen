#pragma once

// The Studio shell (ADR-2293; plan sections 3 and 6, A4 section 4.4): the menu bar built from the command registry,
// the project bar with the workspace switcher, the status bar from engine facts, one dock tree per workspace kept
// alive, toasts and the notification centre, the one app-modal policy, and Go to Anything.
//
//   [menus: File Edit Camera View Help]                                                    (the macOS-style menu bar)
//   [Tide Garden ●     Overview Create Inspect Render Advanced     usage  account  Go to... ⌘K  SHOW · output  Perform|v]
//   [ workspace body: that workspace's own dock tree ]
//   [Unsaved changes   SHOW · output   GPU lock: held   Jobs 2 · rendering 34%   Claude working: ...   01:23.40        bell  info]
//
// Every word on the bars comes from the store (status_logic.hpp). The shell owns no project state and makes no engine
// call of its own: a workspace switch is the store's, and everything else is a command.

#include "ui/kit/kit_logic.hpp"
#include "ui/shell/account_menu_logic.hpp"
#include "ui/shell/usage_meter_logic.hpp"
#include "ui/shell/commands.hpp"
#include "ui/shell/palette_logic.hpp"
#include "ui/shell/status_logic.hpp"
#include "ui/shell/workspaces.hpp"
#include "ui/studio/store.hpp"

#include <imgui.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::shell {

// The frame's measured numbers (what the footer's performance mark opens).
struct FrameFacts {
    float fps = 0.0f;
    double frameMs = 0.0;
    double cpuMs = 0.0;
    double gpuMs = -1.0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t sceneWidth = 0;
    std::uint32_t sceneHeight = 0;
    std::uint32_t draws = 0;
    std::uint32_t triangles = 0;
    std::string adapter;
    std::string playhead;   // in the transport bar's format
    bool playing = false;
    std::string message;    // the legacy status line's latest message, if any
    bool pausedForSpeed = false; // the world is not drawn while a speed measurement runs
    std::string playingLine; // ADR-3342: what is being played is kept apart, or what that just left behind
    bool saving = false;    // the person's save is being written
};

// A banner across the top of the workspace area (A1's: example, read-only, scratch, degraded). The shell lays the
// strip out between the project bar and the workspace, so a banner pushes the workspace down and never covers it.
struct ShellBanner {
    enum class Tone : std::uint8_t { Info, Warning };
    Tone tone = Tone::Info;
    std::string text;
    struct Action {
        std::string label;
        std::function<void()> run;
    };
    std::vector<Action> actions;
};

// What the shell needs from its host each frame.
struct ShellHost {
    studio::StudioStore* store = nullptr;
    CommandRegistry* commands = nullptr;
    GateContext gates;
    // Lists drawn inside a menu after a section (File: Open Recent, Examples, Engineering Labs).
    std::function<void(std::string_view menu, int section)> menuExtension;
    // The Advanced workspace's body: the legacy panels and the canvas, docked into `dockspace`.
    std::function<void(ImGuiID dockspace, bool rebuildLayout)> drawAdvanced;
    // A new workspace's body, docked into its own tree (A2's Create, then A1, A3 and A5's). Returns false when that
    // workspace has no body in this build, and the shell draws its labelled empty state instead.
    std::function<bool(WorkspaceId id, ImGuiID dockspace, bool rebuildLayout)> drawWorkspace;
    // The Settings window's body (Settings..., Cmd+,): drawn by the shell in a window of its own over any workspace.
    std::function<void()> drawSettings;
    // Palette sources the shell does not own.
    std::vector<std::filesystem::path> recentProjects;
    std::vector<HelpTopic> helpTopics;
    std::function<void(const std::filesystem::path&)> openRecent;
    std::function<void(const std::string& topic)> openHelp;
    // ADR-2368: Inspect's finder for Go to's @ nodes and # assets. `find` is told the query every frame the palette
    // shows one (the finder debounces); `found` is what it has; `choose` acts on a chosen row (select the node or open
    // the asset, in Inspect). Unset: the @ and # rows say they need a project.
    std::function<void(char prefix, const std::string& text)> find;
    std::function<PaletteFound()> found;
    std::function<void(const PaletteItem&)> choose;
    // C1: a status item's click opens a legacy panel by id ("Edit") in the Advanced workspace the shell just entered.
    std::function<void(std::string_view panel)> revealPanel;
    AssetRootFacts assets; // unknown until the engine reports them
    // The banners to show this frame, in order (empty: no strip, and the workspace takes the space).
    std::vector<ShellBanner> banners;
    // ADR-3413: a copy of the project is being made for sharing: the status bar's item and what a click opens. Empty: none.
    std::string exporting;
    std::function<void()> openExporting;
    // ADR-2298: the Claude account menu on the project bar (not shown: nothing drawn).
    AccountMenu accountMenu;
    // C0.3: the active account's usage, beside the account menu (not shown: nothing drawn).
    UsageMeter usageMeter;
    std::chrono::steady_clock::time_point now{};
};

class StudioShell {
public:
    // The whole shell for one frame, inside an ImGui frame. Returns the dock node the current workspace's body uses.
    void draw(ShellHost& host, const FrameFacts& frame);

    // Keyboard: the chord resolved against the registry and run when its gate allows. True when the shell consumed the
    // key (a command ran, or a modified chord matched a gated command).
    bool dispatch(ShellHost& host, const KeyChord& chord, const FocusState& focus);

    void openPalette() { paletteWanted_ = true; }
    // Opens it with a query already typed (a capture photographs "@elder" this way).
    void openPalette(std::string query) {
        paletteWanted_ = true;
        paletteInitial_ = std::move(query);
    }
    // ADR-2661: Settings opened while a dialog is up (a sheet's link to it) is nested over that dialog, so it is on top
    // and usable; otherwise it is the shell's own window.
    void openSettings() {
        settingsOpen_ = true;
        settingsOverModal_ = modals_.any();
    }
    void closeSettings() { settingsOpen_ = false; }
    void toggleNotifications() { notificationsOpen_ = !notificationsOpen_; }
    // Opens the project bar's account menu on the next frame (a capture photographs it this way).
    void openAccountMenu() { accountMenuWanted_ = true; }
    void openViewMenu() { menuWanted_ = "View"; } // --capture-ui-open view-menu: the View menu, open
    // --capture-ui-open menu:<name>: that menu-bar menu, open on the next frame.
    void openMenu(std::string name) { menuWanted_ = std::move(name); }
    // --capture-ui-open notifications: the notification centre, open.
    void openNotifications() { notificationsOpen_ = true; }
    // ADR-2450: draws the status bar's agent tooltip without a pointer over it (a capture photographs it this way).
    void showAgentTip() { agentTipForced_ = true; }
    void hideAgentTip() { agentTipForced_ = false; } // ADR-2520: the demo shows it for one capture, then lets it go
    void resetWorkspace() { resetWanted_ = true; }
    [[nodiscard]] kit::ModalPolicy& modals() { return modals_; }
    // The Advanced dock tree is rebuilt on its next frame (View > Restore Default Layout).
    void rebuildAdvancedLayout() { rebuildAdvanced_ = true; }

    // Landing (plan section 3): A1 installs its rule here. `pendingLanding` overrides it once, for the next project
    // to open (the command line's `--workspace`).
    LandingRules landing;
    std::optional<WorkspaceId> pendingLanding;
    // ADR-2522: a landing decided after the project has already landed goes there now. A new project with music
    // becomes current at project.create and its flow ends a step later, after the music import: by then the shell has
    // landed it by the rule (Overview), and a pending landing would wait for the next project instead.
    void landCreated(studio::StudioStore& store, WorkspaceId id) {
        if (!firstFrame_ && store.session.projectOpen() && store.session.generation == landedGeneration_) {
            (void)store.setWorkspace(id);
            pendingLanding.reset();
        } else {
            pendingLanding = id;
        }
    }

private:
    void drawMenuBar(ShellHost& host);
    void drawProjectBar(ShellHost& host);
    void drawStatusBar(ShellHost& host, const FrameFacts& frame);
    void drawBannerStrip(ShellHost& host);
    void drawAccountMenu(ShellHost& host);
    void drawUsageMeter(const UsageMeter& meter);
    void drawWorkspaces(ShellHost& host);
    void drawToasts(ShellHost& host);
    void drawNotificationCentre(ShellHost& host);
    void drawPalette(ShellHost& host);
    void drawSettings(ShellHost& host);
    void switchTo(ShellHost& host, WorkspaceId id);
    void openStatusTarget(ShellHost& host, const StatusTarget& target);

    kit::ModalPolicy modals_;
    bool paletteWanted_ = false;
    bool paletteOpen_ = false;
    std::string paletteQuery_;
    std::string paletteInitial_;
    int paletteCursor_ = 0;
    bool notificationsOpen_ = false;
    float bellRight_ = 0.0f; // where the bell ended when it was last drawn: the list of notifications ends there
    bool accountMenuWanted_ = false;
    std::string menuWanted_;
    bool agentTipForced_ = false;
    bool settingsOpen_ = false;
    bool settingsOverModal_ = false;
    bool resetWanted_ = false;
    bool rebuildAdvanced_ = false;
    bool firstFrame_ = true;
    std::uint64_t landedGeneration_ = 0;
};

} // namespace avgen::ui::shell
