// The Takes list in Show setup, drawn by Dear ImGui with no window and no device, then clicked and typed into.

#include "rendering/ui_page.hpp"
#include "ui/workspace/show_setup_workspace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

#include <string>
#include <utility>
#include <vector>

using namespace avgen;
namespace ws = avgen::ui::workspace;

namespace {

struct SetupPage {
    testui::Page page{ImVec2(1280.0f, 720.0f)};
    ws::ShowSetupWorkspace setup;
    ws::TakesView list;
    std::vector<std::pair<std::string, std::string>> renames;
    std::vector<std::string> binned;
    std::vector<std::string> played;
    std::vector<std::string> toRender;
    std::string refusal; // what a rename answers

    SetupPage() {
        list.rows = {{"first", "4:12", "", false, false, true}, {"now", "", "Recording", false, true, false}};
        setup.host.takes = [this] { return list; };
        setup.host.renameTake = [this](const std::string& name, const std::string& to) {
            renames.emplace_back(name, to);
            return refusal;
        };
        setup.host.trashTake = [this](const std::string& name) {
            binned.push_back(name);
            return std::string();
        };
        setup.host.playTake = [this](const std::string& name) {
            played.push_back(name);
            return std::string();
        };
        setup.host.renderTake = [this](const std::string& name) { toRender.push_back(name); };
        page.body = [this] {
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
            setup.draw(0);
        };
        page.frames(3);
    }
    [[nodiscard]] bool has(const std::string& id) const { return page.find(id) != nullptr; }
    void click(const std::string& id) { page.click(id); }
    void key(ImGuiKey k) { page.key(k); }
    void type(const char* words) { page.type(words); }
};

} // namespace

TEST_CASE("Delete asks first, and only Move to Trash removes a take", "[ui][takes]") {
    SetupPage page;
    page.click("###take.delete.first");
    CHECK(page.binned.empty());
    page.click("###take.trash.no");
    CHECK(page.binned.empty());
    CHECK_FALSE(page.has("###take.trash.yes"));

    page.click("###take.delete.first");
    page.click("###take.trash.yes");
    CHECK(page.binned == std::vector<std::string>{"first"});
}

TEST_CASE("Rename takes the typed name on Enter, and Escape leaves it", "[ui][takes]") {
    SetupPage page;
    page.click("###take.rename.first");
    CHECK(ImGui::GetIO().WantTextInput);
    page.type("opening");
    page.key(ImGuiKey_Escape);
    CHECK(page.renames.empty());

    page.click("###take.rename.first");
    CHECK(ImGui::GetIO().WantTextInput);
    page.type("opening");
    CHECK(ImGui::GetIO().WantTextInput);
    page.key(ImGuiKey_Enter);
    REQUIRE(page.renames.size() == 1);
    CHECK(page.renames[0] == std::pair<std::string, std::string>{"first", "opening"});
}

TEST_CASE("The take being recorded can be neither renamed nor deleted", "[ui][takes]") {
    SetupPage page;
    page.click("###take.delete.now");
    CHECK_FALSE(page.has("###take.trash.yes"));
    page.click("###take.rename.now");
    page.type("x");
    page.key(ImGuiKey_Enter);
    CHECK(page.renames.empty());
    CHECK(page.binned.empty());
}

TEST_CASE("Play names its take, and a take being recorded cannot be played", "[ui][takes]") {
    SetupPage page;
    page.click("###take.play.now");
    CHECK(page.played.empty());
    page.click("###take.play.first");
    CHECK(page.played == std::vector<std::string>{"first"});
}

TEST_CASE("Render names its take", "[ui][takes]") {
    SetupPage page;
    page.click("###take.render.first");
    CHECK(page.toRender == std::vector<std::string>{"first"});
}
