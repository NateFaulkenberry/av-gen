#pragma once

// The Create workspace drawn headless, for the tests that click and type in its message box: real ImGui input, no window,
// no GPU (unless a picture is asked for), Claude Code played by the stand-in. The clipboard is never this computer's.

#include "ai/control_plane.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "assets/image.hpp"
#include "integration/fake_claude_rig.hpp"
#include "platform/pasteboard.hpp"
#include "rendering/imgui_errors.hpp"
#include "rendering/ui_picture.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <unistd.h>

namespace testui::create {

using namespace avgen;
namespace fs = std::filesystem;
namespace ws = avgen::ui::workspace;

struct FakePasteboard : platform::Pasteboard {
    platform::PasteboardContents contents;
    std::optional<platform::PasteboardPicture> bytes;
    int looks = 0;
    platform::PasteboardContents look() override {
        ++looks;
        return contents;
    }
    Result<platform::PasteboardPicture> picture() override {
        if (!bytes) {
            return fail("unreadable");
        }
        return *bytes;
    }
};

inline ui::session::SessionInfoView opened(const fs::path& folder) {
    ui::session::SessionInfoView v;
    v.project.state = "open";
    v.project.file = (folder / "project.json").string();
    v.project.folder = folder.string();
    v.project.writable = true;
    v.revisions = {1, 1, 1, false};
    v.apiLevel = 3;
    return v;
}

struct Studio {
    fake::Rig claude;
    fs::path root = fs::temp_directory_path() / fmt::format("avgen-chat-input-{}", ::getpid());
    fs::path project = root / "First.avgen";
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    ai::ControlPlane plane;
    ui::studio::StudioStore store;
    ui::shell::CommandRegistry commands;
    ws::CreateWorkspace create{"run-1"};
    FakePasteboard board;
    std::string clipboard; // ImGui's, in this test only
    ws::AgentAccess access;
    std::function<ws::AgentAccess()> accessNow;
    int imports = 0;
    int saves = 0;
    std::function<void()> saveCopy;
    ImGuiContext* ctx = nullptr;
    bool logging = false;
    std::string seen;
    testui::Picture look;

    explicit Studio(api::SessionOptions options = ai::studioSessionOptions()) : plane(engine, &jobs, std::move(options)) {
        fs::remove_all(root);
        fs::create_directories(project);
        root = fs::canonical(root);
        project = root / "First.avgen";
        ctx = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 900.0f);
        io.IniFilename = nullptr;
        io.ConfigMacOSXBehaviors = true; // Cmd is Cmd
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = &clipboard;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* words) {
            *static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) = words;
        };
        platform.Platform_GetClipboardTextFn = [](ImGuiContext*) {
            return static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData)->c_str();
        };
        REQUIRE(ui::kit::loadFonts());
        claude.apply(plane);
        plane.setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
        claude.script({fake::Turn{"Done."}, fake::Turn{"Done again."}});
        ui::shell::Command save;
        save.id = ui::shell::cmd::kSaveProjectAs;
        save.label = "Save Project As";
        save.category = "File";
        save.run = [this] {
            ++saves;
            if (saveCopy) {
                saveCopy();
            }
        };
        REQUIRE(commands.add(std::move(save)).has_value());
        create.plane = &plane;
        create.store = &store;
        create.commands = &commands;
        create.pasteboard = &board;
        create.agentAccess = [this] { return accessNow ? accessNow() : access; };
        create.importOutside = [this] { ++imports; };
        create.worldGeneration = [this] { return engine.projectGeneration(); };
        create.registerCommands();
        (void)store.applyInfo(opened(project));
        frames(6);
    }
    ~Studio() {
        plane.shutdown();
        look.close();
        ImGui::DestroyContext(ctx);
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Studio(const Studio&) = delete;
    Studio& operator=(const Studio&) = delete;

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        look.newFrame();
        ImGui::NewFrame();
        if (logging) {
            ImGui::LogToBuffer();
        }
        plane.pump();
        create.update();
        const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
        create.draw(dock, false);
        if (logging) {
            seen = ImGui::GetCurrentContext()->LogBuffer.c_str();
            ImGui::LogFinish();
        }
        ImGui::Render();
        if (look.isOpen()) {
            look.draw();
            return;
        }
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            } else if (t->Status == ImTextureStatus_WantDestroy) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_Destroyed);
            }
        }
    }
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            frame();
        }
    }
    bool shows(std::string_view part) {
        logging = true;
        frame();
        logging = false;
        return seen.find(part) != std::string::npos;
    }
    void press() {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frames(4);
    }
    // The pointer moved until an item called `label` is hovered. False: not drawn.
    bool over(const char* label, const char* row = nullptr) { // `row`: of the row with this id
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        for (float y = size.y - 4.0f; y > 0.0f; y -= 7.0f) {
            for (float x = 4.0f; x < size.x; x += 9.0f) {
                ImGui::GetIO().AddMousePosEvent(x, y);
                frame();
                const ImGuiContext& g = *ImGui::GetCurrentContext();
                if (g.HoveredId == 0) {
                    continue;
                }
                // A multi-line field is a window of its own, under its parent's id: any window's id of this name.
                for (ImGuiWindow* w : g.Windows) {
                    if (!w->WasActive) {
                        continue;
                    }
                    if (row != nullptr) {
                        if (g.HoveredId == ImHashStr(label, 0, w->GetID(row))) {
                            return true;
                        }
                        continue;
                    }
                    if (g.HoveredId == w->GetID(label)) {
                        return true;
                    }
                    for (int n = 0; n < 32; ++n) { // or one of a row of them, each under its number
                        if (g.HoveredId == ImHashStr(label, 0, w->GetID(n))) {
                            return true;
                        }
                    }
                }
            }
        }
        return false;
    }
    // False: not drawn, or disabled.
    bool click(const char* label, const char* row = nullptr) {
        if (!over(label, row) || ImGui::GetCurrentContext()->HoveredIdIsDisabled) {
            return false;
        }
        press();
        return true;
    }
    bool clickBox() { return click("##message"); }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frame();
        ImGui::GetIO().AddKeyEvent(k, false);
        frames(2);
    }
    void command(ImGuiKey k, int held = 1) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiMod_Super, true);
        io.AddKeyEvent(ImGuiKey_LeftSuper, true);
        frame();
        io.AddKeyEvent(k, true);
        frames(held);
        io.AddKeyEvent(k, false);
        io.AddKeyEvent(ImGuiKey_LeftSuper, false);
        io.AddKeyEvent(ImGuiMod_Super, false);
        frames(3);
    }
    void type(const char* text) {
        ImGui::GetIO().AddInputCharactersUTF8(text);
        frames(3);
    }
    bool sent() {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(40);
        while (plane.currentTask() != nullptr && !plane.currentTask()->finished() && std::chrono::steady_clock::now() < end) {
            frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return plane.currentTask() != nullptr && plane.currentTask()->finished();
    }
    std::vector<std::uint8_t> picture() {
        const fs::path file = root / "source.png";
        const std::vector<std::uint8_t> rgba(64 * 48 * 4, 180);
        REQUIRE(assets::writePng(file, 64, 48, rgba).has_value());
        std::ifstream in(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
};

} // namespace testui::create
