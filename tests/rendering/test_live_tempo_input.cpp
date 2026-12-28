// ADR-3359: typing a tempo on the transport bar while live, with REAL ImGui mouse and key events (one a frame)
// through the real TransportBar on a real live engine. Headless ImGui, no window and no device.
#include "app/engine.hpp"
#include "core/time.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/transport_bar.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <imgui.h>

#include <functional>

using namespace avgen;

namespace {

struct Screen {
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    ui::TransportBar bar;
    ImGuiContext* context = nullptr;

    Screen() {
        engine.setLiveControl(false);
        REQUIRE(engine.applyProjectBlocks({{"sonic", {{"live", true}}}}).has_value());
        context = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1600.0f, 400.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        static_cast<void>(ui::kit::loadFonts());
    }
    ~Screen() { ImGui::DestroyContext(context); }
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;

    void frame(const std::function<void(ImGuiIO&)>& input = {}) {
        engine.update(engine.tick(clock));
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        if (input) {
            input(io);
        }
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImVec2(1600.0f, 200.0f));
        ImGui::Begin("transport");
        bar.draw(engine);
        ImGui::End();
        ImGui::Render();
    }
    float signal(const char* name) {
        const auto id = engine.signals().find(name);
        REQUIRE(id.has_value());
        return engine.signals().value(*id);
    }
};

} // namespace

TEST_CASE("live tempo: a tempo typed on the transport bar while live drives the beat", "[ui][live-tempo][adr3359]") {
    Screen s;
    for (int i = 0; i < 3; ++i) {
        s.frame();
    }
    const auto field = s.bar.tempoField();
    REQUIRE(field.maxX > field.minX); // the tempo is there to set, with nothing loaded and nothing typed yet
    const ImVec2 at((field.minX + field.maxX) * 0.5f, (field.minY + field.maxY) * 0.5f);
    s.frame([&](ImGuiIO& io) { io.AddMousePosEvent(at.x, at.y); });
    s.frame();
    for (int click = 0; click < 2; ++click) {
        s.frame([](ImGuiIO& io) { io.AddMouseButtonEvent(0, true); });
        s.frame([](ImGuiIO& io) { io.AddMouseButtonEvent(0, false); });
    }
    s.frame([](ImGuiIO& io) { io.AddInputCharactersUTF8("96"); });
    s.frame([](ImGuiIO& io) { io.AddKeyEvent(ImGuiKey_Enter, true); });
    s.frame([](ImGuiIO& io) { io.AddKeyEvent(ImGuiKey_Enter, false); });
    s.frame();
    CHECK(s.signal("beat.bpm") == Catch::Approx(96.0f));
    CHECK(s.engine.tempo().bpm == Catch::Approx(96.0));
}
