// A folded group's overview lane (ADR-2970): what counts as activity, the counts per bin and their pyramid, the cache
// and its cost.

#include "seq/timeline_activity.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <random>
#include <string>
#include <vector>

using namespace avgen;
using seq::GroupMember;
using seq::ActivitySpan;
using seq::GroupActivity;

namespace {

GroupMember A(const std::string& id) { return GroupMember::actor(id); }

seq::Actor clipActor(const std::string& id, std::vector<std::pair<double, std::string>> cues) {
    seq::Actor a;
    a.id = id;
    for (auto& [t, clip] : cues) {
        a.clips.push_back(seq::ClipCue{.timeSeconds = t, .clip = clip});
    }
    return a;
}

std::vector<std::string> idsOf(const std::vector<seq::Actor>& actors) {
    std::vector<std::string> ids;
    for (const auto& a : actors) {
        ids.push_back(a.id);
    }
    return ids;
}

GroupActivity::Key keyFor(const std::vector<seq::Actor>& actors, std::uint64_t seqRev, std::uint64_t groupRev,
                          double duration, std::uint64_t projectRev = 0) {
    return GroupActivity::Key{seqRev, groupRev, projectRev, actors.size(), actors.empty() ? "" : actors.front().id,
                              actors.empty() ? "" : actors.back().id, duration, duration};
}

// The count at one second, read the way the panel reads a pixel.
std::uint32_t at(const GroupActivity& act, const std::string& group, double seconds) {
    return act.countIn(group, seconds, seconds + 0.01);
}

} // namespace

TEST_CASE("an actor's activity is its named clip cues, its path and its keys", "[timeline-activity]") {
    seq::Actor a = clipActor("a", {{2.0, "Walk"}, {5.0, ""}, {7.0, "Run"}});
    // A cue with no clip leaves the rig alone: it closes the clip before it and is no activity of its own.
    CHECK(seq::actorActivity(a, 20.0) == std::vector<ActivitySpan>{{2.0, 5.0}, {7.0, 20.0}});

    a.path.active = true;
    a.path.startSeconds = 9.0;
    a.path.endSeconds = 12.0;
    a.keys.push_back(seq::ActorKey{.timeSeconds = 14.0});
    a.keys.push_back(seq::ActorKey{.timeSeconds = 16.0});
    const auto spans = seq::actorActivity(a, 20.0);
    CHECK(std::count(spans.begin(), spans.end(), ActivitySpan{9.0, 12.0}) == 1);
    CHECK(std::count(spans.begin(), spans.end(), ActivitySpan{14.0, 16.0}) == 1);

    // A path that is off, and a single key (a pose, not motion), are no activity.
    seq::Actor b;
    b.path.startSeconds = 1.0;
    b.path.endSeconds = 3.0;
    b.keys.push_back(seq::ActorKey{.timeSeconds = 4.0});
    CHECK(seq::actorActivity(b, 20.0).empty());
}

params::Track positionTrack(const std::string& node, std::vector<std::pair<double, float>> keys) {
    params::Track t;
    t.target = "nodes/" + node + "/position";
    for (const auto& [time, z] : keys) {
        params::Key k;
        k.time = time;
        k.value = {1.0f, 0.0f, z, 0.0f};
        t.keys.push_back(k);
    }
    return t;
}

TEST_CASE("a parameter track is active where its value moves", "[timeline-activity]") {
    CHECK(seq::parameterNode("nodes/walker_03/position") == "walker_03");
    CHECK(seq::parameterNode("nodes/ship/nodes/hull/rotation") == "ship");
    CHECK(seq::parameterNode("lights/key/intensity").empty());
    CHECK(seq::parameterNode("nodes/").empty());

    // Moves 2-6 s, holds 6-10 s, moves again 10-12 s and 12-14 s (one run).
    params::Track t = positionTrack("w", {{2.0, 0.0f}, {6.0, 4.0f}, {10.0, 4.0f}, {12.0, 5.0f}, {14.0, 9.0f}});
    CHECK(seq::parameterActivity(t, 100.0) == std::vector<ActivitySpan>{{2.0, 6.0}, {10.0, 14.0}});
    // A held value is no motion; a disabled track, a single key or a track in beats has none.
    CHECK(seq::parameterActivity(positionTrack("w", {{1.0, 3.0f}, {5.0, 3.0f}}), 100.0).empty());
    CHECK(seq::parameterActivity(positionTrack("w", {{1.0, 3.0f}}), 100.0).empty());
    params::Track off = t;
    off.enabled = false;
    CHECK(seq::parameterActivity(off, 100.0).empty());
    params::Track beats = t;
    beats.timeBase = params::TimeBase::Beats;
    CHECK(seq::parameterActivity(beats, 100.0).empty());
    // A loop that moves plays from its first key to the end.
    params::Track loop = t;
    loop.loopLength = 16.0;
    CHECK(seq::parameterActivity(loop, 100.0) == std::vector<ActivitySpan>{{2.0, 100.0}});
}

