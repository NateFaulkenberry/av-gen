// Perform's page, drawn by Dear ImGui with no window and no device, and clicked (ADR-3343).

#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/live_mode.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/workspace/perform_workspace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>

#include <memory>
#include <optional>
#include <vector>

using namespace avgen;
namespace st = avgen::ui::studio;
namespace us = avgen::ui::session;

// ---- the projection button in Perform (ADR-3343) --------------------------------------------------------------------

namespace {

// Perform on its own: an engine with no window and no device, ImGui with no renderer.
struct Page {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    st::StudioStore store;
    app::PerformController controller{host, store};
    st::EnginePerformerPort port{engine};
    std::unique_ptr<api::Session> session;
    std::optional<us::SessionClient> client;
    ImGuiContext* ctx = nullptr;
    std::optional<ui::workspace::PerformWorkspace> perform;

    Page() {
        auto made = api::Session::create(api::SessionOptions{}, host);
        REQUIRE(made.has_value());
        session = std::move(*made);
        client.emplace(*session);
        ctx = ImGui::CreateContext();
        ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 720.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
        perform.emplace(*client, store, controller, port);
    }
    ~Page() {
        perform.reset();
        ImPlot::DestroyContext();
        ImGui::DestroyContext(ctx);
    }
    void frame() {
        session->pump();
        client->beginFrame();
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        perform->update(st::Clock::now(), 1.0 / 60.0);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(io.DisplaySize);
        perform->draw(0);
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
    // Where a button of the top bar is, found by pointing along it.
    std::optional<ImVec2> find(const char* id) {
        ImGuiIO& io = ImGui::GetIO();
        for (float y = 8.0f; y < 60.0f; y += 6.0f) {
            for (float x = 0.0f; x < io.DisplaySize.x; x += 12.0f) {
                io.AddMousePosEvent(x, y);
                frame();
                const ImGuiWindow* over = ctx->HoveredWindow;
                if (over != nullptr && ctx->HoveredIdPreviousFrame != 0 &&
                    ctx->HoveredIdPreviousFrame == const_cast<ImGuiWindow*>(over)->GetID(id)) {
                    return ImVec2(x, y);
                }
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
        frame();
    }
};

} // namespace

TEST_CASE("Perform stops the projection on a plain click", "[ui][perform][projection]") {
    Page page;
    bool projecting = true;
    int starts = 0;
    int stops = 0;
    auto& perform = *page.perform;
    std::vector<ImVec2> rooms;
    perform.host.liveRoom = [&](float w, float h) { rooms.emplace_back(w, h); };
    perform.host.projecting = [&] { return projecting; };
    perform.host.startProjection = [&] { ++starts; projecting = true; };
    perform.host.stopProjection = [&] { ++stops; projecting = false; };

    page.frame();
    page.frame();

    // no picture here, but the show is still asked to be drawn every frame, at one size
    rooms.clear();
    page.frame();
    page.frame();
    REQUIRE(rooms.size() == 2);
    CHECK(rooms[0].x > 500.0f);
    CHECK(rooms[0].y > 200.0f);
    CHECK(rooms[1].x == rooms[0].x);
    CHECK(rooms[1].y == rooms[0].y);

    const std::optional<ImVec2> button = page.find("Stop projection##projection");
    REQUIRE(button.has_value());

    page.click(*button);
    CHECK(stops == 1);
    CHECK_FALSE(projecting);
    CHECK(starts == 0); // the release that stopped it does not press the Start in its place

    page.click(*button); // and Start is still a click
    CHECK(starts == 1);
    CHECK(projecting);
}

TEST_CASE("Perform's Record button starts and stops with a click, and says when it cannot", "[ui][perform][take]") {
    Page page;
    ui::workspace::RecordFacts facts;
    int presses = 0;
    page.perform->host.recordFacts = [&] { return facts; };
    page.perform->host.toggleRecord = [&] {
        ++presses;
        facts.recording = !facts.recording;
    };
    page.frame();
    page.frame();
    const std::optional<ImVec2> button = page.find("###perform.record");
    REQUIRE(button.has_value());

    page.click(*button);
    CHECK(presses == 1);
    CHECK(facts.recording);
    page.click(*button); // the same place stops it, on one click
    CHECK(presses == 2);
    CHECK_FALSE(facts.recording);

    facts.refusal = "Save the project first";
    page.frame();
    page.click(*button);
    CHECK(presses == 2);
}
