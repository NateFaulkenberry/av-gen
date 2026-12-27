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

#include <optional>
#include <vector>

using namespace avgen;
namespace st = avgen::ui::studio;
namespace us = avgen::ui::session;

// ---- the projection button in Perform (ADR-3343) --------------------------------------------------------------------

TEST_CASE("Perform stops the projection on a plain click", "[ui][perform][projection]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    st::StudioStore store;
    app::PerformController controller(host, store);
    st::EnginePerformerPort port(engine);
    auto options = api::SessionOptions{};
    auto session = api::Session::create(std::move(options), host);
    REQUIRE(session.has_value());
    us::SessionClient client(**session);

    ImGuiContext* ctx = ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    REQUIRE(ui::kit::loadFonts());

    bool projecting = true;
    int starts = 0;
    int stops = 0;
    ui::workspace::PerformWorkspace perform(client, store, controller, port);
    std::vector<ImVec2> rooms;
    perform.host.liveRoom = [&](float w, float h) { rooms.emplace_back(w, h); };
    perform.host.projecting = [&] { return projecting; };
    perform.host.startProjection = [&] { ++starts; projecting = true; };
    perform.host.stopProjection = [&] { ++stops; projecting = false; };

    const auto frame = [&] {
        (*session)->pump();
        client.beginFrame();
        io.DeltaTime = 1.0f / 60.0f;
        perform.update(st::Clock::now(), 1.0 / 60.0);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(io.DisplaySize);
        perform.draw(0);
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
    };
    frame();
    frame();

    // no picture here, but the show is still asked to be drawn every frame, at one size
    rooms.clear();
    frame();
    frame();
    REQUIRE(rooms.size() == 2);
    CHECK(rooms[0].x > 500.0f);
    CHECK(rooms[0].y > 200.0f);
    CHECK(rooms[1].x == rooms[0].x);
    CHECK(rooms[1].y == rooms[0].y);

    // where the button is, found by pointing along the top of the page
    std::optional<ImVec2> button;
    for (float y = 8.0f; y < 60.0f && !button; y += 6.0f) {
        for (float x = 0.0f; x < io.DisplaySize.x && !button; x += 12.0f) {
            io.AddMousePosEvent(x, y);
            frame();
            const ImGuiWindow* over = ctx->HoveredWindow;
            if (over != nullptr && ctx->HoveredIdPreviousFrame != 0 &&
                ctx->HoveredIdPreviousFrame == const_cast<ImGuiWindow*>(over)->GetID("Stop projection##projection")) {
                button = ImVec2(x, y);
            }
        }
    }
    REQUIRE(button.has_value());
    const auto click = [&] {
        io.AddMousePosEvent(button->x, button->y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
        frame();
    };

    click();
    CHECK(stops == 1);
    CHECK_FALSE(projecting);
    CHECK(starts == 0); // the release that stopped it does not press the Start in its place

    click(); // and Start is still a click
    CHECK(starts == 1);
    CHECK(projecting);

    ImPlot::DestroyContext();
    ImGui::DestroyContext(ctx);
}
