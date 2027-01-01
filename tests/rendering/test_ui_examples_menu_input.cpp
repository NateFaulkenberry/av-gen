// File > Examples and Test Scenes, hovered row by row with REAL ImGui mouse input, through the real menu bar path
// (`StudioShell::draw` -> the registry's File commands -> `ControlPanel::drawMenuExtension`).
//
// Why this exists: hovering "Glowmere Density - Medium" in File > Examples > Offline showed ImGui's "2 visible items with
// conflicting ID!" and a red box round the row. A conflict is the hovered id submitted twice in one frame; here the
// whole Examples list was submitted twice, because the File commands were not in section order.
#include "rendering/imgui_errors.hpp"
#include "ui/control_panel.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/shell/commands.hpp"
#include "ui/shell/shell.hpp"
#include "ui/studio/store.hpp"
#include "ui/theme.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <filesystem>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::ui;

namespace {

struct MenuRig {
    MenuRig() {
        ctx = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 800.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.ConfigDebugHighlightIdConflicts = true;
        kit::loadFonts();
        REQUIRE(shell::registerStudioCommands(commands).has_value());
        // What the application adds after the table (application.cpp): Close Project belongs to section 0 and Import
        // into Project to section 2, but both are registered after Settings, in section 3.
        shell::Command close;
        close.id = "file.close_project";
        close.label = "Close Project";
        close.category = close.menu = "File";
        close.section = 0;
        close.run = [] {};
        REQUIRE(commands.add(close).has_value());
        shell::Command import;
        import.id = "file.import";
        import.label = "Import into Project...";
        import.category = import.menu = "File";
        import.section = 2;
        import.run = [] {};
        REQUIRE(commands.add(import).has_value());
        panel = std::make_unique<ControlPanel>(store);
        host.store = &store;
        host.commands = &commands;
        host.menuExtension = [this](std::string_view menu, int section) {
            extensionCalls += (menu == "File" && section == 0) ? 1 : 0;
            panel->drawMenuExtension(menu, section);
        };
    }
    ~MenuRig() { ImGui::DestroyContext(ctx); }

    void frame() {
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        if (logging) {
            ImGui::LogToBuffer();
        }
        shell.draw(host, shell::FrameFacts{});
        if (logging) {
            drawn = ImGui::GetCurrentContext()->LogBuffer.c_str();
            ImGui::LogFinish();
        }
        ImGui::Render();
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            } else if (t->Status == ImTextureStatus_WantDestroy) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_Destroyed);
            }
        }
        ImGuiContext& g = *ImGui::GetCurrentContext();
        if (g.HoveredIdPreviousFrameItemCount > 1) {
            ++conflicts;
        }
    }
    // Every word one frame draws, menus included.
    std::string wordsDrawn() {
        logging = true;
        frame();
        logging = false;
        return drawn;
    }
    void move(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        frame();
    }
    void click(ImVec2 p) {
        move(p);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
    }
    ImGuiWindow* topPopup() {
        ImGuiContext& g = *ImGui::GetCurrentContext();
        return g.OpenPopupStack.empty() ? nullptr : g.OpenPopupStack.back().Window;
    }
    // Moves the pointer down the middle of the open popup, one row's step at a time, and returns the labels of the rows
    // it hovered (an item the pointer rested on).
    std::vector<ImGuiID> sweep(ImGuiWindow* w) {
        std::vector<ImGuiID> seen;
        ImGuiContext& g = *ImGui::GetCurrentContext();
        for (float y = w->Pos.y + 2.0f; y < w->Pos.y + w->Size.y; y += 3.0f) {
            move(ImVec2(w->Pos.x + w->Size.x * 0.5f, y));
            if (g.HoveredId != 0 && (seen.empty() || seen.back() != g.HoveredId)) {
                seen.push_back(g.HoveredId);
            }
        }
        return seen;
    }
    // Hover item `label` of popup `w` until its submenu is open.
    bool openSubmenu(ImGuiWindow* w, const char* label) {
        const ImGuiID id = w->GetID(label);
        ImGuiContext& g = *ImGui::GetCurrentContext();
        for (float y = w->Pos.y + 2.0f; y < w->Pos.y + w->Size.y; y += 3.0f) {
            move(ImVec2(w->Pos.x + 24.0f, y));
            if (g.HoveredId == id) {
                for (int i = 0; i < 20; ++i) {
                    frame();
                }
                return topPopup() != w;
            }
        }
        return false;
    }

    ImGuiContext* ctx = nullptr;
    studio::StudioStore store;
    shell::CommandRegistry commands;
    shell::StudioShell shell;
    shell::ShellHost host;
    std::unique_ptr<ControlPanel> panel;
    int extensionCalls = 0;
    int conflicts = 0;
    bool logging = false;
    std::string drawn;
};

} // namespace

