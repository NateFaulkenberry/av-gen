// C0.3 (ADR-2360): the Create workspace's Results, without a window. What is checked:
//   - `output.list`'s outputs become cards: a capture's PNG, a sequence's first frame (by frame number), a video's
//     kind, the title from the file or the folder, `current`, and a missing file marked; a malformed entry is skipped;
//   - each card belongs to the iteration whose run made it (from its start to its outcome; an iteration with no outcome
//     ends where the next starts), groups are newest first and end with Other results;
//   - the filter: Everything, Stills, Clips and This iteration (the newest iteration's group only);
//   - the author: an iteration's results say Orchestrator; others say who the job feed says started them.

#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/render_logic.hpp"

#include "ui/workspace/create_logic.hpp"
#include "ui/workspace/create_thread_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <fmt/format.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <set>

using namespace avgen;
using namespace avgen::ui::workspace;
using nlohmann::json;

namespace {

json output(std::string job, std::string kind, std::string created, json files, bool current = false) {
    return json{{"manifest", "/p/renders/" + job + ".avgen-render.json"},
                {"job", std::move(job)},
                {"tool", kind == "capture" ? "render.capture" : "render.start"},
                {"kind", std::move(kind)},
                {"state", "completed"},
                {"created", std::move(created)},
                {"current", current},
                {"files", std::move(files)}};
}

json file(std::string path, bool present = true, std::optional<int> frame = std::nullopt) {
    json f{{"path", std::move(path)}, {"bytes", 10}, {"sha256", "abc"}, {"present", present}};
    if (frame) {
        f["frame"] = *frame;
    }
    return f;
}

IterationLog logOf(std::vector<std::tuple<std::string, int, std::string, std::optional<std::string>>> its) {
    app::JournalState j;
    for (auto& [id, n, at, end] : its) {
        app::JournalIteration it;
        it.id = id;
        it.n = n;
        it.at = at;
        if (end) {
            app::JournalOutcome o;
            o.iteration = id;
            o.state = "completed";
            o.at = *end;
            o.changedTargets = {"scene/fogDensity"}; // work, not chat (ADR-2651)
            it.outcome = o;
        }
        j.iterations.push_back(it);
    }
    IterationLog log;
    log.reset(j, "s-1");
    return log;
}

} // namespace

TEST_CASE("output.list's outputs become result cards", "[ui][create][results]") {
    const json result{
        {"outputs",
         json::array({output("job-3", "sequence", "2026-11-30T10:20:00.5Z",
                             json::array({file("/p/renders/wave/frame_0002.png", true, 2),
                                          file("/p/renders/wave/frame_0001.png", true, 1)}),
                             true),
                      output("job-2", "capture", "2026-11-30T10:10:00Z",
                             json::array({file("/p/renders/hills.png", false)})),
                      output("job-1", "sequence", "2026-11-30T10:05:00Z", json::array({file("/p/renders/clip.mp4")})),
                      json{{"job", "job-0"}, {"files", json::array()}}, // nothing to show: skipped
                      json{{"files", json::array({file("/p/x.png")})}}, // no job: skipped
                      json("not an object")})},
        {"truncated", false}};
    const std::vector<ResultCard> cards = parseOutputs(result);
    REQUIRE(cards.size() == 3);
    CHECK(cards[0].kind == ResultKind::Clip);
    CHECK(cards[0].image == "/p/renders/wave/frame_0001.png"); // the first frame, by number
    CHECK(cards[0].title == "wave");
    CHECK(cards[0].current);
    CHECK(cards[0].frames == 2);
    CHECK(cards[1].kind == ResultKind::Still);
    CHECK(cards[1].title == "hills");
    CHECK_FALSE(cards[1].present);
    CHECK(cards[1].imageHash == "abc");
    CHECK(cards[2].image.empty());
    CHECK(cards[2].video == "/p/renders/clip.mp4");
    CHECK(cards[2].title == "clip");
    CHECK(parseOutputs(json::object()).empty());
    CHECK(parseOutputs(json()).empty());
}

