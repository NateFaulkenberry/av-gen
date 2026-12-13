// ADR-2291: the visual system's tokens, with no ImGui context. Every colour pair the UI draws reaches its contrast in
// both themes; the metrics give a 19 pt control and a 23 pt row; and no new literal colour bypasses the theme (the
// allowlist only shrinks).

#include "ui/kit/tokens.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>

using namespace avgen::ui::kit;
using Catch::Matchers::WithinAbs;

TEST_CASE("Every colour pair in use reaches its contrast, dark and light", "[ui][kit][contrast]") {
    for (const auto& [name, tokens] : {std::pair{"dark", darkTokens()}, std::pair{"light", lightTokens()}}) {
        for (const ContrastRule& r : contrastRules(tokens)) {
            INFO(name << ": " << r.what << " is " << contrast(r.fg, r.bg) << ":1, needs " << r.minimum << ":1");
            CHECK(contrast(r.fg, r.bg) >= r.minimum);
        }
    }
    // The contrast function itself: black on white is 21:1, a colour on itself 1:1.
    CHECK_THAT(contrast(Rgba{0, 0, 0}, Rgba{255, 255, 255}), WithinAbs(21.0, 1e-9));
    CHECK_THAT(contrast(Rgba{90, 90, 90}, Rgba{90, 90, 90}), WithinAbs(1.0, 1e-9));
}

TEST_CASE("The live role is the only red fill, and no other role is red", "[ui][kit][contrast]") {
    const PaletteTokens p = darkTokens();
    CHECK(p.live.r > 2 * p.live.g);
    for (const Rgba other : {p.accent, p.draft, p.agent, p.dirty, p.held, p.waiting, p.focus, p.selected}) {
        CHECK_FALSE((other.r > 2 * other.g && other.r > 2 * other.b)); // `error` is a text colour, not a fill
    }
}

TEST_CASE("The metrics: Inter 13, a 19 pt control, a 23 pt row, square panels", "[ui][kit][metrics]") {
    const Metrics& m = metrics();
    CHECK(m.fontUi == 13.0f);
    CHECK(m.fontMono == 13.0f); // ADR-2663: 12 sat 1.14 pt off Inter 13's baseline on a shared line
    // ADR-2663: four type sizes, no others.
    CHECK(m.fontCaption == 11.0f);
    CHECK(m.fontTitle == 16.0f);
    CHECK(m.gapSection > m.gapGroup);
    CHECK(m.dialogButtonMinWidth >= 80.0f);
    CHECK(m.controlHeight() == 19.0f);
    CHECK(m.rowPitch() == 23.0f);
    CHECK(m.radiusPanel == 0.0f);
    CHECK(m.radiusFrame == 2.0f);
    CHECK(m.radiusPopup == 3.0f);
    CHECK(m.minWindowWidth == 1280.0f);
    CHECK(m.minWindowHeight == 720.0f);
    // Spacing sits on the 4 pt grid.
    for (const float v : {m.itemSpacingX, m.itemSpacingY, m.windowPadX, m.windowPadY, m.projectBarHeight,
                          m.statusBarHeight, m.gapGroup, m.gapSection, m.inset, m.dialogPadX, m.dialogPadY,
                          m.dialogButtonMinWidth, m.dialogButtonPadX, m.formLabelColumn}) {
        CHECK(std::fmod(v, m.grid) == 0.0f);
    }
}

namespace {
std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}
} // namespace

TEST_CASE("No new literal colour bypasses the theme: the allowlist only shrinks", "[ui][kit][lint]") {
    // Literal colours counted per file on 2026-11-27 (ui/114-shell M2). A file not listed must have none. When a count
    // goes DOWN, lower it here; it may never go up. Phase G takes every row to zero. theme.cpp and theme.hpp are where
    // colours become ImGui values, and kit/tokens.cpp is where they are defined.
    const std::map<std::string, int> allowed = {
        {"control_panel.cpp", 52}, {"graph_editor.cpp", 30},
        {"help_panel.cpp", 1},      {"show_setup_sections.cpp", 13},
        {"sequence_panel.cpp", 18}, {"settings_panel.cpp", 4}, {"transport_bar.cpp", 2},
        {"viewport_overlay.cpp", 41}, {"world_builder_panel.cpp", 4}, {"world_edit_panel.cpp", 28},
        {"world_panel.cpp", 3},
    };
    const std::regex literal(R"(IM_COL32\(|ImVec4\(-?[0-9.]+f?, *-?[0-9.]+f?, *-?[0-9.]+f?, *-?[0-9.]+f?\))");
    const std::filesystem::path root = std::filesystem::path(AVGEN_SOURCE_DIR) / "src" / "ui";
    int files = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(root)) {
        const std::string ext = e.path().extension().string();
        if (!e.is_regular_file() || (ext != ".cpp" && ext != ".hpp")) {
            continue;
        }
        const std::string name = e.path().filename().string();
        if (name == "theme.cpp" || name == "theme.hpp" || name == "tokens.cpp") {
            continue;
        }
        ++files;
        const std::string text = readFile(e.path());
        const int count = static_cast<int>(
            std::distance(std::sregex_iterator(text.begin(), text.end(), literal), std::sregex_iterator()));
        const auto it = allowed.find(name);
        const int limit = it == allowed.end() ? 0 : it->second;
        INFO(std::filesystem::relative(e.path(), root).string() << " has " << count << " literal colour(s); allowed "
                                                                 << limit << ". Use a ui::palette() role instead.");
        CHECK(count <= limit);
    }
    CHECK(files > 50); // the tree was actually read
}

TEST_CASE("No new SmallButton in a Studio surface: the allowlist only shrinks", "[ui][kit][lint][adr2663]") {
    // ADR-2663: a 13 pt SmallButton beside 19 pt controls reads as misaligned (polish audit R4). The Studio surfaces use
    // full-height buttons; a dense list row may still use a small one until its own pass. Counted 2026-12-13 after the
    // polish pass. When a count goes DOWN, lower it here; it may never go up, and a file not listed has none.
    const std::map<std::string, int> allowed = {
        {"create_workspace.cpp", 5}, {"edit_timeline_tab.cpp", 1}, {"modulation_tab.cpp", 9},
        {"edit_workspace.cpp", 1},   {"edit_inspector.cpp", 7},    {"notes_panel.cpp", 15},
        {"show_setup_workspace.cpp", 1}, {"perform_workspace.cpp", 3}, {"inspect_workspace.cpp", 3},
        {"draft_controls.cpp", 6},   {"property_row.cpp", 1},
    };
    const std::filesystem::path root = std::filesystem::path(AVGEN_SOURCE_DIR) / "src" / "ui";
    int files = 0;
    for (const char* dir : {"workspace", "shell", "inspect", "studio", "draft", "kit"}) {
        for (const auto& e : std::filesystem::directory_iterator(root / dir)) {
            if (!e.is_regular_file() || e.path().extension() != ".cpp") {
                continue;
            }
            ++files;
            const std::string text = readFile(e.path());
            int count = 0;
            for (std::size_t at = text.find("ImGui::SmallButton("); at != std::string::npos;
                 at = text.find("ImGui::SmallButton(", at + 1)) {
                ++count;
            }
            const std::string name = e.path().filename().string();
            const auto it = allowed.find(name);
            INFO(name << " has " << count << " SmallButton(s); allowed " << (it == allowed.end() ? 0 : it->second));
            CHECK(count <= (it == allowed.end() ? 0 : it->second));
        }
    }
    CHECK(files > 20);
}
