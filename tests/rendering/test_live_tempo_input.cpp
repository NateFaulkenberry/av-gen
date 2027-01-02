// ADR-3359: typing a tempo on the transport bar while live, with REAL ImGui mouse and key events (one a frame)
// through the real TransportBar on a real live engine. Headless ImGui, no window and no device.
#include "rendering/imgui_errors.hpp"
#include "app/engine.hpp"
#include "app/control_hub.hpp"
#include "core/time.hpp"
#include "ui/live_tempo_row.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/transport_bar.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <array>
#include <chrono>
#include <functional>
#include <string>
#include <thread>

using namespace avgen;

namespace {

struct Screen {
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    ui::TransportBar bar;
    ImGuiContext* context = nullptr;

    // What the window holds; the transport bar when not said.
    std::function<void()> content;
    std::string text; // every word drawn last frame

    explicit Screen(bool live = true) {
        engine.setLiveControl(false);
        if (live) {
            REQUIRE(engine.applyProjectBlocks({{"sonic", {{"live", true}}}}).has_value());
        }
        context = ImGui::CreateContext();
        testui::failOnImGuiErrors();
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
        ImGui::LogToBuffer();
        if (content) {
            content();
        } else {
            bar.draw(engine);
        }
        text = ImGui::GetCurrentContext()->LogBuffer.c_str();
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
    }
    void settle() {
        for (int i = 0; i < 3; ++i) {
            frame();
        }
    }
    void hover(const ui::TransportBar::FieldRect& r) {
        REQUIRE(r.maxX > r.minX);
        frame([&](ImGuiIO& io) { io.AddMousePosEvent((r.minX + r.maxX) * 0.5f, (r.minY + r.maxY) * 0.5f); });
        frame();
    }
    void click(const ui::TransportBar::FieldRect& r) {
        hover(r);
        frame([](ImGuiIO& io) { io.AddMouseButtonEvent(0, true); });
        frame([](ImGuiIO& io) { io.AddMouseButtonEvent(0, false); });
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

TEST_CASE("live tempo: Tap and Beat 1 now clicked in the live tempo row", "[ui][live-tempo][adr3359]") {
    Screen s;
    ui::LiveTempoRects rects;
    s.content = [&] { ui::drawLiveTempo(s.engine, &rects); };
    s.settle();
    CHECK(std::string(ui::liveTempoFrom(s.engine)) == "Set here");
    for (int i = 0; i < 70; ++i) {
        s.frame();
    }
    REQUIRE(static_cast<int>(s.signal("beat.count")) % 4 != 0);
    s.click(rects.beatOne);
    s.frame();
    CHECK(static_cast<int>(s.signal("beat.count")) % 4 == 0);
    s.click(rects.tap);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    s.click(rects.tap);
    s.frame();
    REQUIRE(s.engine.tempoOverride().available);
    CHECK(s.engine.tempoOverride().bpm == Catch::Approx(100.0).margin(12.0));
}

TEST_CASE("live tempo: the row's tempo and Tap cannot act while a MIDI clock drives", "[ui][live-tempo][adr3359]") {
    Screen s;
    ui::LiveTempoRects rects;
    s.content = [&] {
        s.engine.control().injectMidi(std::array<std::uint8_t, 1>{0xF8});
        ui::drawLiveTempo(s.engine, &rects);
    };
    for (int i = 0; i < 90; ++i) {
        s.frame();
    }
    CHECK(std::string(ui::liveTempoFrom(s.engine)) == "From MIDI clock");
    s.click(rects.tap);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    s.click(rects.tap);
    CHECK_FALSE(s.engine.tempoOverride().available);
    // Dragging the tempo does nothing either.
    s.hover(rects.tempo);
    s.frame([](ImGuiIO& io) { io.AddMouseButtonEvent(0, true); });
    for (int i = 1; i <= 6; ++i) {
        const float x = (rects.tempo.minX + rects.tempo.maxX) * 0.5f + static_cast<float>(i) * 10.0f;
        const float y = (rects.tempo.minY + rects.tempo.maxY) * 0.5f;
        s.frame([&](ImGuiIO& io) { io.AddMousePosEvent(x, y); });
    }
    s.frame([](ImGuiIO& io) { io.AddMouseButtonEvent(0, false); });
    CHECK_FALSE(s.engine.tempoOverride().available);
}

TEST_CASE("live tempo: the transport bar's beat button says Beat 1 now while live", "[ui][live-tempo][adr3359]") {
    Screen s;
    s.settle();
    for (int i = 0; i < 70; ++i) {
        s.frame();
    }
    CHECK(s.text.find("Beat 1 now") != std::string::npos);
    CHECK(s.text.find("Mark beat") == std::string::npos);
    REQUIRE(static_cast<int>(s.signal("beat.count")) % 4 != 0);
    s.click(s.bar.beatButton());
    s.frame();
    CHECK(static_cast<int>(s.signal("beat.count")) % 4 == 0);
    CHECK_FALSE(s.engine.beatAnchor().has_value()); // a live mark is not the file's
}

TEST_CASE("the Modulation tab says what drives the tempo, and its Start and Stop box", "[ui][live-tempo][adr3359]") {
    ui::TempoSourceRects rects;
    {
        Screen live;
        live.content = [&] { ui::drawTempoSource(live.engine, 0, &rects); };
        live.settle();
        CHECK(live.text.find("The transport") != std::string::npos);
        CHECK(live.text.find("120.0 bpm") != std::string::npos);
        live.click(rects.transport);
        CHECK_FALSE(live.engine.control().map().midiTransport); // never on live input
    }
    Screen file(false);
    file.content = [&] { ui::drawTempoSource(file.engine, 0, &rects); };
    file.settle();
    CHECK(file.text.find("The song") != std::string::npos);
    file.click(rects.transport);
    CHECK(file.engine.control().map().midiTransport);
}

TEST_CASE("the clock device is chosen from the connected ones", "[ui][midi][adr3359]") {
    Screen s;
    ui::TransportBar::FieldRect rect;
    std::string saved = "untouched";
    float line = 0.0f;
    float padding = 0.0f;
    s.content = [&] {
        line = ImGui::GetTextLineHeightWithSpacing();
        padding = ImGui::GetStyle().WindowPadding.y;
        ui::drawClockDevice(s.engine, [&](const std::string& id) { saved = id; }, &rect);
    };
    s.engine.control().injectMidi(std::array<std::uint8_t, 1>{0xF8}, "desk");
    s.settle();
    s.click(rect);
    s.settle();
    // The list opens under the box: the automatic line first, then the device.
    ui::TransportBar::FieldRect row = rect;
    row.minY = rect.maxY + padding + line;
    row.maxY = row.minY + line;
    s.click(row);
    s.settle();
    CHECK(s.engine.control().clockDevice() == "inject:desk");
    CHECK(saved == "inject:desk");
}