TEST_CASE("Results are grouped by the iteration that made them, newest first, then Other results",
          "[ui][create][results]") {
    const IterationLog log = logOf({{"s-1/task-1", 1, "2026-11-30T10:00:00Z", std::string("2026-11-30T10:08:00Z")},
                                    {"s-1/task-2", 2, "2026-11-30T10:15:00Z", std::nullopt},   // no outcome
                                    {"s-1/task-3", 3, "2026-11-30T10:30:00Z", std::string("2026-11-30T10:40:00Z")}});
    const std::vector<IterationWindow> windows = iterationWindows(log);
    REQUIRE(windows.size() == 3);
    REQUIRE(windows[1].to.has_value());
    CHECK(*windows[1].to == windows[2].from); // an open window ends where the next begins

    const json result{{"outputs", json::array({output("a", "capture", "2026-11-30T10:35:00Z",
                                                      json::array({file("/p/a.png")})),
                                               output("b", "sequence", "2026-11-30T10:20:00Z",
                                                      json::array({file("/p/b/f1.png", true, 1), file("/p/b/f2.png", true, 2)})),
                                               output("c", "capture", "2026-11-30T10:05:00Z",
                                                      json::array({file("/p/c.png")})),
                                               output("d", "capture", "2026-11-30T10:10:00Z",
                                                      json::array({file("/p/d.png")})), // between 1 and 2
                                               output("e", "capture", "2026-11-30T10:06:00Z",
                                                      json::array({file("/p/e.png")}))})}};
    const std::map<std::string, std::string> sources{{"d", "Render panel"}, {"a", "Assistant"}};
    std::vector<ResultGroup> g = groupResults(parseOutputs(result), windows, ResultFilter::Everything, sources);
    REQUIRE(g.size() == 4);
    CHECK(g[0].title == "Iteration 3");
    CHECK(g[0].cards.size() == 1);
    CHECK(g[0].cards[0].author == "Orchestrator"); // the job feed's "Assistant"
    CHECK(g[1].title == "Iteration 2");
    CHECK(g[1].cards[0].job == "b");
    CHECK(g[2].title == "Iteration 1");
    REQUIRE(g[2].cards.size() == 2);
    CHECK(g[2].cards[0].job == "e"); // newest first
    CHECK(g[2].cards[1].job == "c");
    CHECK(g[2].cards[0].author == "Orchestrator");
    CHECK(g[3].title == "Other results");
    REQUIRE(g[3].cards.size() == 1);
    CHECK(g[3].cards[0].job == "d");
    CHECK(g[3].cards[0].author == "Render panel");
    CHECK(g[3].cards[0].iteration.empty());

    g = groupResults(parseOutputs(result), windows, ResultFilter::Clips);
    REQUIRE(g.size() == 1);
    CHECK(g[0].cards[0].job == "b");
    g = groupResults(parseOutputs(result), windows, ResultFilter::Stills);
    std::size_t stills = 0;
    for (const ResultGroup& x : g) {
        stills += x.cards.size();
    }
    CHECK(stills == 4);
    g = groupResults(parseOutputs(result), windows, ResultFilter::ThisIteration);
    REQUIRE(g.size() == 1);
    CHECK(g[0].title == "Iteration 3");
    // No iterations: everything is Other results; This iteration is empty.
    g = groupResults(parseOutputs(result), {}, ResultFilter::Everything);
    REQUIRE(g.size() == 1);
    CHECK(g[0].cards.size() == 5);
    CHECK(groupResults(parseOutputs(result), {}, ResultFilter::ThisIteration).empty());

    // Whole-second journal times: an iteration's end and the next one's start share a second. A render made in that
    // second belongs to the earlier iteration (it was made during a run, not at the next one's first instant).
    const IterationLog tie = logOf({{"s-1/task-1", 1, "2026-11-30T10:00:00Z", std::string("2026-11-30T10:00:05Z")},
                                    {"s-1/task-2", 2, "2026-11-30T10:00:05Z", std::string("2026-11-30T10:00:09Z")}});
    const json same{{"outputs", json::array({output("t", "capture", "2026-11-30T10:00:05.400Z",
                                                    json::array({file("/p/t.png")}))})}};
    g = groupResults(parseOutputs(same), iterationWindows(tie), ResultFilter::Everything);
    REQUIRE(g.size() == 1);
    CHECK(g[0].title == "Iteration 1");

    CHECK(filterFromName("stills") == ResultFilter::Stills);
    CHECK(filterFromName("iteration") == ResultFilter::ThisIteration);
    CHECK_FALSE(filterFromName("comparisons").has_value());
    CHECK(std::string(filterLabel(ResultFilter::ThisIteration)) == "This iteration");
}

