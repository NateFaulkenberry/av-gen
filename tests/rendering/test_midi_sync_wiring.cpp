// ADR-3359: the live tempo row and the clock device box are reached through the panels a person opens (Perform, Show
// setup, the MIDI panel), and the chosen device is kept in the settings file. Headless ImGui: no window, no device,
// and the settings go to a temporary folder.
#include "rendering/imgui_errors.hpp"
#include "api/session.hpp"
#include "app/control_hub.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/live_mode.hpp"
#include "app/settings.hpp"
#include "core/time.hpp"
#include "support/temp_dir.hpp"
#include "ui/control_panel.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/midi_clock_setting.hpp"
#include "ui/midi_panel.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/perform_workspace.hpp"
#include "ui/workspace/show_setup_workspace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <implot.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

using namespace avgen;
namespace us = avgen::ui::session;

namespace {

// Every word a window draws goes through ImGui's clipboard log: it ends when the window ends, and the clipboard is
// this string, not the machine's.
struct Ui {
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    ImGuiContext* context = nullptr;
    ImPlotContext* plots = nullptr;
    std::string text;

    Ui() {
        engine.setLiveControl(false);
        REQUIRE(engine.applyProjectBlocks({{"sonic", {{"live", true}}}}).has_value());
        context = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        plots = ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1600.0f, 6000.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = &text;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* words) {
            *static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) += words;
        };
        static_cast<void>(ui::kit::loadFonts());
    }
    ~Ui() {
        ImPlot::DestroyContext(plots);
        ImGui::DestroyContext(context);
    }
    Ui(const Ui&) = delete;
    Ui& operator=(const Ui&) = delete;

    void frame(const std::function<void()>& draw, const std::function<void(ImGuiIO&)>& input = {}) {
        engine.update(engine.tick(clock));
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        if (input) {
            input(io);
        }
        ImGui::NewFrame();
        text.clear();
        ImGui::LogToClipboard();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImVec2(1600.0f, 6000.0f));
        draw();
        ImGui::Render();
    }
    [[nodiscard]] bool shows(const char* words) const { return text.find(words) != std::string::npos; }
};

} // namespace

TEST_CASE("Show setup draws the live tempo in a card of its own", "[ui][live-tempo][adr3359]") {
    Ui ui;
    ui::studio::StudioStore store;
    ui::ControlPanel panel(store);
    ui::workspace::ShowSetupWorkspace setup;
    setup.host.facts = [] {
        ui::workspace::SetupFacts facts;
        facts.projectOpen = true;
        return facts;
    };
    setup.host.drawControl = [&](bool locked) { panel.drawLiveTempoCard(ui.engine, locked); }; // as Application does
    for (int i = 0; i < 4; ++i) {
        ui.frame([&] { setup.draw(0); });
    }
    INFO(ui.text);
    REQUIRE(ui.shows("Show setup"));
    CHECK(ui.shows("Set here"));
    CHECK(ui.shows("Beat 1 now"));
    CHECK(ui.shows("Tap"));
}

TEST_CASE("Perform draws the live tempo row among its controls", "[ui][live-tempo][adr3359]") {
    const auto home = testsupport::processTempDir() / "midi-sync-perform";
    std::filesystem::create_directories(home);
    Ui ui;
    app::EditSystem edits;
    edits.attach(&ui.engine);
    api::LocalHost host(ui.engine);
    us::OperatorRoots roots;
    roots.granted = {home};
    auto op = us::OperatorSession::create(host, ui.engine, edits, us::operatorSessionOptions(roots));
    REQUIRE(op.has_value());
    us::SessionClient client((*op)->session());
    ui::studio::StudioStore store;
    app::PerformController controller(host, store);
    ui::studio::EnginePerformerPort port(ui.engine);
    ui::workspace::PerformWorkspace perform(client, store, controller, port);
    for (int i = 0; i < 4; ++i) {
        ui.frame([&] { perform.draw(0); });
    }
    INFO(ui.text);
    REQUIRE(ui.shows("Leave Perform"));
    CHECK(ui.shows("from transport"));
    CHECK(ui.shows("Beat 1 now"));
    CHECK(ui.shows("Tap"));
    std::filesystem::remove_all(home);
}

TEST_CASE("the MIDI panel's clock device is chosen there, kept in the settings file and put back",
          "[ui][midi][settings][adr3359]") {
    const auto dir = testsupport::processTempDir() / "midi-sync-settings";
    std::filesystem::create_directories(dir);
    const auto file = dir / "settings.json";
    {
        Ui ui;
        ui::MidiPanel midi;
        app::AppSettings settings;
        int saves = 0;
        ui::keepClockDevice(ui.engine, midi, settings, [&] {
            ++saves;
            REQUIRE(settings.save(file).has_value());
        });
        midi.showTab(ui::MidiPanel::Tab::Devices);
        const auto draw = [&] {
            ImGui::Begin("MIDI");
            midi.draw(ui.engine);
            ImGui::End();
        };
        ui.engine.control().injectMidi(std::array<std::uint8_t, 1>{0xF8}, "desk");
        for (int i = 0; i < 4; ++i) {
            ui.frame(draw);
        }
        INFO(ui.text);
        REQUIRE(ui.shows("Clock from"));
        const auto box = midi.clockBox();
        REQUIRE(box.maxX > box.minX);
        const auto click = [&](float x, float y) {
            ui.frame(draw, [&](ImGuiIO& io) { io.AddMousePosEvent(x, y); });
            ui.frame(draw);
            ui.frame(draw, [](ImGuiIO& io) { io.AddMouseButtonEvent(0, true); });
            ui.frame(draw, [](ImGuiIO& io) { io.AddMouseButtonEvent(0, false); });
            ui.frame(draw);
            ui.frame(draw);
        };
        click((box.minX + box.maxX) * 0.5f, (box.minY + box.maxY) * 0.5f);
        // The list opens under the box: the automatic line first, then the device.
        const float line = ImGui::GetTextLineHeightWithSpacing();
        click((box.minX + box.maxX) * 0.5f, box.maxY + ImGui::GetStyle().WindowPadding.y + line * 1.5f);
        CHECK(ui.engine.control().clockDevice() == "inject:desk");
        CHECK(saves == 1);
    }
    // The next start of the app: the file is read and the device is set before anything is drawn.
    const auto loaded = app::AppSettings::load(file);
    REQUIRE(loaded.has_value());
    app::AppSettings settings = *loaded;
    Ui ui;
    ui::MidiPanel midi;
    ui::keepClockDevice(ui.engine, midi, settings, [] {});
    CHECK(ui.engine.control().clockDevice() == "inject:desk");
    std::filesystem::remove_all(dir);
}
