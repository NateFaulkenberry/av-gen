// ADR-3445: the sound level meters. The shared ballistics, and where each panel uses them. No window and no device.

#include "rendering/imgui_errors.hpp"
#include "app/engine.hpp"
#include "audio/synthetic_capture.hpp"
#include "core/time.hpp"
#include "ui/control_panel.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/level_meter.hpp"
#include "ui/studio/store.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <implot.h>

#include <functional>
#include <optional>
#include <algorithm>

#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

using namespace avgen::ui;

TEST_CASE("a level meter falls at the same rate at any frame rate and reads silence without moving",
          "[ui][meters][adr3445]") {
    const auto after = [](int fps) {
        kit::Meter m = kit::silentMeter();
        for (int i = 0; i < fps / 2; ++i) {
            kit::stepDb(m, -6.0f, 1.0 / fps);
        }
        CHECK(m.value == Catch::Approx(-6.0));
        for (int i = 0; i < fps; ++i) { // one second of nothing
            kit::stepDb(m, -120.0f, 1.0 / fps);
        }
        return m.value;
    };
    CHECK(after(30) == Catch::Approx(-28.0).margin(0.05));
    CHECK(after(60) == Catch::Approx(after(30)).margin(0.05));
    CHECK(after(120) == Catch::Approx(after(30)).margin(0.05));

    kit::Meter quiet = kit::silentMeter();
    for (int i = 0; i < 120; ++i) {
        kit::stepDb(quiet, i % 2 == 0 ? -200.0f : -120.0f, 1.0 / 60.0);
        CHECK(quiet.number == -120.0);
    }
}

TEST_CASE("a level meter's number changes at most five times a second", "[ui][meters][adr3445]") {
    kit::Meter m = kit::silentMeter();
    int changes = 0;
    double last = m.number;
    for (int i = 0; i < 60; ++i) {
        kit::stepDb(m, i % 2 == 0 ? -3.0f : -40.0f, 1.0 / 60.0);
        changes += m.number != last ? 1 : 0;
        last = m.number;
    }
    CHECK(changes <= 5);
}

TEST_CASE("the number beside a level bar stays where it is, in a narrow window too", "[ui][meters][adr3445]") {
    ImGuiContext* context = ImGui::CreateContext();
    testui::failOnImGuiErrors();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(800.0f, 600.0f);
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    for (const float width : {600.0f, 160.0f}) {
        float first = -1.0f;
        for (const float db : {-120.0f, -60.0f, -37.0f, -6.0f, 0.0f}) {
            io.DeltaTime = 1.0f / 60.0f;
            ImGui::NewFrame();
            ImGui::SetNextWindowSize(ImVec2(width, 200.0f));
            ImGui::Begin("meter");
            char text[32];
            std::snprintf(text, sizeof text, "%.0f dBFS", static_cast<double>(db));
            const float right = kit::levelBar(kit::dbBar(db), text, "-120 dBFS");
            CHECK(right <= ImGui::GetWindowPos().x + width);
            ImGui::End();
            ImGui::Render();
            for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
                if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                    t->SetTexID(static_cast<ImTextureID>(1));
                    t->SetStatus(ImTextureStatus_OK);
                }
            }
            if (first < 0.0f) {
                first = right;
            }
            CHECK(right == Catch::Approx(first).margin(0.5));
        }
    }
    ImGui::DestroyContext(context);
}

