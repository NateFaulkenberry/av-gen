// Render as a whole page at the sizes of its drawings: no control runs over a side. Pictures of each too, with the GPU:
// AVGEN_LOOK_DIR=<folder> [AVGEN_LOOK_ART=<folder of pictures>] avgen_render_tests '[pages-look]'.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "rendering/ui_page.hpp"
#include "ui/kit/image_cache_gpu.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/render_workspace.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <memory>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
namespace us = avgen::ui::session;

namespace {

const char* const kOut = std::getenv("AVGEN_LOOK_DIR");

std::string art(const std::string& name) {
    const char* dir = std::getenv("AVGEN_LOOK_ART");
    return (fs::path(dir != nullptr ? dir : "/nonexistent") / (name + ".png")).string();
}

us::JobEntry job(us::JobOrigin who, const char* id, const char* tool, api::JobState state, std::uint64_t done = 0, std::uint64_t of = 0) {
    us::JobEntry e;
    e.origin = who;
    e.source = who == us::JobOrigin::Operator ? "You" : "Assistant";
    e.job.id = id;
    e.job.tool = tool;
    e.job.state = state;
    e.job.phase = state == api::JobState::Running ? "rendering" : "";
    e.job.framesDone = done;
    e.job.framesTotal = of;
    e.job.progress = of > 0 ? static_cast<double>(done) / static_cast<double>(of) : 0.0;
    return e;
}

json file(const char* id, const std::string& path, const char* at, const char* kind, bool current, bool present = true, int frames = 1) {
    json files = json::array();
    for (int i = 0; i < frames; ++i) {
        files.push_back({{"path", path}, {"frame", i}, {"present", present}});
    }
    return {{"job", id}, {"kind", kind}, {"created", at}, {"files", files}, {"current", current}, {"final", true},
            {"provenance", {{"render", {{"tier", "offline"}, {"history", "play"}}}, {"actor", {{"role", "person"}}}}}};
}

} // namespace

