#pragma once

// The organising pass (ADR-2973): putting tracks into clearly named groups, as an agent does after it adds tracks.
// Pure: a plan in, the new `timelineGroups` block out. Everything it makes is the agent's (`arrangedBy: agent`), and it
// never changes a group the owner arranged except to add a new or top-level track at the end of one whose name is an
// exact fit (ADR-2972).
//
// The default rules (`defaultOrganisePlan`), used when an agent asks for them and as the backstop at the end of every
// agent request that added tracks and left them ungrouped:
//   - a track's stem is its id without the number at its end ("alien_pop_0013" -> "alien_pop", "walkerB_07" ->
//     "walkerB"); its group name is the stem in words, first letter capital ("Alien pop", "Walker B");
//   - a group with exactly that name anywhere in the tree (the agent's or the owner's) takes the track;
//   - otherwise two or more tracks with one stem make a new top-level group; a track alone stays at the top level;
//   - two or more new groups whose stems share a first word ("alien_pop", "alien_band") go inside a group named for that
//     word ("Alien"), an existing one if there is one;
//   - groups the agent made that are now empty are removed. Nothing is folded by the defaults.
//
// ADR-3051: parameter tracks and routes (`defaultItemPlan`), placed by the same pass:
//   - parameter tracks go in an agent group "Parameters" at the top level, folded when the pass makes it. Inside it, a
//     group for the part of the scene the target belongs to, named from the target's first segment: "nodes" is "Node
//     motion", "material" "Materials", "fx" "Effects", any other in words ("camera" -> "Camera", "clouds" -> "Clouds");
//   - when more than twelve tracks go into one of those, the tracks whose second segment shares a first word make a
//     group inside it named for that word ("nodes/walkA_walk_000_0/position" -> "Walk A", "material/ndSign_sign_a/..."
//     -> "Nd Sign"); fewer than two stay in the outer group;
//   - routes go in an agent group "Routes" at the top level, folded when the pass makes it. Inside it, the routes of
//     one source family make a group named for it: the second segment of a `stem.`, `role.` or `audio.` source
//     ("stem.kick.onset" -> "Kick", "audio.bass" -> "Bass"), else the first ("timeline.blockStep" -> "Timeline",
//     "response.onset" -> "Response"); a family of one stays in "Routes";
//   - these inner groups are found by name only inside their parent, so a route group "Kick" never takes over an
//     actor group "Kick".

#include "core/error.hpp"
#include "seq/timeline_groups.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::seq {

// The undo entry an agent request's organising pass becomes (ADR-2973).
inline constexpr std::string_view kOrganisedLabel = "Organised the timeline";

struct OrganiseGroup {
    std::string name;
    std::vector<std::string> tracks; // actor ids, in the order they go in
    std::string parent;              // a group name ("" = the top level); made at the top level when there is none
    std::optional<bool> folded;      // a view request the caller carries out (folding is not part of the block)
    // ADR-3013: the colour a NEW group gets. Unset: a new top-level group takes the palette colour fewest groups use
    // (`nextPaletteColor`), and a new group inside another takes none, so it wears its parent's.
    std::optional<std::uint32_t> color;
    std::vector<std::string> params; // ADR-3051: parameter track keys, after the actors
    std::vector<std::string> routes; // ADR-3051: route keys, after the parameter tracks
    // ADR-3051: found by name only inside `parent` (or at the top level, with none), never anywhere else.
    bool onlyUnderParent = false;
    // ADR-3051: folded when this plan makes it (a group that was there already stays as the person left it).
    bool foldWhenMade = false;
};

struct OrganisePlan {
    std::vector<OrganiseGroup> groups;
    bool removeEmpty = true; // remove the agent's groups left empty
    [[nodiscard]] bool empty() const { return groups.empty(); }
};

struct OrganiseOutcome {
    TimelineGroups groups;
    std::vector<std::string> made;     // ids of groups made
    std::vector<std::string> removed;  // names of empty groups removed
    std::vector<std::string> placed;   // tracks moved into a group
    std::vector<std::string> skipped;  // "<track>: <why>" for tracks left where they were
    std::vector<std::pair<std::string, bool>> folds; // group id, folded
    [[nodiscard]] bool changed(const TimelineGroups& before) const { return !(groups == before); }
};

// The plan the default rules make for `fresh` (tracks to place; those already in a group are left alone).
[[nodiscard]] OrganisePlan defaultOrganisePlan(const TimelineGroups& groups, std::span<const std::string> actors,
                                               std::span<const std::string> fresh);
// ADR-3051: the plan the default rules make for fresh parameter tracks and routes (keys; those in a group, or that do
// not exist, are left alone).
[[nodiscard]] OrganisePlan defaultItemPlan(const TimelineGroups& groups, const TrackIds& tracks,
                                           std::span<const std::string> freshParams,
                                           std::span<const std::string> freshRoutes);
// The group a parameter track's target or a route's source falls in under the rules above: ("Clouds", "Glow").
[[nodiscard]] std::pair<std::string, std::string> parameterGroupNames(std::string_view key);
[[nodiscard]] std::string routeGroupName(std::string_view key);

// Carries a plan out as an agent. `seed` mints group ids (anything that changes, such as a clock). Never refused for a
// track it cannot place (it is skipped, with the reason); refused for a plan that names no group or an empty name.
[[nodiscard]] Result<OrganiseOutcome> applyOrganisePlan(const TimelineGroups& groups, const TrackIds& actors,
                                                        const OrganisePlan& plan, std::uint64_t seed);

// "alien_pop_0013" -> "alien_pop"; an id that is all number stays as it is.
[[nodiscard]] std::string trackStem(std::string_view id);
// "alien_pop" -> "Alien pop", "walkerB" -> "Walker B".
[[nodiscard]] std::string stemName(std::string_view stem);

} // namespace avgen::seq