TEST_CASE("A fetched texture set is a result card: its colour map, the site it came from, its set's name",
          "[ui][create][results][reference]") {
    namespace fs = std::filesystem;
    const fs::path project = fs::temp_directory_path() / ("avgen_texture_cards_" + std::to_string(::getpid()));
    fs::remove_all(project);
    const fs::path set = project / "references" / "textures" / "moss 2k";
    fs::create_directories(set);
    std::ofstream(set / "Moss_Color.png") << "png";
    std::ofstream(set / "Moss_Roughness.png") << "png";
    std::ofstream(project / "references" / "textures" / "moss 2k.source.json")
        << json{{"textureSet", true},
                {"urls", json::array({"https://ambientcg.com/get?file=Moss001_2K-PNG.zip"})},
                {"finalUrls", json::array({"https://ambientcg.com/get?file=Moss001_2K-PNG.zip"})},
                {"site", "ambientCG"},
                {"licence", "CC0"},
                {"fetchedAt", "2026-12-21T15:00:00Z"},
                {"cardImage", "references/textures/moss 2k/Moss_Color.png"}}
               .dump();
    // A set with no readable note, and a folder with no picture to show, are not cards.
    fs::create_directories(project / "references" / "textures" / "stray");
    fs::create_directories(project / "references" / "textures" / "exr only");
    std::ofstream(project / "references" / "textures" / "exr only.source.json")
        << json{{"textureSet", true}, {"fetchedAt", "2026-12-21T15:00:00Z"}}.dump();

    const std::vector<ResultCard> cards = referenceCards(project, {});
    REQUIRE(cards.size() == 1);
    CHECK(cards[0].reference);
    CHECK(cards[0].title == "moss 2k");
    CHECK(cards[0].image == (set / "Moss_Color.png").string());
    CHECK(cards[0].source == "ambientcg.com");
    CHECK(cards[0].sourceUrl == "https://ambientcg.com/get?file=Moss001_2K-PNG.zip");
    CHECK(cards[0].at == "2026-12-21T15:00:00Z");
    CHECK(cards[0].job == "ref:references/textures/moss 2k/Moss_Color.png");
    fs::remove_all(project);
}

TEST_CASE("a render of one picture is a still, however it was asked for", "[ui][create][results][still]") {
    const json result{
        {"outputs",
         json::array({// render.start over a one-frame range: kind "sequence", one PNG in a folder named for the render
                      output("one", "sequence", "2026-11-30T10:01:00Z",
                             json::array({file("/p/renders/hero-shot/frame_000000.png", true, 0)})),
                      // two frames are a clip and still play
                      output("two", "sequence", "2026-11-30T10:02:00Z",
                             json::array({file("/p/renders/wave/frame_000000.png", true, 0),
                                          file("/p/renders/wave/frame_000001.png", true, 1)})),
                      // a video of one frame stays a clip
                      output("video", "sequence", "2026-11-30T10:03:00Z", json::array({file("/p/renders/one-frame.mp4")})),
                      // one PNG whose file is gone is still a still, shown as missing
                      output("gone", "sequence", "2026-11-30T10:04:00Z",
                             json::array({file("/p/renders/lost/frame_000000.png", false, 0)})),
                      // a video next to one PNG is a clip
                      output("both", "sequence", "2026-11-30T10:05:00Z",
                             json::array({file("/p/renders/both/frame_000000.png", true, 0), file("/p/renders/both/out.mp4")}))})}};
    const std::vector<ResultCard> cards = parseOutputs(result);
    REQUIRE(cards.size() == 5);
    const auto find = [&](const char* job) -> const ResultCard& {
        for (const ResultCard& c : cards) {
            if (c.job == job) {
                return c;
            }
        }
        FAIL("no card for " << job);
        return cards.front();
    };
    const ResultCard& one = find("one");
    CHECK(one.kind == ResultKind::Still);
    CHECK_FALSE(one.sequence);
    CHECK(one.video.empty()); // nothing to play
    CHECK(one.image == "/p/renders/hero-shot/frame_000000.png");
    CHECK(one.title == "hero-shot"); // the folder's name, not frame_000000 on every card
    CHECK(one.present);
    CHECK(find("two").kind == ResultKind::Clip);
    CHECK(find("two").sequence);
    CHECK(find("two").frames == 2);
    CHECK(find("video").kind == ResultKind::Clip);
    CHECK(find("video").video == "/p/renders/one-frame.mp4");
    const ResultCard& gone = find("gone");
    CHECK(gone.kind == ResultKind::Still);
    CHECK_FALSE(gone.present);
    CHECK(gone.title == "lost");
    CHECK(find("both").kind == ResultKind::Clip);

    // the filters: the one picture is in Stills and not in Clips
    const auto jobsOf = [&](ResultFilter f) {
        std::vector<std::string> jobs;
        for (const ResultGroup& g : groupResults(parseOutputs(result), {}, f, {})) {
            for (const ResultCard& c : g.cards) {
                jobs.push_back(c.job);
            }
        }
        std::sort(jobs.begin(), jobs.end());
        return jobs;
    };
    CHECK(jobsOf(ResultFilter::Stills) == std::vector<std::string>{"gone", "one"});
    CHECK(jobsOf(ResultFilter::Clips) == std::vector<std::string>{"both", "two", "video"});
}

