// The top bar and the footer, with REAL ImGui mouse input through StudioShell::draw. No window, no GPU.
// `[.shell-bars-look]` (hidden) draws them into pictures: AVGEN_LOOK_DIR=<folder>.

#include "rendering/ui_picture.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/shell/commands.hpp"
#include "ui/shell/shell.hpp"
#include "ui/studio/store.hpp"
#include "ui/theme.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::ui;

namespace {

constexpr const char* kTop = "##studio-project-bar";
constexpr const char* kFoot = "##studio-status-bar";

struct Bars {
    ImGuiContext* ctx = ImGui::CreateContext();
    studio::StudioStore store;
    shell::CommandRegistry commands;
    shell::StudioShell shell;
    shell::ShellHost host;
    shell::FrameFacts facts;
    testui::Picture look;
    int performs = 0;

    explicit Bars(ImVec2 size, app::AppearanceTheme theme = app::AppearanceTheme::Dark) {
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = size;
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        applyTheme(theme);
        REQUIRE(kit::loadFonts());
        shell::Command perform;
        perform.id = shell::cmd::kPerform;
        perform.label = "Perform";
        perform.category = "View";
        perform.run = [this] { ++performs; };
        REQUIRE(commands.add(std::move(perform)).has_value());
        ui::session::SessionInfoView v;
        v.project.state = "open";
        v.project.file = "/tmp/Tide Garden.avgen/project.json";
        v.project.folder = "/tmp/Tide Garden.avgen";
        v.project.writable = true;
        v.revisions = {41, 40, 41, true};
        v.apiLevel = 3;
        (void)store.applyInfo(v);
        host.store = &store;
        host.commands = &commands;
        host.accountMenu.shown = true;
        host.accountMenu.label = "Studio";
        host.accountMenu.state = "Signed in";
        host.accountMenu.tone = shell::AccountTone::Good;
        host.usageMeter.shown = true;
        host.usageMeter.text = "Weekly 62%";
        host.usageMeter.fraction = 0.62f;
        host.usageMeter.tone = shell::AccountTone::Good;
        facts.fps = 60.0f;
        facts.frameMs = 16.6;
        facts.playhead = "01:23.40";
        frames(4);
    }
    ~Bars() {
        look.close();
        ImGui::DestroyContext(ctx);
    }
    Bars(const Bars&) = delete;
    Bars& operator=(const Bars&) = delete;

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        look.newFrame();
        ImGui::NewFrame();
        shell.draw(host, facts);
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
    void move(ImVec2 at) {
        ImGui::GetIO().AddMousePosEvent(at.x, at.y);
        frame();
    }
    void click(ImVec2 at) {
        move(at);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frames(3);
    }
    struct Span {
        float x0 = 0.0f, x1 = 0.0f;
        [[nodiscard]] float mid() const { return (x0 + x1) * 0.5f; }
    };
    ImGuiWindow* bar(const char* name) {
        ImGuiWindow* w = ImGui::FindWindowByName(name);
        REQUIRE(w != nullptr);
        return w;
    }
    float midOf(const char* name) {
        const ImGuiWindow* w = bar(name);
        return w->Pos.y + w->Size.y * 0.5f;
    }
    // What can be clicked along a bar's middle line, by its id.
    std::map<ImGuiID, Span> along(const char* name) {
        const float y = midOf(name);
        std::map<ImGuiID, Span> out;
        for (float x = 1.0f; x < ImGui::GetIO().DisplaySize.x; x += 1.0f) {
            move(ImVec2(x, y));
            if (const ImGuiID id = ImGui::GetCurrentContext()->HoveredId; id != 0) {
                auto [it, fresh] = out.try_emplace(id, Span{x, x});
                it->second.x1 = x;
            }
        }
        return out;
    }
    ImGuiID idIn(const char* name, const char* label, const char* under = nullptr) {
        ImGuiWindow* w = bar(name);
        return under == nullptr ? w->GetID(label) : ImHashStr(label, 0, w->GetID(under));
    }
};

const std::vector<const char*> kTabs = {"Overview", "Create", "Inspect", "Render", "Advanced"};

} // namespace

