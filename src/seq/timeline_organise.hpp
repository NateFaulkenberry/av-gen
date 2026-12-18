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

// Carries a plan out as an agent. `seed` mints group ids (anything that changes, such as a clock). Never refused for a
// track it cannot place (it is skipped, with the reason); refused for a plan that names no group or an empty name.
[[nodiscard]] Result<OrganiseOutcome> applyOrganisePlan(const TimelineGroups& groups, std::span<const std::string> actors,
                                                        const OrganisePlan& plan, std::uint64_t seed);

// "alien_pop_0013" -> "alien_pop"; an id that is all number stays as it is.
[[nodiscard]] std::string trackStem(std::string_view id);
// "alien_pop" -> "Alien pop", "walkerB" -> "Walker B".
[[nodiscard]] std::string stemName(std::string_view stem);

} // namespace avgen::seq
