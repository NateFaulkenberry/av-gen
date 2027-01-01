// Names where there is little room: a docked group's tabs, a value's name beside its slider, a page's row of buttons, Help in
// a side panel, and a colour's field. Real ImGui layout and mouse, no window and no GPU.

#include "rendering/ui_page.hpp"
#include "ui/help_panel.hpp"
#include "ui/kit/dock_tabs.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/property_row.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/widgets.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <string>

using namespace avgen;
using namespace avgen::ui;
using Catch::Approx;

namespace {

void wholeScreen(const char* name, float width, const std::function<void()>& inside) {
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(width, ImGui::GetIO().DisplaySize.y));
    ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
    inside();
    ImGui::End();
}

float wide(const char* words) { return ImGui::CalcTextSize(words, nullptr, true).x; }

} // namespace

TEST_CASE("Tabs that do not fit are in the menu, and the open one is whole", "[ui][tabs]") {
    const std::vector<kit::TabNeed> tabs{{70.0f, 48.0f}, {112.0f, 90.0f}, {116.0f, 94.0f}, {63.0f, 41.0f}, {87.0f, 65.0f}};
    SECTION("room for all") {
        const kit::TabFit fit = kit::fitTabs(tabs, 1, 500.0f, 20.0f, 4.0f);
        CHECK(fit.widths.empty());
        CHECK_FALSE(fit.menu);
    }
    SECTION("room without the other tabs' close marks") {
        const kit::TabFit fit = kit::fitTabs(tabs, 1, 400.0f, 20.0f, 4.0f);
        CHECK_FALSE(fit.menu);
        CHECK(fit.widths == std::vector<float>{48.0f, 112.0f, 94.0f, 41.0f, 65.0f});
    }
    SECTION("a side panel") {
        for (int open = 0; open < 5; ++open) {
            const kit::TabFit fit = kit::fitTabs(tabs, open, 273.0f, 20.0f, 4.0f);
            INFO("open " << open);
            CHECK(fit.menu);
            CHECK(fit.widths[static_cast<std::size_t>(open)] >= tabs[static_cast<std::size_t>(open)].withClose);
            float all = 20.0f + 4.0f * 4.0f;
            for (std::size_t i = 0; i < 5; ++i) {
                CHECK((fit.widths[i] == 0.0f || fit.widths[i] >= tabs[i].alone));
                all += std::max(1.0f, fit.widths[i]);
            }
            CHECK(all <= 273.0f);
            CHECK(all > 272.0f); // the bar is full: nothing but one gap before the menu
        }
    }
}

TEST_CASE("A docked group in a side panel cuts no tab and covers none", "[ui][tabs][input]") {
    static constexpr std::array<const char*, 5> kPanels = {"World", "Composition", "Performance", "Help", "Director"};
    testui::Page page(ImVec2(316.0f, 500.0f));
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    ImGuiID dock = 0;
    const char* focus = nullptr;
    page.body = [&] {
        wholeScreen("host", 316.0f, [&] {
            dock = ImGui::GetID("dock");
            kit::dockSpace(dock, ImVec2(0.0f, 0.0f), 0);
        });
        for (const char* name : kPanels) {
            ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
            bool open = true;
            ImGui::Begin(name, &open);
            ImGui::End();
        }
        if (focus != nullptr) {
            ImGui::SetWindowFocus(focus);
            focus = nullptr;
        }
    };
    page.frames(6);
    const auto check = [&](const char* open) {
        ImGuiDockNode* node = ImGui::DockBuilderGetNode(dock);
        REQUIRE(node != nullptr);
        REQUIRE(node->TabBar != nullptr);
        INFO(open << " is open");
        CHECK_FALSE(node->TabBar->ScrollButtonEnabled); // no arrows
        bool seen = false;
        for (const ImGuiTabItem& tab : node->TabBar->Tabs) {
            const std::string name = tab.Window->Name;
            INFO(name << " is " << tab.Width << " wide");
            const bool isOpen = tab.ID == node->TabBar->SelectedTabId;
            if (tab.Width > 1.0f || isOpen) {
                const float close = isOpen ? ImGui::GetFontSize() : 0.0f;
                CHECK(tab.Width >= wide(name.c_str()) + close + 2.0f * ImGui::GetStyle().FramePadding.x);
                CHECK(tab.Offset + tab.Width <= node->TabBar->BarRect.GetWidth() + 0.5f);
            }
            seen = seen || (isOpen && name == open);
        }
        CHECK(seen);
    };
    for (const char* name : kPanels) {
        focus = name;
        page.frames(4);
        check(name);
    }
    // The last tab ends a gap before the menu's button, which ends a gap before the close mark.
    focus = "Director";
    page.frames(4);
    {
        const ImGuiDockNode* node = ImGui::DockBuilderGetNode(dock);
        const ImGuiStyle& s = ImGui::GetStyle();
        const float side = ImGui::GetFontSize();
        const ImGuiTabItem& last = node->TabBar->Tabs.back();
        REQUIRE(last.ID == node->TabBar->SelectedTabId);
        REQUIRE(node->HasWindowMenuButton);
        REQUIRE(node->HasCloseButton);
        const float closeMark = node->Pos.x + node->Size.x - s.WindowBorderSize - s.FramePadding.x - side;
        const float menu = closeMark - s.ItemInnerSpacing.x - side;
        CHECK(node->TabBar->BarRect.Min.x + last.Offset + last.Width == Approx(menu - s.ItemInnerSpacing.x).margin(1.01));
    }
    // Every panel is in the menu at the end, those with no tab to press too.
    focus = "World";
    page.frames(4);
    ImGuiDockNode* node = ImGui::DockBuilderGetNode(dock);
    REQUIRE(node->HasWindowMenuButton);
    const ImGuiStyle& style = ImGui::GetStyle();
    const float side = ImGui::GetFontSize();
    page.click(ImVec2(node->Pos.x + node->Size.x - style.WindowBorderSize - style.FramePadding.x - (node->HasCloseButton ? side + style.ItemInnerSpacing.x : 0.0f) - side * 0.5f,
                      node->Pos.y + style.FramePadding.y + side * 0.5f));
    for (const char* name : kPanels) {
        CHECK(page.shows(name));
    }
    page.click("Director", 0);
    page.frames(4);
    check("Director");
}

