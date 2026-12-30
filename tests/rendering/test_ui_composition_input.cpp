// The Composition panel, drawn by Dear ImGui with no window and no device, clicked and typed into (ADR-3393).

#include "app/engine.hpp"
#include "assets/image.hpp"
#include "comp/picture_layer.hpp"
#include "comp/text_layer.hpp"
#include "support/picture_files.hpp"
#include "support/temp_dir.hpp"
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
    // Moves the pointer over the whole panel until it is on this widget, and clicks there.
    void clickOn(ImGuiID want) {
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        for (float y = 8.0f; y < size.y; y += 7.0f) {
            for (float x = 12.0f; x < size.x; x += 14.0f) {
                ImGui::GetIO().AddMousePosEvent(x, y);
                frame();
                frame();
                if (ctx->HoveredIdPreviousFrame == want) {
                    click(ImVec2(x, y));
                    return;
                }
            }
        }
        FAIL("the widget is not in the panel");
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

TEST_CASE("a picture is added from the Add Layer menu and changed for another in the inspector", "[ui][composition][adr3410]") {
    const auto folder = testsupport::processTempDir();
    REQUIRE(assets::writePng(folder / "first.png", 8, 2, testsupport::oneColour(8, 2, 255, 0, 0)).has_value());
    REQUIRE(assets::writePng(folder / "second.png", 6, 6, testsupport::oneColour(6, 6, 0, 0, 255)).has_value());
    Panel p;
    std::function<void(std::string)> answer; // the dialog that is open
    p.panel.choosePicture = [&](std::function<void(std::string)> chosen) { answer = std::move(chosen); };
    p.frame();
    p.frame();
    const auto pick = [&] {
        p.clickOn(ImHashStr("+ Add Layer", 0, ImGui::FindWindowByName("Composition")->ID));
        REQUIRE(p.ctx->OpenPopupStack.Size == 1);
        REQUIRE(p.ctx->OpenPopupStack.back().Window != nullptr);
        p.clickOn(ImHashStr("Picture...", 0, p.ctx->OpenPopupStack.back().Window->ID));
        REQUIRE(answer);
    };
    pick();
    CHECK(p.engine.layers().empty()); // nothing until a file is chosen
    answer({});                       // cancelled
    p.frame();
    CHECK(p.engine.layers().empty());
    pick();
    answer((folder / "first.png").string());
    p.frame();
    p.frame();
    REQUIRE(p.engine.layers().size() == 1);
    auto& picture = dynamic_cast<comp::PictureLayer&>(*p.engine.layers().at(0));
    CHECK(p.panel.selected() == picture.id);
    REQUIRE(picture.picture() != nullptr);
    CHECK(picture.picture()->fileWidth == 8);

    answer = {};
    const int id = static_cast<int>(picture.id);
    p.clickOn(ImHashStr("Change...", 0, ImHashData(&id, sizeof(id), ImGui::FindWindowByName("Composition")->ID)));
    REQUIRE(answer);
    answer((folder / "second.png").string());
    p.frame();
    p.frame();
    CHECK(p.engine.layers().size() == 1);
    REQUIRE(picture.picture() != nullptr);
    CHECK(picture.picture()->fileWidth == 6);
}
