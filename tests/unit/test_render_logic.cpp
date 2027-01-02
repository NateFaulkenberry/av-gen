// ADR-2398 (E-11): the Render workspace's decisions, without a window. What is checked:
//   - the form becomes render.start's arguments (and only what was set: the project's size, rate and tier are not
//     sent), a pure path trace is never produced, and a form that cannot render says what to change;
//   - the queue is the UI's until U-15: due only while running, with nothing of this session's unfinished, the gate
//     open and no submit on its way; it takes entries in order and stops itself when empty;
//   - the job rows: held and waiting are states, Cancel is offered only for the operator session's own jobs;
//   - the output rows: current and older version, Reveal's file, and the Review pair (an older result against the newest
//     current one and the reverse).

#include "ui/workspace/render_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <cstdlib>
#include <filesystem>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;
namespace us = avgen::ui::session;
namespace fs = std::filesystem;

TEST_CASE("The form builds render.start's arguments and sends only what was set", "[ui][render]") {
    RenderForm form;
    const BuiltRequest song = buildStartRequest(form, 231.0, "T1");
    REQUIRE(song.args);
    CHECK((*song.args)["range"] == "0:231");
    CHECK((*song.args)["output"] == "png");
    CHECK((*song.args)["path"] == "renders/render-T1");
    CHECK((*song.args)["history"] == "play");
    for (const char* unset : {"width", "height", "fps", "tier", "camera", "renderer", "pathtrace", "preRoll"}) {
        CHECK_FALSE(song.args->contains(unset));
    }
    CHECK(song.label == "Whole song, PNG frames, Raster");
    CHECK(song.doing == "Rendering the whole song");

    form.wholeSong = false;
    form.start = 2.0;
    form.end = 6.5;
    form.width = 1280;
    form.height = 720;
    form.fps = 30.0;
    form.output = RenderOutputKind::Video;
    form.tier = RenderTierChoice::High;
    form.camera = RenderCameraChoice::Named;
    form.cameraName = "Crane";
    form.preRoll = false;
    const BuiltRequest custom = buildStartRequest(form, 0.0, "T2");
    REQUIRE(custom.args);
    const json& a = *custom.args;
    CHECK(a["range"] == "2:6.5");
    CHECK(a["output"] == "video");
    CHECK(a["path"] == "renders/render-T2.mp4");
    CHECK(a["history"] == "seek"); // a range that starts after 0
    CHECK(a["width"] == 1280);
    CHECK(a["height"] == 720);
    CHECK(a["fps"] == 30.0);
    CHECK(a["tier"] == "high");
    CHECK(a["camera"] == json{{"name", "Crane"}});
    CHECK(a["preRoll"] == false);
}

TEST_CASE("Hybrid sends only the trace settings the person changed, and never a pure path trace", "[ui][render]") {
    RenderForm form;
    form.renderer = RendererChoice::Hybrid;
    BuiltRequest plain = buildStartRequest(form, 10.0, "T");
    REQUIRE(plain.args);
    CHECK((*plain.args)["renderer"] == "hybrid");
    CHECK_FALSE(plain.args->contains("pathtrace")); // the project's own block applies

    form.samples = 256;
    form.denoiseOverride = true;
    form.denoise = false;
    const BuiltRequest tuned = buildStartRequest(form, 10.0, "T");
    REQUIRE(tuned.args);
    CHECK((*tuned.args)["pathtrace"] == json{{"samples", 256}, {"denoise", false}});
    // The renderer enum has no path trace in it: the workspace cannot ask for one (Q2).
    CHECK(static_cast<int>(RendererChoice::Hybrid) == 1);
}

TEST_CASE("A form that cannot render says what to change", "[ui][render]") {
    RenderForm form;
    CHECK_FALSE(buildStartRequest(form, 0.0, "T").args); // the song, with no audio
    CHECK(buildStartRequest(form, 0.0, "T").problem.find("no audio") != std::string::npos);
    form.wholeSong = false;
    form.start = 5.0;
    form.end = 5.0;
    CHECK_FALSE(buildStartRequest(form, 10.0, "T").args);
    form.end = 6.0;
    form.width = 1920; // a width without a height
    CHECK_FALSE(buildStartRequest(form, 10.0, "T").args);
    form.height = 99999;
    CHECK_FALSE(buildStartRequest(form, 10.0, "T").args);
    form.height = 1080;
    REQUIRE(buildStartRequest(form, 10.0, "T").args);
    form.camera = RenderCameraChoice::Named;
    CHECK_FALSE(buildStartRequest(form, 10.0, "T").args); // no camera chosen
    form.camera = RenderCameraChoice::Shot;
    form.output = RenderOutputKind::Video;
    form.path = "out.avi";
    CHECK(buildStartRequest(form, 10.0, "T").problem.find(".mp4") != std::string::npos);
}

