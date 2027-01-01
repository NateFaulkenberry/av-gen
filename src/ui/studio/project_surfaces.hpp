#pragma once

// Studio's project surfaces, drawn with Dear ImGui on the shell's kit (ADR-2275): Home (the no-project state), the
// New-project and Save-as sheets, the questions the flows ask, the Open-failed and failure sheets, the banners, the
// Opening overlay, and Overview (a workspace, docked into the shell's Overview dock tree). Everything they show and
// decide comes from ProjectController and the pure models it builds; these functions only draw and forward clicks.
// Sheets are app-modal through the shell's one ModalPolicy.

#include "ui/kit/image_cache.hpp"
#include "ui/kit/kit_logic.hpp"
#include "ui/kit/page_parts.hpp"
#include "ui/shell/shell.hpp"
#include "ui/shell/workspaces.hpp"
#include "ui/studio/export_model.hpp"
#include "ui/studio/home_model.hpp"
#include "ui/studio/overview_model.hpp"
#include "ui/studio/project_controller.hpp"

#include <imgui.h>

#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::studio {

// What only the host can do for the surfaces: native dialogs (asynchronous, an empty path on cancel), Finder, the
// clipboard, Settings, Help, and the shell's modal policy.
struct SurfaceHost {
    std::function<void(std::function<void(std::string)>)> pickProjectFile;
    std::function<void(std::function<void(std::vector<std::string>)>)> pickAudioFiles; // several at once
    std::function<void(std::function<void(std::string)>)> pickImportFile;
    // ADR-2660: the native folder chooser (New Project's and Save As's location), starting in the given folder.
    std::function<void(const std::filesystem::path&, std::function<void(std::string)>)> pickFolder;
    std::function<void(const std::filesystem::path&)> revealInFinder;
    std::function<void(const std::string&)> copyText;
    // ADR-3413: starts a copy of the open project at `target`; the error is why it could not start. `replace`: the person said
    // what is there may go.
    std::function<Result<void>(const std::filesystem::path& target, const app::exporting::Boxes& boxes, bool replace)> exportProject;
    std::function<void()> openSettings; // from inside a sheet it opens nested over the sheet (ADR-2661)
    std::function<void()> openHelp;
    std::function<void()> continueWithoutProject; // the shell's scratch mode: Advanced on the built-in scene
    // The open project's newest results, as the app already has them.
    std::function<OverviewResults()> results;
    std::function<void(const std::string& job)> openResult; // one of them, in Create's viewer
    kit::ImageCache* images = nullptr;                      // the small pictures; null: a plain mark
    kit::ImageCache* largeImages = nullptr;                 // ... and the newest one's
    // A project's picture on Home, made while it was open. Asked only for the cards in sight.
    std::function<kit::Picture(const std::filesystem::path& project)> projectPicture;
    kit::ModalPolicy* modals = nullptr;
};

// One of Overview's creative direction boxes between frames (ADR-3203). `buf` is what the person sees and types; the engine's
// text arrives through project.get_state, so the box takes it only while the person is not in it (their typing wins over an
// assistant's draft that lands meanwhile) and has nothing typed that is not committed yet. A change commits when the person
// leaves the box.
struct DirectionBox {
    std::array<char, 4001> buf{}; // 1000 characters of up to four bytes, and the end
    std::uint64_t project = 0;    // the project the buffer belongs to (`documentId`); another one reseeds it
    bool seeded = false;
    bool edited = false;          // typed into since the last commit
    bool wasActive = false;
    bool expecting = false;       // a commit is on its way: the old text must not come back over it
    std::string expect;
    double expectUntil = 0.0;
    int drawnFrame = -100;
};

// The surfaces' own state between frames: sheet buffers.
struct SurfaceState {
    std::array<DirectionBox, 5> direction;
    bool newSheet = false;
    std::array<char, 128> name{};
    std::array<char, 1024> description{};
    int start = 0; // StartingPoint
    // New Project's audio: every file chosen, and which one is the project's own track. `mainChosen` is set once the
    // person picks the main track themselves; until then the default rule follows the list.
    std::vector<std::string> audio;
    int mainAudio = 0;
    bool mainChosen = false;
    std::string sheetError;
    bool copySheet = false; // Save a copy: the name for the copy
    std::array<char, 128> copyName{};
    bool saveAsSheet = false;
    // ADR-2660: the folder the new project (or the copy) goes in, as the person chose it. Seeded from the controller's
    // suggestion each time a sheet opens; empty until chosen when there is none.
    std::filesystem::path location;
    bool locationSeeded = false;
    ExportModel exporting;     // Export for Sharing's sheet
    bool exportWanted = false; // the sheet of the export that is running
    bool focusName = false; // the name field takes the keyboard when a sheet opens
};

// The project banners (example, read-only, scratch, degraded) as rows for the shell's banner strip.
std::vector<shell::ShellBanner> projectBanners(ProjectController& controller, StudioStore& store, SurfaceState& ui);

// Home, the Opening overlay and the sheets: after the shell has drawn, every frame.
void drawProjectSurfaces(ProjectController& controller, StudioStore& store, SurfaceState& ui, const SurfaceHost& host);

// For the on-screen suite: what a box of the creative direction last said of itself ("Yours", "Draft", "Empty").
[[nodiscard]] std::string directionWord(const std::string& key);

// The shell's drawWorkspace hook for A1's workspaces (Overview). False when `id` is not one of them.
bool drawProjectWorkspace(ProjectController& controller, StudioStore& store, SurfaceState& ui, const SurfaceHost& host,
                          shell::WorkspaceId id, ImGuiID dockspace);

// Opens the New-project sheet (File > New Project, Home, Cmd+N).
void openNewProjectSheet(SurfaceState& ui);
// Opens the Save-as sheet (File > Save Project As, scratch work's Save).
void openSaveAsSheet(SurfaceState& ui, const std::string& suggestedName);

// Opens the Export for Sharing sheet for the open project (File > Export for Sharing).
void openExportSheet(SurfaceState& ui, ProjectController& controller, app::exporting::Used used);

} // namespace avgen::ui::studio