TEST_CASE("Whichever tab is open and however wide the group is, a panel with no tab to press is in the menu", "[ui][tabs][input]") {
    static constexpr std::array<const char*, 5> kPanels = {"World", "Composition", "Performance", "Help", "Director"};
    for (const float width : {230.0f, 304.0f, 360.0f, 420.0f, 480.0f, 700.0f}) {
        testui::Page page(ImVec2(width, 500.0f));
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        ImGuiID dock = 0;
        const char* focus = nullptr;
        page.body = [&] {
            wholeScreen("host", width, [&] {
                dock = ImGui::GetID("dock");
                kit::dockSpace(dock, ImVec2(0.0f, 0.0f), 0);
            });
            for (const char* name : kPanels) {
                ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
                bool open = true;
                ImGui::Begin(name, &open);
                ImGui::End();
            }
            if (focus != nullptr) {
                ImGui::SetWindowFocus(focus);
                focus = nullptr;
            }
        };
        page.frames(6);
        for (const char* open : kPanels) {
            INFO(open << " is open, " << width << " wide");
            focus = open;
            page.frames(4);
            const ImGuiDockNode* node = ImGui::DockBuilderGetNode(dock);
            REQUIRE(node != nullptr);
            REQUIRE(node->TabBar->Tabs.Size == 5);
            const bool hidden = std::ranges::any_of(node->TabBar->Tabs, [](const ImGuiTabItem& tab) { return tab.Width <= 1.0f; });
            REQUIRE(node->HasWindowMenuButton == hidden);
            if (!hidden) {
                continue;
            }
            const ImGuiStyle& style = ImGui::GetStyle();
            const float side = ImGui::GetFontSize();
            page.click(ImVec2(node->Pos.x + node->Size.x - style.WindowBorderSize - style.FramePadding.x - side - style.ItemInnerSpacing.x - side * 0.5f,
                              node->Pos.y + style.FramePadding.y + side * 0.5f));
            for (const char* name : kPanels) {
                INFO(name);
                CHECK(page.find(name, 0, true, true) != nullptr);
            }
            page.key(ImGuiKey_Escape);
        }
    }
}

TEST_CASE("A value's whole name stands beside its slider in the inspector of a laptop", "[ui][inspector]") {
    testui::Page page(ImVec2(1440.0f, 900.0f));
    page.body = [&] { wholeScreen("w", 400.0f, [] {}); };
    page.frames(2);
    // The inspector's rows in a window 1440 wide: 0.36 of what the outline leaves, without its edges and its scroll bar.
    const kit::RowColumns c = kit::rowColumns(1440.0f * 0.8f * 0.36f - 28.0f);
    REQUIRE_FALSE(c.stacked);
    const float indent = 46.0f; // a row in a group in a section
    for (const char* name : {"Fog takes sky from", "Fog height falloff", "Fog height curve", "Fog upper density", "Fog shadow strength", "Shadow strength",
                             "Contact shadows", "Fastest view swing", "Horizon density", "Fog march distance", "Fog follows terrain"}) {
        INFO(name << " is " << wide(name) << " wide, of " << c.labelEnd - indent);
        CHECK(wide(name) <= c.labelEnd - indent);
    }
    CHECK(c.controlEnd - c.controlX >= 100.0f); // and the slider can still be used
}

