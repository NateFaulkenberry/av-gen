#pragma once

// The parameter tracks and authored modulation routes the timeline draws as rows of their own (ADR-3050), read from an
// engine: their keys, what their headers say, and what the seq layer needs of each route. The Sequence panel keeps one
// of these between frames; the timeline tools make one per call.

#include "app/engine.hpp"
#include "seq/timeline_groups.hpp"
#include "seq/timeline_items.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace avgen::app {

struct TimelineItems {
    std::vector<std::size_t> paramAt;     // the tracks that are rows: indices into `Engine::timeline().tracks()`
    std::vector<std::string> paramKeys;   // each one's key
    std::vector<std::string> paramLabels;
    std::vector<seq::RouteInfo> routes;   // the authored routes, in the modulator's order
    std::vector<std::size_t> routeAt;     // each one's index into `Engine::modulator().routes()`
    std::vector<std::string> routeKeys;
    std::vector<std::string> routeLabels;

    // Every track the timeline has, with `actors` (the sequence's actor ids, which the caller keeps alive).
    [[nodiscard]] seq::TrackIds ids(std::span<const std::string> actors) const { return {actors, paramKeys, routeKeys}; }
    [[nodiscard]] seq::TimelineItemsView view() const { return {paramAt, paramKeys, routes, routeKeys}; }
    friend bool operator==(const TimelineItems&, const TimelineItems&) = default;
};

// A parameter track that is a row of its own: one the project authored, not one the sequence bakes for an actor (its
// actor is the row, and the save leaves it out).
// A route a person or a plan authored: not one a graph, an entity's reactions or a world macro installs (those are
// rebuilt by their subsystems and never saved, so they have no place in the project's groups).
[[nodiscard]] inline bool authoredRoute(const params::ModRoute& r) { return !(r.fromGraph || r.fromEntity || r.fromMacro); }

[[nodiscard]] inline TimelineItems timelineItems(Engine& engine) {
    TimelineItems out;
    const auto& tracks = engine.timeline().tracks();
    const std::unordered_set<std::string_view> baked(engine.sequenceTargets().begin(), engine.sequenceTargets().end());
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (!baked.contains(tracks[i].target)) {
            out.paramAt.push_back(i);
            out.paramLabels.push_back(seq::parameterLabel(tracks[i]));
        }
    }
    out.paramKeys = seq::parameterKeys(tracks, out.paramAt);
    const auto& routes = engine.modulator().routes();
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const params::ModRoute& r = routes[i];
        if (!authoredRoute(r)) {
            continue;
        }
        out.routes.push_back(seq::RouteInfo{r.source, r.target, r.component, r.amount, r.enabled});
        out.routeAt.push_back(i);
    }
    out.routeKeys = seq::routeKeys(out.routes);
    out.routeLabels.reserve(out.routes.size());
    for (const seq::RouteInfo& r : out.routes) {
        out.routeLabels.push_back(seq::routeLabel(r));
    }
    return out;
}

} // namespace avgen::app
