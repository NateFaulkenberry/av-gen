// ADR-3020: the timeline's budgets at the plan's target size, 500 tracks, 10,000 clip cues and 36 groups four deep.
// Each piece the Sequence panel rebuilds on a change is timed on its own, best of seven: the rows, their offsets, the
// search index, and a keystroke in Find (match plus the rows it leaves). The overview lanes have their own budget test
// in test_timeline_activity.cpp. Timed, so `[needs-lock]`: the locked suite runs it on a quiet machine.
//
// ADR-3050: the same again with 1,000 parameter tracks (20 keys each) and 200 routes as rows of their own, half of
// each in groups and the rest in their sections, opened; and the overview lanes over all of it.

#include "seq/timeline_activity.hpp"
#include "seq/timeline_filter.hpp"
#include "seq/timeline_groups.hpp"
#include "seq/timeline_items.hpp"
#include "ui/timeline_layout.hpp"
#include "ui/timeline_rows.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace avgen;
using seq::GroupMember;

namespace {

struct Target {
    std::vector<seq::Actor> actors;
    std::vector<std::string> ids;
    seq::TimelineGroups groups;
};

// The same shape as the activity budget's: a top group, 5 under it, 10 under those and 20 leaves of 25 tracks each.
Target target() {
    static const std::array<const char*, 6> kClips{"Walk", "Run", "Dance", "Wave", "ND_Watch", "Idle"};
    Target t;
    std::mt19937 rng(7);
    for (int i = 0; i < 500; ++i) {
        seq::Actor a;
        a.id = fmt::format("pop_{:04d}", i);
        a.node = fmt::format("alien_{:04d}", i);
        double at = 0.0;
        for (int c = 0; c < 20; ++c) {
            a.clips.push_back(seq::ClipCue{.timeSeconds = at, .clip = kClips[rng() % kClips.size()]});
            at += 1.0 + static_cast<double>(rng() % 200) / 10.0;
        }
        t.ids.push_back(a.id);
        t.actors.push_back(std::move(a));
    }
    seq::TimelineGroups g = *seq::createGroup({}, t.ids, "top00000", "Top", {"", 0});
    std::vector<std::string> level{"top00000"};
    int made = 0;
    for (int depth = 0; depth < 3; ++depth) {
        std::vector<std::string> next;
        for (const auto& parent : level) {
            for (int k = 0; k < (depth == 0 ? 5 : 2); ++k) {
                const std::string id = fmt::format("{:08x}", ++made);
                g = *seq::createGroup(g, t.ids, id, fmt::format("Block {}", made), {parent, 0});
                next.push_back(id);
            }
        }
        level = next;
    }
    for (std::size_t i = 0; i < t.ids.size(); ++i) {
        g = *seq::moveMembers(g, t.ids, std::vector{GroupMember::actor(t.ids[i])}, {level[i % level.size()], 0});
    }
    t.groups = std::move(g);
    return t;
}

template <class F> double bestOf7(F&& f) {
    double best = 1e9;
    for (int run = 0; run < 7; ++run) {
        const auto t0 = std::chrono::steady_clock::now();
        f(run);
        best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    return best;
}

} // namespace

TEST_CASE("The timeline's rebuilds fit their budgets at 500 tracks and 10k clips", "[timeline-hardening][needs-lock]") {
    const Target t = target();
    REQUIRE(t.groups.validate());
    REQUIRE(t.groups.groups.size() == 36);

    // Everything open: 536 rows. Rebuilt on a group edit, a fold or a new track.
    ui::TrackRows rows;
    const double rowsMs = bestOf7([&](int run) {
        REQUIRE(rows.refresh({.sequence = static_cast<std::uint64_t>(run + 1)}, t.groups, t.ids, {}));
    });
    REQUIRE(rows.size() == 536);

    // Where each row starts, with a per-track height on every tenth track. Rebuilt with the rows or a height change.
    std::map<std::string, std::string> perTrack;
    for (std::size_t i = 0; i < t.ids.size(); i += 10) {
        perTrack[t.ids[i]] = "expanded";
    }
    std::vector<float> offsets;
    const double offsetsMs = bestOf7([&](int) {
        ui::rowOffsetsFor(rows.rows(), ui::TrackDensity::Normal, perTrack, 1.0f, 2.0f, offsets);
    });
    REQUIRE(offsets.size() == rows.size() + 1);

    // The search index: rebuilt when the sequence, the groups or the project changes, not per keystroke.
    seq::TrackIndex index;
    const double indexMs = bestOf7([&](int run) {
        REQUIRE(index.refresh({.sequence = static_cast<std::uint64_t>(run + 1), .actors = t.actors.size()}, t.actors,
                              t.groups));
    });

    // A keystroke in Find: the words matched over 10k clip names, and the rows the match leaves.
    const std::array<const char*, 7> typed{"d", "da", "dan", "danc", "dance", "dance block 1", "nd_w"};
    double keyMs = 0.0;
    std::size_t kept = 0;
    for (const char* text : typed) {
        const double ms = bestOf7([&](int) {
            const auto keep = index.match(seq::TrackFilter{.text = text}, {});
            const auto left = seq::filteredGroupRows(t.groups, t.ids, keep);
            kept = left.size();
        });
        keyMs = std::max(keyMs, ms);
    }
    CHECK(kept > 0);

    WARN(fmt::format("500 tracks / 10k clips / 36 groups, best of 7: rows {:.3f} ms, offsets {:.3f} ms, search index "
                     "{:.3f} ms, slowest keystroke {:.3f} ms",
                     rowsMs, offsetsMs, indexMs, keyMs));
#ifdef NDEBUG
    CHECK(rowsMs + offsetsMs < 1.0);
    CHECK(keyMs < 2.0);
    CHECK(indexMs < 5.0);
#endif
}

TEST_CASE("The rebuilds fit their budgets with 1,000 parameter tracks and 200 routes as rows too",
          "[timeline-hardening][timeline-items][needs-lock]") {
    const Target t = target();
    std::vector<params::Track> tracks;
    std::vector<std::size_t> at;
    static const std::array<const char*, 6> kParts{"nodes/walk_{:03d}/position", "clouds/glow/{}/intensity",
                                                    "material/ndSign_{}/emission", "lights/spot_{}/intensity",
                                                    "particles/spark_{}/rate", "camera/fov"};
    std::mt19937 rng(11);
    for (int i = 0; i < 1000; ++i) {
        params::Track tr;
        tr.target = fmt::format(fmt::runtime(kParts[static_cast<std::size_t>(i) % kParts.size()]), i);
        for (int k = 0; k < 20; ++k) {
            params::Key key;
            key.time = k * 9.0 + static_cast<double>(rng() % 50) / 10.0;
            key.value = {static_cast<float>(rng() % 3), 0.0f, 0.0f, 0.0f};
            tr.keys.push_back(key);
        }
        at.push_back(tracks.size());
        tracks.push_back(std::move(tr));
    }
    std::vector<seq::RouteInfo> routes;
    for (int i = 0; i < 200; ++i) {
        routes.push_back(seq::RouteInfo{fmt::format("stem.s{}.onset", i % 9), tracks[static_cast<std::size_t>(i) * 5].target,
                                        -1, 0.5f, i % 7 != 0});
    }
    const std::vector<std::string> paramKeys = seq::parameterKeys(tracks, at);
    const std::vector<std::string> routeKeys = seq::routeKeys(routes);
    const seq::TrackIds ids{t.ids, paramKeys, routeKeys};
    const seq::TimelineItemsView view{at, paramKeys, routes, routeKeys};
    // Half of each into the leaf groups.
    seq::TimelineGroups g = t.groups;
    std::vector<std::string> leaves;
    for (const auto& [id, grp] : g.groups) {
        if (grp.name.starts_with("Block") && g.children(id)->size() > 0 &&
            std::all_of(grp.children.begin(), grp.children.end(), [](const GroupMember& m) { return m.isActor(); })) {
            leaves.push_back(id);
        }
    }
    REQUIRE(!leaves.empty());
    for (std::size_t i = 0; i < paramKeys.size(); i += 2) {
        auto& kids = g.find(leaves[i % leaves.size()])->children;
        kids.push_back(GroupMember::param(paramKeys[i]));
    }
    for (std::size_t i = 0; i < routeKeys.size(); i += 2) {
        auto& kids = g.find(leaves[i % leaves.size()])->children;
        kids.push_back(GroupMember::route(routeKeys[i]));
    }
    REQUIRE(g.validate());
    const std::vector<std::string> open{std::string(seq::kSectionParams), std::string(seq::kSectionRoutes)};

    ui::TrackRows rows;
    const double rowsMs = bestOf7([&](int run) {
        REQUIRE(rows.refresh({.sequence = static_cast<std::uint64_t>(run + 1)}, g, ids, {}, open));
    });
    REQUIRE(rows.size() == 536 + 1000 + 200 + 2);
    std::vector<float> offsets;
    const double offsetsMs = bestOf7([&](int) {
        ui::rowOffsetsFor(rows.rows(), ui::TrackDensity::Normal, {}, 1.0f, 2.0f, offsets);
    });

    seq::TrackIndex index;
    const double indexMs = bestOf7([&](int run) {
        REQUIRE(index.refresh({.sequence = static_cast<std::uint64_t>(run + 1), .actors = t.actors.size()}, t.actors, g,
                              tracks, &view));
    });
    REQUIRE(index.entries().size() == 1700);
    const std::array<const char*, 6> typed{"g", "gl", "glow", "stem.s3", "dance", "spot 1"};
    double keyMs = 0.0;
    std::size_t kept = 0;
    for (const char* text : typed) {
        const double ms = bestOf7([&](int) {
            const auto keep = index.match(seq::TrackFilter{.text = text}, {});
            kept = seq::filteredGroupRows(g, ids, keep).size();
        });
        keyMs = std::max(keyMs, ms);
    }
    CHECK(kept > 0);

    seq::GroupActivity lanes;
    const double lanesMs = bestOf7([&](int run) {
        REQUIRE(lanes.refresh({.sequence = static_cast<std::uint64_t>(run + 1), .actors = t.actors.size(), .duration = 200.0,
                               .endOfPiece = 200.0},
                              t.actors, g, tracks, &view));
    });
    CHECK(lanes.lane(seq::kSectionParams) != nullptr);

    WARN(fmt::format("500 tracks / 10k clips / 1,000 parameter tracks / 200 routes / 36 groups, best of 7: rows {:.3f} "
                     "ms, offsets {:.3f} ms, search index {:.3f} ms, slowest keystroke {:.3f} ms, overview lanes {:.3f} ms",
                     rowsMs, offsetsMs, indexMs, keyMs, lanesMs));
#ifdef NDEBUG
    // The same budgets as without them, and the lanes within the 5 ms a rebuild after an edit may take.
    CHECK(rowsMs + offsetsMs < 1.0);
    CHECK(keyMs < 2.0);
    CHECK(indexMs < 5.0);
    CHECK(lanesMs < 5.0);
#endif
}