TEST_CASE("A row of page buttons has fewer on a line when a word would touch its edge", "[ui][kit]") {
    static constexpr kit::Segment kPages[] = {{"List"}, {"Values"}, {"States"}, {"Direction"}, {"Scenarios"}, {"Macros"}, {"Debug"}};
    for (const float width : {230.0f, 275.0f, 340.0f, 420.0f}) {
        testui::Page page(ImVec2(600.0f, 300.0f));
        page.body = [&] {
            wholeScreen("w", 600.0f, [&] {
                ImGui::SetNextItemWidth(width);
                (void)kit::segmented("pages", kPages, 7, 0, 4);
            });
        };
        page.frames(3);
        for (const kit::Segment& s : kPages) {
            const e2e::Item* item = page.find(s.label, 0, true, true);
            INFO(s.label << " at " << width);
            REQUIRE(item != nullptr);
            CHECK(item->rect.x1 - item->rect.x0 >= wide(s.label) + 15.0f);
        }
    }
}

TEST_CASE("Help in a side panel shows its topics or an article, each at the panel's whole width", "[ui][help][input]") {
    ::setenv("AVGEN_HELP_DIR", AVGEN_SOURCE_DIR "/docs/help", 1);
    HelpPanel help;
    testui::Page page(ImVec2(900.0f, 800.0f));
    float width = 300.0f;
    page.body = [&] { wholeScreen("w", width, [&] { help.draw(); }); };
    page.frames(3);
    REQUIRE_FALSE(help.database().empty());
    CHECK(page.shows("Getting Started"));
    CHECK(page.shows("Troubleshooting"));
    CHECK_FALSE(page.shows("..."));
    CHECK_FALSE(page.shows("AV Gen Help"));
    help.open("start/welcome");
    page.frames(3);
    CHECK_FALSE(page.shows("Troubleshooting\n"));
    CHECK(page.find("Topics") != nullptr);
    CHECK(page.find("Getting Started") == nullptr);
    page.click("Topics");
    CHECK(page.find("Getting Started") != nullptr);
    width = 900.0f; // both, and no button to turn from one to the other
    page.frames(3);
    CHECK(page.find("Topics") == nullptr);
    CHECK(page.find("Getting Started") != nullptr);
    ::unsetenv("AVGEN_HELP_DIR");
}

TEST_CASE("Three numbers under a colour's name are a colour", "[ui][inspector]") {
    CHECK(kit::isColourValue("color", "scene/fogColor", 3));
    CHECK(kit::isColourValue("vec3", "lights/key/color", 3));
    CHECK(kit::isColourValue("vec3", "nodes/orb/material/emissiveColor", 3));
    CHECK(kit::isColourValue("vec3", "post/halation/tint", 3));
    CHECK_FALSE(kit::isColourValue("vec3", "lights/key/position", 3));
    CHECK_FALSE(kit::isColourValue("float", "lights/key/tint", 1)); // one number: a white balance
    CHECK_FALSE(kit::isColourValue("vec3", "colorGrid/position", 3)); // the last name says what it is
}

TEST_CASE("A colour has its digits and its square, and keeps how bright it is", "[ui][kit][input]") {
    testui::Page page(ImVec2(600.0f, 500.0f));
    std::array<float, 3> light{1.0f, 0.8f, 0.5f};
    float width = 116.0f; // an inspector's control
    page.body = [&] {
        wholeScreen("w", 600.0f, [&] {
            ImGui::SetNextItemWidth(width);
            (void)kit::colour("##v", light.data(), false, 16.0f);
        });
    };
    page.frames(3);
    CHECK(page.shows("#FFCC80"));
    light = {2.0f, 1.6f, 1.0f}; // twice as bright as the digits can say
    width = 200.0f;
    page.frames(3);
    CHECK(page.shows("#FFCC80"));
    CHECK(page.shows("x2"));
    // Digits typed over it change its hue, not how bright it is.
    page.clickField("##Text");
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Super, true);
    page.key(ImGuiKey_A);
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Super, false);
    page.type("#00FF00");
    page.key(ImGuiKey_Enter);
    CHECK(light[0] == Approx(0.0f).margin(0.01));
    CHECK(light[1] == Approx(2.0f).margin(0.01));
    CHECK(light[2] == Approx(0.0f).margin(0.01));
}
