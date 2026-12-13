// ADR-2672: a panel dragged narrow never clips a label or a field, and nothing overflows the panel. The owner, 13 Dec:
// "form elements and text are being cut off when I re-drag the sections".
//
// What is checked, in a headless ImGui context with docking (no window, no GPU): the Render workspace's three docked
// regions (Settings with every folded section open, Video output and the hybrid renderer so every row shows, Jobs and
// Outputs) and the review panel's control row (comparing, so the A and B pickers show) are laid out at a wide, a medium
// and a narrow width. After each frame, every window's widest item (`DC.CursorMaxPos.x`, which every item and every
// line of text extends) must end inside the window's work rectangle: an item past it is cut off by the panel's edge.
//
// In this binary because it needs the interface fonts (avgen_platform).

#include "api/session.hpp"
#include "app/engine.hpp"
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

void openHeader(const char* window, const char* label) {
    ImGuiWindow* w = ImGui::FindWindowByName(window);
    REQUIRE(w != nullptr);
    w->DC.StateStorage->SetInt(w->GetID(label), 1);
}

} // namespace

TEST_CASE("Render: every row fits its panel at a wide, a medium and a narrow width", "[ui][layout][narrow][adr2672]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost apiHost(engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Studio, "narrow-layout-test", "1"};
    auto session = api::Session::create(std::move(o), apiHost);
    REQUIRE(session.has_value());
    (*session)->pump();
    session::SessionClient client(**session);
    studio::StudioStore store;

    // The display widths give the Settings region about 490, 306 and 211 points (the layout's 34%).
    for (const float display : {1440.0f, 900.0f, 620.0f}) {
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

        bool first = true;
        const auto draw = [&] {
            const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
            ws.draw(dock, first);
            first = false;
        };
        c.frame(draw);
        c.frame(draw);
        openHeader("Settings###render.settings", "Project encoding");
        openHeader("Settings###render.settings", "While rendering");
        for (int i = 0; i < 3; ++i) {
            c.frame(draw);
        }
        for (const char* name : {"Settings###render.settings", "Jobs###render.jobs", "Outputs###render.outputs"}) {
            float width = 0.0f;
            const float over = overflow(name, width);
            INFO(name << " is " << width << " pt wide; its widest item runs " << over << " pt past its edge");
            CHECK(over <= 0.5f);
        }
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
