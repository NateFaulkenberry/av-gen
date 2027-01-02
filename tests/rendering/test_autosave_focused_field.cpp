// A text field left with the cursor in it, drawn by Dear ImGui with no window and no device, must not hold autosave
// back (ADR-3351).

#include "rendering/imgui_errors.hpp"
#include "app/autosave.hpp"
#include "ui/studio/hands.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

using namespace avgen;
using app::autosave::Action;

TEST_CASE("A focused text field nobody is typing in does not hold autosave back", "[autosave][hands]") {
    ImGuiContext* ctx = ImGui::CreateContext();
    testui::failOnImGuiErrors();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(640.0f, 360.0f);
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;

    char text[64] = "half a mess";
    ui::studio::Hands hands;
    bool active = false;
    const auto frame = [&](bool focus) {
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::Begin("Create");
        if (focus) {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::InputText("##message", text, sizeof(text));
        active = ImGui::IsAnyItemActive();
        ImGui::End();
        hands = ui::studio::handsNow();
        ImGui::Render();
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            }
        }
    };
    frame(true);
    for (int i = 0; i < 200; ++i) { // over three seconds, and the cursor is still in the field
        frame(false);
    }
    REQUIRE(active);
    CHECK_FALSE(hands.held);
    CHECK_FALSE(hands.input);

    app::autosave::Facts f;
    f.now = 10000.0;
    f.lastWrite = 0.0;
    f.revision = 2;
    f.written = 1;
    f.dirty = true;
    f.hasFile = true;
    f.writable = true;
    f.held = hands.held;
    f.busy = hands.input;
    CHECK(app::autosave::decide(f) == Action::Save);
    f.request = true;
    CHECK(app::autosave::decide(f) == Action::Recovery);

    ImGui::DestroyContext(ctx);
}
