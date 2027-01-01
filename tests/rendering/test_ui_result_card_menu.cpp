// The results strip's card menu, driven by real ImGui mouse input: "Reveal in Finder" asks the host for THIS card's own
// file (not the one shown as A), and is disabled when the card's file is gone.
#include "ui/kit/fonts.hpp"
#include "ui/theme.hpp"
#include "ui/workspace/result_card.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <filesystem>
#include <map>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::ui;
using namespace avgen::ui::workspace;

namespace {

struct CardRig {
    CardRig() {
        ctx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(800.0f, 600.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        kit::loadFonts();
        viewer.a = "job-a";
    }
    ~CardRig() { ImGui::DestroyContext(ctx); }

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(800, 600));
        ImGui::Begin("rail", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
        ResultCardEnv env;
        env.viewer = &viewer;
        labels.clear();
        env.labelsDrawn = &labels;
        env.reveal = [this](const std::filesystem::path& f) { asked.push_back(f.string()); };
        for (const ResultCard& c : cards) {
            ImGui::PushID(c.job.c_str());
            drawResultCard(c, 160.0f, env);
            ImGui::PopID();
            ImGui::SameLine();
        }
        ImGui::End();
        ImGui::Render();
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            }
        }
    }
    void move(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        frame();
    }
    void button(ImGuiMouseButton b) {
        ImGui::GetIO().AddMouseButtonEvent(b, true);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(b, false);
        frame();
    }
    // Right-clicks the card `index` (cards sit left to right, 160 wide) and finds "Reveal in Finder" in its menu.
    // Returns where the item is, or {-1,-1}.
    ImVec2 openMenu(int index) {
        frame();
        frame();
        move(ImVec2(8.0f + 168.0f * static_cast<float>(index) + 40.0f, 40.0f));
        button(ImGuiMouseButton_Right);
        ImGuiContext& g = *ImGui::GetCurrentContext();
        if (g.OpenPopupStack.empty()) {
            return ImVec2(-1.0f, -1.0f);
        }
        ImGuiWindow* w = g.OpenPopupStack.back().Window;
        const ImGuiID id = w->GetID("Reveal in Finder");
        for (float y = w->Pos.y + 2.0f; y < w->Pos.y + w->Size.y; y += 3.0f) {
            move(ImVec2(w->Pos.x + 20.0f, y));
            if (g.HoveredId == id || g.NavId == id) {
                return ImVec2(w->Pos.x + 20.0f, y);
            }
        }
        return ImVec2(-1.0f, -1.0f);
    }

    ImGuiContext* ctx = nullptr;
    ViewerState viewer;
    std::vector<ResultCard> cards;
    std::vector<std::string> asked;
    std::map<std::string, ResultCardEnv::Label> labels;
};

ResultCard card(const char* job, const char* file, bool present) {
    ResultCard c;
    c.job = job;
    c.title = job;
    c.image = file;
    c.present = present;
    return c;
}

} // namespace

TEST_CASE("A card's menu reveals that card's own file, not the one shown as A", "[ui][cardmenu]") {
    CardRig rig;
    rig.cards = {card("job-a", "/proj/outputs/a.png", true), card("job-b", "/proj/outputs/b.png", true)};
    const ImVec2 at = rig.openMenu(1);
    REQUIRE(at.x >= 0.0f);
    rig.button(ImGuiMouseButton_Left);
    REQUIRE(rig.asked.size() == 1);
    CHECK(rig.asked[0] == "/proj/outputs/b.png");
}

TEST_CASE("A card whose file is gone has Reveal in Finder disabled", "[ui][cardmenu]") {
    CardRig rig;
    rig.cards = {card("job-a", "/proj/outputs/a.png", true), card("job-b", "/proj/outputs/gone.png", false)};
    const ImVec2 at = rig.openMenu(1);
    REQUIRE(at.x >= 0.0f);
    rig.button(ImGuiMouseButton_Left);
    CHECK(rig.asked.empty());
}

TEST_CASE("Each card shows Final or Preview in one place, whatever else it says", "[ui][cardmenu][verdict]") {
    CardRig rig;
    ResultCard full = card("job-a", "/proj/a.png", true);
    full.isFinal = true;
    ResultCard quick = card("job-b", "/proj/b.png", true);
    quick.isFinal = false;
    quick.previewReasons = {"mist not fully formed", "small picture"};
    rig.cards = {full, quick, card("job-old", "/proj/c.png", true)};
    rig.frame();
    rig.frame();
    REQUIRE(rig.labels.size() == 2); // an older result says nothing
    CHECK(rig.labels.at("job-a").text == "Final");
    CHECK(rig.labels.at("job-b").text == "Preview: mist not fully formed +1");
    const auto a = rig.labels.at("job-a");
    const auto b = rig.labels.at("job-b");
    // Inside its own card's picture (160 wide from x 8), not cut off and not over the next one.
    CHECK(b.x0 >= 168.0f);
    CHECK(b.x1 <= 8.0f + 168.0f + 160.0f);
    CHECK(b.y1 - b.y0 > a.y1 - a.y0); // the reason took a second line
    CHECK(b.y0 >= 8.0f);
    // Picked, pointed at, older, a clip: it stays where it was.
    rig.viewer.b = "job-b";
    rig.cards[1].older = true;
    rig.cards[1].kind = ResultKind::Clip;
    rig.cards[1].video = "/proj/b.mp4";
    rig.move(ImVec2(b.x0 + 10.0f, b.y0 + 4.0f));
    rig.frame();
    CHECK(rig.labels.at("job-b").x0 == b.x0);
    CHECK(rig.labels.at("job-b").y0 == b.y0);
    CHECK(rig.labels.at("job-b").y1 == b.y1);
}