namespace {
us::JobEntry entry(us::JobOrigin origin, std::string tool, api::JobState state, std::string phase = "", double progress = 0.0) {
    us::JobEntry e;
    e.origin = origin;
    e.source = origin == us::JobOrigin::Operator ? "You" : origin == us::JobOrigin::Assistant ? "Assistant" : "Render panel";
    e.job.id = "job-" + tool;
    e.job.tool = std::move(tool);
    e.job.state = state;
    e.job.phase = std::move(phase);
    e.job.progress = progress;
    return e;
}
} // namespace

TEST_CASE("The queue is sequenced by the UI: one at a time, in order, only while running", "[ui][render][queue]") {
    RenderQueue q;
    QueueFacts facts;
    CHECK_FALSE(queueDue(q, facts)); // empty
    const auto first = q.add(RenderForm{}, "first");
    const auto second = q.add(RenderForm{}, "second");
    CHECK_FALSE(queueDue(q, facts)); // added, not run
    q.run();
    CHECK(queueDue(q, facts));
    facts.ownUnfinished = 1;
    CHECK_FALSE(queueDue(q, facts)); // waits for the previous
    facts.ownUnfinished = 0;
    facts.callInFlight = true;
    CHECK_FALSE(queueDue(q, facts)); // a submit is on its way
    facts.callInFlight = false;
    facts.submitEnabled = false;
    CHECK_FALSE(queueDue(q, facts)); // the show or the gate holds render.start
    facts.submitEnabled = true;

    auto a = q.take();
    REQUIRE(a);
    CHECK(a->id == first);
    CHECK(q.running());
    auto b = q.take();
    REQUIRE(b);
    CHECK(b->id == second);
    CHECK_FALSE(q.running()); // the last one stops it
    CHECK_FALSE(q.take());
    q.add(RenderForm{}, "again");
    q.run();
    q.remove(3);
    CHECK_FALSE(q.running()); // removing the last one stops it too
}

TEST_CASE("Only this session's unfinished renders hold the queue", "[ui][render][queue]") {
    std::vector<us::JobEntry> jobs{entry(us::JobOrigin::Assistant, "render.start", api::JobState::Running),
                                   entry(us::JobOrigin::Operator, "render.start", api::JobState::Succeeded),
                                   entry(us::JobOrigin::Operator, "job.list", api::JobState::Running)};
    CHECK(ownUnfinishedRenders(jobs) == 0);
    jobs.push_back(entry(us::JobOrigin::Operator, "render.capture", api::JobState::Queued));
    CHECK(ownUnfinishedRenders(jobs) == 1);
}

TEST_CASE("Job rows: held and waiting are states, Cancel only for the operator's own", "[ui][render][jobs]") {
    const JobRow running = describeJob(entry(us::JobOrigin::Operator, "render.start", api::JobState::Running, "rendering", 0.34));
    CHECK(running.tone == JobTone::Running);
    CHECK(running.status.empty());
    CHECK(running.title == "Render");
    CHECK(running.canCancel);
    CHECK(running.showProgress);

    const JobRow held = describeJob(entry(us::JobOrigin::Assistant, "render.start", api::JobState::Queued, "held: show active"));
    CHECK(held.tone == JobTone::Held);
    CHECK(held.status == "Held: show active");
    CHECK(held.title == "Assistant: render");
    CHECK_FALSE(held.canCancel);
    CHECK(held.cancelHint == "Stop it in Create");

    const JobRow lock = describeJob(entry(us::JobOrigin::Operator, "render.start", api::JobState::Running, "waiting for the GPU lock"));
    CHECK(lock.tone == JobTone::Waiting);
    CHECK(lock.canCancel);

    us::JobEntry failed = entry(us::JobOrigin::Operator, "render.start", api::JobState::Failed);
    failed.job.errorMessage = "no GPU";
    const JobRow f = describeJob(failed);
    CHECK(f.tone == JobTone::Failed);
    CHECK(f.status == "Failed: no GPU");
    CHECK_FALSE(f.canCancel);

    us::JobEntry cancelling = entry(us::JobOrigin::Operator, "render.start", api::JobState::Running, "rendering", 0.1);
    cancelling.job.cancelRequested = true;
    CHECK_FALSE(describeJob(cancelling).canCancel); // asked already
}

