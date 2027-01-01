// The Composition panel, drawn by Dear ImGui with no window and no device, clicked and typed into (ADR-3393).

#include "app/engine.hpp"
#include "assets/image.hpp"
#include "comp/picture_layer.hpp"
#include "comp/text_layer.hpp"
#include "support/picture_files.hpp"
#include "rendering/ui_page.hpp"
#include "support/temp_dir.hpp"
#include "ui/composition_panel.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

#include <functional>
#include <string>

using namespace avgen;

namespace {

struct Panel {
    app::Engine engine{app::EngineMode::Offline};
    ui::CompositionPanel panel;
    testui::Page page{ImVec2(480.0f, 1200.0f)};

    Panel() {
        page.body = [this] {
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
            ImGui::Begin("Composition");
            panel.draw(engine);
            ImGui::End();
        };
    }
    void frame() { page.frame(); }
    // A click in the field, the caret to its end, and one letter.
    void typeInto(const char* id, const char* letter) {
        page.click(id);
        page.key(ImGuiKey_End);
        page.type(letter);
        page.click(ImVec2(470.0f, 1190.0f)); // and out of it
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
    p.typeInto("##text", "!");
    CHECK(words.text() == "AFTER!");
    p.typeInto("##name", "2");
    CHECK(words.name == "new2");
    CHECK(p.engine.params().find(words.parameterPath("opacity"))->baseComponent(0) == 0.4f);
}

TEST_CASE("a picture is added from the Add layer menu and changed for another in the inspector", "[ui][composition][adr3410]") {
    const auto folder = testsupport::processTempDir();
    REQUIRE(assets::writePng(folder / "first.png", 8, 2, testsupport::oneColour(8, 2, 255, 0, 0)).has_value());
    REQUIRE(assets::writePng(folder / "second.png", 6, 6, testsupport::oneColour(6, 6, 0, 0, 255)).has_value());
    Panel p;
    std::function<void(std::string)> answer; // the dialog that is open
    p.panel.choosePicture = [&](std::function<void(std::string)> chosen) { answer = std::move(chosen); };
    p.frame();
    p.frame();
    const auto pick = [&] {
        p.page.click("Add layer");
        p.page.click("Picture...");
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
    p.page.click("Change...");
    REQUIRE(answer);
    answer((folder / "second.png").string());
    p.frame();
    p.frame();
    CHECK(p.engine.layers().size() == 1);
    REQUIRE(picture.picture() != nullptr);
    CHECK(picture.picture()->fileWidth == 6);
}
