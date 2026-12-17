// ADR-2398 (G-1, G-7): a retired panel leaves nothing behind. The symbols and files of the panels the overhaul made
// redundant (AI Assistant, Assets, the docked Settings, Parameters, Environment, Lights, Control, Live, Render) are searched for in the source tree; a hit is a shim, a
// dead include or a caller that was missed. The needles are built from pieces so that this file does not find itself.

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {
std::string read(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}
} // namespace

TEST_CASE("The retired panels' files and symbols are gone from the tree", "[ui][layout][retired]") {
    const std::filesystem::path root = AVGEN_SOURCE_DIR;
    for (const char* gone : {"src/ui/ai_panel.cpp", "src/ui/ai_panel.hpp", "src/app/asset_browser.cpp",
                             "src/app/asset_browser.hpp", "tests/unit/test_asset_browser.cpp",
                             // ADR-2465 (G-3): Environment, Lights, and what only they used.
                             "src/ui/environment_panel.cpp", "src/ui/environment_panel.hpp", "src/ui/lights_panel.cpp",
                             "src/ui/lights_panel.hpp", "src/ui/lights_panel_logic.cpp", "src/ui/lights_panel_logic.hpp",
                             "tests/unit/test_lights_panel.cpp", "src/ui/live_panel.cpp",
                             // The Edit workspace folded into Inspect (ADR-2940): its class, its Modulation tab and their logic.
                             "src/ui/workspace/edit_workspace.cpp", "src/ui/workspace/edit_workspace.hpp",
                             "src/ui/workspace/edit_effects.cpp", "src/ui/workspace/edit_inspector.cpp",
                             "src/ui/workspace/modulation_tab.cpp", "src/ui/workspace/modulation_tab.hpp",
                             "src/ui/edit/modulation_logic.cpp", "src/ui/edit/modulation_logic.hpp",
                             "src/ui/edit/modulation_session.cpp", "src/ui/edit/modulation_session.hpp",
                             "tests/unit/test_ui_modulation.cpp"}) {
        INFO(gone);
        CHECK_FALSE(std::filesystem::exists(root / gone));
    }
    const std::vector<std::string> needles = {
        std::string("Ai") + "Panel",          std::string("ai_panel") + ".hpp",     std::string("Asset") + "Browser",
        std::string("asset_") + "browser",    std::string("drawAssets") + "Window", std::string("onRescan") + "Assets",
        std::string("onOpen") + "Asset(",     std::string("scan") + "Assets(",      std::string("filter") + "Assets(",
        std::string("panel_->") + "ai.",      std::string("slot(\"Set") + "tings\")",
        // ADR-2418 (F-12): the UI's interim show-tier table is gone; the catalogue's `liveShow` is the one source.
        std::string("live_") + "overlay",     std::string("kLiveTier") + "ByName", std::string("LiveTier") + "Row",
        // ADR-2465 (G-3): Parameters, Environment, Lights and Control. Edit's inspector, search and sections, the transport
        // strip, Modulation and the status bar replace them.
        std::string("ControlPanel::draw") + "Parameters", std::string("ControlPanel::draw") + "Response",
        std::string("ControlPanel::draw") + "Transport",  std::string("ControlPanel::draw") + "Performance(",
        std::string("drawEnvironment") + "Panel",         std::string("drawLights") + "Panel",
        std::string("environment_") + "panel.hpp",        std::string("lights_") + "panel",
        std::string("meterDetect") + "Note",              std::string("onUseAudio") + "Input",
        std::string("onStopAudio") + "Input",             std::string("panel(\"Param") + "eters\"",
        std::string("panel(\"Env") + "ironment\"",        std::string("panel(\"Li") + "ghts\"",
        std::string("panel(\"Con") + "trol\"",
        // ADR-2466 (G-4): the editor's pure path trace (Hybrid replaces it; `--pathtrace` stays).
        std::string("startPathTrace") + "FromUi",         std::string("drawPath") + "Trace",
        std::string("onStartPath") + "Trace",             std::string("onCancelPath") + "Trace",
        std::string("rendererChoice") + "_",              std::string("uiPath") + "Trace_",
        std::string("openAdvanced") + "Render",           std::string("OfflinePath") + "Trace",
        // ADR-2464 (G-5): the Live panel. Perform (performer controls, monitor, set list) and Show setup replace it.
        std::string("draw") + "Live(",        std::string("live_") + "panel.cpp",   std::string("liveScene") + "Current",
        std::string("onLive") + "Scene",      std::string("liveScene") + "Families", std::string("panel(\"") + "Live\"",
        std::string("slot(\"") + "Live\")",
        // ADR-2468 (G-4b): the Render panel and the scratch-copy render path. The Render workspace starts every render.
        std::string("startRender") + "FromUi",            std::string("drawRender") + "(",
        std::string("panel(\"Ren") + "der\"",             std::string("render-in") + "-app",
        std::string("renderIn") + "App",                  std::string("onEnqueue") + "Render",
        std::string("onRun") + "Queue",                   std::string("panelJob") + "Id_",
        std::string("servicePanel") + "Job",              std::string("writeRender") + "Source",
        std::string("legacyJob") + "Source",              std::string("uiRen") + "der_",
        std::string("onChooseRender") + "Output",         std::string("drawViewport") + "Suspension",
        std::string("gatedDuring") + "Show",  std::string("liveOverlay") + "(",     std::string("liveTier") + "Why(",
        // ADR-2483 (G-9): the Cameras and Auto-director panels, and what only they used. Edit's camera rig view, the outline's
        // Cameras menu, the Camera menu and the Direction rows replace them.
        std::string("draw") + "Cameras(",      std::string("drawFollow") + "Controls(", std::string("drawSong") + "Director(",
        std::string("drawAuto") + "Director(", std::string("panel(\"Came") + "ras\"",   std::string("panel(\"Auto-dir") + "ector\"",
        std::string("slot(\"Came") + "ras\")",  std::string("slot(\"Auto-dir") + "ector\")", std::string("onMove") + "Viewport",
        std::string("camera") + "Locked",      std::string("selected") + "Camera_",     std::string("rigSlider") + "Drag_",
        // ADR-2940: the Edit workspace folded into Inspect. No alias, no second home for its parts.
        std::string("Edit") + "Workspace",     std::string("WorkspaceId::") + "Edit",   std::string("\"ws/") + "edit\"",
        std::string("openIn") + "Edit",        std::string("press") + "Edit",           std::string("hostedIn") + "Edit",
        std::string("edit") + "Handoff",       std::string("Modulation") + "Tab",       std::string("modulation_") + "tab",
        std::string("edit_work") + "space.hpp", std::string("Workspace::") + "Edit",
        std::string("camera") + "Problem_",    std::string("director") + "Summary =",   std::string("panel_->select") + "Camera",
    };
    int files = 0;
    for (const char* dir : {"src", "tests", "tools"}) {
        for (const auto& e : std::filesystem::recursive_directory_iterator(root / dir)) {
            const std::string ext = e.path().extension().string();
            if (!e.is_regular_file() || (ext != ".cpp" && ext != ".hpp" && ext != ".txt" && ext != ".mm")) {
                continue;
            }
            if (e.path().filename() == "test_retired_panels.cpp") {
                continue; // it names the files it looks for
            }
            ++files;
            const std::string text = read(e.path());
            for (const std::string& needle : needles) {
                INFO(e.path().string() << " names " << needle);
                CHECK(text.find(needle) == std::string::npos);
            }
        }
    }
    CHECK(files > 500); // the tree was actually read
}
