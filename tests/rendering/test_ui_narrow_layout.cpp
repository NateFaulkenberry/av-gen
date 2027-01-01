// ADR-2672: a panel dragged narrow never clips a label or a field, and nothing overflows the panel. The owner, 13 Dec:
// "form elements and text are being cut off when I re-drag the sections".
//
// What is checked, in a headless ImGui context with docking (no window, no GPU): the Render page (with every folded
// section open, Video output and the hybrid renderer so every row shows) and the review panel's control row (comparing, so the A and B pickers show) are laid out at a wide, a medium
// and a narrow width. After each frame, every window's widest item (`DC.CursorMaxPos.x`, which every item and every
// line of text extends) must end inside the window's work rectangle: an item past it is cut off by the panel's edge.
//
// In this binary because it needs the interface fonts (avgen_platform).

#include "rendering/imgui_errors.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/render_workspace.hpp"
#include "ui/workspace/result_viewer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <functional>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::ui;
using namespace avgen::ui::workspace;

namespace {

class Context {
public:
    explicit Context(float width, float height = 900.0f) {
        ctx_ = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(width, height);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        fontsOk = kit::loadFonts();
    }
    ~Context() { ImGui::DestroyContext(ctx_); }
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    bool fontsOk = false;

    void frame(const std::function<void()>& body) {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        body();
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

private:
    ImGuiContext* ctx_ = nullptr;
};

// How far the window's widest item runs past its work rectangle (<= 0: it fits). Reported with the window's width.
float overflow(const char* name, float& width) {
    ImGuiWindow* w = ImGui::FindWindowByName(name);
    REQUIRE(w != nullptr);
    width = w->Size.x;
    return w->DC.CursorMaxPos.x - w->WorkRect.Max.x;
}

} // namespace

TEST_CASE("Render: every row fits the page at a wide, a medium and a narrow width", "[ui][layout][narrow][adr2672]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost apiHost(engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Studio, "narrow-layout-test", "1"};
    auto session = api::Session::create(std::move(o), apiHost);
    REQUIRE(session.has_value());
    (*session)->pump();
    session::SessionClient client(**session);
    studio::StudioStore store;

    // Four columns, three, two and one.
    for (const float display : {2560.0f, 1440.0f, 900.0f, 620.0f}) {
        INFO("display width " << display);
        Context c(display);
        REQUIRE(c.fontsOk);
        RenderWorkspace ws(client, store);
        ws.host.facts = [] {
            ProjectRenderFacts f;
            f.width = 1920;
            f.height = 1080;
            f.fps = 30.0;
            f.songSeconds = 214.0;
            f.codec = "h264";
            f.quality = 23;
            f.supersample = 1.0;
            f.tier = "offline";
            return f;
        };
        ws.host.codecs = [] { return std::vector<std::string>{"h264", "hevc", "prores"}; };
        ws.host.cameraNames = [] { return std::vector<std::string>{"a camera with a long descriptive name"}; };
        ws.host.videoBackends = [] { return std::string("native: h264, hevc; ffmpeg: not found"); };
        bool match = false;
        ws.host.viewportMatchesRender = [&] { return match; };
        ws.host.setViewportMatchesRender = [&](bool v) { match = v; };
        ws.host.chooseOutput = [](bool, std::function<void(std::string)>) {};
        ws.form().output = RenderOutputKind::Video;
        ws.form().renderer = RendererChoice::Hybrid;
        ws.form().wholeSong = false;

        const auto draw = [&] { ws.draw(ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None)); };
        ui::e2e::ItemRegistry::get().enable(true);
        c.frame(draw);
        c.frame(draw);
        const ui::e2e::ItemRegistry& items = ui::e2e::ItemRegistry::get();
        for (const char* section : {"Saved with the project", "While it renders"}) {
            const ui::e2e::Item* head = items.find({.label = section, .exact = true, .reachableOnly = false});
            REQUIRE(head != nullptr);
            ImGuiWindow* in = ImGui::FindWindowByID(head->windowId);
            REQUIRE(in != nullptr);
            in->DC.StateStorage->SetBool(head->id ^ 0x5EC7104EU, true); // as kit::setOpen, from outside its frame
        }
        for (int i = 0; i < 3; ++i) {
            c.frame(draw);
        }
        REQUIRE(items.find({.label = "##codec", .fullLabel = true, .reachableOnly = false}) != nullptr);
        for (const ui::e2e::Item& item : items.items()) {
            if (item.labelled && ui::e2e::windowMatches(item.window, item.rootWindow, "###render.body")) {
                INFO(item.window << " > " << item.label);
                CHECK(item.rect.x1 <= item.clip.x1 + 0.5f);
                CHECK(item.rect.x0 >= item.clip.x0 - 0.5f);
            }
        }
        ui::e2e::ItemRegistry::get().enable(false);
    }
}

TEST_CASE("The review panel's control row fits at a wide, a medium and a narrow width", "[ui][layout][narrow][adr2672]") {
    ResultGroup g;
    for (const char* job : {"job-1", "job-2"}) {
        ResultCard card;
        card.job = job;
        card.title = "a result with a fairly long title";
        card.image = std::string("/nonexistent/") + job + ".png";
        card.present = true;
        card.kind = ResultKind::Still;
        card.iteration = "it-1";
        card.n = 1;
        g.cards.push_back(card);
    }
    const std::vector<ResultGroup> groups{g};
    for (const float width : {900.0f, 480.0f, 300.0f}) {
        for (const ViewMode mode : {ViewMode::Single, ViewMode::Wipe}) {
            INFO("panel width " << width << ", mode " << static_cast<int>(mode));
            Context c(1440.0f);
            REQUIRE(c.fontsOk);
            ResultViewer viewer;
            pickA(viewer.state(), "job-1");
            pickB(viewer.state(), "job-2");
            setMode(viewer.state(), mode);
            const auto draw = [&] {
                ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
                ImGui::SetNextWindowSize(ImVec2(width, 600.0f));
                ImGui::Begin("results", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
                ImGui::TextUnformatted("Results");
                ImGui::SameLine();
                viewer.drawControls(groups);
                viewer.draw(groups, ImVec2(0.0f, 400.0f));
                ImGui::End();
            };
            for (int i = 0; i < 3; ++i) {
                c.frame(draw);
            }
            float w = 0.0f;
            const float over = overflow("results", w);
            INFO("its widest item runs " << over << " pt past its edge");
            CHECK(over <= 0.5f);
        }
    }
}
