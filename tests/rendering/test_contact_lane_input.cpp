// The timeline's Contacts lane (ADR-3234), driven by REAL ImGui mouse events through the real Sequence panel, a real
// session and a real engine: its button reads the piece, a mark under the pointer is clicked, and the playhead goes to
// that moment. Headless ImGui (no window, no GPU).

#include "rendering/imgui_errors.hpp"
#include "api/session.hpp"
#include "app/contact_scan.hpp"
#include "app/engine.hpp"
#include "support/contact_clearing.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/sequence_panel.hpp"
#include "ui/session/availability.hpp"
#include "ui/session/session_client.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

#include <chrono>
#include <cmath>
#include <fstream>
#include <thread>

using namespace avgen;
using nlohmann::json;

namespace {

class Strip {
public:
    Strip() {
        const std::filesystem::path file = test::contacts::scratch() / "lane.scene.json";
        std::ofstream(file) << test::contacts::clearing().dump();
        REQUIRE(engine.loadFile(file).has_value());
        seq::Sequence piece;
        piece.shots.push_back(seq::Shot{.name = "walk", .startSeconds = 0.0, .durationSeconds = 8.0});
        REQUIRE(engine.setSequence(std::move(piece)).has_value());
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Studio, "lane-test", "1"};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        session = std::move(*made);
        session->pump();
        client = std::make_unique<ui::session::SessionClient>(*session);
        availability = std::make_unique<ui::session::AvailabilityCache>(*session);
        panel.client = client.get();
        panel.availability = availability.get();
        ctx_ = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 420.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
        frames(3);
    }
    ~Strip() { ImGui::DestroyContext(ctx_); }
    Strip(const Strip&) = delete;
    Strip& operator=(const Strip&) = delete;

    void frame() {
        session->pump();
        client->beginFrame();
        (void)engine.serviceSeekRequest(0.0);
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("Sequence", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize);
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
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            frame();
        }
    }
    void click(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frames(2);
    }
    [[nodiscard]] float xOf(double seconds) const {
        const auto& strip = panel.stripRect();
        return panel.contactsArea().x + static_cast<float>((seconds - strip.viewSeconds) / strip.spanSeconds) * panel.contactsArea().width;
    }

    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> session;
    std::unique_ptr<ui::session::SessionClient> client;
    std::unique_ptr<ui::session::AvailabilityCache> availability;
    ui::SequencePanel panel;

private:
    ImGuiContext* ctx_ = nullptr;
};

} // namespace

TEST_CASE("the Contacts lane finds the contacts and goes to the one that is clicked", "[ui][timeline][contact][adr3234]") {
    Strip s;
    // Always there, before anything is known, with its button live.
    REQUIRE(s.panel.contactsArea().height > 8.0f);
    REQUIRE(s.panel.contactsArea().find);
    CHECK(s.panel.contactLane().marks().empty());
    const float laneY = s.panel.contactsArea().y + 0.5f * s.panel.contactsArea().height;

    s.click(ImVec2(s.panel.contactsArea().findX, laneY));
    CHECK_FALSE(s.panel.contactsArea().find); // being read: the button stays where it is and rests
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!s.panel.contactsArea().current && std::chrono::steady_clock::now() < deadline) {
        s.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(s.panel.contactsArea().current);
    CHECK_FALSE(s.panel.contactsArea().find);
    CHECK(s.panel.contactsArea().y + 0.5f * s.panel.contactsArea().height == laneY); // nothing moved
    REQUIRE(s.panel.contactLane().marks().size() > 20);

    // A mark that stands alone, so that the pointer can only mean that one.
    const auto& marks = s.panel.contactLane().marks();
    double wanted = -1.0;
    for (std::size_t i = 1; i + 1 < marks.size(); ++i) {
        if (marks[i].begin > 2.0 && marks[i].begin - marks[i - 1].begin > 0.08 && marks[i + 1].begin - marks[i].begin > 0.08) {
            wanted = marks[i].begin;
            break;
        }
    }
    REQUIRE(wanted > 0.0);
    REQUIRE(std::abs(s.engine.timelineClock().seconds - wanted) > 0.5);
    s.click(ImVec2(s.xOf(wanted) + 2.0f, laneY)); // a little beside it
    CHECK(s.engine.positionSeconds() == Catch::Approx(wanted).margin(1e-6)); // the moment itself, not the pointer's

    // An edit makes the reading old: the marks stay, the button comes back.
    const auto moved = s.session->call("scene.set_node_transform", json{{"name", "ash"}, {"position", json::array({5.0, 0.0, 5.0})}});
    REQUIRE(moved.success);
    s.frames(2);
    CHECK_FALSE(s.panel.contactsArea().current);
    CHECK(s.panel.contactsArea().find);
    CHECK(s.panel.contactLane().marks().size() > 20);
}