TEST_CASE("The File menu offers no bundled examples or test scenes, and hovering its rows raises no ID conflict",
          "[ui][menu][examplesmenu]") {
    MenuRig rig;
    for (int i = 0; i < 3; ++i) {
        rig.frame();
    }
    ImGuiWindow* bar = ImGui::FindWindowByName("##MainMenuBar");
    REQUIRE(bar != nullptr);
    // The menu bar's first menu is File: the first thing the pointer rests on.
    bool onFile = false;
    for (float x = 2.0f; x < 300.0f && !onFile; x += 4.0f) {
        rig.move(ImVec2(x, bar->Size.y * 0.5f));
        onFile = ImGui::GetCurrentContext()->HoveredId != 0;
    }
    REQUIRE(onFile);
    ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    rig.frame();
    ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    rig.frame();
    ImGuiWindow* fileMenu = rig.topPopup();
    REQUIRE(fileMenu != nullptr);

    // The lists in the File menu are drawn once per frame, wherever the File commands' sections fall.
    rig.extensionCalls = 0;
    rig.frame();
    CHECK(rig.extensionCalls == 1);

    const std::string words = rig.wordsDrawn();
    INFO(words);
    CHECK(words.find("Open") != std::string::npos);
    CHECK(words.find("xample") == std::string::npos);
    CHECK(words.find("Test Scenes") == std::string::npos);
    CHECK(rig.sweep(fileMenu).size() > 3);
    CHECK(rig.conflicts == 0);
}

TEST_CASE("File > Exit is the last row of the File menu, and a click on it asks to quit once", "[ui][menu][exitmenu]") {
    MenuRig rig;
    int exits = 0;
    for (const char* id : {"studio.settings", "file.exit"}) {
        if (rig.commands.find(id) != nullptr) {
            rig.commands.rebind(id, [&exits, last = std::string(id) == "file.exit"] { exits += last ? 1 : 100; });
        }
    }
    for (int i = 0; i < 3; ++i) {
        rig.frame();
    }
    ImGuiWindow* bar = ImGui::FindWindowByName("##MainMenuBar");
    REQUIRE(bar != nullptr);
    bool onFile = false;
    float x = 2.0f;
    for (; x < 300.0f && !onFile; x += 4.0f) {
        rig.move(ImVec2(x, bar->Size.y * 0.5f));
        onFile = ImGui::GetCurrentContext()->HoveredId != 0;
    }
    REQUIRE(onFile);
    rig.click(ImVec2(x, bar->Size.y * 0.5f));
    for (int i = 0; i < 3; ++i) {
        rig.frame();
    }
    ImGuiWindow* menu = rig.topPopup();
    REQUIRE(menu != nullptr);
    // The bottom row, whatever it is: Settings... would count 100.
    rig.click(ImVec2(menu->Pos.x + 24.0f,
                     menu->Pos.y + menu->Size.y - menu->WindowPadding.y - ImGui::GetTextLineHeight() * 0.5f));
    CHECK(exits == 1);
    for (int i = 0; i < 3; ++i) {
        rig.frame();
    }
    CHECK(exits == 1);
}