TEST_CASE("a group shows its actors' parameter motion, added and moved", "[timeline-activity]") {
    // A walker whose only motion is on the parameter timeline (Neon Dreams' walkers), and one that drives another node.
    std::vector<seq::Actor> actors{clipActor("walker_01", {}), clipActor("walker_02", {})};
    actors[1].node = "street_walker";
    const auto ids = idsOf(actors);
    const seq::TimelineGroups g =
        *seq::createGroup({}, ids, "g1", "Walkers", {"", 0}, std::vector{A("walker_01"), A("walker_02")});
    std::vector<params::Track> tracks{positionTrack("unrelated", {{0.0, 0.0f}, {100.0, 9.0f}})};
    GroupActivity act;
    std::uint64_t project = 1;
    REQUIRE(act.refresh(keyFor(actors, 1, 1, 100.0, project), actors, g, tracks));
    CHECK(act.lane("g1")->peak() == 0); // a node no actor drives counts for nobody

    // Added: keys on walker_01's node, and on the node walker_02 drives (not on its id).
    tracks.push_back(positionTrack("walker_01", {{10.0, 0.0f}, {20.0, 5.0f}}));
    tracks.push_back(positionTrack("street_walker", {{15.0, 0.0f}, {25.0, 5.0f}}));
    tracks.push_back(positionTrack("walker_02", {{60.0, 0.0f}, {70.0, 5.0f}}));
    CHECK(act.refresh(keyFor(actors, 1, 1, 100.0, ++project), actors, g, tracks));
    CHECK(at(act, "g1", 12.0) == 1);
    CHECK(at(act, "g1", 18.0) == 2);
    CHECK(at(act, "g1", 23.0) == 1);
    CHECK(at(act, "g1", 65.0) == 0);

    // Moved: walker_01's keys thirty seconds later. Only the project revision says so.
    for (params::Key& k : tracks[1].keys) {
        k.time += 30.0;
    }
    CHECK_FALSE(act.refresh(keyFor(actors, 1, 1, 100.0, project), actors, g, tracks)); // no new revision, no rebuild
    CHECK(act.refresh(keyFor(actors, 1, 1, 100.0, ++project), actors, g, tracks));
    CHECK(at(act, "g1", 12.0) == 0);
    CHECK(at(act, "g1", 45.0) == 1);

    // A clip of its own and parameter motion at once is still one track.
    actors[1].clips.push_back(seq::ClipCue{.timeSeconds = 16.0, .clip = "Walk"});
    actors[1].clips.push_back(seq::ClipCue{.timeSeconds = 24.0, .clip = ""});
    CHECK(act.refresh(keyFor(actors, 2, 1, 100.0, project), actors, g, tracks));
    CHECK(at(act, "g1", 20.0) == 1);
}

TEST_CASE("the pyramid's max over any range is the bins' max", "[timeline-activity]") {
    std::mt19937 rng(7);
    std::vector<std::uint32_t> bins(64);
    for (auto& b : bins) {
        b = rng() % 5 == 0 ? rng() % 9 : 0;
    }
    const seq::ActivityLane lane(bins);
    CHECK(lane.bins() == 64);
    CHECK(lane.levels() == 7);
    CHECK(lane.peak() == *std::max_element(bins.begin(), bins.end()));
    for (std::size_t b0 = 0; b0 < 64; ++b0) {
        for (std::size_t b1 = b0; b1 <= 70; ++b1) {
            const std::size_t e = std::min<std::size_t>(b1, 64);
            const std::uint32_t want = b0 >= e ? 0 : *std::max_element(bins.begin() + b0, bins.begin() + e);
            REQUIRE(lane.maxIn(b0, b1) == want);
        }
    }
}

