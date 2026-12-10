// ADR-2398 (G-1, G-7): a retired panel leaves nothing behind. The symbols and files of the panels the overhaul made
// redundant (AI Assistant, Assets, the docked Settings, Live) are searched for in the source tree; a hit is a shim, a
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
                             "src/app/asset_browser.hpp", "tests/unit/test_asset_browser.cpp", "src/ui/live_panel.cpp"}) {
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
        // ADR-2464 (G-5): the Live panel. Perform (performer controls, monitor, set list) and Show setup replace it.
        std::string("draw") + "Live(",        std::string("live_") + "panel.cpp",   std::string("liveScene") + "Current",
        std::string("onLive") + "Scene",      std::string("liveScene") + "Families", std::string("panel(\"") + "Live\"",
        std::string("slot(\"") + "Live\")",
        std::string("gatedDuring") + "Show",  std::string("liveOverlay") + "(",     std::string("liveTier") + "Why(",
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