TEST_CASE("The top bar: every page and button can be clicked, in a large window and a small one", "[ui][shell][bars][real-input]") {
    for (const float width : {1720.0f, 1280.0f, 1000.0f, 860.0f}) {
        INFO("window " << width);
        Bars s(ImVec2(width, 700.0f));
        CHECK(s.bar(kTop)->Size.y == kit::metrics().projectBarHeight);
        const auto items = s.along(kTop);
        float end = 0.0f;
        for (const char* tab : kTabs) {
            INFO(tab);
            const auto it = items.find(s.idIn(kTop, tab, "workspaces"));
            REQUIRE(it != items.end());
            CHECK(it->second.x0 > end); // in order, none on another
            end = it->second.x1;
        }
        for (const char* id : {"###account-menu-button", "Go to...", "Perform", "##perform-menu"}) {
            INFO(id);
            const auto it = items.find(s.idIn(kTop, id));
            REQUIRE(it != items.end());
            CHECK(it->second.x0 > end);
            CHECK(it->second.x1 < width - 14.0f);
            end = it->second.x1;
        }
        const float y = s.midOf(kTop);
        s.click(ImVec2(items.at(s.idIn(kTop, "Render", "workspaces")).mid(), y));
        CHECK(s.store.workspace.current == shell::WorkspaceId::Render);
        s.click(ImVec2(items.at(s.idIn(kTop, "Perform")).mid(), y));
        CHECK(s.performs == 1);
        s.click(ImVec2(items.at(s.idIn(kTop, "##perform-menu")).mid(), y));
        CHECK(s.performs == 1);
        CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 1);
    }
}

TEST_CASE("The footer: the bell and the performance mark open their windows and never move", "[ui][shell][bars][real-input]") {
    Bars s(ImVec2(1280.0f, 700.0f));
    const auto items = s.along(kFoot);
    const auto info = items.at(s.idIn(kFoot, "###studio-fps"));
    const auto bell = items.at(s.idIn(kFoot, "###studio-bell"));
    CHECK(bell.x1 < info.x0);
    const float y = s.midOf(kFoot);
    // Three digits, two or one: nothing in the footer shows the number, so nothing changes width.
    for (const float fps : {120.0f, 24.0f, 7.0f}) {
        s.facts.fps = fps;
        s.frames(2);
        const auto now = s.along(kFoot);
        CHECK(now.at(s.idIn(kFoot, "###studio-fps")).x0 == info.x0);
        CHECK(now.at(s.idIn(kFoot, "###studio-bell")).x0 == bell.x0);
    }
    s.click(ImVec2(info.mid(), y));
    CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 1);
    s.click(ImVec2(300.0f, 300.0f));
    CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 0);
    // A count beside the bell takes room to its left; the mark after it stays.
    studio::Notification n;
    n.title = "Render finished";
    n.toast = false;
    (void)s.store.notify(std::move(n), std::chrono::steady_clock::now());
    s.frames(2);
    const auto counted = s.along(kFoot);
    CHECK(counted.at(s.idIn(kFoot, "###studio-fps")).x0 == info.x0);
    const auto wide = counted.at(s.idIn(kFoot, "###studio-bell"));
    CHECK(wide.x0 < bell.x0);
    CHECK(wide.x1 == bell.x1);
    s.click(ImVec2(wide.mid(), y));
    s.frames(2);
    const ImGuiWindow* centre = ImGui::FindWindowByName("Notifications###studio-notifications");
    REQUIRE(centre != nullptr);
    CHECK(centre->WasActive);
}

TEST_CASE("The top bar and the footer: pictures", "[.shell-bars-look]") {
    const char* dir = std::getenv("AVGEN_LOOK_DIR");
    if (dir == nullptr) {
        SKIP("AVGEN_LOOK_DIR is not set");
    }
    const std::filesystem::path out(dir);
    std::filesystem::create_directories(out);
    for (const auto theme : {app::AppearanceTheme::Dark, app::AppearanceTheme::Light}) {
        const std::string tail = theme == app::AppearanceTheme::Dark ? ".png" : "-light.png";
        for (const float width : {1600.0f, 900.0f}) {
            Bars s(ImVec2(width, 420.0f), theme);
            s.look.open(theme == app::AppearanceTheme::Light);
            studio::Notification n;
            n.title = "Render finished";
            n.toast = false;
            (void)s.store.notify(std::move(n), std::chrono::steady_clock::now());
            const std::string name = width > 1000.0f ? "1-wide" : "2-small";
            s.frames(4);
            s.look.save(out / (name + tail));
            if (width > 1000.0f) {
                s.facts.fps = 22.0f;
                const ImGuiWindow* foot = s.bar(kFoot);
                s.click(ImVec2(width - 18.0f, foot->Pos.y + foot->Size.y * 0.5f));
                s.frames(20);
                s.look.save(out / ("3-performance" + tail));
            }
        }
    }
}