TEST_CASE("overlapping tracks add up, and a track counts once however many of its spans overlap", "[timeline-activity]") {
    std::vector<seq::Actor> actors{clipActor("a0", {{10.0, "Walk"}, {30.0, ""}}), clipActor("a1", {{20.0, "Run"}, {40.0, ""}}),
                                   clipActor("a2", {{70.0, "Wave"}, {80.0, ""}})};
    // a1's keys run over its own clip: still one track.
    actors[1].keys = {seq::ActorKey{.timeSeconds = 22.0}, seq::ActorKey{.timeSeconds = 35.0}};
    const auto ids = idsOf(actors);
    seq::TimelineGroups g = *seq::createGroup({}, ids, "g1", "Crowd", {"", 0}, std::vector{A("a0"), A("a1"), A("a2")});
    GroupActivity act;
    REQUIRE(act.refresh(keyFor(actors, 1, 1, 100.0), actors, g));
    CHECK(at(act, "g1", 5.0) == 0);
    CHECK(at(act, "g1", 15.0) == 1);
    CHECK(at(act, "g1", 25.0) == 2);
    CHECK(at(act, "g1", 33.0) == 1);
    CHECK(at(act, "g1", 50.0) == 0);
    CHECK(at(act, "g1", 75.0) == 1);
    CHECK(at(act, "g1", 90.0) == 0);
    CHECK(act.lane("g1")->peak() == 2);
    // A whole-piece pixel reads the largest count under it.
    CHECK(act.countIn("g1", 0.0, 100.0) == 2);
    CHECK(act.countIn("nope", 0.0, 100.0) == 0);
}

TEST_CASE("a group counts the tracks of its nested groups; an empty group has no activity", "[timeline-activity]") {
    std::vector<seq::Actor> actors{clipActor("a0", {{10.0, "Walk"}}), clipActor("a1", {{20.0, "Run"}, {30.0, ""}}),
                                   clipActor("a2", {{50.0, "Wave"}, {60.0, ""}})};
    const auto ids = idsOf(actors);
    seq::TimelineGroups g;
    g = *seq::createGroup(g, ids, "outer", "Characters", {"", 0}, std::vector{A("a0")});
    g = *seq::createGroup(g, ids, "inner", "Background", {"outer", 1}, std::vector{A("a1")});
    g = *seq::createGroup(g, ids, "deep", "Far", {"inner", 1}, std::vector{A("a2")});
    g = *seq::createGroup(g, ids, "empty", "Nothing yet", {"", 1});
    GroupActivity act;
    REQUIRE(act.refresh(keyFor(actors, 1, 1, 100.0), actors, g));
    CHECK(at(act, "outer", 25.0) == 2); // a0 runs to the end, a1 is in its clip
    CHECK(at(act, "outer", 55.0) == 2); // a0 and a2, two levels down
    CHECK(at(act, "inner", 25.0) == 1);
    CHECK(at(act, "inner", 55.0) == 1);
    CHECK(at(act, "deep", 25.0) == 0);
    CHECK(at(act, "deep", 55.0) == 1);
    REQUIRE(act.lane("empty") != nullptr);
    CHECK(act.lane("empty")->peak() == 0);
    CHECK(at(act, "outer", 5.0) == 0);
}