TEST_CASE("Unfinished jobs come first, then the ended ones newest first, capped", "[ui][render][jobs]") {
    std::vector<us::JobEntry> jobs;
    for (int i = 0; i < 5; ++i) {
        us::JobEntry e = entry(us::JobOrigin::Operator, "render.start", api::JobState::Succeeded);
        e.job.id = "done-" + std::to_string(i);
        jobs.push_back(e);
    }
    us::JobEntry live = entry(us::JobOrigin::Operator, "render.start", api::JobState::Running, "rendering", 0.2);
    live.job.id = "live";
    jobs.push_back(live);
    const std::vector<JobRow> rows = jobRows(jobs, 4);
    REQUIRE(rows.size() == 4);
    CHECK(rows[0].id == "live");
    CHECK(rows[1].id == "done-4");
    CHECK(rows[3].id == "done-2");
}

namespace {
json out(const std::string& job, bool current, const std::string& file, bool present = true) {
    return json{{"job", job},
                {"kind", "capture"},
                {"created", "2026-12-07T10:15:00Z"},
                {"current", current},
                {"provenance", json{{"render", json{{"tier", "offline"}, {"history", "play"}}}}},
                {"files", json::array({json{{"path", file}, {"present", present}, {"sha256", "x"}}})}};
}
} // namespace

TEST_CASE("Outputs say current or older version, and Review pairs it with the other kind", "[ui][render][outputs]") {
    const std::vector<ResultCard> cards =
        parseOutputs(json{{"outputs", json::array({out("j4", true, "/p/a.png"), out("j3", false, "/p/b.png"),
                                                   out("j2", false, "/p/c.png", false), out("j1", true, "/p/d.png")})}});
    REQUIRE(cards.size() == 4);
    CHECK(standingLabel(cards[0]) == "current");
    CHECK(standingLabel(cards[1]) == "older version");
    CHECK(standingLabel(cards[2]) == "file missing, older version");
    CHECK(revealFile(cards[0]) == "/p/a.png");
    CHECK(canReview(cards[0]));
    CHECK_FALSE(canReview(cards[2]));

    const ReviewPair olderVsCurrent = reviewPairFor(cards, cards[1]);
    CHECK(olderVsCurrent.a == "j3");
    CHECK(olderVsCurrent.b == "j4"); // the newest current one
    const ReviewPair currentVsOlder = reviewPairFor(cards, cards[0]);
    CHECK(currentVsOlder.b == "j3"); // the newest older one that is present (j2's file is gone)
    const ReviewPair alone = reviewPairFor({cards[0]}, cards[0]);
    CHECK(alone.b.empty());
}

TEST_CASE("An output with no recorded provenance is neither current nor older", "[ui][render][outputs]") {
    json o = out("j1", false, "/p/a.png");
    o.erase("provenance");
    const std::vector<ResultCard> cards = parseOutputs(json{{"outputs", json::array({o})}});
    REQUIRE(cards.size() == 1);
    CHECK(standingOf(cards[0]) == OutputStanding::Unknown);
    CHECK(standingLabel(cards[0]).empty());
}

TEST_CASE("render.renderers' hybrid entry gives the trace defaults and ranges", "[ui][render]") {
    const json result{{"renderers",
                       json::array({json{{"id", "raster"}},
                                    json{{"id", "hybrid"},
                                         {"defaults", json{{"samples", 128}, {"bounces", 6}, {"denoise", false}}},
                                         {"denoise", json{{"available", false}}},
                                         {"settings",
                                          json{{"properties", json{{"samples", json{{"minimum", 2}, {"maximum", 4096}}}}}}}}})}};
    const HybridInfo info = parseHybridInfo(result);
    CHECK(info.known);
    CHECK(info.samples == 128);
    CHECK(info.bounces == 6);
    CHECK_FALSE(info.denoise);
    CHECK_FALSE(info.denoiseAvailable);
    CHECK(info.samplesMin == 2);
    CHECK(info.samplesMax == 4096);
    CHECK(info.bouncesMax == 64); // unchanged: not in the schema
    CHECK_FALSE(parseHybridInfo(json::object()).known);
}

