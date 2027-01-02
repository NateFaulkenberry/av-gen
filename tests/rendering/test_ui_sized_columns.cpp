// The dividers between the parts of the Render page, dragged as a person does (ADR-3453).

#include "api/session.hpp"
#include "app/engine.hpp"
#include "rendering/ui_lines.hpp"
#include "rendering/ui_page.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/sized_columns.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/render_workspace.hpp"

#include <catch2/catch_approx.hpp>
#include <fmt/format.h>

using namespace avgen;
using Catch::Approx;
namespace kit = avgen::ui::kit;

namespace {

int dots(const std::string& text) { // words that were cut end in them, and a few names
    int n = 0;
    for (std::size_t at = text.find("..."); at != std::string::npos; at = text.find("...", at + 3)) {
        ++n;
    }
    return n;
}

struct RenderPage {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> session;
    std::unique_ptr<ui::session::SessionClient> client;
    ui::studio::StudioStore store;
    testui::Page page;
    std::unique_ptr<ui::workspace::RenderWorkspace> render;

    explicit RenderPage(ImVec2 size, const std::string& layout = {}) : page(size) {
        kit::columnSizes().clear();
        kit::keepColumnSizesInLayout();
        ImGui::LoadIniSettingsFromMemory(layout.c_str(), layout.size());
        auto made = api::Session::create(api::SessionOptions{}, host);
        REQUIRE(made.has_value());
        session = std::move(*made);
        client = std::make_unique<ui::session::SessionClient>(*session);
        store.availability = ui::session::AvailabilityCache(*session); // as Studio does
        render = std::make_unique<ui::workspace::RenderWorkspace>(*client, store);
        render->host.facts = [] {
            ui::workspace::ProjectRenderFacts f;
            f.width = 1920;
            f.height = 1080;
            f.fps = 60.0;
            f.songSeconds = 222.0;
            f.tier = "offline";
            f.codec = "h264";
            f.quality = 80;
            return f;
        };
        render->host.chooseOutput = [](bool, const std::function<void(std::string)>&) {};
        render->form().output = ui::workspace::RenderOutputKind::Video;
        render->form().renderer = ui::workspace::RendererChoice::Hybrid;
        render->setPath("renders/night.mp4", true);
        page.body = [this] {
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
            render->draw(0);
        };
        page.frames(4);
    }
    ~RenderPage() { kit::columnSizes().clear(); }

    const ui::e2e::Item& item(const std::string& label) {
        const ui::e2e::Item* it = page.find(label, 0, true, true);
        INFO("looking for " << label << " among " << ui::e2e::ItemRegistry::get().near("", 80));
        REQUIRE(it != nullptr);
        return *it;
    }
    float width(const std::string& card) {
        const ui::e2e::Item& it = item(card);
        return it.rect.x1 - it.rect.x0;
    }
    std::vector<float> widths(const std::vector<std::string>& cards) {
        std::vector<float> out;
        for (const std::string& c : cards) {
            out.push_back(width(c));
        }
        return out;
    }
    // Held by its middle, moved by `dx` in steps, and let go.
    void drag(int divider, float dx, float dy = 0.0f) {
        const ImVec2 at = item("##divider" + std::to_string(divider)).centre();
        page.move(at);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        page.frames(2);
        for (int i = 1; i <= 4; ++i) {
            page.move(ImVec2(at.x + dx * static_cast<float>(i) / 4.0f, at.y + dy * static_cast<float>(i) / 4.0f));
        }
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        page.frames(3);
    }
};

const std::vector<std::string> kThree{"What to render", "Queue", "Finished files"};
const std::vector<std::string> kFour{"What to render", "Look", "Queue", "Finished files"};

} // namespace

TEST_CASE("Columns share the room as they were set, and none is under its least", "[ui][kit][columns]") {
    const std::vector<kit::SizedColumn> three{{1.0f, 100.0f}, {1.0f, 100.0f}, {2.0f, 100.0f}};
    CHECK(kit::columnWidths(three, {}, 800.0f) == std::vector<float>{200.0f, 200.0f, 400.0f});
    const std::vector<float> set{0.05f, 0.05f, 0.9f};
    CHECK(kit::columnWidths(three, set, 800.0f) == std::vector<float>{100.0f, 100.0f, 600.0f});
    CHECK(kit::columnWidths(three, set, 4000.0f)[0] == Approx(200.0f)); // the share again when there is room for it
    CHECK(kit::columnWidths(three, set, 150.0f) == std::vector<float>{50.0f, 50.0f, 50.0f});
}

TEST_CASE("Render: the lines between the parts and under the heading are the divider's, on whole points, dark and light",
          "[ui][render][render-page][columns][dividers]") {
    for (const auto theme : {app::AppearanceTheme::Dark, app::AppearanceTheme::Light}) {
        CAPTURE(theme == app::AppearanceTheme::Light);
        RenderPage p({1440.0f, 900.0f});
        ui::applyTheme(theme);
        p.page.frames(3);
        const testui::Dividers seen = testui::dividers(nullptr, ui::palette().divider);
        CHECK(seen.upright.size() == 2);
        CHECK(seen.across.size() == 1);
    }
}

