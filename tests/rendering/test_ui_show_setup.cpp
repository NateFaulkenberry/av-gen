// Show setup (ADR-2426, ADR-3453) as Application wires it, with REAL ImGui mouse input. No window, no GPU, no devices: the
// sound is made up. `[.show-setup-look]` (hidden) draws it into pictures: AVGEN_LOOK_DIR=<folder>.

#include "app/engine.hpp"
#include "app/output_manager.hpp"
#include "app/settings.hpp"
#include "audio/synthetic_capture.hpp"
#include "core/time.hpp"
#include "rendering/ui_page.hpp"
#include "ui/control_panel.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/show_setup_workspace.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <imgui.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace avgen;
namespace ws = avgen::ui::workspace;
using Catch::Matchers::WithinAbs;

namespace {

struct Setup {
    app::Engine engine{app::EngineMode::Live};
    FixedStepClock clock{60.0};
    audio::SyntheticCapture* device = nullptr;
    app::AppSettings settings;
    app::OutputManager outputs;
    ui::studio::StudioStore store;
    testui::Page page;
    ui::ControlPanel panel{store};
    ws::ShowSetupWorkspace setup;
    ws::SetupFacts facts;
    ui::studio::SetListView list;
    std::vector<std::pair<std::size_t, int>> moves;
    std::vector<std::size_t> removals;
    std::vector<std::vector<audio::InputSource>> sources;
    int starts = 0;
    int stops = 0;
    int reopened = 0;

