// ADR-3000: finding tracks on the timeline. The index's words, each filter on its own and combined, the rows a filter
// leaves, and that clearing it gives back exactly the rows it found.

#include "seq/timeline_filter.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>

using namespace avgen;
using seq::GroupMember;

namespace {

seq::Actor actor(std::string id, std::vector<std::pair<double, std::string>> clips = {}, std::string node = {}) {
    seq::Actor a;
    a.id = std::move(id);
    a.node = std::move(node);
    for (auto& [t, name] : clips) {
        seq::ClipCue c;
        c.timeSeconds = t;
        c.clip = name;
        a.clips.push_back(std::move(c));
    }
    return a;
}

seq::ActorKey key(double t) {
    seq::ActorKey k;
    k.timeSeconds = t;
    return k;
}

params::Track nodeTrack(const std::string& node, double a, double b) {
    params::Track t;
    t.target = "nodes/" + node + "/position";
    t.keys.push_back(params::Key{a, params::KeyValue{0.0f, 0.0f, 0.0f, 0.0f}});
    t.keys.push_back(params::Key{b, params::KeyValue{1.0f, 0.0f, 0.0f, 0.0f}});
    return t;
}

struct Fixture {
    std::vector<seq::Actor> actors;
    std::vector<std::string> ids;
    seq::TimelineGroups groups;
    std::vector<params::Track> parameters;
    seq::TrackIndex index;

    Fixture() {
        actors.push_back(actor("alien_pop_0013", {{2.0, "ND_Watch"}, {6.0, ""}}));
        actors.push_back(actor("alien_pop_0014", {{10.0, "Dance"}}));
        actors.push_back(actor("walker_01", {}, "walkerA"));
        actors.push_back(actor("lamp", {{0.0, "Glow"}}));
        actors.push_back(actor("drone"));
        actors[4].keys = {key(20.0), key(30.0)};
        for (const auto& a : actors) {
            ids.push_back(a.id);
        }
        // Crowd { Pop { alien_pop_0013, alien_pop_0014 }, walker_01 }, lamp, drone at the top level.
        groups = *seq::createGroup({}, ids, "c", "Crowd", {"", 0},
                                   std::vector{GroupMember::actor("alien_pop_0013"), GroupMember::actor("alien_pop_0014"),
                                               GroupMember::actor("walker_01")});
        groups = *seq::createGroup(groups, ids, "p", "Pop", {"c", 0},
                                   std::vector{GroupMember::actor("alien_pop_0013"), GroupMember::actor("alien_pop_0014")});
        parameters.push_back(nodeTrack("walkerA", 40.0, 50.0));
        refresh();
    }
    bool refresh(std::uint64_t sequence = 1, std::uint64_t g = 1, std::uint64_t project = 1) {
        return index.refresh({sequence, g, project, actors.size(), actors.front().id, actors.back().id, 60.0}, actors,
                             groups, parameters);
    }
    std::vector<std::string> kept(const seq::TrackFilter& f, seq::FilterContext c = {}) const {
        const auto keep = index.match(f, c);
        std::vector<std::string> out;
        for (std::size_t i = 0; i < keep.size(); ++i) {
            if (keep[i] != 0) {
                out.push_back(ids[i]);
            }
        }
        return out;
    }
    static seq::TrackFilter text(std::string t) {
        seq::TrackFilter f;
        f.text = std::move(t);
        return f;
    }
};

using V = std::vector<std::string>;

std::vector<std::string> rowIds(const std::vector<seq::GroupRow>& rows) {
    std::vector<std::string> out;
    for (const auto& r : rows) {
        out.push_back(r.id);
    }
    return out;
}

} // namespace

TEST_CASE("Search finds a track by its id, its node, its groups and its clips, case ignored", "[timeline-filter]") {
    Fixture f;
    CHECK(f.kept(Fixture::text("alien_pop_0013")) == V{"alien_pop_0013"});
    CHECK(f.kept(Fixture::text("WALKERA")) == V{"walker_01"});                             // the node it drives
    CHECK(f.kept(Fixture::text("pop")) == V{"alien_pop_0013", "alien_pop_0014"});          // its id and its group
    CHECK(f.kept(Fixture::text("crowd")) == V{"alien_pop_0013", "alien_pop_0014", "walker_01"}); // an outer group
    CHECK(f.kept(Fixture::text("nd_watch")) == V{"alien_pop_0013"});                       // a clip name
    CHECK(f.kept(Fixture::text("nothing like it")).empty());
    CHECK(f.kept(seq::TrackFilter{}).size() == 5);                                         // empty keeps all
    CHECK(seq::TrackFilter{}.empty());
    CHECK(Fixture::text("   ").empty());
}