TEST_CASE("Choose...: a path inside the project folder is kept relative to it", "[ui][render][adr2467]") {
    CHECK(pathForForm("/p/film/renders/take1", "/p/film") == "renders/take1");
    CHECK(pathForForm("/p/film/out.mov", "/p/film") == "out.mov");
    CHECK(pathForForm("/elsewhere/take1", "/p/film") == "/elsewhere/take1");
    CHECK(pathForForm("/p/film-two/take1", "/p/film") == "/p/film-two/take1"); // a sibling with the same prefix
    CHECK(pathForForm("/p/film/../other/x", "/p/film") == "/p/film/../other/x"); // outside it: as chosen
    CHECK(pathForForm("/p/film", "/p/film") == "/p/film"); // the folder itself is not a relative path
    CHECK(pathForForm("/a/b", "").empty() == false);
    CHECK(pathForForm("", "/p/film").empty());
}

TEST_CASE("Only a path the person named outside the project opens a folder", "[ui][render][render-folder]") {
    std::string name = (fs::temp_directory_path() / "avgen-output-place-XXXXXX").string();
    const fs::path home = fs::weakly_canonical(::mkdtemp(name.data()));
    const fs::path film = home / "film";
    const fs::path desktop = home / "Desktop";
    fs::create_directories(film);
    fs::create_directories(desktop / "frames");
    const auto place = [&](const std::string& path, RenderOutputKind kind, bool persons = true) {
        RenderForm form;
        form.output = kind;
        form.path = path;
        form.personPath = persons ? path : "";
        return outputPlace(form, film, home);
    };
    const auto video = RenderOutputKind::Video;
    const auto frames = RenderOutputKind::Png;

    const std::string mov = (desktop / "a.mov").string();
    CHECK(place(mov, video).folder == desktop);
    CHECK(place(mov, video).path == mov);
    CHECK(place((desktop / "frames").string(), frames).folder == desktop / "frames");
    CHECK(place((desktop / "frames").string() + "/", frames).folder == desktop / "frames");
    CHECK(place((desktop / "new").string(), frames).folder == desktop / "new");
    CHECK_FALSE(fs::exists(desktop / "new")); // asking makes nothing
    CHECK(place("~/Desktop/a.mov", video).path == mov);
    CHECK(place("~/Desktop/a.mov", video).folder == desktop);
    CHECK(place("../Desktop/a.mov", video).path == mov);
    CHECK(place("../Desktop/a.mov", video).folder == desktop);

    // Inside the project, no path, or a path that is not the person's: as it was, and nothing opens.
    for (const auto& p : {place("renders/a.mov", video), place((film / "a.mov").string(), video), place("", video),
                          place("..frames", frames), place(mov, video, false)}) {
        CHECK_FALSE(p.folder);
        CHECK(p.problem.empty());
    }
    CHECK(place(mov, video, false).path == mov);

    CHECK(place((desktop / "no" / "a.mov").string(), video).problem == "There is no folder " + (desktop / "no").string() + ".");
    CHECK_FALSE(place((desktop / "no" / "a.mov").string(), video).folder);
    std::error_code ec;
    fs::remove_all(home, ec);
}

TEST_CASE("A take is rendered by name, whole, through the film's camera", "[ui][render][take]") {
    RenderForm form;
    form.take = "night one";
    form.output = RenderOutputKind::Video;
    form.path = "renders/night one.mp4";
    form.camera = RenderCameraChoice::Viewport;
    form.width = 3840;
    form.height = 2160;
    const BuiltRequest built = buildStartRequest(form, 0.0, "T");
    REQUIRE(built.args);
    CHECK((*built.args)["take"] == "night one");
    CHECK((*built.args)["width"] == 3840);
    for (const char* unset : {"range", "history", "camera", "preRoll", "offsetMs"}) {
        CHECK_FALSE(built.args->contains(unset));
    }
    CHECK(built.label == "night one, video, Raster");
    CHECK(built.doing == "Rendering night one");
    form.takeOffsetMs = 20.0;
    CHECK((*buildStartRequest(form, 0.0, "T").args)["offsetMs"] == 20.0);
}