TEST_CASE("the lanes follow a cue that moves, grows or is added", "[timeline-activity]") {
    std::vector<seq::Actor> actors{clipActor("a0", {{10.0, "Walk"}, {20.0, ""}})};
    const auto ids = idsOf(actors);
    const seq::TimelineGroups g = *seq::createGroup({}, ids, "g1", "Crowd", {"", 0}, std::vector{A("a0")});
    GroupActivity act;
    std::uint64_t rev = 1;
    REQUIRE(act.refresh(keyFor(actors, rev, 1, 100.0), actors, g));
    CHECK(at(act, "g1", 15.0) == 1);

    // Moved: the whole cue later.
    actors[0].clips[0].timeSeconds = 40.0;
    actors[0].clips[1].timeSeconds = 50.0;
    CHECK(act.refresh(keyFor(actors, ++rev, 1, 100.0), actors, g));
    CHECK(at(act, "g1", 15.0) == 0);
    CHECK(at(act, "g1", 45.0) == 1);

    // Resized: its end later.
    actors[0].clips[1].timeSeconds = 70.0;
    CHECK(act.refresh(keyFor(actors, ++rev, 1, 100.0), actors, g));
    CHECK(at(act, "g1", 65.0) == 1);

    // A cue inserted before it.
    actors[0].clips.insert(actors[0].clips.begin(), seq::ClipCue{.timeSeconds = 5.0, .clip = "Wave"});
    actors[0].clips.insert(actors[0].clips.begin() + 1, seq::ClipCue{.timeSeconds = 8.0, .clip = ""});
    CHECK(act.refresh(keyFor(actors, ++rev, 1, 100.0), actors, g));
    CHECK(at(act, "g1", 6.0) == 1);
    CHECK(at(act, "g1", 9.0) == 0);

    // A longer piece moves where the last open cue ends and what the bins cover.
    actors[0].clips.push_back(seq::ClipCue{.timeSeconds = 90.0, .clip = "Bow"});
    CHECK(act.refresh(keyFor(actors, ++rev, 1, 200.0), actors, g));
    CHECK(at(act, "g1", 150.0) == 1);
}

TEST_CASE("the lanes follow a change of membership and a change inside a nested group", "[timeline-activity]") {
    std::vector<seq::Actor> actors{clipActor("a0", {{10.0, "Walk"}, {20.0, ""}}), clipActor("a1", {{50.0, "Run"}, {60.0, ""}})};
    const auto ids = idsOf(actors);
    seq::TimelineGroups g;
    g = *seq::createGroup(g, ids, "outer", "Outer", {"", 0}, std::vector{A("a0")});
    g = *seq::createGroup(g, ids, "inner", "Inner", {"outer", 1});
    GroupActivity act;
    REQUIRE(act.refresh(keyFor(actors, 1, 1, 100.0), actors, g));
    CHECK(at(act, "outer", 55.0) == 0);

    // a1 joins the nested group: the outer group shows it too.
    g = *seq::moveMembers(g, ids, std::vector{A("a1")}, {"inner", 0});
    CHECK(act.refresh(keyFor(actors, 1, 2, 100.0), actors, g));
    CHECK(at(act, "inner", 55.0) == 1);
    CHECK(at(act, "outer", 55.0) == 1);

    // A descendant's own clip changes (a sequence edit, not a groups edit).
    actors[1].clips[1].timeSeconds = 80.0;
    CHECK(act.refresh(keyFor(actors, 2, 2, 100.0), actors, g));
    CHECK(at(act, "outer", 75.0) == 1);

    // a0 leaves the outer group for the top level.
    g = *seq::moveMembers(g, ids, std::vector{A("a0")}, {"", 1});
    CHECK(act.refresh(keyFor(actors, 2, 3, 100.0), actors, g));
    CHECK(at(act, "outer", 15.0) == 0);

    // An actor added in place, with no new revision, is still noticed.
    actors.push_back(clipActor("a2", {{30.0, "Wave"}, {35.0, ""}}));
    g = *seq::moveMembers(g, idsOf(actors), std::vector{A("a2")}, {"outer", 0});
    CHECK(act.refresh(keyFor(actors, 2, 4, 100.0), actors, g));
    CHECK(at(act, "outer", 32.0) == 1);
}

TEST_CASE("an unchanged frame builds nothing", "[timeline-activity]") {
    std::vector<seq::Actor> actors{clipActor("a0", {{10.0, "Walk"}, {20.0, ""}})};
    const auto ids = idsOf(actors);
    const seq::TimelineGroups g = *seq::createGroup({}, ids, "g1", "Crowd", {"", 0}, std::vector{A("a0")});
    GroupActivity act;
    const auto key = keyFor(actors, 3, 4, 100.0);
    CHECK(act.builds() == 0);
    CHECK(act.refresh(key, actors, g));
    CHECK(act.builds() == 1);
    for (int frame = 0; frame < 100; ++frame) {
        CHECK_FALSE(act.refresh(key, actors, g));
    }
    CHECK(act.builds() == 1);
    CHECK(act.current(key));
    act.invalidate();
    CHECK(act.refresh(key, actors, g));
    CHECK(act.builds() == 2);
}

