#pragma once

// Parameter animation tracks and modulation routes as timeline rows (ADR-3050). Pure and ImGui-free.
//
// The timeline strip draws a row for every parameter track (`params::Timeline`) and every authored modulation route,
// beside the sequence's actors, and they are grouped, folded, searched and coloured like actors. A member of the
// `timelineGroups` block names them by key (see `seq/timeline_groups.hpp`):
//   - a parameter track: `target`, or `target#component` when it keys one component;
//   - a route: `source>target`, or `source>target#component`.
// Routes have no id of their own, and a project may hold two tracks or routes with one key; the second is then
// `<key>~2`, the third `<key>~3`, in the order the project lists them. A key that names nothing (a route since
// removed) is kept in its group and not drawn, like an actor that no longer exists, so undoing the removal puts it back.

#include "params/timeline.hpp"
#include "seq/timeline_activity.hpp"
#include "seq/timeline_groups.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::seq {

// `RouteInfo` (what the timeline needs of a route) is in `seq/timeline_activity.hpp`.

// The keys of every parameter track, in order; or of the tracks `at` names (indices into `tracks`), in that order.
[[nodiscard]] std::vector<std::string> parameterKeys(std::span<const params::Track> tracks);
[[nodiscard]] std::vector<std::string> parameterKeys(std::span<const params::Track> tracks,
                                                     std::span<const std::size_t> at);
// The keys of every route, in order.
[[nodiscard]] std::vector<std::string> routeKeys(std::span<const RouteInfo> routes);

// `groups` once the route at `removed` is gone, where `before` is every route's key in order and `after` the same without
// it: its key leaves its group, and a group that names a later route of the same key follows it (`~2` becomes the key
// itself). A key that names no route stays as it is.
[[nodiscard]] TimelineGroups withoutRoute(TimelineGroups groups, std::span<const std::string> before,
                                          std::span<const std::string> after, std::size_t removed);

// What a row's header says. A parameter track: its target without a leading `nodes/` and with its component as
// `.x`/`.y`/`.z`/`.w` ("walker_3/position", "clouds/glow/29/intensity.x"). A route: its source, "->", and its target
// the same way ("stem.kick.onset -> clouds/swell").
[[nodiscard]] std::string parameterLabel(const params::Track& track);
[[nodiscard]] std::string routeLabel(const RouteInfo& route);

// When a route acts: all of the piece while it is enabled (a route follows its signal at every moment), none when not.
[[nodiscard]] std::vector<ActivitySpan> routeActivity(const RouteInfo& route, double endOfPiece);

} // namespace avgen::seq