TEST_CASE("Render is whole at every size", "[ui][render][pages-look][render-look]") {
    struct Shot {
        const char* file;
        ImVec2 size;
        bool running = true;
        bool bad = false;
        bool light = false;
        bool open = false;
    };
    for (const Shot& shot : {Shot{"01-large-screen", {2560.0f, 1392.0f}}, Shot{"02-laptop", {1440.0f, 852.0f}},
                             Shot{"03-nothing-rendering", {1440.0f, 852.0f}, false}, Shot{"04-cannot-save-there", {1440.0f, 852.0f}, false, true},
                             Shot{"05-narrow", {620.0f, 1500.0f}}, Shot{"06-light", {1440.0f, 852.0f}, true, false, true},
                             Shot{"07-everything-open-laptop", {1440.0f, 1132.0f}, true, false, false, true}}) {
        CAPTURE(shot.file);
        app::Engine engine{app::EngineMode::Offline};
        api::LocalHost host{engine};
        auto session = api::Session::create(api::SessionOptions{}, host);
        REQUIRE(session.has_value());
        us::SessionClient client{**session};
        ui::studio::StudioStore store;
        store.workspace.current = ui::shell::WorkspaceId::Render;
        testui::Page page(shot.size);
        std::unique_ptr<ui::kit::ImageCache> images;
        if (kOut != nullptr) {
            page.look.open(shot.light);
            images = std::make_unique<ui::kit::ImageCache>(ui::kit::makeGpuTextureSink(page.look.context()));
        }
        ui::workspace::RenderWorkspace render{client, store};
        render.host.images = images.get();
        render.host.facts = [] {
            ui::workspace::ProjectRenderFacts f;
            f.width = 1920;
            f.height = 1080;
            f.fps = 60.0;
            f.songSeconds = 222.0;
            f.tier = "offline";
            f.codec = "h264";
            f.quality = 80;
            return f;
        };
        render.host.codecs = [] { return std::vector<std::string>{"prores4444", "prores422", "h264", "hevc"}; };
        render.host.chooseOutput = [](bool, const std::function<void(std::string)>&) {};
        render.host.viewportMatchesRender = [] { return false; };
        render.host.setViewportMatchesRender = [](bool) {};
        render.host.takes = [] {
            ui::workspace::TakesView v;
            v.rows = {{.name = "Take 1", .length = "0:42", .canPlay = true}, {.name = "Take 2", .length = "4:12", .canPlay = true}};
            return v;
        };
        ui::RenderFramePreview frame;
        frame.enabled = frame.live = shot.running;
        render.host.framePreview = [&] { return &frame; };
        render.update(ui::studio::Clock::now());
        render.form().output = ui::workspace::RenderOutputKind::Video;
        render.form().renderer = ui::workspace::RendererChoice::Hybrid;
        render.setPath(shot.bad ? "/Volumes/No Such Drive/night-harbour.mp4" : "renders/night-harbour.mp4", true);
        if (shot.running) {
            store.jobs.jobs.push_back(job(us::JobOrigin::Operator, "ended", "render.start", api::JobState::Succeeded, 13320, 13320));
            us::JobEntry failed = job(us::JobOrigin::Operator, "failed", "render.start", api::JobState::Failed);
            failed.job.errorMessage = "the disk is full";
            store.jobs.jobs.push_back(failed);
            store.jobs.jobs.push_back(job(us::JobOrigin::Operator, "now", "render.start", api::JobState::Running, 4529, 13320));
            store.jobs.jobs.push_back(job(us::JobOrigin::Assistant, "theirs", "render.capture", api::JobState::Queued));
            render.nameJob("ended", "Whole song, video", "Rendering the whole song");
            render.nameJob("failed", "1:04 to 1:12, PNG frames", "Rendering 1:04 to 1:12");
            render.nameJob("now", "Whole song, video, Hybrid", "Rendering the whole song");
            render.addToQueue();
            render.form().wholeSong = false;
            render.form().start = 64.0;
            render.form().end = 96.0;
            render.form().output = ui::workspace::RenderOutputKind::Exr;
            render.form().renderer = ui::workspace::RendererChoice::Raster;
            render.addToQueue();
            render.form().wholeSong = true;
            render.form().output = ui::workspace::RenderOutputKind::Video;
            render.form().renderer = ui::workspace::RendererChoice::Hybrid;
        }
        render.showOutputs({{"outputs", {file("f1", art("night-harbour-final"), "2026-12-30T20:14:00Z", "capture", true),
                                         file("f2", art("opening-still"), "2026-12-30T17:02:00Z", "capture", true),
                                         file("f3", art("chorus-frames"), "2026-12-29T21:40:00Z", "sequence", false, true, 480),
                                         file("f4", "/nonexistent/first-draft.mp4", "2026-12-28T10:00:00Z", "sequence", false, false)}}});
        if (shot.bad) {
            store.session.project.folder = "/nonexistent/Night Harbour";
            render.renderNow();
        }
        page.body = [&] {
            if (images) {
                images->pump();
                const ui::kit::ImageCache::Image live = images->get(art("night-harbour-final"), "live");
                frame.texture = live.texture;
                frame.u1 = live.u1;
                frame.v1 = live.v1;
                frame.width = live.width;
                frame.height = live.height;
                frame.sourceWidth = 1920;
                frame.sourceHeight = 1080;
                frame.index = 4529;
            }
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(shot.size);
            render.draw(0);
        };
        page.frames(4);
        if (shot.open) {
            page.click("Saved with the project");
            page.click("While it renders");
        }
        page.move(ImVec2(-10.0f, -10.0f));
        for (int i = 0; images && i < 20; ++i) {
            images->waitIdle(std::chrono::seconds(10));
            page.frame();
        }
        CHECK(page.cut() == "");
        CHECK(page.find("Render") != nullptr);
        if (kOut != nullptr) {
            page.look.save(fs::path(kOut) / "158-render-page" / "01-first-pass" / (std::string(shot.file) + ".png"));
        }
    }
}