namespace {

json manyOutputs(int count) {
    json outs = json::array();
    for (int i = 0; i < count; ++i) {
        const int day = 1 + (i % 27);
        const int sec = i % 60;
        outs.push_back(output(fmt::format("job-{:04d}", i), "capture",
                              fmt::format("2026-11-{:02d}T10:{:02d}:{:02d}Z", day, (i / 60) % 60, sec),
                              json::array({file(fmt::format("/p/renders/job-{}.png", i))})));
    }
    return json{{"outputs", std::move(outs)}};
}

} // namespace

TEST_CASE("The Results groups are made again only when something they are made from changes",
          "[ui][create][results][cache]") {
    const json result = manyOutputs(40);
    const auto windows = iterationWindows(logOf({{"it-1", 1, "2026-11-01T00:00:00Z", "2026-11-15T00:00:00Z"},
                                                 {"it-2", 2, "2026-11-15T00:00:00Z", std::nullopt}}));
    const std::map<std::string, std::string> sources{{"job-0001", "Assistant"}};
    const std::map<std::string, ResultAttachment> attached;
    const std::vector<ResultCard> agentCards;
    int parsed = 0;
    const auto cards = [&] {
        ++parsed;
        return parseOutputs(result);
    };
    ResultGroupCache cache;
    ResultGroupCache::Inputs in;
    in.outputsRevision = 1;
    in.windows = &windows;
    in.sources = &sources;
    in.attached = &attached;
    in.agentCards = &agentCards;
    in.now = std::chrono::system_clock::time_point{} + std::chrono::hours{24 * 20000};

    const std::vector<ResultGroup> expected = groupResults(parseOutputs(result), windows, ResultFilter::Everything, sources);
    for (int frame = 0; frame < 120; ++frame) { // two seconds of frames, nothing changing
        in.now += std::chrono::milliseconds{16};
        const auto& g = cache.get(in, cards);
        REQUIRE(g.size() == expected.size());
        for (std::size_t i = 0; i < g.size(); ++i) {
            CHECK(g[i].title == expected[i].title);
            REQUIRE(g[i].cards.size() == expected[i].cards.size());
            for (std::size_t c = 0; c < g[i].cards.size(); ++c) {
                CHECK(g[i].cards[c].job == expected[i].cards[c].job);
            }
        }
    }
    CHECK(cache.regroups() == 1);
    CHECK(parsed == 1);

    in.filter = ResultFilter::Stills; // the filter
    (void)cache.get(in, cards);
    CHECK(cache.regroups() == 2);
    (void)cache.get(in, cards);
    CHECK(cache.regroups() == 2);

    in.outputsRevision = 2; // the outputs
    (void)cache.get(in, cards);
    CHECK(cache.regroups() == 3);

    const std::map<std::string, std::string> moreSources{{"job-0001", "You"}}; // who started a job
    in.sources = &moreSources;
    (void)cache.get(in, cards);
    CHECK(cache.regroups() == 4);

    in.now += std::chrono::hours{26}; // the calendar day rolls over
    (void)cache.get(in, cards);
    CHECK(cache.regroups() == 5);
}

