// The plain controls of the docked panels (ui/kit/controls.hpp) with REAL ImGui mouse input. No window, no GPU.
// `[.panel-controls-look]` (hidden) draws them into pictures: AVGEN_LOOK_DIR=<folder>.

#include "rendering/imgui_errors.hpp"
#include "rendering/ui_picture.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/theme.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <cstdlib>
#include <filesystem>
#include <functional>

using namespace avgen;
using namespace avgen::ui;

namespace {

struct Panel {
    ImGuiContext* ctx = ImGui::CreateContext();
    std::function<void()> body;
    testui::Picture look;

    Panel() {
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(420.0f, 640.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        applyTheme(app::AppearanceTheme::Dark);
        REQUIRE(kit::loadFonts());
    }
    ~Panel() {
        look.close();
        ImGui::DestroyContext(ctx);
    }
    Panel(const Panel&) = delete;
    Panel& operator=(const Panel&) = delete;

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        look.newFrame();
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("panel", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
        body();
        ImGui::End();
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
    void click(ImVec2 at) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at.x, at.y);
        frames(2);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frames(2);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frames(2);
    }
};

ImVec2 middle() {
    const ImVec2 a = ImGui::GetItemRectMin();
    const ImVec2 b = ImGui::GetItemRectMax();
    return {(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
}

} // namespace

TEST_CASE("A section bar opens and closes, and keeps what a collapsing header kept", "[ui][kit][panel-controls]") {
    Panel p;
    ImVec2 first;
    bool open = false;
    bool shut = true;
    bool told = false;
    p.body = [&] {
        open = kit::sectionBar("Recipe", ImGuiTreeNodeFlags_DefaultOpen);
        first = middle();
        if (told) {
            ImGui::SetNextItemOpen(true);
        }
        shut = !kit::sectionBar("Place assets###other");
        ImGui::PushID("stock"); // the same words in another place are another section
        CHECK(ImGui::CollapsingHeader("Recipe", ImGuiTreeNodeFlags_DefaultOpen));
        ImGui::PopID();
    };
    p.frames(3);
    CHECK(open);
    CHECK(shut);
    p.click(first);
    CHECK_FALSE(open);
    CHECK(shut); // only the one under the pointer
    p.click(first);
    CHECK(open);
    told = true;
    p.frames(1);
    CHECK_FALSE(shut);
}

TEST_CASE("A list gives the row that was clicked, whichever way its rows are written", "[ui][kit][panel-controls]") {
    Panel p;
    const char* const kinds[] = {"Move", "Turn", "Size"};
    int a = 0;
    int b = 1;
    int changedA = 0;
    int changedB = 0;
    int edited = 0;
    ImVec2 at[2];
    p.body = [&] {
        changedA += kit::combo("kind", &a, kinds, 3) ? 1 : 0;
        edited += ImGui::IsItemEdited() ? 1 : 0;
        at[0] = ImVec2(ImGui::GetItemRectMin().x + 30.0f, middle().y);
        changedB += kit::combo("##zeros", &b, "One\0Two\0Three\0") ? 1 : 0;
        at[1] = ImVec2(ImGui::GetItemRectMin().x + 30.0f, middle().y);
    };
    p.frames(3);
    const auto row = [](int n) { // the middle of row n of the open list
        ImGuiContext& g = *ImGui::GetCurrentContext();
        REQUIRE(g.OpenPopupStack.Size == 1);
        const ImGuiWindow* w = g.OpenPopupStack[0].Window;
        REQUIRE(w != nullptr);
        const float pitch = ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y;
        return ImVec2(w->Pos.x + 30.0f, w->Pos.y + w->WindowPadding.y + pitch * (static_cast<float>(n) + 0.4f));
    };
    p.click(at[0]);
    p.click(row(2));
    CHECK(a == 2);
    CHECK(changedA == 1);
    CHECK(edited == 1);
    CHECK(b == 1);
    p.click(at[1]);
    p.click(row(0));
    CHECK(b == 0);
    CHECK(changedB == 1);
    p.click(at[1]); // the one it has already: closes, changes nothing
    p.click(row(0));
    CHECK(changedB == 1);
    b = 7; // a number without a row shows nothing and does not read past the words
    p.frames(2);
    a = -1;
    p.frames(2);
    CHECK(b == 7);
}

TEST_CASE("Round marks set their own number", "[ui][kit][panel-controls]") {
    Panel p;
    int value = 0;
    ImVec2 second;
    p.body = [&] {
        kit::radio("Frame", &value, 0);
        ImGui::SameLine();
        kit::radio("GPU", &value, 1);
        second = middle();
    };
    p.frames(3);
    p.click(second);
    CHECK(value == 1);
}

TEST_CASE("Controls are as tall as a page's, and lower in a working surface", "[ui][kit][panel-controls]") {
    Panel p;
    float plain = 0.0f;
    float low = 0.0f;
    float after = 0.0f;
    p.body = [&] {
        ImGui::Button("Plain");
        plain = ImGui::GetItemRectSize().y;
        {
            const kit::LowControls l;
            ImGui::Button("Low");
            low = ImGui::GetItemRectSize().y;
        }
        ImGui::Button("After");
        after = ImGui::GetItemRectSize().y;
    };
    p.frames(2);
    CHECK(plain == kit::metrics().fieldHeight);
    CHECK(low == 20.0f); // 16 points of text and two over and under it
    CHECK(after == plain);
}

TEST_CASE("The plain controls, as a picture", "[.panel-controls-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    std::filesystem::create_directories(out);
    for (const bool light : {false, true}) {
        Panel p;
        p.look.open(light);
        int mode = 1;
        bool on = true;
        bool off = false;
        float amount = 0.4f;
        float place[3] = {1.0f, 2.0f, 3.0f};
        float colour[3] = {0.9f, 0.5f, 0.2f};
        char name[32] = "Night Harbor";
        p.body = [&] {
            if (kit::sectionBar("Recipe", ImGuiTreeNodeFlags_DefaultOpen)) {
                ImGui::InputText("name", name, sizeof(name));
                kit::combo("kind", &mode, "Move\0Turn\0Size\0");
                kit::check("Snap to the grid", &on);
                ImGui::SameLine();
                kit::check("Locked", &off);
                kit::radio("Frame", &mode, 0);
                ImGui::SameLine();
                kit::radio("GPU", &mode, 1);
                ImGui::SliderFloat("amount", &amount, 0.0f, 1.0f);
                ImGui::DragFloat3("place", place);
                ImGui::ColorEdit3("colour", colour);
                ImGui::SeparatorText("Actions");
                ImGui::Button("Generate World", ImVec2(-1.0f, 0.0f));
                ImGui::Button("Duplicate");
                ImGui::SameLine();
                ImGui::BeginDisabled();
                ImGui::Button("Delete");
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::SmallButton("Frame it");
                ImGui::ProgressBar(0.6f, ImVec2(-1.0f, 0.0f));
            }
            kit::sectionBar("World contents");
            if (ImGui::BeginTabBar("tabs")) {
                if (ImGui::BeginTabItem("Objects")) {
                    ImGui::Selectable("Lamp", true);
                    ImGui::Selectable("Crane", false);
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Lights")) {
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
        };
        p.frames(8);
        p.look.save(std::filesystem::path(out) / (light ? "controls-light.png" : "controls-dark.png"));
    }
}
