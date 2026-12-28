// The Takes list in Show setup, drawn by Dear ImGui with no window and no device, then clicked and typed into.

#include "ui/kit/fonts.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/show_setup_workspace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace avgen;
namespace ws = avgen::ui::workspace;

namespace {

struct SetupPage {
    ui::studio::StudioStore store;
    ImGuiContext* ctx = nullptr;
    std::optional<ws::ShowSetupWorkspace> setup;
    ws::TakesView list;
    std::vector<std::pair<std::string, std::string>> renames;
    std::vector<std::string> binned;
    std::vector<std::string> played;
    std::vector<std::string> toRender;
    std::string refusal; // what a rename answers

    SetupPage() {
        ctx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 720.0f);
        io.IniFilename = nullptr;
        io.ConfigInputTrickleEventQueue = false;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
        list.rows = {{"first", "4:12", "", false, false, true}, {"now", "", "Recording", false, true, false}};
        setup.emplace(store);
        setup->host.takes = [this] { return list; };
        setup->host.renameTake = [this](const std::string& name, const std::string& to) {
            renames.emplace_back(name, to);
            return refusal;
        };
        setup->host.trashTake = [this](const std::string& name) {
            binned.push_back(name);
            return std::string();
        };
        setup->host.playTake = [this](const std::string& name) {
            played.push_back(name);
            return std::string();
        };
        setup->host.renderTake = [this](const std::string& name) { toRender.push_back(name); };
        frame();
        frame();
    }
    ~SetupPage() {
        setup.reset();
        ImGui::DestroyContext(ctx);
    }
    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        setup->draw(0);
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
    }
    // Where the button with this id is, found by pointing across the page.
    std::optional<ImVec2> find(const std::string& id) {
        ImGuiIO& io = ImGui::GetIO();
        for (float y = 4.0f; y < io.DisplaySize.y; y += 7.0f) {
            for (float x = 8.0f; x < 700.0f; x += 16.0f) {
                io.AddMousePosEvent(x, y);
                frame();
                ImGuiWindow* over = ctx->HoveredWindow;
                if (over != nullptr && ctx->HoveredIdPreviousFrame != 0 &&
                    ctx->HoveredIdPreviousFrame == over->GetID(id.c_str())) {
                    return ImVec2(x, y);
                }
            }
        }
        return std::nullopt;
    }
    void click(const std::string& id) {
        const auto at = find(id);
        INFO(id);
        REQUIRE(at.has_value());
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at->x, at->y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        for (int i = 0; i < 4; ++i) { // a field that takes the keyboard does so a frame or two later
            frame();
        }
    }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frame();
        ImGui::GetIO().AddKeyEvent(k, false);
        frame();
    }
};

} // namespace

TEST_CASE("Delete asks first, and only Move to Trash removes a take", "[ui][takes]") {
    SetupPage page;
    page.click("Delete###take.delete.first");
    CHECK(page.binned.empty());
    page.click("Cancel###take.trash.no");
    CHECK(page.binned.empty());
    CHECK_FALSE(page.find("Move to Trash###take.trash.yes").has_value());

    page.click("Delete###take.delete.first");
    page.click("Move to Trash###take.trash.yes");
    CHECK(page.binned == std::vector<std::string>{"first"});
}

TEST_CASE("Rename takes the typed name on Enter, and Escape leaves it", "[ui][takes]") {
    SetupPage page;
    page.click("Rename###take.rename.first");
    CHECK(ImGui::GetIO().WantTextInput);
    ImGui::GetIO().AddInputCharactersUTF8("opening");
    page.frame();
    page.key(ImGuiKey_Escape);
    CHECK(page.renames.empty());

    page.click("Rename###take.rename.first");
    CHECK(ImGui::GetIO().WantTextInput);
    ImGui::GetIO().AddInputCharactersUTF8("opening");
    page.frame();
    CHECK(ImGui::GetIO().WantTextInput);
    page.key(ImGuiKey_Enter);
    REQUIRE(page.renames.size() == 1);
    CHECK(page.renames[0] == std::pair<std::string, std::string>{"first", "opening"});
}

TEST_CASE("The take being recorded can be neither renamed nor deleted", "[ui][takes]") {
    SetupPage page;
    page.click("Delete###take.delete.now");
    CHECK_FALSE(page.find("Move to Trash###take.trash.yes").has_value());
    page.click("Rename###take.rename.now");
    ImGui::GetIO().AddInputCharactersUTF8("x");
    page.frame();
    page.key(ImGuiKey_Enter);
    CHECK(page.renames.empty());
    CHECK(page.binned.empty());
}

TEST_CASE("Play names its take, and a take being recorded cannot be played", "[ui][takes]") {
    SetupPage page;
    page.click("Play###take.play.now");
    CHECK(page.played.empty());
    page.click("Play###take.play.first");
    CHECK(page.played == std::vector<std::string>{"first"});
}

TEST_CASE("Render names its take", "[ui][takes]") {
    SetupPage page;
    page.click("Render...###take.render.first");
    CHECK(page.toRender == std::vector<std::string>{"first"});
}
