// Perform with nothing on a display, in a show with a set list and a take being recorded, and in a small window: no
// control runs over the edge of its column. Pictures of each too, with the GPU:
// AVGEN_LOOK_DIR=<folder> [AVGEN_LOOK_LIGHT=1] avgen_render_tests '[perform-look]'.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/live_mode.hpp"
#include "rendering/ui_page.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/perform_rides.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/workspace/perform_workspace.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <memory>

using namespace avgen;
namespace st = avgen::ui::studio;

TEST_CASE("Perform's controls are whole at every size", "[ui][perform][perform-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    const bool light = std::getenv("AVGEN_LOOK_LIGHT") != nullptr;
    struct Shot {
        const char* file;
        ImVec2 size;
        bool showing;
        bool takes;
        bool over;
        ui::workspace::OpeningView opening = {}; // ADR-3459: what the Monitor's heading says under the logo, and after it
    };
    for (const Shot& shot : {Shot{"perform", {1440.0f, 900.0f}, false, false, false}, Shot{"perform-showing", {1440.0f, 900.0f}, true, false, false},
                             Shot{"perform-takes", {1440.0f, 900.0f}, false, true, false}, Shot{"perform-small", {1120.0f, 720.0f}, true, false, true},
                             Shot{"perform-opening", {1440.0f, 900.0f}, true, false, false, {true, 12, 31, "Preparing, 12 of 31", false}},
                             Shot{"perform-opening-late", {1120.0f, 720.0f}, true, false, true, {false, 28, 31, "Started, 3 not loaded yet", true}}}) {
        app::Engine engine{app::EngineMode::Offline};
        api::LocalHost host{engine};
        st::StudioStore store;
        app::PerformController controller{host, store};
        st::EnginePerformerPort port{engine};
        auto session = api::Session::create(api::SessionOptions{}, host);
        REQUIRE(session.has_value());
        ui::session::SessionClient client{**session};
        testui::Page page(shot.size);
        if (out != nullptr) {
            page.look.open(light);
        }
        ui::workspace::PerformWorkspace perform{client, store, controller, port};
        perform.host.projecting = [&] { return shot.showing; };
        perform.host.startProjection = [] {};
        perform.host.stopProjection = [] {};
        perform.host.toggleRecord = [] {};
        perform.host.openingView = [&] { return shot.opening; };
        perform.host.recordFacts = [&] {
            ui::workspace::RecordFacts f;
            f.recording = shot.showing && !shot.over;
            f.noSound = !f.recording;
            f.status = "0:42, 128 MB, 40.2 GB free";
            f.level = 0.6f;
            return f;
        };
        int n = 0;
        perform.host.monitorInputs = [&] {
            st::MonitorInputs in;
            ++n;
            in.frameIntervalMs = n % 47 == 0 ? 27.0 + n % 5 : 13.8 + 0.4 * (n % 7);
            in.medianFrameMs = shot.over ? 17.9 : 14.4;
            in.rung = {.available = true, .level = "Ultra", .automatic = true, .gpuMs = 6.2, .budgetMs = 14.7};
            in.rung.lastDrop = shot.over ? "3 missed frames; shadows grew" : "";
            in.pictures.measured = true;
            in.pictures.recent = {300, 1, 1, 0, 17.4, 10.0};
            in.pictures.total = {static_cast<std::uint64_t>(300 + n), 1, 1, 0, 17.4, 10.0};
            in.controllerMissedDeadlines = shot.over && n > 200 ? 2 : 0;
            in.rung.paced = true;
            in.live.midiOpen = in.live.oscOpen = in.live.audioOpen = shot.showing;
            in.live.midiSources = 2;
            in.live.midiReceiving = true;
            in.live.midiSource = "*";
            in.live.oscPort = 9000;
            in.live.audioDevice = "BlackHole 16ch";
            in.live.audioReceiving = true;
            in.live.audioLevelDb = -18.0f;
            in.live.snapshotToFrameMs = 18.0;
            return in;
        };
        perform.host.setList = [&] {
            st::SetListView v;
            if (shot.showing) {
                v.rows = {{.index = 0, .name = "Night Harbor", .current = true, .canCue = false}, {.index = 1, .name = "Glass Garden"},
                          {.index = 2, .name = "Tidal", .status = "file not found", .tone = st::Tone::Warn, .canCue = false}};
                v.canNext = true;
            }
            return v;
        };
        perform.host.takes.takes = [] {
            ui::workspace::TakesView v;
            v.rows = {{.name = "Take 2026-12-31 0917", .length = "0:03", .canPlay = true}, {.name = "Second set, rehearsal", .length = "41:20", .canPlay = true}};
            return v;
        };
        if (shot.showing) {
            REQUIRE(engine.applyProjectBlocks({{"sources", nlohmann::json::parse(R"([{"kind": "macro", "name": "knobs",
                "settings": {"knobs": [{"name": "flash", "default": 0}, {"name": "rain", "default": 1}, {"name": "look", "default": 0}]}}])")}}).has_value());
            REQUIRE(engine.applyProjectBlocks({{"performControls", nlohmann::json::parse(R"([
                {"parameter": "macros/look", "label": "Look", "as": "choices", "choices": [{"name": "Harbor", "value": 0}, {"name": "Neon", "value": 0.5}]},
                {"parameter": "post/bloom/intensity", "label": "Glow"},
                {"parameter": "macros/rain", "label": "Rain", "as": "switch"},
                {"parameter": "macros/flash", "label": "Flash", "as": "button"}])")}}).has_value());
        }
        REQUIRE(controller.enter());
        store.workspace.current = ui::shell::WorkspaceId::Perform;
        page.body = [&] {
            (*session)->pump();
            client.beginFrame();
            perform.update(st::Clock::now(), 1.0 / 60.0);
            if (shot.showing) {
                store.show.reasons = {"output", "performance"};
            }
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(shot.size);
            perform.draw(0);
        };
        page.frames(600);
        if (shot.takes) {
            page.click("###perform.takes");
        }
        page.move(ImVec2(-10.0f, -10.0f));
        page.frames(4);
        CHECK(page.cut() == "");
        CHECK(page.find("Beat 1 now") != nullptr);
        CHECK(page.shows(shot.opening.text.empty() ? "Last 10 seconds" : shot.opening.text));
        if (out == nullptr) {
            continue;
        }
        page.look.save(std::filesystem::path(out) / (std::string(shot.file) + (light ? "-light" : "") + ".png"));
    }
}