TEST_CASE("Show setup's input meter rises with the sound, is stepped once a frame and empties when the input closes",
          "[ui][meters][adr3445]") {
    using namespace avgen;
    app::Engine engine{app::EngineMode::Live};
    engine.setLiveControl(false);
    audio::SyntheticCaptureConfig config;
    config.realtime = false;
    auto backend = std::make_unique<audio::SyntheticCapture>(config);
    audio::SyntheticCapture* device = backend.get();
    REQUIRE(engine.useAudioInputBackend(std::move(backend)).has_value());
    REQUIRE(engine.setLiveSonic(true).has_value());

    ImGuiContext* context = ImGui::CreateContext();
    testui::failOnImGuiErrors();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(800.0f, 600.0f);
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ui::studio::StudioStore store;
    ui::ControlPanel panel(store);
    FixedStepClock clock{60.0};
    const auto frame = [&] {
        engine.update(engine.tick(clock));
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        const double value = panel.inputMeter(engine).value;
        CHECK(panel.inputMeter(engine).value == value); // Perform asking too does not step it again
        ImGui::EndFrame();
        return value;
    };
    double shown = -120.0;
    for (int i = 0; i < 180 && shown <= -100.0; ++i) {
        device->pump(6);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        shown = frame();
    }
    CHECK(shown > -100.0);
    engine.stopAudioInput();
    CHECK(frame() == -120.0);
    ImGui::DestroyContext(context);
}

namespace {

// A live engine on a synthetic input, and ImGui with no renderer.
struct MeterPage {
    avgen::app::Engine engine{avgen::app::EngineMode::Live};
    avgen::audio::SyntheticCapture* device = nullptr;
    avgen::ui::studio::StudioStore store;
    ImGuiContext* context = nullptr;
    std::optional<avgen::ui::ControlPanel> panel;
    avgen::FixedStepClock clock{60.0};

    MeterPage() {
        engine.setLiveControl(false);
        avgen::audio::SyntheticCaptureConfig config;
        config.realtime = false;
        auto backend = std::make_unique<avgen::audio::SyntheticCapture>(config);
        device = backend.get();
        REQUIRE(engine.useAudioInputBackend(std::move(backend)).has_value());
        REQUIRE(engine.setLiveSonic(true).has_value());
        context = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = ImVec2(800.0f, 2000.0f);
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(avgen::ui::kit::loadFonts());
        panel.emplace(store);
    }
    ~MeterPage() {
        panel.reset();
        ImPlot::DestroyContext();
        ImGui::DestroyContext(context);
    }
    void frame(const std::function<void()>& draw) {
        engine.update(engine.tick(clock));
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(700.0f, 1900.0f));
        ImGui::Begin("page");
        draw();
        ImGui::End();
        ImGui::Render();
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            }
        }
    }
    void pump() {
        device->pump(6);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
};

} // namespace

TEST_CASE("Show setup's channel meters rise through the shared meter", "[ui][meters][adr3445]") {
    MeterPage page;
    const auto draw = [&] { page.panel->drawLiveAudio(page.engine); };
    double first = 0.0;
    for (int i = 0; i < 180 && first <= 0.0; ++i) {
        page.pump();
        page.frame(draw);
        const auto& meters = page.panel->channelMeters();
        first = meters.empty() ? 0.0 : meters[0].value;
    }
    REQUIRE(first > 0.0);
    for (int i = 0; i < 30; ++i) {
        page.pump();
        page.frame(draw);
    }
    CHECK(page.panel->channelMeters()[0].value > first); // the bar was still on its way up: no jump to the level
}

TEST_CASE("the Sonic bars fall away when nothing is heard, and do not drop at once", "[ui][meters][adr3445]") {
    MeterPage page;
    REQUIRE(page.engine.applyProjectBlocks({{"sonic", {{"live", true}}}}).has_value());
    const auto draw = [&] { page.panel->drawSonic(page.engine); };
    const auto loudest = [&] {
        double most = 0.0;
        for (const auto& [name, meter] : page.panel->sonicMeters()) {
            most = std::max(most, meter.value);
        }
        return most;
    };
    for (int i = 0; i < 180; ++i) {
        page.pump();
        page.frame(draw);
    }
    const double full = loudest();
    REQUIRE(full > 0.05);
    page.engine.stopAudioInput();
    REQUIRE(page.engine.setLiveSonic(false).has_value());
    page.frame(draw);
    CHECK(loudest() > 0.0);
    CHECK(loudest() < full);
    for (int i = 0; i < 400; ++i) {
        page.frame(draw);
    }
    CHECK(loudest() == 0.0);
}