    explicit Setup(ImVec2 size = ImVec2(1440.0f, 1000.0f), bool sound = true) : page(size) {
        engine.setLiveControl(false);
        if (sound) {
            audio::SyntheticCaptureConfig config;
            config.realtime = false;
            auto backend = std::make_unique<audio::SyntheticCapture>(config);
            device = backend.get();
            REQUIRE(engine.useAudioInputBackend(std::move(backend)).has_value());
            REQUIRE(engine.setLiveSonic(true).has_value());
        }
        facts.projectOpen = true;
        const auto row = [this](const char* name, bool found) {
            ui::studio::SetListRow r;
            r.index = static_cast<int>(list.rows.size());
            r.name = name;
            r.status = found ? "" : "File not found";
            r.tone = found ? ui::studio::Tone::Normal : ui::studio::Tone::Warn;
            list.rows.push_back(r);
        };
        row("Opening", true);
        row("Second Song", true);
        row("Slow One", false);
        row("Encore", true);
        facts.setListEntries = 4;
        facts.setListMissing = 1;
        panel.settings.settings = &settings;
        panel.outputs = &outputs;
        panel.listMidiDevices = [] { return std::vector<control::MidiDeviceInfo>{}; };
        panel.listAudioInputs = [] { return std::vector<audio::AudioDeviceInfo>{}; };
        panel.listDisplays = [] {
            return std::vector<app::ProjectionDisplay>{{.index = 0, .name = "Laptop screen", .width = 1728, .height = 1117, .primary = true},
                                                       {.index = 1, .name = "Projector", .width = 1920, .height = 1080}};
        };
        panel.onLiveInputSources = [this](std::vector<audio::InputSource> s) {
            sources.push_back(s);
            engine.setInputSources(std::move(s));
        };
        panel.onOutputsChanged = [this] { ++reopened; };
        ws::ShowSetupHost& h = setup.host;
        h.facts = [this] { return facts; };
        h.refresh = [this] { panel.refreshLiveDevices(); };
        h.drawSound = [this](bool locked) { panel.drawLiveAudio(engine, locked); };
        h.drawControl = [this](bool locked) {
            panel.drawLiveMidi(engine, locked);
            panel.drawLiveTempoCard(engine, locked);
            panel.drawLiveOsc(engine, locked);
        };
        h.drawProjection = [this](bool locked) { panel.drawLiveProjection(locked); };
        h.drawOutputs = [this](bool locked) {
            panel.drawOutputs(locked);
            panel.drawShare(locked);
        };
        h.drawQuality = [this](bool locked) { panel.drawLiveQuality(locked); };
        h.projecting = [this] { return panel.projection.active; };
        h.startProjection = [this] {
            ++starts;
            project(true);
        };
        h.stopProjection = [this] {
            ++stops;
            project(false);
        };
        h.setList = [this] { return list; };
        h.moveEntry = [this](std::size_t index, int delta) { moves.emplace_back(index, delta); };
        h.removeEntry = [this](std::size_t index) { removals.push_back(index); };
        h.takes = [] {
            return ws::TakesView{
                {{"Take 1", "4:12", "", false, false, true}, {"Take 2", "", "Recording", false, true, false}}};
        };
        page.body = [this] {
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
            setup.draw(0);
        };
        run(4);
    }
    void project(bool on) {
        panel.projection = {.active = on, .display = on ? "Projector" : "", .status = on ? "Projecting on Projector." : ""};
        facts.showActive = on;
        facts.projectionRunning = on;
    }
    void quality() { // as the app fills it once the live picture runs
        auto& q = panel.liveQuality;
        q.available = true;
        q.level = "High";
        q.gpuMs = 9.8;
        q.cpuMs = 4.1;
        q.internalWidth = 1632;
        q.internalHeight = 918;
        q.outputWidth = 1920;
        q.outputHeight = 1080;
        q.strategy = "resolution first";
        q.minimumLevel = "Emergency";
        q.paced = true;
    }
    void run(int n) {
        for (int i = 0; i < n; ++i) {
            if (device != nullptr) {
                device->pump(6);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            engine.update(engine.tick(clock));
            page.frame();
        }
    }
};

} // namespace

TEST_CASE("Start and Stop projection share one place, and a press does one thing", "[ui][setup][adr3453]") {
    Setup s;
    REQUIRE(s.page.find("Start projection") != nullptr);
    const auto at = s.page.find("Start projection")->rect;
    s.page.click("Start projection");
    CHECK(s.starts == 1);
    CHECK(s.stops == 0); // the Stop that took its place was not pressed too
    REQUIRE(s.page.find("Stop projection") != nullptr);
    CHECK_THAT(s.page.find("Stop projection")->rect.x0, WithinAbs(at.x0, 0.5));
    CHECK_THAT(s.page.find("Stop projection")->rect.y0, WithinAbs(at.y0, 0.5));
    CHECK(s.page.shows("On Projector"));
    s.page.click("Stop projection");
    CHECK(s.stops == 1);
    CHECK(s.starts == 1);
}

TEST_CASE("A running show locks the devices, the quality and the set list, and leaves the way out",
          "[ui][setup][adr3453]") {
    Setup s;
    s.quality();
    s.run(2);
    const auto disabled = [&s](const char* control) {
        INFO(control);
        const ui::e2e::Item* item = s.page.find(control, 1, false) != nullptr && std::string(control) == "##down"
                                        ? s.page.find(control, 1, false)
                                        : s.page.find(control, 0, false);
        REQUIRE(item != nullptr);
        return item->disabled;
    };
    const std::vector<const char*> closed{"##live-audio", "##live-midi", "Beat 1 now", "##quality",
                                          "Add the open project", "##down"};
    for (const char* control : closed) {
        if (std::string(control) != "Beat 1 now") { // it acts only with a live tempo
            CHECK_FALSE(disabled(control));
        }
    }
    s.project(true);
    s.run(2);
    CHECK(s.page.shows(ws::kShowRunningNote));
    for (const char* control : closed) {
        CHECK(disabled(control));
    }
    CHECK_FALSE(disabled("##projection-display"));
    CHECK_FALSE(disabled("Stop projection"));
}

TEST_CASE("The set list is put in order from its rows", "[ui][setup][adr3453]") {
    Setup s;
    CHECK(s.page.shows("4 projects in the set list, 1 not found"));
    CHECK(s.page.shows("1 file not found"));
    s.page.click("##up", 0); // the first cannot go up, nor the last down
    s.page.click("##down", 3);
    CHECK(s.moves.empty());
    s.page.click("##up", 2);
    s.page.click("##down", 1);
    CHECK(s.moves == std::vector<std::pair<std::size_t, int>>{{2, -1}, {1, 1}});
    CHECK(s.removals.empty());
    s.page.click("##remove", 3);
    CHECK(s.removals == std::vector<std::size_t>{3});
}

TEST_CASE("A channel is heard on its own from the sound card's table", "[ui][setup][adr3453]") {
    Setup s(ImVec2(2400.0f, 1200.0f));
    CHECK(s.page.shows("None used"));
    CHECK(s.page.find("##on") == nullptr);
    s.page.click("channels");
    s.page.click("##on");
    REQUIRE(s.sources.size() == 1);
    REQUIRE(s.sources[0].size() == 1);
    CHECK(s.sources[0][0].channel == 0);
    s.run(2);
    CHECK(s.page.shows("1 of 8 used"));
    s.page.click("##pair");
    REQUIRE(s.sources.size() == 2);
    CHECK(s.sources[1][0].pair);
    s.run(2);
    CHECK(s.page.shows("2 of 8 used"));
    s.page.click("##on");
    REQUIRE(s.sources.size() == 3);
    CHECK(s.sources[2].empty());
}

TEST_CASE("An output window is changed and removed from its part of the card", "[ui][setup][adr3453]") {
    Setup s(ImVec2(2400.0f, 1400.0f));
    app::OutputDesc desc;
    desc.name = "output1";
    REQUIRE(s.outputs.add(desc).has_value());
    s.run(2);
    CHECK(s.page.shows("1 closed"));
    s.page.click("More outputs");
    s.page.click("On top");
    CHECK(s.outputs.find("output1")->desc.alwaysOnTop);
    CHECK(s.reopened == 1);
    s.page.click("mapping");
    s.page.click("Across");
    CHECK(s.outputs.find("output1")->desc.mapping.flipX);
    CHECK(s.reopened == 1); // the picture in the window changes, and the window stays
    s.page.click("Reset");
    CHECK(s.outputs.find("output1")->desc.mapping.isIdentity());
    s.page.click("##remove"); // the outputs are drawn before the set list
    CHECK(s.outputs.find("output1") == nullptr);
}

TEST_CASE("What is wrong is said in the card's heading and on its row", "[ui][setup][adr3453]") {
    Setup s;
    s.quality();
    s.panel.liveQuality.unsustainable = true;
    s.panel.liveAudioProblem = "Studio interface was not found.";
    s.settings.projection.display = "Hall projector";
    s.run(2);
    CHECK(s.page.shows("Target not held"));
    CHECK(s.page.shows("Frames are still missed at the lowest quality (Emergency)."));
    CHECK(s.page.shows("Not heard"));
    CHECK(s.page.shows("Studio interface was not found."));
    CHECK(s.page.shows("Display not connected"));
    CHECK(s.page.shows("Hall projector is not connected."));
}

TEST_CASE("Every control of Show setup is inside the page at every width", "[ui][setup][adr3453]") {
    for (const float width : {2560.0f, 1720.0f, 1440.0f, 1000.0f, 620.0f}) {
        INFO(width);
        Setup s(ImVec2(width, 3400.0f));
        s.quality();
        s.run(3);
        for (const char* closed : {"channels", "OSC", "More outputs", "Share the picture", "limits"}) {
            s.page.click(closed);
        }
        s.run(2);
        for (const ui::e2e::Item& item : ui::e2e::ItemRegistry::get().items()) {
            if (item.labelled) {
                INFO(item.label << " in " << item.window);
                CHECK(item.rect.x0 >= 0.0);
                CHECK(item.rect.x1 <= static_cast<double>(width));
            }
        }
    }
}

TEST_CASE("Pictures of Show setup", "[.show-setup-look][gpu]") {
    const char* dir = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(dir != nullptr);
    const std::filesystem::path out(dir);
    std::filesystem::create_directories(out);
    const auto shoot = [&](const char* name, ImVec2 size, bool light, bool sound, const std::function<void(Setup&)>& change) {
        Setup s(size, sound);
        change(s);
        s.run(120);
        s.page.look.open(light);
        s.run(8);
        s.page.look.save(out / (std::string(name) + ".png"));
    };
    const auto usual = [](Setup& s) { s.quality(); };
    shoot("01-large-screen", ImVec2(2560.0f, 1300.0f), false, true, usual);
    shoot("02-laptop", ImVec2(1440.0f, 860.0f), false, true, usual);
    shoot("03-nothing-connected", ImVec2(1440.0f, 860.0f), false, false, [](Setup& s) {
        s.quality();
        s.list.rows.clear();
        s.facts.setListEntries = s.facts.setListMissing = 0;
        s.setup.host.takes = {};
    });
    shoot("04-during-a-show", ImVec2(1440.0f, 860.0f), false, true, [](Setup& s) {
        s.quality();
        s.project(true);
    });
    shoot("10-small-screen", ImVec2(1280.0f, 760.0f), false, true, usual);
    shoot("05-narrow", ImVec2(620.0f, 1700.0f), false, true, usual);
    shoot("06-laptop-light", ImVec2(1440.0f, 860.0f), true, true, usual);
    const auto everything = [](Setup& s) {
        s.quality();
        app::OutputDesc desc;
        desc.name = "output1";
        desc.width = 1920;
        desc.height = 1080;
        REQUIRE(s.outputs.add(desc).has_value());
        s.run(2);
        for (const char* closed : {"channels", "OSC", "More outputs", "mapping", "Share the picture", "limits"}) {
            s.page.click(closed);
        }
        s.page.click("##on");
        s.page.move(ImVec2(2.0f, 2.0f));
    };
    shoot("07-everything-open", ImVec2(2560.0f, 1900.0f), false, true, everything);
    shoot("08-everything-open-light", ImVec2(2560.0f, 1900.0f), true, true, everything);
    shoot("09-what-is-wrong", ImVec2(1440.0f, 1000.0f), false, true, [](Setup& s) {
        s.quality();
        s.panel.liveQuality.unsustainable = true;
        s.panel.liveAudioProblem = "Studio interface was not found.";
        s.settings.projection.display = "Hall projector";
    });
}