TEST_CASE("the bins are a power of two, about eight a second", "[timeline-activity]") {
    CHECK(seq::activityBinsFor(0.0) == 64);
    CHECK(seq::activityBinsFor(5.0) == 64);
    CHECK(seq::activityBinsFor(60.0) == 512);
    CHECK(seq::activityBinsFor(240.0) == 2048);
    CHECK(seq::activityBinsFor(3600.0) == 4096);
}

TEST_CASE("the drawn runs are the columns with activity", "[timeline-activity]") {
    std::vector<seq::Actor> actors{clipActor("a0", {{16.0, "Walk"}, {32.0, ""}}), clipActor("a1", {{24.0, "Run"}, {32.0, ""}})};
    const auto ids = idsOf(actors);
    const seq::TimelineGroups g = *seq::createGroup({}, ids, "g1", "Crowd", {"", 0}, std::vector{A("a0"), A("a1")});
    GroupActivity act;
    REQUIRE(act.refresh(keyFor(actors, 1, 1, 64.0), actors, g)); // 512 bins, eight to a column below
    std::vector<seq::ActivityRun> runs;
    // 64 columns over the whole piece: a column a second.
    seq::activityRuns(act, "g1", 0.0, 64.0, 64, runs);
    CHECK(runs == std::vector<seq::ActivityRun>{{16, 24, 1}, {24, 32, 2}});
    // Scrolled half a piece to the right: the time before zero has nothing.
    seq::activityRuns(act, "g1", -32.0, 64.0, 64, runs);
    CHECK(runs == std::vector<seq::ActivityRun>{{48, 56, 1}, {56, 64, 2}});
    seq::activityRuns(act, "nope", 0.0, 64.0, 64, runs);
    CHECK(runs.empty());
}

TEST_CASE("ten thousand clips build inside the budget", "[timeline-activity][needs-lock]") {
    // The plan's target: 500 tracks, 10k cues, groups five deep; an aggregation rebuild at most 1 ms.
    std::mt19937 rng(1);
    std::vector<seq::Actor> actors;
    for (int i = 0; i < 500; ++i) {
        seq::Actor a;
        a.id = fmt::format("pop_{:04d}", i);
        double t = 0.0;
        for (int c = 0; c < 20; ++c) {
            a.clips.push_back(seq::ClipCue{.timeSeconds = t, .clip = c % 2 == 0 ? "Walk" : ""});
            t += 1.0 + static_cast<double>(rng() % 200) / 10.0;
        }
        actors.push_back(std::move(a));
    }
    const auto ids = idsOf(actors);
    // 36 groups four levels deep: a top group, 5 under it, 10 under those and 20 leaves of 25 tracks each.
    seq::TimelineGroups g;
    int made = 0;
    g = *seq::createGroup(g, ids, "top00000", "Top", {"", 0});
    std::vector<std::string> level{"top00000"};
    for (int depth = 0; depth < 3; ++depth) {
        std::vector<std::string> next;
        for (const auto& parent : level) {
            for (int k = 0; k < (depth == 0 ? 5 : 2); ++k) {
                const std::string id = fmt::format("{:08x}", ++made);
                g = *seq::createGroup(g, ids, id, id, {parent, 0});
                next.push_back(id);
            }
        }
        level = next;
    }
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const std::string& leaf = level[i % level.size()];
        g = *seq::moveMembers(g, ids, std::vector{A(ids[i])}, {leaf, 0});
    }
    REQUIRE(g.validate());
    std::size_t cues = 0;
    for (const auto& a : actors) {
        cues += a.clips.size();
    }
    REQUIRE(cues == 10000);

    double best = 1e9;
    GroupActivity act;
    for (int run = 0; run < 7; ++run) {
        const auto t0 = std::chrono::steady_clock::now();
        REQUIRE(act.refresh(keyFor(actors, static_cast<std::uint64_t>(run + 1), 1, 240.0), actors, g));
        best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    WARN(fmt::format("activity rebuild, 500 tracks / 10k cues / {} groups: best of 7 {:.3f} ms", g.groups.size(), best));
    CHECK(act.lane("top00000")->peak() > 0);
    CHECK(act.lane("top00000")->peak() <= 500);
#ifdef NDEBUG
    CHECK(best < 1.0);
#endif
}
