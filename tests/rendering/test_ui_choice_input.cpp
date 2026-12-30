// A parameter whose values have names, picked with a mouse: the Parameters window's widget, drawn by Dear ImGui with no
// window and no device.

#include "app/engine.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/param_widget.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

using namespace avgen;

TEST_CASE("a parameter with named values is picked from a list of the names", "[ui][choices]") {
    app::Engine engine{app::EngineMode::Offline};
    params::ParamDesc<int> d;
    d.path = "test/shape";
    d.label = "shape";
    d.hardMax = 4;
    d.choices = {{0, "Round"}, {1, "Square"}, {4, "Star"}};
    params::IParameter& shape = engine.params().add(std::move(d));

    ImGuiContext* ctx = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(400.0f, 300.0f);
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    REQUIRE(ui::kit::loadFonts());
    ImRect at;
    const auto frame = [&] {
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("Parameters");
        ui::drawParameterValue(engine, shape, nullptr);
        at = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        ImGui::End();
        ImGui::Render();
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            }
        }
    };
    const auto click = [&](ImVec2 p) {
        io.AddMousePosEvent(p.x, p.y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
        frame();
    };
    frame();
    frame();
    click(ImVec2(at.Min.x + 30.0f, at.GetCenter().y)); // a slider would jump to where it is clicked
    CHECK(shape.baseComponent(0) == 0.0f);
    REQUIRE(ctx->OpenPopupStack.Size == 1);
    const ImGuiWindow* list = ctx->OpenPopupStack[0].Window;
    REQUIRE(list != nullptr);
    click(ImVec2(list->Rect().GetCenter().x, list->Rect().Max.y - ImGui::GetStyle().WindowPadding.y - 6.0f)); // the last
    CHECK(shape.baseComponent(0) == 4.0f);
    CHECK(ctx->OpenPopupStack.Size == 0);
    shape.setBaseComponent(0, 3.0f); // a value without a name still draws
    frame();
    CHECK(shape.baseComponent(0) == 3.0f);
    ImGui::DestroyContext(ctx);
}
