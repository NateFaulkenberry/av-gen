#pragma once

// Studio's project surfaces, drawn with Dear ImGui (ADR-2275): Home, the New-project sheet, the questions the flows
// ask, the Open-failed and failure sheets, the banners, the Opening overlay and Overview. Placeholders in look: they
// use plain ImGui and the existing theme until the shell's kit (A4, M2) lands, then they are reskinned. Everything
// they show and decide comes from ProjectController (and the pure models it builds); these functions only draw and
// forward clicks.

#include "ui/studio/home_model.hpp"
#include "ui/studio/project_controller.hpp"

#include <array>
#include <optional>
#include <filesystem>
#include <functional>
#include <string>

namespace avgen::ui::studio {

// What only the host can do for the surfaces: native dialogs (asynchronous, an empty path on cancel), Finder, the
// clipboard, Settings.
struct SurfaceHost {
    std::function<void(std::function<void(std::string)>)> pickProjectFile;
    std::function<void(std::function<void(std::string)>)> pickAudioFile;
    std::function<void(std::function<void(std::string)>)> pickImportFile;
    std::function<void(const std::filesystem::path&)> revealInFinder;
    std::function<void(const std::string&)> copyText;
    std::function<void()> openSettings;
    std::function<void()> openHelp;
};

// The surfaces' own state between frames: sheet buffers, the Home filter.
struct SurfaceState {
    ExampleFilter filter = ExampleFilter::All;
    bool newSheet = false;
    std::array<char, 128> name{};
    std::array<char, 1024> description{};
    int start = 0; // StartingPoint
    std::size_t example = 0;
    std::string music;
    std::string sheetError;
    bool copySheet = false; // Save a copy: the name for the copy
    std::array<char, 128> copyName{};
    bool saveAsSheet = false;
    bool requestedOverview = false;
};

// Draws whatever applies this frame. `menuBarHeight`: the main menu bar the body sits under.
void drawProjectSurfaces(ProjectController& controller, StudioStore& store, SurfaceState& ui, const SurfaceHost& host,
                         float menuBarHeight);

// Opens the New-project sheet (File > New Project, Home, Cmd+N), optionally starting from an example.
void openNewProjectSheet(SurfaceState& ui, std::optional<std::size_t> example = std::nullopt);

} // namespace avgen::ui::studio