TEST_CASE("Render: a divider gives the part on one side what the other loses", "[ui][render][render-page][columns][real-input]") {
    for (const float display : {1440.0f, 2560.0f}) {
        const std::vector<std::string>& cards = display > 2000.0f ? kFour : kThree;
        for (int divider = 1; divider < static_cast<int>(cards.size()); ++divider) {
            for (const float dx : {-40.0f, 20.0f}) { // at 1440 the last part has 26 to give
                CAPTURE(display, divider, dx);
                RenderPage p({display, 1000.0f});
                const std::vector<float> was = p.widths(cards);
                p.drag(divider, dx);
                const std::vector<float> now = p.widths(cards);
                for (int i = 0; i < static_cast<int>(cards.size()); ++i) {
                    CAPTURE(i);
                    const float change = i == divider - 1 ? dx : i == divider ? -dx : 0.0f;
                    CHECK(now[static_cast<std::size_t>(i)] == Approx(was[static_cast<std::size_t>(i)] + change).margin(1.6));
                }
            }
        }
    }
}

TEST_CASE("Render: a divider stops where something would be cut", "[ui][render][render-page][columns][real-input]") {
    for (const float display : {900.0f, 1340.0f, 1440.0f, 2000.0f}) {
        for (const float dx : {-3000.0f, 3000.0f}) {
            CAPTURE(display, dx);
            RenderPage p({display, 1400.0f});
            const int cut = dots(p.page.text);
            const int dividers = display < 1340.0f ? 1 : display < 2000.0f ? 2 : 3;
            for (int pass = 1; pass <= dividers; ++pass) { // all of them, pushed the same way
                p.drag(dx < 0.0f ? pass : dividers + 1 - pass, dx);
                INFO("divider " << pass);
                CHECK(p.page.cut() == "");
                CHECK(dots(p.page.text) == cut);
                CHECK(p.page.shows("Play the frames before the range first"));
                for (const char* segment : {"EXR frames", "Hybrid", "Choose..."}) {
                    CHECK(p.item(segment).rect.x1 <= p.item(segment).clip.x1);
                }
            }
        }
    }
}

TEST_CASE("Render: where a divider was left is there at the next start, and in a window of another size", "[ui][render][render-page][columns][real-input]") {
    std::string layout;
    std::vector<float> left;
    {
        RenderPage p({1700.0f, 1000.0f});
        p.drag(1, 60.0f);
        p.drag(2, -50.0f);
        left = p.widths(kThree);
        layout = ImGui::SaveIniSettingsToMemory();
    }
    CHECK(layout.find("AvgenColumns") != std::string::npos);
    RenderPage p({1700.0f, 1000.0f}, layout);
    const std::vector<float> again = p.widths(kThree);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(again[i] == Approx(left[i]).margin(1.1));
    }
    const auto sized = [&](float w) {
        ImGui::GetIO().DisplaySize = ImVec2(w, 1000.0f);
        p.page.frames(4);
    };
    sized(1900.0f);
    const float pads = 2.0f * ui::kit::metrics().cardPad + 2.0f; // a heading is inside its card
    const float gaps = 2.0f * ui::kit::metrics().columnGap + 2.0f * ui::kit::metrics().pageMargin;
    for (std::size_t i = 0; i < 3; ++i) { // as much of the page as before
        CHECK((p.width(kThree[i]) + pads) / (1900.0f - gaps) == Approx((left[i] + pads) / (1700.0f - gaps)).margin(0.004));
    }
    sized(620.0f); // one under another: nothing to drag
    CHECK(p.page.find("##divider1") == nullptr);
    CHECK(p.page.cut() == "");
    sized(1700.0f);
    CHECK(p.width("Queue") == Approx(left[1]).margin(1.1));
}

TEST_CASE("Render: a double click on a divider gives the parts their first sizes", "[ui][render][render-page][columns][real-input]") {
    RenderPage p({1700.0f, 1000.0f});
    const std::vector<float> first = p.widths(kThree);
    p.drag(1, 60.0f);
    p.drag(2, 40.0f);
    REQUIRE(p.width("Queue") != Approx(first[1]).margin(5.0));
    for (int i = 0; i < 40; ++i) {
        p.page.frame(); // the drag's press is no half of it
    }
    p.page.click("##divider2");
    CHECK(p.width("Queue") != Approx(first[1]).margin(5.0)); // one click alone does nothing
    p.page.click("##divider2");
    const std::vector<float> now = p.widths(kThree);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(now[i] == Approx(first[i]).margin(1.1));
    }
}

TEST_CASE("Render: dragging a divider presses nothing beside it", "[ui][render][render-page][columns][real-input]") {
    RenderPage p({1700.0f, 1000.0f});
    // Let go over the heading of the part beside it, which a press folds.
    for (const float dx : {-120.0f, 120.0f}) {
        CAPTURE(dx);
        const ImVec2 from = p.item("##divider1").centre();
        p.drag(1, dx, p.item("Queue").centre().y - from.y);
        CHECK(p.page.find("EXR frames") != nullptr); // both are still open
        CHECK(p.page.find("###run-queue") != nullptr);
    }
    // And its whole width is its own: the cards begin where it ends.
    const ui::e2e::Item& divider = p.item("##divider1");
    CHECK(divider.rect.x1 - divider.rect.x0 >= 12.0f);
    CHECK(p.item("What to render").rect.x1 <= divider.rect.x0);
    CHECK(p.item("Queue").rect.x0 >= divider.rect.x1);
}

TEST_CASE("Render: a frame rate is whole in its field", "[ui][render][render-page]") {
    for (const double fps : {60.0, 29.97, 23.976}) {
        CAPTURE(fps);
        RenderPage p({1440.0f, 1000.0f});
        float words = 0.0f;
        const auto draw = p.page.body;
        p.page.body = [&] {
            draw();
            const kit::MonoScope mono;
            words = ImGui::CalcTextSize(fmt::format("{:g} fps", fps).c_str()).x + 2.0f * ImGui::GetStyle().FramePadding.x;
        };
        p.render->form().fps = fps;
        p.page.frames(3);
        CHECK(p.width("##fps") >= words);
    }
}