TEST_CASE("a video with no place of its own goes to the folder in Settings", "[render][videos]") {
    RenderForm form;
    form.output = RenderOutputKind::Video;
    CHECK(inVideosFolder(form, {}, "Tide", "T1").path.empty());
    const RenderForm video = inVideosFolder(form, "/films", "Tide", "T1");
    CHECK(video.path == "/films/Tide T1.mp4");
    CHECK(outputPlace(video, "/work/Tide.avgen", {}).problem == "There is no folder /films.");
    form.path = form.personPath = "renders/mine.mp4";
    CHECK(inVideosFolder(form, "/films", "Tide", "T1").path == "renders/mine.mp4");
    RenderForm frames;
    frames.output = RenderOutputKind::Png;
    CHECK(inVideosFolder(frames, "/films", "Tide", "T1").path.empty());
}

TEST_CASE("Renders that wait in the queue go with a renamed project", "[render][moved][follow]") {
    RenderQueue q;
    RenderForm inside;
    inside.path = "/p/Show.avgen/renders/a.mp4";
    RenderForm outside;
    outside.path = "/p/Show.avgen-old/a.mp4"; // only begins like the project
    q.add(inside, "inside");
    q.add(outside, "outside");
    q.projectMoved({"/p/Show.avgen", "/q/Late.avgen"});
    CHECK(q.take()->form.path == "/q/Late.avgen/renders/a.mp4");
    CHECK(q.take()->form.path == "/p/Show.avgen-old/a.mp4");
}

TEST_CASE("A render is called what the person asked for, while it waits, runs and after it ended", "[ui][render][jobs]") {
    RenderForm part;
    part.wholeSong = false;
    part.start = 64.0;
    part.end = 96.0;
    part.output = RenderOutputKind::Exr;
    part.renderer = RendererChoice::Hybrid;
    const BuiltRequest built = buildStartRequest(part, 300.0, "T");
    CHECK(built.label == "1:04 to 1:36, EXR frames, Hybrid");
    CHECK(built.doing == "Rendering 1:04 to 1:36");

    us::JobEntry mine = entry(us::JobOrigin::Operator, "render.start", api::JobState::Running, "rendering", 0.34);
    mine.job.id = "j1";
    mine.job.framesDone = 4529;
    mine.job.framesTotal = 13320;
    us::JobEntry theirs = entry(us::JobOrigin::Assistant, "render.capture", api::JobState::Queued);
    theirs.job.id = "j1"; // the other table counts its own
    const std::vector<JobRow> rows = jobRows({mine, theirs}, 40, {{"j1", built.label}});
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].title == built.label);
    CHECK(rows[0].detail == "4,529 of 13,320 frames");
    CHECK(rows[1].title == "Assistant: picture");
    CHECK(rows[1].status == "Waiting");

    mine.job.state = api::JobState::Succeeded;
    const JobRow done = describeJob(mine, built.label);
    CHECK(done.status == "Done, 13,320 frames");
    CHECK(done.ended);
    CHECK(queueLabel(1, 3) == "1 rendering, 3 waiting");
    CHECK(queueLabel(0, 2) == "2 waiting");
    CHECK(queueLabel(0, 0) == "Empty");
}

TEST_CASE("A finished file says what it is", "[ui][render][outputs]") {
    ResultCard c;
    CHECK(fileKindLabel(c) == "Still");
    c.title = "opening-still";
    c.image = "/p/renders/opening-still.png";
    CHECK(fileName(c) == "opening-still.png");
    c.image = "/p/thumbs/2f.png"; // a small copy of it
    CHECK(fileName(c) == "opening-still");
    c.image.clear();
    c.title = "film";
    c.kind = ResultKind::Clip;
    c.video = "/p/renders/film.mp4";
    c.frames = 13320;
    CHECK(fileKindLabel(c) == "Video, 13,320 frames");
    CHECK(fileName(c) == "film.mp4");
    c.video.clear();
    CHECK(fileKindLabel(c) == "13,320 frames"); // EXR: none of them can be shown
    c.sequence = true;
    c.image = "/p/renders/chorus/frame_000000.png";
    c.frames = 480;
    CHECK(fileKindLabel(c) == "480 PNG frames");
    c.title = "chorus";
    CHECK(fileName(c) == "chorus");
    CHECK(madeLabel(c).empty());
    c.at = "2026-12-30T12:14:00Z";
    CHECK(madeLabel(c).starts_with("Dec 30, ")); // the hour is this machine's
    CHECK(codecLabel("h264") == "H.264");
    CHECK(countLabel(999) == "999");
    CHECK(countLabel(1000000) == "1,000,000");
}
