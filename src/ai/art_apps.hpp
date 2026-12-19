#pragma once

// The art agent's sister applications, as one availability set (ADR-3091).
//
// Each application the art agent can drive (Blender, Houdini, and later Substance 3D Designer and Painter) reports the
// same shape: whether it can run now, why not in words a person can act on, its version, whether a run needs a window
// Studio owns, and what this installation and licence can do (`capabilities`). The art agent's role text, its preloaded
// skills and the tools it is offered are all made from one `ArtApps`, so they cannot disagree: an application that is
// missing or unlicensed is simply not offered, and the agent falls back to another.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

// A run that needs a window opens one Studio owns, closed when the run ends and never opened during a show. Blender and
// Houdini need none.
enum class AppWindow : std::uint8_t { None, StudioOwned };

struct AppStatus {
    std::string app;   // "blender", "houdini"
    std::string title; // "Blender", "Houdini"
    bool available = false;
    std::string reason; // empty when available
    // When a missing install is the person's choice rather than a fault (an optional application never installed), the
    // reason is not shown in Settings.
    bool installed = false;
    std::string version;
    AppWindow window = AppWindow::None;
    // Runs on the GPU outside shows. False: CPU only, the GPU denied (Blender by rule, Houdini by the sandbox).
    bool needsGpu = false;
    // Localhost ports the sandbox opens for the application's licence service (Houdini: hserver's 1714).
    std::vector<int> licencePorts;
    // What this installation can do. Houdini: {"licence": "apprentice"|"indie"|...|"unknown", "gltfExport": bool,
    // "objExport": bool, "watermarkedRenders": bool}.
    nlohmann::json capabilities = nlohmann::json::object();
    [[nodiscard]] nlohmann::json toJson() const;
    bool operator==(const AppStatus&) const = default;
};

// The name a person knows an application by: "blender" is "Blender", "designer" is "Substance 3D Designer". An unknown
// name is returned as it is.
[[nodiscard]] std::string artAppTitle(std::string_view app);

struct ArtApps {
    std::vector<AppStatus> apps; // in the order the role text names them
    [[nodiscard]] const AppStatus* find(std::string_view app) const;
    [[nodiscard]] bool available(std::string_view app) const;
    [[nodiscard]] bool any() const;
    // Shorthand for tests and callers that only know Blender: {blender: available}.
    [[nodiscard]] static ArtApps blenderOnly(bool available);
    bool operator==(const ArtApps&) const = default;
};

} // namespace avgen::ai