TEST_CASE("Grouping 500 results: a frame that changes nothing costs next to nothing",
          "[ui][create][results][cache]") {
    const json result = manyOutputs(500);
    const auto windows = iterationWindows(logOf({{"it-1", 1, "2026-11-01T00:00:00Z", "2026-11-15T00:00:00Z"},
                                                 {"it-2", 2, "2026-11-15T00:00:00Z", std::nullopt}}));
    const std::map<std::string, std::string> sources;
    const std::map<std::string, ResultAttachment> attached;
    const std::vector<ResultCard> agentCards;
    ResultGroupCache cache;
    ResultGroupCache::Inputs in;
    in.windows = &windows;
    in.sources = &sources;
    in.attached = &attached;
    in.agentCards = &agentCards;
    in.now = std::chrono::system_clock::time_point{} + std::chrono::hours{24 * 20000};
    const auto cards = [&] { return parseOutputs(result); };
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    for (int i = 0; i < 100; ++i) {
        (void)groupResults(parseOutputs(result), windows, ResultFilter::Everything, sources, attached, agentCards);
    }
    const auto t1 = clock::now();
    for (int i = 0; i < 100; ++i) {
        (void)cache.get(in, cards);
    }
    const auto t2 = clock::now();
    const double perFrameBefore = std::chrono::duration<double, std::milli>(t1 - t0).count() / 100;
    const double perFrameAfter = std::chrono::duration<double, std::milli>(t2 - t1).count() / 100;
    WARN(fmt::format("500 cards, per frame: {:.3f} ms regrouping every frame, {:.4f} ms with the cache", perFrameBefore,
                     perFrameAfter));
    CHECK(cache.regroups() == 1);
}

TEST_CASE("Create looks for new outputs every 15 s only on screen, and asks nothing during a show", "[create][results][adr3362]") {
    using Clock = std::chrono::steady_clock;
    ResultsPoll poll;
    ResultsPoll::Facts f;
    f.generation = 1;
    f.visible = true;
    Clock::time_point now{} ;
    now += std::chrono::hours(1);
    const auto asks = [&](std::chrono::seconds span) {
        int n = 0;
        for (const auto end = now + span; now < end; now += std::chrono::milliseconds(33)) {
            n += poll.due(f, now) ? 1 : 0;
        }
        return n;
    };
    CHECK(poll.due(f, now)); // a project opened
    f.known = true;
    CHECK(asks(std::chrono::seconds(61)) == 4); // on screen: every 15 s

    f.visible = false; // another workspace: only when something happened
    CHECK(asks(std::chrono::seconds(120)) == 0);
    f.unfinishedJobs = 1;
    CHECK(asks(std::chrono::seconds(20)) == 0);
    f.unfinishedJobs = 0;
    CHECK(asks(std::chrono::seconds(120)) == 1); // a job finished
    f.cleanups = 1;
    CHECK(asks(std::chrono::seconds(120)) == 1); // a clean-up removed files

    f.show = true; // a show, whichever workspace is up
    f.visible = true;
    CHECK(asks(std::chrono::seconds(120)) == 0);
    f.unfinishedJobs = 1;
    CHECK(asks(std::chrono::seconds(5)) == 0);
    f.unfinishedJobs = 0;
    f.outcomes = 1;
    CHECK(asks(std::chrono::seconds(120)) == 0);
    f.visible = false;
    f.show = false;
    CHECK(asks(std::chrono::seconds(120)) == 1); // what came due meanwhile, once
}

TEST_CASE("a result whose standing is not known is neither current nor older", "[create][results][adr3362]") {
    const auto parsed = parseOutputs(nlohmann::json::parse(R"({"outputs": [{"job": "job-1", "kind": "capture", "manifest": "/p/a.png.avgen-render.json",
        "current": null, "provenance": {"render": {"tier": "offline", "history": "play"}}, "files": [{"path": "/p/a.png", "present": true}]}]})"));
    REQUIRE(parsed.size() == 1);
    CHECK_FALSE(parsed[0].currentKnown);
    CHECK(standingOf(parsed[0]) == OutputStanding::Unknown);
}

