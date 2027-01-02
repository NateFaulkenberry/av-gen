// ADR-3419, with real ImGui mouse input: the MIDI input box on Show setup and "Listen to all inputs" in the MIDI panel
// when the saved device is switched off. Headless ImGui (no window, no GPU); the devices are a stand-in rack.

#include "rendering/imgui_errors.hpp"
#include "app/control_hub.hpp"
#include "app/engine.hpp"
#include "app/settings.hpp"
#include "audio/audio_file.hpp"
#include "core/time.hpp"
#include "support/fake_midi_backend.hpp"
#include "support/temp_dir.hpp"
#include "ui/control_panel.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/midi_input_setting.hpp"
#include "ui/midi_panel.hpp"
#include "ui/studio/store.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <implot.h>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

using namespace avgen;

namespace {

const std::string kKeys = "SE49 USB MIDI";
const std::string kPads = "Zildjian Pads";

struct Ui {
    testsupport::FakeMidiRack rack;
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    app::AppSettings settings;
    ui::studio::StudioStore store;
    ui::ControlPanel panel{store};
    ImGuiContext* context = nullptr;
    ImPlotContext* plots = nullptr;
    std::string text;
    int saves = 0;
    std::filesystem::path file = testsupport::processTempDir() / "midi-input-choice" / "settings.json";
    // What the next start of the app reads.
    [[nodiscard]] std::string saved() const {
        const auto loaded = app::AppSettings::load(file);
        return loaded.has_value() ? loaded->live.midiInput : std::string("(no file)");
    }

    explicit Ui(bool live = true) {
        rack.present = {kKeys};
        engine.setLiveControl(false);
        if (live) {
            REQUIRE(engine.applyProjectBlocks({{"sonic", {{"live", true}}}}).has_value());
        }
        settings.live.midiInput = kPads;
        engine.control().setMidiBackend(rack.factory());
        engine.control().map().midiEnabled = true;
        engine.control().map().midiFilter = kPads;
        engine.control().setLiveMidi(true);
        panel.settings.settings = &settings;
        panel.listMidiDevices = [this] {
            std::vector<control::MidiDeviceInfo> out;
            for (const std::string& name : rack.present) {
                control::MidiDeviceInfo info;
                info.name = name;
                out.push_back(info);
            }
            return out;
        };
        // As Application does it, saving to a file of the test's own.
        std::filesystem::create_directories(file.parent_path());
        ui::keepMidiInput(panel, settings, [this] {
            ++saves;
            REQUIRE(settings.save(file).has_value());
        });
        context = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        plots = ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1200.0f, 900.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = &text;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* words) {
            *static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) += words;
        };
        static_cast<void>(ui::kit::loadFonts());
        ui::e2e::ItemRegistry::get().enable(true);
    }
    ~Ui() {
        ui::e2e::ItemRegistry::get().enable(false);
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
        ImGui::SetNextWindowSize(ImVec2(1200.0f, 900.0f));
        ImGui::Begin("MIDI");
        draw();
        ImGui::End();
        ImGui::Render();
    }
    void click(const std::function<void()>& draw, float x, float y) {
        frame(draw, [&](ImGuiIO& io) { io.AddMousePosEvent(x, y); });
        frame(draw);
        frame(draw, [](ImGuiIO& io) { io.AddMouseButtonEvent(0, true); });
        frame(draw, [](ImGuiIO& io) { io.AddMouseButtonEvent(0, false); });
        frame(draw);
        frame(draw);
    }
    // Opens the input box and clicks the line at `index`.
    void choose(const std::function<void()>& draw, int index) {
        ui::e2e::Query box;
        box.label = "##live-midi";
        box.fullLabel = true;
        const ui::e2e::Item* item = ui::e2e::ItemRegistry::get().find(box);
        REQUIRE(item != nullptr);
        const ui::e2e::Rect at = item->rect;
        const auto x = static_cast<float>(at.x0) + 40.0f;
        click(draw, x, static_cast<float>(at.y0 + at.y1) * 0.5f);
        const float line = ImGui::GetTextLineHeightWithSpacing();
        click(draw, x, static_cast<float>(at.y1) + ImGui::GetStyle().WindowPadding.y + line * (static_cast<float>(index) + 0.5f));
    }
    [[nodiscard]] bool shows(const std::string& words) const { return text.find(words) != std::string::npos; }
};

} // namespace

TEST_CASE("The input box names a saved device that is off, and All MIDI inputs can be chosen over it",
          "[ui][midi][settings][adr3419]") {
    Ui ui;
    const auto draw = [&] { ui.panel.drawLiveMidi(ui.engine); };
    for (int i = 0; i < 4; ++i) {
        ui.frame(draw);
    }
    INFO(ui.text);
    CHECK(ui.shows(kPads + " (not connected)"));
    CHECK(ui.shows("is listening to all MIDI inputs until it is back"));
    ui.choose(draw, 0);
    CHECK(ui.saves == 1);
    CHECK(ui.saved() == "*");
    CHECK(ui.engine.control().map().midiFilter == "*");
    CHECK_FALSE(ui.shows("not connected"));
}

TEST_CASE("A connected device can be chosen over one that is off", "[ui][midi][settings][adr3419]") {
    Ui ui;
    const auto draw = [&] { ui.panel.drawLiveMidi(ui.engine); };
    for (int i = 0; i < 4; ++i) {
        ui.frame(draw);
    }
    ui.choose(draw, 1);
    CHECK(ui.saved() == kKeys);
    CHECK(ui.engine.control().map().midiFilter == kKeys);
}

TEST_CASE("Listen to all inputs in the MIDI panel is saved", "[ui][midi][settings][adr3419]") {
    Ui ui;
    ui.panel.midi.showTab(ui::MidiPanel::Tab::Devices);
    const auto draw = [&] { ui.panel.midi.draw(ui.engine); };
    for (int i = 0; i < 4; ++i) {
        ui.frame(draw);
    }
    INFO(ui.text);
    CHECK(ui.shows("All MIDI inputs"));
    CHECK(ui.shows("is not connected"));
    const auto button = ui.panel.midi.allInputsButton();
    REQUIRE(button.maxX > button.minX);
    ui.click(draw, (button.minX + button.maxX) * 0.5f, (button.minY + button.maxY) * 0.5f);
    CHECK(ui.engine.control().map().midiFilter == "*");
    CHECK(ui.saved() == "*");
    CHECK(ui.saves == 1);
}

TEST_CASE("The MIDI light and last note follow what is played while the scene reacts to the song, and say so",
          "[ui][midi][adr3419][adr3444]") {
    Ui ui(false);
    REQUIRE_FALSE(ui.engine.liveSonic());
    const auto wav = testsupport::processTempDir() / "midi-input-choice-song.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(std::vector<float>(4800, 0.0f), 1, 48000).writeWav(wav).has_value());
    REQUIRE(ui.engine.loadAudio(wav).has_value()); // with a song, the song drives the scene until an input is opened
    const auto draw = [&] { ui.panel.drawLiveMidi(ui.engine); };
    for (int i = 0; i < 4; ++i) {
        ui.frame(draw);
    }
    CHECK_FALSE(ui.shows("Receiving"));
    CHECK(ui.shows("Not connected")); // the one chosen
    REQUIRE(ui.rack.noteOn(kKeys, 60));
    ui.frame(draw);
    INFO(ui.text);
    CHECK(ui.shows("Receiving"));
    CHECK(ui.shows("C4, velocity"));
    CHECK(ui.shows("The song"));
}