TEST_CASE("Every word must match, and the toggles combine with the text", "[timeline-filter]") {
    Fixture f;
    CHECK(f.kept(Fixture::text("crowd dance")) == V{"alien_pop_0014"});
    seq::TrackFilter both = Fixture::text("alien");
    both.activeAtPlayhead = true;
    CHECK(f.kept(both, {.playhead = 3.0}) == V{"alien_pop_0013"});
    CHECK(f.kept(both, {.playhead = 7.0}).empty()); // the watch ended at 6 s, the dance starts at 10 s
    CHECK(f.kept(both, {.playhead = 12.0}) == V{"alien_pop_0014"});
}

TEST_CASE("Active at the playhead counts clips, keys and the node's parameter motion", "[timeline-filter]") {
    Fixture f;
    seq::TrackFilter active;
    active.activeAtPlayhead = true;
    CHECK(f.kept(active, {.playhead = 1.0}) == V{"lamp"});
    CHECK(f.kept(active, {.playhead = 25.0}) == V{"alien_pop_0014", "lamp", "drone"}); // drone by its keys
    CHECK(f.kept(active, {.playhead = 45.0}) == V{"alien_pop_0014", "walker_01", "lamp"}); // walker by node motion
}

TEST_CASE("Has clips in range keeps tracks with a named clip in the range shown", "[timeline-filter]") {
    Fixture f;
    seq::TrackFilter clips;
    clips.clipsInRange = true;
    CHECK(f.kept(clips, {.rangeFrom = 6.5, .rangeTo = 9.0}) == V{"lamp"});
    CHECK(f.kept(clips, {.rangeFrom = 0.0, .rangeTo = 5.0}) == V{"alien_pop_0013", "lamp"});
}

TEST_CASE("Selected only keeps the selected tracks", "[timeline-filter]") {
    Fixture f;
    seq::TrackFilter sel;
    sel.selectedOnly = true;
    const std::vector<std::string> picked{"drone", "walker_01"};
    CHECK(f.kept(sel, {.selected = picked}) == V{"walker_01", "drone"});
}

TEST_CASE("A filter's rows are the kept tracks and the groups above them, open; clearing gives the rows back",
          "[timeline-filter]") {
    Fixture f;
    const std::vector<std::string> folded{"c"};
    const auto before = seq::groupRows(f.groups, f.ids, folded);
    CHECK(rowIds(before) == V{"c", "lamp", "drone"}); // Crowd folded

    const auto keep = f.index.match(Fixture::text("alien_pop_0013"), {});
    const auto rows = seq::filteredGroupRows(f.groups, f.ids, keep);
    REQUIRE(rowIds(rows) == V{"c", "p", "alien_pop_0013"});
    CHECK_FALSE(rows[0].collapsed); // shown open, though Crowd is folded
    CHECK(rows[0].trackCount == 1);
    CHECK(rows[2].depth == 2);

    // The folded set was never touched, so clearing the filter is the rows as they were.
    CHECK(seq::groupRows(f.groups, f.ids, folded) == before);
}

TEST_CASE("The index follows renames and deletions, and is rebuilt only when a revision moves", "[timeline-filter]") {
    Fixture f;
    const auto builds = f.index.builds();
    CHECK_FALSE(f.refresh()); // nothing moved
    CHECK(f.index.builds() == builds);

    f.groups = *seq::renameGroup(f.groups, "p", "Chorus");
    CHECK(f.refresh(1, 2, 1));
    CHECK(f.kept(Fixture::text("chorus")) == V{"alien_pop_0013", "alien_pop_0014"});
    CHECK(f.kept(Fixture::text("pop")) == V{"alien_pop_0013", "alien_pop_0014"}); // still by id

    f.actors.erase(f.actors.begin() + 1);
    f.ids.erase(f.ids.begin() + 1);
    CHECK(f.refresh(2, 2, 1));
    CHECK(f.kept(Fixture::text("dance")).empty());
    CHECK(f.index.builds() == builds + 2);

    // The parameter timeline changes only the project revision.
    f.parameters.push_back(nodeTrack("lamp", 50.0, 55.0));
    CHECK(f.refresh(2, 2, 2));
    seq::TrackFilter active;
    active.activeAtPlayhead = true;
    const auto lit = f.kept(active, {.playhead = 52.0});
    CHECK(std::find(lit.begin(), lit.end(), "lamp") != lit.end());
}
