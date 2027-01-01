// Render, Overview and Home as whole pages at the sizes of their drawings: no control runs over a side. Pictures of each too, with the GPU:
// AVGEN_LOOK_DIR=<folder> [AVGEN_LOOK_ART=<folder of pictures>] avgen_render_tests '[pages-look]'.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "rendering/studio_pages.hpp"
#include "rendering/ui_page.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/image_cache_gpu.hpp"
#include "ui/kit/sized_columns.hpp"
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
        float drag = 0.0f; // the first divider by this, the second by as much the other way
        bool held = false;
    };
    for (const Shot& shot : {Shot{"01-large-screen", {2560.0f, 1392.0f}}, Shot{"02-laptop", {1440.0f, 852.0f}},
                             Shot{"03-nothing-rendering", {1440.0f, 852.0f}, false}, Shot{"04-cannot-save-there", {1440.0f, 852.0f}, false, true},
                             Shot{"05-narrow", {620.0f, 1500.0f}}, Shot{"06-light", {1440.0f, 852.0f}, true, false, true},
                             Shot{"07-everything-open-laptop", {1440.0f, 1132.0f}, true, false, false, true},
                             Shot{"08-dividers-moved-laptop", {1440.0f, 852.0f}, true, false, false, false, -50.0f},
                             Shot{"09-divider-held-large-screen", {2560.0f, 1392.0f}, true, false, false, false, 180.0f, true},
                             Shot{"", {1280.0f, 752.0f}}, Shot{"", {1920.0f, 1032.0f}}, Shot{"", {900.0f, 700.0f}}, Shot{"", {480.0f, 900.0f}}}) {
        CAPTURE(shot.file, shot.size.x);
        if (kOut != nullptr && shot.file[0] == '\0') {
            continue; // a size that has no drawing: only whether anything is cut
        }
        app::Engine engine{app::EngineMode::Offline};
        api::LocalHost host{engine};
        auto session = api::Session::create(api::SessionOptions{}, host);
        REQUIRE(session.has_value());
        us::SessionClient client{**session};
        ui::studio::StudioStore store;
        store.workspace.current = ui::shell::WorkspaceId::Render;
        store.availability = us::AvailabilityCache(**session); // as Studio does
        ui::kit::columnSizes().clear();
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
        render.showOutputs({{"outputs", {file("ended", (fs::path(art("night-harbour-final")).replace_extension(".mp4")).string(), "2026-12-31T02:14:00Z", "sequence", true),
                                         file("f2", art("opening-still"), "2026-12-30T23:02:00Z", "capture", true),
                                         file("f3", art("chorus-frames/frame_000000"), "2026-12-30T03:40:00Z", "sequence", false, true, 480),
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
        for (int i = 1; shot.drag != 0.0f && i <= 2; ++i) {
            const ui::e2e::Item* divider = page.find("##divider" + std::to_string(i));
            REQUIRE(divider != nullptr);
            const ImVec2 from = divider->centre();
            page.move(from);
            page.mouse(true);
            page.move(ImVec2(from.x + (i == 1 ? shot.drag : -shot.drag), from.y));
            if (i == 1 || !shot.held) {
                page.mouse(false);
            }
        }
        if (!shot.held) {
            page.move(ImVec2(-10.0f, -10.0f));
        }
        for (int i = 0; images && i < 20; ++i) {
            images->waitIdle(std::chrono::seconds(10));
            page.frame();
        }
        CHECK(page.cut() == "");
        // With a picture the words are drawn by the GPU and not written down.
        if (const ui::e2e::Item* files = kOut == nullptr ? page.find("Finished files") : nullptr) {
            CAPTURE(files->rect.x1 - files->rect.x0);
            CHECK((shot.size.x < 900.0f || page.shows("older version")));
            CHECK((shot.size.x < 900.0f || page.shows("File missing")));
        }
        CHECK(page.find("Render", 0, true, true) != nullptr); // the button
        CHECK((page.find("##stop") != nullptr) == shot.running);
        if (kOut != nullptr) {
            page.look.save(fs::path(kOut) / "158-render-page" / "01-first-pass" / (std::string(shot.file) + ".png"));
        }
    }
}

TEST_CASE("Overview is whole at every size", "[ui][studio][overview][pages-look][overview-look]") {
    struct Shot {
        const char* file;
        ImVec2 size;
        bool fresh = false;
        bool wrong = false;
        bool light = false;
    };
    for (const Shot& shot : {Shot{"01-large-screen", {2560.0f, 1440.0f}}, Shot{"02-laptop", {1440.0f, 900.0f}},
                             Shot{"03-new-project", {1440.0f, 900.0f}, true}, Shot{"04-with-problems", {1440.0f, 900.0f}, false, true},
                             Shot{"05-narrow", {620.0f, 1620.0f}, false, true}, Shot{"06-light", {1440.0f, 900.0f}, false, false, true},
                             Shot{"", {1280.0f, 800.0f}, false, true}, Shot{"", {1920.0f, 1080.0f}, false, true}, Shot{"", {900.0f, 700.0f}, false, true},
                             Shot{"", {480.0f, 900.0f}, false, true}}) {
        CAPTURE(shot.file, shot.size.x);
        if (kOut != nullptr && shot.file[0] == '\0') {
            continue; // a size that has no drawing: only whether anything is cut
        }
        testui::Studio s(shot.size, ui::shell::WorkspaceId::Overview);
        std::unique_ptr<ui::kit::ImageCache> images;
        if (kOut != nullptr) {
            s.page.look.open(shot.light);
            ui::kit::ImageCache::Options o;
            o.slotWidth = 1024;
            o.slotHeight = 576;
            images = std::make_unique<ui::kit::ImageCache>(o, ui::kit::makeGpuTextureSink(s.page.look.context()));
        }
        s.host.images = images.get();
        s.host.results = [&] {
            ui::studio::OverviewResults r;
            r.known = true;
            if (!shot.fresh) {
                r.count = 12;
                for (const char* one : {"night-harbour", "slow-tide", "radio-silence", "paper-birds", "glass-garden"}) {
                    r.latest.push_back({.job = one, .name = std::string(one) + "-final", .what = "Video, yesterday 21:14", .picture = art(one), .version = "1"});
                }
            }
            return r;
        };
        s.rig.projects = s.rig.root / "Documents" / "AV Gen";
        fs::create_directories(s.rig.projects);
        if (shot.fresh) {
            s.project("Untitled Night");
        } else {
            json nodes = json::array();
            for (int i = 0; i < 48; ++i) {
                nodes.push_back({{"name", fmt::format("pier {}", i)}, {"kind", "group"}});
            }
            json lights = json::array();
            for (int i = 0; i < 5; ++i) {
                lights.push_back({{"name", fmt::format("lamp {}", i)}, {"type", "point"}});
            }
            json routes = json::array();
            json tracks = json::array();
            for (int i = 0; i < 12; ++i) {
                routes.push_back({{"source", "response.level"}, {"target", "post/bloom/intensity"}, {"amount", 0.01 * (i + 1)}});
            }
            for (const char* target : {"post/bloom/intensity", "post/bloom/threshold", "post/grade/contrast", "post/grade/saturation", "post/lens/chromaticAberration", "post/output/grain"}) {
                tracks.push_back({{"target", target}, {"keys", json::array({{{"time", 0.0}, {"value", 1.0}}})}});
            }
            json more{{"routes", routes}, {"timeline", {{"enabled", true}, {"tracks", tracks}}},
                      {"creativeDirection",
                       {{"world", {{"text", "A working harbour at night, cranes and wet stone, seen from the water."}, {"status", "yours"}}},
                        {"mood", {{"text", "Lonely at first, then the lamps come on one by one."}, {"status", "yours"}}},
                        {"look", {{"text", "Deep blue and sodium orange. Long reflections, light fog."}, {"status", "draft"}}},
                        {"movement", {{"text", "Slow drift past the piers. The lamps answer the beat."}, {"status", "draft"}}}}},
                      {"approved", json::array({{{"id", "a1"}, {"thing", "The lamp colour"}, {"words", "Yes, keep that orange."}, {"at", "2026-12-30T10:00:00Z"}},
                                                {{"id", "a2"}, {"thing", "The opening shot"}, {"words", "Love this, don't touch it."}, {"at", "2026-12-30T10:00:00Z"}}})}};
            const fs::path song = (shot.wrong ? s.rig.root / "Music" : s.rig.projects / "Night Harbour.avgen" / "audio") / "Night Harbour.wav";
            if (shot.wrong) {
                testui::writeWav(song, 220.0);
            }
            more["assets"] = {{"audio", song.string()}};
            if (shot.wrong) {
                testui::writeWav(s.rig.root / "Downloads" / "lamp.wav", 110.0);
                more["assets"]["stems"] = json::array({{{"key", "bass"}, {"label", "Bass"}, {"role", "bass"}, {"file", "stems/bass.wav"}},
                                                       {{"key", "lamp"}, {"label", "Lamp"}, {"role", "other"}, {"file", (s.rig.root / "Downloads" / "lamp.wav").string()}}});
                more["assets"]["environment"] = "assets/skies/dusk.hdr";
            }
            s.project("Night Harbour", more, {{"format", "avgen-scene"}, {"version", 1}, {"name", "harbour"}, {"nodes", nodes}, {"lights", lights}},
                      [&](const fs::path&) {
                          if (!shot.wrong) { // in the package, which is there only once the project is made
                              testui::writeWav(song, 220.0);
                          }
                      });
            if (shot.wrong) {
                fs::remove_all(s.rig.controller->appState().folder / "assets");
                REQUIRE(s.rig.controller->refreshAssets());
                REQUIRE(s.until([&] { return s.page.find("Make it") != nullptr; }));
            } else {
                s.rig.engine.bumpProjectRevision();
            }
        }
        s.page.move(ImVec2(-10.0f, -10.0f));
        for (int i = 0; i < 40; ++i) {
            if (images) {
                images->waitIdle(std::chrono::seconds(10));
                images->pump();
            }
            s.page.frame();
        }
        CHECK(s.page.cut() == "");
        CHECK((s.page.find(shot.fresh ? "Describe your world..." : "Describe a change...") != nullptr));
        INFO(s.rig.controller->projectState().dump().substr(0, 3000));
        if (!shot.fresh) {
            CHECK(s.rig.controller->projectState().value("nodeCount", 0) == 48);
            CHECK(s.rig.controller->projectState().value("lights", 0) == 5);
            CHECK(s.rig.controller->projectState().value("modulationRoutes", 0) == 12);
            CHECK(s.rig.controller->projectState().value("timelineTracks", 0) == 6);
        }
        if (kOut != nullptr) {
            s.page.look.save(fs::path(kOut) / "159-overview-page" / "01-first-pass" / (std::string(shot.file) + ".png"));
        }
    }
}

TEST_CASE("Home is whole at every size", "[ui][studio][home][pages-look][home-look]") {
    struct Shot {
        const char* file;
        ImVec2 size;
        std::size_t projects;
        bool light = false;
    };
    struct One {
        const char* name;
        const char* picture;
        std::int64_t hours;
    };
    const std::array<One, 10> all{{{"Night Harbour", "night-harbour", 2}, {"Slow Tide", "slow-tide", 26}, {"Glass Garden", "glass-garden", 50},
                                   {"Paper Birds", "paper-birds", 98}, {"Old Sketch", nullptr, 24 * 15}, {"First Light", "first-light", 24 * 31},
                                   {"Red Dunes", "red-dunes", 24 * 38}, {"Radio Silence", "radio-silence", 24 * 44}, {"Small Hours", "", 24 * 51},
                                   {"Long Exposure", "long-exposure", 24 * 60}}};
    for (const Shot& shot : {Shot{"01-large-screen", {2560.0f, 1440.0f}, 10}, Shot{"02-laptop", {1440.0f, 900.0f}, 6}, Shot{"03-first-start", {1440.0f, 900.0f}, 0},
                             Shot{"04-one-project", {1440.0f, 900.0f}, 1}, Shot{"05-many-projects-laptop", {1440.0f, 1180.0f}, 10},
                             Shot{"06-narrow", {620.0f, 1560.0f}, 5}, Shot{"07-light", {1440.0f, 900.0f}, 6, true}, Shot{"", {1280.0f, 800.0f}, 10},
                             Shot{"", {1920.0f, 1080.0f}, 10}, Shot{"", {900.0f, 700.0f}, 6}, Shot{"", {480.0f, 900.0f}, 6}, Shot{"", {480.0f, 900.0f}, 0}}) {
        CAPTURE(shot.file, shot.size.x);
        if (kOut != nullptr && shot.file[0] == '\0') {
            continue; // a size that has no drawing: only whether anything is cut
        }
        testui::Studio s(shot.size, ui::shell::WorkspaceId::Home);
        std::unique_ptr<ui::kit::ImageCache> images;
        if (kOut != nullptr) {
            s.page.look.open(shot.light);
            ui::kit::ImageCache::Options o;
            o.atlas = 2560;
            o.slotWidth = 640;
            o.slotHeight = 360;
            images = std::make_unique<ui::kit::ImageCache>(o, ui::kit::makeGpuTextureSink(s.page.look.context()));
        }
        const std::int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        for (std::size_t i = shot.projects; i-- > 0;) {
            s.rig.projects = s.rig.root / (all[i].picture == nullptr ? "Shows" : "Documents/AV Gen");
            (void)s.recentPackage(all[i].name, now - all[i].hours * 3600 - 60, all[i].picture != nullptr);
        }
        s.host.projectPicture = [&](const fs::path& project) {
            ui::kit::Picture plain{.mark = ui::kit::icon::kBox};
            for (const One& one : all) {
                if (images && project.stem() == one.name && one.picture != nullptr && one.picture[0] != '\0') {
                    return ui::kit::pictureOf(images->get(art(one.picture), "1"), plain.mark);
                }
            }
            return plain;
        };
        s.page.frames(4);
        s.page.move(ImVec2(-10.0f, -10.0f));
        for (int i = 0; i < 12; ++i) {
            if (images) {
                images->waitIdle(std::chrono::seconds(10));
                images->pump();
            }
            s.page.frame();
        }
        CHECK(s.page.cut() == "");
        if (kOut != nullptr) {
            s.page.look.save(fs::path(kOut) / "160-home-page" / "01-first-pass" / (std::string(shot.file) + ".png"));
        }
    }
}
