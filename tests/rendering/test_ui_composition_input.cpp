// The Composition panel, drawn by Dear ImGui with no window and no device, clicked and typed into (ADR-3393).

#include "app/engine.hpp"
#include "comp/text_layer.hpp"
#include "ui/composition_panel.hpp"
#include "ui/kit/fonts.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <optional>

using namespace avgen;

namespace {

struct Panel {
    app::Engine engine{app::EngineMode::Offline};
    ui::CompositionPanel panel;
    ImGuiContext* ctx = nullptr;

    Panel() {
        ctx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(480.0f, 900.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
    }
    ~Panel() { ImGui::DestroyContext(ctx); }
    void frame() {
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("Composition");
        panel.draw(engine);
        ImGui::End();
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
    // Where one of the selected layer's fields is, found by pointing down the panel.
    std::optional<ImVec2> field(const char* id) {
        ImGuiIO& io = ImGui::GetIO();
        const ImGuiID want = ImHashStr(id, 0, [&] {
            const int layer = static_cast<int>(panel.selected());
            return ImHashData(&layer, sizeof(layer), ImGui::FindWindowByName("Composition")->ID);
        }());
        for (float y = 40.0f; y < io.DisplaySize.y; y += 5.0f) {
            io.AddMousePosEvent(300.0f, y);
            frame();
            frame();
            if (ctx->HoveredIdPreviousFrame == want || (ctx->HoveredWindow != nullptr && ctx->HoveredWindow->ChildId == want)) {
                return ImVec2(300.0f, y);
            }
        }
        return std::nullopt;
    }
    void click(ImVec2 at) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at.x, at.y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
    }
    void press(ImGuiKey key) {
        ImGui::GetIO().AddKeyEvent(key, true);
        frame();
        ImGui::GetIO().AddKeyEvent(key, false);
        frame();
    }
    // A click in the field, the caret to its end, and one letter.
    void typeInto(const char* id, char letter) {
        const auto at = field(id);
        INFO(id);
        REQUIRE(at.has_value());
        click(*at);
        press(ImGuiKey_End);
        ImGui::GetIO().AddInputCharacter(static_cast<unsigned int>(letter));
        frame();
        frame();
        click(ImVec2(470.0f, 890.0f)); // and out of it
        frame();
    }
};

} // namespace

TEST_CASE("typing in the Composition panel adds to the words an agent put there, not to the ones before", "[ui][composition][adr3393]") {
    Panel p;
    comp::TextLayer& words = p.engine.addTextLayer("BEFORE");
    words.name = "old";
    p.panel.select(words.id);
    p.frame();
    p.frame();
    // While the layer is selected, something else changes it.
    words.setText("AFTER");
    words.name = "new";
    p.engine.params().find(words.parameterPath("opacity"))->setBaseComponent(0, 0.4f);
    p.frame();
    p.typeInto("##text", '!');
    CHECK(words.text() == "AFTER!");
    p.typeInto("##name", '2');
    CHECK(words.name == "new2");
    CHECK(p.engine.params().find(words.parameterPath("opacity"))->baseComponent(0) == 0.4f);
}
