// One line parts panels, columns and bars, wherever it is drawn, dark and light (the owner, 1 Jan 2027). The top bar and the
// footer are in test_ui_shell_bars.cpp, Render's columns in test_ui_sized_columns.cpp. No window, no GPU.

#include "rendering/ui_lines.hpp"
#include "rendering/ui_page.hpp"
#include "ui/kit/dock_tabs.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"

using namespace avgen;
using namespace avgen::ui;

namespace {

constexpr app::AppearanceTheme kThemes[] = {app::AppearanceTheme::Dark, app::AppearanceTheme::Light};

void screen(const char* name) {
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking);
    ImGui::PopStyleVar(2);
}

// Three groups: one at the left, and at the right one over another, which is of fixed size when `fixed`, as Inspect's play
// controls are under the picture.
struct Docked {
    testui::Page page{ImVec2(900.0f, 600.0f)};
    ImGuiID dock = 0;
    ImVec4 inMenus;

    Docked(app::AppearanceTheme theme, bool fixed) {
        applyTheme(theme);
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        page.body = [this, fixed] {
            screen("Host");
            if (dock == 0) {
                dock = ImGui::GetID("dock");
                ImGui::DockBuilderAddNode(dock, ImGuiDockNodeFlags_DockSpace);
                ImGui::DockBuilderSetNodeSize(dock, ImVec2(900.0f, 600.0f));
                ImGuiID right = 0;
                ImGuiID left = 0;
                ImGuiID bottom = 0;
                ImGui::DockBuilderSplitNode(dock, ImGuiDir_Left, 0.4f, &left, &right);
                ImGui::DockBuilderSplitNode(right, ImGuiDir_Down, 0.4f, &bottom, &right);
                if (fixed) {
                    ImGui::DockBuilderGetNode(bottom)->SetLocalFlags(ImGuiDockNodeFlags_NoResize);
                }
                ImGui::DockBuilderDockWindow("Left", left);
                ImGui::DockBuilderDockWindow("Right", right);
                ImGui::DockBuilderDockWindow("Under", bottom);
                ImGui::DockBuilderFinish(dock);
            }
            (void)kit::dockSpace(dock, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_None);
            inMenus = ImGui::GetStyleColorVec4(ImGuiCol_Separator);
            ImGui::End();
            for (const char* name : {"Left", "Right", "Under"}) {
                ImGui::Begin(name);
                ImGui::End();
            }
        };
        page.frames(4);
    }
};

} // namespace

TEST_CASE("Docked panels are parted by the divider, and a menu's lines keep their own color", "[ui][dividers]") {
    for (const bool fixed : {false, true}) {
        for (const app::AppearanceTheme theme : kThemes) {
            CAPTURE(fixed, theme == app::AppearanceTheme::Light);
            Docked d(theme, fixed);
            const testui::Dividers seen = testui::dividers(nullptr, palette().divider);
            CHECK(seen.upright.size() == 1);
            CHECK(seen.across.size() == 1);
            CHECK(ImGui::ColorConvertFloat4ToU32(d.inMenus) == palette().border);
        }
    }
}

TEST_CASE("The groups of a floating window are parted by the divider too", "[ui][dividers]") {
    for (const app::AppearanceTheme theme : kThemes) {
        CAPTURE(theme == app::AppearanceTheme::Light);
        testui::Page page(ImVec2(900.0f, 600.0f));
        applyTheme(theme);
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        ImGuiID group = 0;
        page.body = [&] {
            kit::floatingDividers();
            if (group == 0) {
                group = ImGui::DockBuilderAddNode(0, ImGuiDockNodeFlags_None);
                ImGui::DockBuilderSetNodePos(group, ImVec2(50.0f, 50.0f));
                ImGui::DockBuilderSetNodeSize(group, ImVec2(700.0f, 400.0f));
                ImGuiID right = 0;
                ImGuiID left = 0;
                ImGui::DockBuilderSplitNode(group, ImGuiDir_Left, 0.4f, &left, &right);
                ImGui::DockBuilderDockWindow("Left", left);
                ImGui::DockBuilderDockWindow("Right", right);
                ImGui::DockBuilderFinish(group);
            }
            for (const char* name : {"Left", "Right"}) {
                ImGui::Begin(name);
                ImGui::End();
            }
        };
        page.frames(6);
        CHECK(testui::dividers(nullptr, palette().divider).upright.size() == 1);
    }
}

TEST_CASE("The line between the picture and the play controls is the divider's in every pixel", "[ui][dividers][gpu]") {
    for (const app::AppearanceTheme theme : kThemes) {
        const bool light = theme == app::AppearanceTheme::Light;
        CAPTURE(light);
        Docked d(theme, true);
        const ImGuiWindow* under = ImGui::FindWindowByName("Under");
        REQUIRE(under != nullptr);
        REQUIRE(under->DockNode != nullptr);
        const auto top = static_cast<std::uint32_t>(under->DockNode->Pos.y) * 2; // the picture is twice the points
        const auto left = static_cast<std::uint32_t>(under->DockNode->Pos.x) * 2;
        d.page.look.open(light);
        d.page.frames(3);
        const auto picture = d.page.look.pixels();
        const kit::Rgba want = (light ? kit::lightTokens() : kit::darkTokens()).divider;
        const auto is = [&](std::uint32_t x, std::uint32_t y) {
            const std::uint8_t* p = &picture.rgba[(static_cast<std::size_t>(y) * picture.width + x) * 4];
            return std::abs(p[0] - want.r) <= 1 && std::abs(p[1] - want.g) <= 1 && std::abs(p[2] - want.b) <= 1;
        };
        int right = 0;
        int spill = 0;
        int all = 0;
        for (std::uint32_t x = left + 4; x < picture.width - 4; ++x, ++all) {
            right += is(x, top - 1) && is(x, top - 2) ? 1 : 0;
            spill += is(x, top - 3) || is(x, top) ? 1 : 0;
        }
        CHECK(right == all);
        CHECK(spill == 0);
    }
}

TEST_CASE("A page's heading and a pop-up's heading end in the divider", "[ui][dividers]") {
    for (const app::AppearanceTheme theme : kThemes) {
        CAPTURE(theme == app::AppearanceTheme::Light);
        testui::Page page(ImVec2(900.0f, 600.0f));
        applyTheme(theme);
        bool popup = false;
        page.body = [&] {
            screen("Page");
            if (popup) {
                (void)kit::windowHeader("Settings");
                ImGui::TextUnformatted("Words"); // a heading stands over something
            } else {
                (void)kit::pageBar("##bar", "Render", "Nothing is rendering");
            }
            ImGui::End();
        };
        for (const bool which : {false, true}) {
            popup = which;
            CAPTURE(popup);
            page.frames(3);
            const testui::Dividers seen = testui::dividers(nullptr, palette().divider);
            CHECK(seen.across.size() == 1);
            CHECK(seen.upright.empty());
        }
    }
}

TEST_CASE("The divider is quiet: hardly more than a card's outline, and far less than a field's border", "[ui][dividers]") {
    for (const kit::PaletteTokens& t : {kit::darkTokens(), kit::lightTokens()}) {
        for (const kit::Rgba beside : {t.panel, t.ground, t.topBar}) {
            CHECK(kit::contrast(t.divider, beside) <= kit::contrast(t.line, beside) * 1.1);
            CHECK(kit::contrast(t.divider, beside) < kit::contrast(t.border, beside) * 0.8);
        }
        CHECK(kit::contrast(t.divider, t.panel) >= 1.15);
        CHECK(t.divider.a == 255);
    }
}