// ADR-3385: a clip of the review set is listed by its job; its kept moments share the job's place and name.
TEST_CASE("the kept moments of a review clip stay in its iteration, each under its own name", "[create][results][cleanup]") {
    const std::string kMark = "/p/.avgen/studio/kept/mark-" + std::string(32, 'a') + "-";
    json clip = file("/p/renders/review/it1-1.mp4", false);
    clip["smallCopies"] = {kMark + "600.jpg", kMark + "900.jpg"};
    const std::vector<IterationWindow> windows{{"it1", 1, *parseIsoTime("2026-12-06T09:00:00Z"), *parseIsoTime("2026-12-06T09:30:00Z")}};
    const std::map<std::string, ResultAttachment> attached{{"r", {"it1", "chorus", 12.0}}};
    // Rendered after the iteration's outcome, as the review set is.
    const auto groups = groupResults(parseOutputs(json{{"outputs", {output("r", "sequence", "2026-12-06T10:00:00Z", {clip})}}}), windows,
                                     ResultFilter::Everything, {}, attached);
    REQUIRE(groups.size() == 1);
    CHECK(groups[0].n == 1);
    REQUIRE(groups[0].cards.size() == 2);
    std::set<std::string> titles;
    for (const ResultCard& c : groups[0].cards) {
        titles.insert(c.title);
        CHECK(c.moment == "chorus");
    }
    CHECK(titles == std::set<std::string>{"chorus, 0.60 s", "chorus, 0.90 s"});
}

// ADR-3385: what the clean-up left of an older result.
TEST_CASE("a removed result shows the small copy that was kept, and says so; without one it is missing", "[create][results][cleanup]") {
    const std::string kMark = "/p/.avgen/studio/kept/mark-" + std::string(32, 'a') + "-";
    json kept = file("/p/renders/a.png", false, 0);
    kept["smallCopies"] = {"/p/.avgen/studio/kept/pic-1.jpg"};
    json clip = file("/p/renders/b.mp4", false);
    clip["smallCopies"] = {kMark + "600.jpg", kMark + "900.jpg"};
    const auto cards = parseOutputs(json{{"outputs", {output("a", "capture", "2026-12-06T10:00:00Z", {kept}),
                                                      output("b", "sequence", "2026-12-06T10:00:00Z", {clip}),
                                                      output("c", "capture", "2026-12-06T10:00:00Z", {file("/p/renders/c.png", false, 0)})}}});
    REQUIRE(cards.size() == 4);
    CHECK(cards[0].present);
    CHECK(cards[0].small);
    CHECK(cards[0].image == "/p/.avgen/studio/kept/pic-1.jpg");
    CHECK(cards[1].present);
    CHECK(cards[1].kind == ResultKind::Still); // the marked moment, not a clip that cannot play
    CHECK(cards[1].image == kMark + "600.jpg");
    CHECK(cards[1].video.empty());
    CHECK(cards[1].job == "b");
    CHECK(cards[2].present); // the second marked moment has a card of its own
    CHECK(cards[2].small);
    CHECK(cards[2].image == kMark + "900.jpg");
    CHECK(cards[2].job != "b");
    CHECK(cards[0].title == "a"); // the result's own name, not its small copy's
    CHECK(cards[1].title == "b, 0.60 s");
    CHECK(cards[2].title == "b, 0.90 s");
    CHECK_FALSE(cards[3].present);
    CHECK_FALSE(cards[3].small);

    // Each shows the notes made at its moment, and a click on a note finds its picture.
    Note early, late;
    early.source = late.source = "result";
    early.outputJob = late.outputJob = "b";
    early.outputClipTime = 0.6;
    late.outputClipTime = 0.9;
    CHECK(noteOnCard(early, cards[1]));
    CHECK_FALSE(noteOnCard(late, cards[1]));
    CHECK(noteOnCard(late, cards[2]));
    CHECK_FALSE(noteOnCard(early, cards[2]));
    CHECK_FALSE(noteOnCard(late, cards[0]));
    const std::vector<ResultGroup> groups{ResultGroup{"Other results", {}, 0, cards}};
    CHECK(cardForNote(early, groups) == "b");
    CHECK(cardForNote(late, groups) == cards[2].job);
    Note fresh = early; // one made on the kept picture itself
    fresh.outputJob = cards[2].job;
    fresh.outputClipTime.reset();
    CHECK(noteOnCard(fresh, cards[2]));
    CHECK_FALSE(noteOnCard(fresh, cards[1]));
}
