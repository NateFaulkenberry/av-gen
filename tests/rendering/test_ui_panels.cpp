// The docked panels of Advanced, drawn over a real engine with a project open. No window, no GPU.
// `[.panels-look]` (hidden) draws each one into a picture: AVGEN_LOOK_DIR=<folder>.

#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "app/settings.hpp"
#include "app/world_builder.hpp"
#include "control/midi.hpp"
#include "control/midi_learn.hpp"
#include "graph/graph.hpp"
#include "rendering/ui_page.hpp"
#include "ui/control_panel.hpp"
#include "ui/studio/store.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

using namespace avgen;

namespace {

struct Panels {
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    app::AppSettings settings;
    app::RenderSettings render;
    app::JobSystem jobs{1};
    app::WorldBuilder builder{jobs};
    ui::studio::StudioStore store;
    testui::Page page;
    ui::ControlPanel panel{store};
    ui::FrameStats stats;
    std::string shown;
    ImVec2 size;

    explicit Panels(ImVec2 display) : page(display), size(display) {
        const std::filesystem::path project = std::filesystem::path(AVGEN_SOURCE_DIR) / "tests/fixtures/city/night-shift.json";
        const auto opened = engine.loadProject(project);
        INFO((opened ? std::string() : opened.error().message));
        REQUIRE(opened.has_value());
        edits.attach(&engine);
        panel.edits = &edits;
        panel.jobs = &jobs;
        panel.builder = &builder;
        panel.settings.settings = &settings;
        panel.renderSettings = &render;
        panel.listMidiDevices = [] { return std::vector<control::MidiDeviceInfo>{}; };
        panel.listAudioInputs = [] { return std::vector<audio::AudioDeviceInfo>{}; };
        stats.fps = 60.0;
        stats.cpuFrameMs = 5.1;
        stats.gpuFrameMs = 9.8;
        stats.frameIntervalMs = 16.7;
        stats.drawCalls = 412;
        stats.triangles = 1840000;
        stats.width = stats.sceneWidth = 1920;
        stats.height = stats.sceneHeight = 1080;
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        page.body = [this] {
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(ImVec2(1.0f, 1.0f));
            ImGui::Begin("host", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
            const ImGuiID dock = ImGui::DockSpace(ImGui::GetID("dock"), ImVec2(1.0f, 1.0f));
            ImGui::End();
            panel.drawAdvanced(engine, stats, dock, false);
            if (!shown.empty()) {
                ImGui::SetWindowPos(shown.c_str(), ImVec2(0.0f, 0.0f));
                ImGui::SetWindowSize(shown.c_str(), size);
                ImGui::SetWindowFocus(shown.c_str());
            }
        };
        page.frames(2);
    }
    void only(const std::string& id) {
        panel.layout().restoreDefaults(); // forgets where the panels were docked: each is a window of its own here
        for (const ui::EditorPanel& p : ui::editorPanels()) {
            *panel.layout().slot(p.id) = p.id == id;
            ImGui::DockBuilderDockWindow(std::string(p.id).c_str(), 0);
        }
        shown = id;
        page.frames(6);
    }
    // A page of the panel, on the switch at its top.
    bool tab(const char* name) {
        for (const ui::e2e::Item& item : ui::e2e::ItemRegistry::get().items()) {
            if (item.rootWindow == shown && item.shown() == name && item.reachable()) {
                page.click(item.centre());
                return true;
            }
        }
        return false;
    }
};

} // namespace

TEST_CASE("Every docked panel of Advanced draws its controls and answers", "[ui][panels]") {
    Panels p(ImVec2(520.0f, 1400.0f));
    for (const ui::EditorPanel& entry : ui::editorPanels()) {
        INFO(entry.id);
        p.only(std::string(entry.id));
        int controls = 0;
        for (const ui::e2e::Item& item : ui::e2e::ItemRegistry::get().items()) {
            controls += item.rootWindow == entry.id && item.labelled && item.reachable() ? 1 : 0;
        }
        CHECK(controls > 0);
        CHECK(p.page.cut() == "");
    }
}

TEST_CASE("Every page of the docked panels is drawn without an error from Dear ImGui", "[ui][panels]") {
    struct PanelPages {
        const char* panel;
        std::vector<const char*> pages;
    };
    const PanelPages all[] = {
        {"Edit", {"Place", "Select"}},
        {"World", {"List", "Values", "States", "Direction", "Scenarios", "Macros", "Debug"}},
        {"MIDI", {"Assignments", "Monitor", "Devices"}},
        {"Modulation", {"Routes", "Sources", "Presets", "Shaders", "Scene", "Timeline", "Control", "Outputs"}},
    };
    Panels p(ImVec2(900.0f, 1100.0f));
    for (const PanelPages& one : all) {
        p.only(one.panel);
        for (const char* name : one.pages) {
            INFO(one.panel << " > " << name);
            CHECK(p.tab(name));
            p.page.frames(4); // an error in any frame fails the case (rendering/imgui_errors.hpp)
        }
    }
}

TEST_CASE("Modulation: the box on a route's row switches the route, and the row beside it opens it", "[ui][panels][real-input]") {
    Panels p(ImVec2(900.0f, 620.0f));
    auto& routes = p.engine.modulator().routes();
    routes.clear();
    routes.push_back({.source = "audio.bass", .target = "post/grade/contrast"});
    p.only("Modulation");
    p.page.clickField("##on");
    CHECK_FALSE(routes.at(0).enabled);
    CHECK(p.page.find("##Curve") == nullptr); // still folded
    p.page.clickField("##on");
    CHECK(routes.at(0).enabled);
    const ui::e2e::Item* row = p.page.find("audio.bass -> post/grade/contrast");
    REQUIRE(row != nullptr);
    p.page.click(ImVec2(row->rect.x0 + 120.0f, row->centre().y));
    CHECK(routes.at(0).enabled);
    CHECK(p.page.find("##Curve") != nullptr);
}

TEST_CASE("Composition: a layer's settings are whole in a narrow panel", "[ui][panels]") {
    Panels p(ImVec2(300.0f, 1400.0f));
    p.only("Composition");
    (void)p.engine.addTextLayer("Low Tide", 0.0);
    (void)p.engine.addShapeLayer(comp::ShapeKind::Line);
    p.page.frames(2);
    for (const char* kind : {"Center", "Rectangle"}) { // the words' switch, the shape's
        INFO(kind);
        p.page.click("###row", std::string(kind) == "Center" ? 0 : 1);
        p.page.frames(4);
        if (p.page.find(kind) == nullptr) { // the list may have the newest first
            p.page.click("###row", std::string(kind) == "Center" ? 1 : 0);
            p.page.frames(4);
        }
        CHECK(p.page.find(kind) != nullptr);
        CHECK(p.page.cut() == "");
    }
}

TEST_CASE("The docked panels, as pictures", "[.panels-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    struct Shot {
        const char* panel;
        const char* tab;
        const char* file;
        ImVec2 size;
        void (*before)(Panels&) = nullptr;
    };
    const auto choose = [](Panels& p) {
        p.panel.editor.selection.set("walker");
        p.page.frames(4);
        p.page.click("##open", 2); // its settings
    };
    const auto place = [](Panels& p) { p.page.click("Place"); };
    const auto mapped = [](Panels& p) {
        control::ControlMap& map = p.engine.control().map();
        for (int i = 0; i < 3; ++i) {
            control::MidiBinding b;
            b.scope = i == 2 ? control::MidiScope::Rig : control::MidiScope::Project;
            b.number = 48 + i;
            b.channel = 0;
            b.kind = i == 1 ? control::MidiBindKind::Note : control::MidiBindKind::ControlChange;
            b.target.parameter = i == 1 ? "scene/brightness" : "post/bloom/intensity";
            p.panel.midi.select(control::commitMidiLearn(map, p.engine.midiSceneKey(), b, control::MidiLearnCommit::Add));
        }
        p.engine.control().mappingsChanged();
        p.page.frames(4);
    };
    const auto nodes = [](Panels& p) {
        graph::Graph g;
        g.name = "columns";
        REQUIRE(g.addNode("generators/primitive", "column", {20.0f, 40.0f}));
        REQUIRE(g.addNode("distributions/radial", "radial", {20.0f, 220.0f}));
        REQUIRE(g.addNode("output/procedural", "columns", {300.0f, 100.0f}));
        REQUIRE(g.connect("column", "mesh", "columns", "source"));
        REQUIRE(g.connect("radial", "spec", "columns", "spec"));
        REQUIRE(p.engine.composition() != nullptr);
        REQUIRE(p.engine.composition()->setGraph(std::move(g)));
        p.page.frames(4);
        p.page.click(ImVec2(110.0f, 293.0f));
        p.page.frames(4);
    };
    const auto aShot = [](Panels& p) { p.page.click(ImVec2(620.0f, 176.0f)); };
    const Shot shots[] = {
        {"World Builder", nullptr, "world-builder", {420.0f, 900.0f}},
        {"Edit", nullptr, "edit", {420.0f, 900.0f}},
        {"Edit", nullptr, "edit-chosen", {420.0f, 1100.0f}, choose},
        {"Edit", nullptr, "edit-place", {420.0f, 1100.0f}, place},
        {"MIDI", nullptr, "midi-assigned", {1300.0f, 520.0f}, mapped},
        {"MIDI", nullptr, "midi-narrow", {760.0f, 620.0f}, mapped},
        {"World", "List", "world-list", {460.0f, 900.0f}},
        {"World", "Values", "world-values", {460.0f, 900.0f}},
        {"World", "States", "world-states", {460.0f, 900.0f}},
        {"World", "Direction", "world-direction", {460.0f, 900.0f}},
        {"World", "Scenarios", "world-scenarios", {460.0f, 900.0f}},
        {"World", "Macros", "world-macros", {460.0f, 900.0f}},
        {"World", "Debug", "world-debug", {460.0f, 900.0f}},
        {"Composition", nullptr, "composition", {460.0f, 900.0f}},
        {"Sequence", nullptr, "sequence", {1300.0f, 560.0f}},
        {"Performance", nullptr, "performance", {520.0f, 900.0f}},
        {"Analysis", nullptr, "analysis", {900.0f, 520.0f}},
        {"MIDI", "Assignments", "midi", {1300.0f, 520.0f}},
        {"MIDI", "Monitor", "midi-monitor", {1300.0f, 520.0f}},
        {"MIDI", "Devices", "midi-devices", {1300.0f, 520.0f}},
        {"Modulation", "Routes", "modulation-routes", {900.0f, 620.0f}},
        {"Modulation", "Sources", "modulation-sources", {900.0f, 620.0f}},
        {"Modulation", "Presets", "modulation-presets", {900.0f, 620.0f}},
        {"Modulation", "Shaders", "modulation-shaders", {900.0f, 620.0f}},
        {"Modulation", "Scene", "modulation-scene", {900.0f, 620.0f}},
        {"Modulation", "Timeline", "modulation-timeline", {900.0f, 620.0f}},
        {"Modulation", "Control", "modulation-control", {1300.0f, 620.0f}},
        {"Modulation", "Outputs", "modulation-outputs", {900.0f, 620.0f}},
        {"Sequence", nullptr, "sequence-shot", {1300.0f, 900.0f}, aShot},
        {"Graph", nullptr, "graph", {900.0f, 520.0f}, nodes},
        {"Help", nullptr, "help", {520.0f, 900.0f}},
        {"Director", nullptr, "director", {460.0f, 900.0f}},
    };
    const bool light = std::getenv("AVGEN_LOOK_LIGHT") != nullptr;
    for (const Shot& s : shots) {
        Panels p(s.size);
        p.page.look.open(light);
        p.only(s.panel);
        if (s.tab != nullptr) {
            CHECK(p.tab(s.tab));
        }
        if (s.before != nullptr) {
            s.before(p);
        }
        p.page.move(ImVec2(-10.0f, -10.0f));
        p.page.frames(6);
        INFO(s.file);
        CHECK(p.page.cut() == "");
        p.page.look.save(std::filesystem::path(out) / (std::string(s.file) + (light ? "-light" : "") + ".png"));
    }
}
