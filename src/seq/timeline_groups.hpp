#pragma once

// How the timeline's tracks are organised into groups (ADR-2900): the project's `timelineGroups` block.
//
// Presentation, not composition. Nothing that plays the piece reads this: the bake, the Director and `animationAt` see
// the same `seq::Sequence` whether or not a single group exists, and the sequence's actors are never reordered by it.
// A group is a named, nestable container the author makes by hand; deleting one moves its children to where it was and
// touches no track and no animation.
//
//   "timelineGroups": {
//     "version": 1,
//     "root":   [ {"group": "3f9a1c07"}, {"actor": "alien_pop_0013"} ],
//     "groups": { "3f9a1c07": { "name": "Characters", "color": "#6f8fb5", "children": [ {"actor": "alien_pop_0021"} ] },
//                 "b21e44d0": { "name": "Dancers", "arrangedBy": "agent", "children": [ ... ] } }
//   }
//
// ADR-2972: who last arranged a group. A group with no `arrangedBy` is the owner's: the person made it or last changed
// it by hand. `"arrangedBy": "agent"` marks one an in-app Claude role made and nobody has rearranged since. An agent never
// renames, moves, deletes or reorders an owner's group, nor takes a track out of one (`agentEditRefusal`). The field is
// optional and additive (no version change): a build that does not know it drops it on save, which makes the group
// the owner's -- the safe direction.
//
// ADR-3011: `"locked": true` protects a group's tracks from edits in the strip (their clips, their visibility, moving
// them in or out) until it is unlocked. Like `color`, optional and additive.
//
// A member is a typed reference: a one-key object `{"<kind>": "<id>"}`. This build knows `group`, `actor` and (ADR-3050)
// `param` and `route`; a member of any other kind is kept where it is, written back unchanged and not drawn, so another
// kind of track can join a group later without a change of format.
//
// ADR-3050: a parameter animation track is keyed `target` or `target#component` (`nodes/walker_3/position`,
// `clouds/glow/29/intensity#0`), a modulation route `source>target` or `source>target#component`
// (`stem.kick.onset>clouds/swell`). Routes have no id, so a second route with the same key is `...~2`, a third `...~3`, in
// the order the project lists them (`seq/timeline_items.hpp` makes the keys). A parameter track or route no group lists
// is drawn under a fixed "Parameters" or "Routes" section after the actors, folded until it is opened.
//
// The rules, all checked by `validate`:
//   - every group is listed exactly once, by the root or by one other group, and can be reached from the root (so
//     there are no cycles and no orphans);
//   - a member appears at most once in the whole tree (a track is in one place);
//   - group ids are non-empty and unique, and a group has a non-empty name.
// A track the tree does not list (a new actor, every actor of a project saved before groups existed) follows the
// listed members at the top level, in sequence order. A listed actor that no longer exists is kept and not drawn, so
// undoing its deletion puts it back in its group.
//
// Pure and value-typed: every operation takes the organisation and returns the new one or a refusal, so an edit is
// "compute the new block, patch it in" and an undo restores the old block.

#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::seq {

inline constexpr int kTimelineGroupsVersion = 1;
inline constexpr std::string_view kMemberGroup = "group";
inline constexpr std::string_view kMemberActor = "actor";
inline constexpr std::string_view kMemberParam = "param"; // ADR-3050
inline constexpr std::string_view kMemberRoute = "route"; // ADR-3050
// ADR-3050: the fixed sections the ungrouped parameter tracks and routes are drawn under. Not groups: never in the
// block, never coloured, locked or dragged; folded unless opened (`editor.timeline.open`, view state).
inline constexpr std::string_view kSectionParams = "@params";
inline constexpr std::string_view kSectionRoutes = "@routes";

struct GroupMember {
    std::string kind; // "group", "actor", or a kind this build does not know (kept verbatim)
    std::string id;
    [[nodiscard]] static GroupMember group(std::string id) { return {std::string(kMemberGroup), std::move(id)}; }
    [[nodiscard]] static GroupMember actor(std::string id) { return {std::string(kMemberActor), std::move(id)}; }
    [[nodiscard]] static GroupMember param(std::string id) { return {std::string(kMemberParam), std::move(id)}; }
    [[nodiscard]] static GroupMember route(std::string id) { return {std::string(kMemberRoute), std::move(id)}; }
    [[nodiscard]] bool isGroup() const { return kind == kMemberGroup; }
    [[nodiscard]] bool isActor() const { return kind == kMemberActor; }
    [[nodiscard]] bool isParam() const { return kind == kMemberParam; }
    [[nodiscard]] bool isRoute() const { return kind == kMemberRoute; }
    // A row of the strip of its own: an actor, a parameter track or a route.
    [[nodiscard]] bool isTrack() const { return isActor() || isParam() || isRoute(); }
    friend bool operator==(const GroupMember&, const GroupMember&) = default;
};

struct TrackGroup {
    std::string name;
    std::optional<std::uint32_t> color; // 0xRRGGBB; unset = no colour
    std::vector<GroupMember> children;
    bool byAgent = false; // ADR-2972: arranged by an agent (and by nobody since); false = the owner's
    bool locked = false;  // ADR-3011: the tracks inside cannot be edited in the strip
    friend bool operator==(const TrackGroup&, const TrackGroup&) = default;
};

// Where a member sits: a group's children, or the top level (empty `group`).
struct GroupSlot {
    std::string group; // "" = the top level
    std::size_t index = 0;
    friend bool operator==(const GroupSlot&, const GroupSlot&) = default;
};

struct TimelineGroups {
    std::vector<GroupMember> root;
    std::map<std::string, TrackGroup> groups; // by id; order lives in the containers, not here

    [[nodiscard]] bool empty() const { return root.empty() && groups.empty(); }
    [[nodiscard]] const TrackGroup* find(std::string_view id) const;
    [[nodiscard]] TrackGroup* find(std::string_view id);
    // The container `group` names ("" = the top level), or null for an unknown group.
    [[nodiscard]] const std::vector<GroupMember>* children(std::string_view group) const;
    [[nodiscard]] std::vector<GroupMember>* children(std::string_view group);
    // Where a member is listed, if it is.
    [[nodiscard]] std::optional<GroupSlot> slotOf(const GroupMember& member) const;
    // The group that lists `member` ("" for the top level), if it is listed.
    [[nodiscard]] std::optional<std::string> parentOf(const GroupMember& member) const;
    // True when `group` is `ancestor` or sits anywhere below it.
    [[nodiscard]] bool isWithin(std::string_view group, std::string_view ancestor) const;
    // Every track below a group, nested groups included, in tree order (tracks only).
    [[nodiscard]] std::vector<GroupMember> tracksIn(std::string_view group) const;

    [[nodiscard]] Result<void> validate() const;

    // The block's JSON; `fromJson` refuses what `validate` refuses, and a version newer than this build's.
    [[nodiscard]] nlohmann::json toJson() const;
    [[nodiscard]] static Result<TimelineGroups> fromJson(const nlohmann::json& j);

    friend bool operator==(const TimelineGroups&, const TimelineGroups&) = default;
};

// The tracks that exist, by kind, each in the project's order: the sequence's actor ids and (ADR-3050) the parameter
// track and route keys. A list of actor ids converts to one, for callers that know only actors.
struct TrackIds {
    std::span<const std::string> actors;
    std::span<const std::string> params;
    std::span<const std::string> routes;
    TrackIds() = default;
    template <class R>
        requires std::convertible_to<const R&, std::span<const std::string>>
    TrackIds(const R& actorIds) : actors(actorIds) {} // NOLINT(google-explicit-constructor): actors only
    TrackIds(std::span<const std::string> a, std::span<const std::string> p, std::span<const std::string> r)
        : actors(a), params(p), routes(r) {}
    // The ids of a member kind (empty for a group or a kind this build does not know).
    [[nodiscard]] std::span<const std::string> of(std::string_view kind) const;
    [[nodiscard]] bool exists(const GroupMember& m) const;
    [[nodiscard]] std::size_t size() const { return actors.size() + params.size() + routes.size(); }
};

// ---- operations -----------------------------------------------------------------------------------------------------
//
// Each returns the organisation after the edit, or why it was refused (unchanged input). `actors` is the tracks that
// exist (`TrackIds`), where an operation needs to know which tracks exist and where an unlisted one sits.

// A new, empty group named `name` with id `id` (the caller mints it: `newGroupId`), inserted into `slot`. Then every
// member of `take` is moved into it, in the order given: "group the selected tracks".
[[nodiscard]] Result<TimelineGroups> createGroup(const TimelineGroups& in, const TrackIds& actors,
                                                 const std::string& id, const std::string& name, GroupSlot slot,
                                                 std::span<const GroupMember> take = {});
[[nodiscard]] Result<TimelineGroups> renameGroup(const TimelineGroups& in, const std::string& id, const std::string& name);
[[nodiscard]] Result<TimelineGroups> setGroupColor(const TimelineGroups& in, const std::string& id,
                                                   std::optional<std::uint32_t> color);
[[nodiscard]] Result<TimelineGroups> setGroupLocked(const TimelineGroups& in, const std::string& id, bool locked);
// Removes the group and puts its children where it was, in order. No track is removed.
[[nodiscard]] Result<TimelineGroups> deleteGroup(const TimelineGroups& in, const std::string& id);
// Moves members (tracks or groups) to `slot`, keeping their relative order. `slot.index` is a position in the
// destination as it is BEFORE the move (what a drop indicator points at). A group cannot go inside itself. A track
// that was not listed (an unlisted actor) is listed by the move. Moving a member to where it already is is a no-op.
[[nodiscard]] Result<TimelineGroups> moveMembers(const TimelineGroups& in, const TrackIds& actors,
                                                 std::span<const GroupMember> members, GroupSlot slot);

// `in` with every existing actor it does not list appended to the top level, in sequence order: the rows look the
// same. `createGroup` and `moveMembers` do this themselves when a top-level slot points past the listed members.
// Parameter tracks and routes are not listed by it: unlisted, they stay in their sections.
[[nodiscard]] TimelineGroups listUnlisted(const TimelineGroups& in, const TrackIds& actors);

// A fresh 8-hex-digit id not used by any group of `in`, from `seed` (any number; a caller passes something that
// changes, such as a clock).
[[nodiscard]] std::string newGroupId(const TimelineGroups& in, std::uint64_t seed);

// ---- colour (ADR-3011) ---------------------------------------------------------------------------------------------
//
// The colours a group is offered: muted, mid-value, told apart by hue rather than by saturation, so an accent says
// "these belong together" without shouting over the clips. The menu, the agents' tool and the organising pass all
// choose from this list.
inline constexpr std::array<std::uint32_t, 8> kGroupPalette{0x6f8fb5, 0x7fa37a, 0xb58f6f, 0x9a7fb5,
                                                             0xb5a46f, 0x6fa8a8, 0xb57f8f, 0x8f9aa3};
inline constexpr std::array<std::string_view, 8> kGroupPaletteNames{"Blue", "Green", "Orange", "Violet",
                                                                    "Yellow", "Teal", "Rose", "Slate"};
// The palette colour to give a new group: the one the fewest groups already use (the first, on a tie), so groups
// made one after another come out different.
[[nodiscard]] std::uint32_t nextPaletteColor(const TimelineGroups& groups);
// A colour named by a palette name ("teal", any case) or "#rrggbb", or nothing.
[[nodiscard]] std::optional<std::uint32_t> parseGroupColor(std::string_view text);
[[nodiscard]] std::string groupColorText(std::uint32_t color);

// ---- who arranged it (ADR-2972) -----------------------------------------------------------------------------------

enum class Arranger : std::uint8_t { Owner, Agent };

// `after` as `who` leaves it: a group the edit made is `who`'s; a group the OWNER changed (its name, colour, children or
// place) becomes the owner's. An agent's edit never makes an owner's group the agent's.
[[nodiscard]] TimelineGroups stampArrangement(const TimelineGroups& before, TimelineGroups after, Arranger who);

// Why an agent may not make this edit, or nothing. Refused: an owner's group renamed, recoloured, moved to another
// parent, deleted or handed to the agent; one of its members removed or reordered; and anything added to it but a track
// that no group held before (a new or top-level track, added at the end: "when the fit is clear").
[[nodiscard]] std::optional<std::string> agentEditRefusal(const TimelineGroups& before, const TimelineGroups& after);

// ---- the tree as drawn ----------------------------------------------------------------------------------------------

struct GroupRow {
    // ADR-3050: Param and Route rows are parameter tracks and routes; a Section row is the fixed "Parameters" or
    // "Routes" header the ungrouped ones sit under (its id `kSectionParams` / `kSectionRoutes`).
    enum class Kind : std::uint8_t { Group, Actor, Param, Route, Section };
    Kind kind = Kind::Actor;
    std::string id;              // group id, or actor id
    int actorIndex = -1;         // index into the sequence's actors (Actor rows)
    int depth = 0;               // 0 = top level
    std::string parent;          // the group that holds it ("" = top level)
    std::size_t indexInParent = 0; // its position among its container's members (as listed; unlisted actors follow)
    bool collapsed = false;      // Group rows: drawn without their children
    std::size_t trackCount = 0;  // Group rows: tracks below it that exist, nested groups included
    // ADR-3011: the colour the row wears: its own group's (a Group row) or the nearest coloured group above it, and how
    // many levels below that group it sits (0 = the coloured group itself), so a nested row can be drawn a shade off.
    std::optional<std::uint32_t> accent;
    int accentDepth = 0;
    bool locked = false; // a locked group, or a row inside one
    int item = -1;       // ADR-3050: Param and Route rows: the index into `TrackIds::params` / `routes`
    // The row's place in one list of every track: actors, then parameter tracks, then routes (-1 for a group or section).
    [[nodiscard]] int trackSlot(const TrackIds& tracks) const;
    [[nodiscard]] bool isTrack() const { return kind == Kind::Actor || kind == Kind::Param || kind == Kind::Route; }
    friend bool operator==(const GroupRow&, const GroupRow&) = default;
};

// The rows of the tree, top to bottom: groups and the tracks that exist, in tree order, the children of a collapsed
// group left out; unlisted actors after the listed top-level members, in sequence order; then (ADR-3050) a "Parameters"
// section holding the unlisted parameter tracks and a "Routes" section holding the unlisted routes, each only when it
// has any, folded unless `open` names it; listed tracks that do not exist and members of unknown kinds skipped.
[[nodiscard]] std::vector<GroupRow> groupRows(const TimelineGroups& groups, const TrackIds& actors,
                                              std::span<const std::string> collapsed,
                                              std::span<const std::string> open = {});
// Fills each row's `accent`, `accentDepth` and `locked` from the groups above it. `groupRows` calls it; so does anything
// else that builds rows (a filtered view).
void styleRows(const TimelineGroups& groups, std::span<GroupRow> rows);
// True when the actor sits in a locked group, at any depth.
[[nodiscard]] bool actorLocked(const TimelineGroups& groups, const std::string& actorId);
// True when the member (any kind) sits in a locked group, at any depth.
[[nodiscard]] bool memberLocked(const TimelineGroups& groups, const GroupMember& member);
// True when the group is locked or sits in a locked group.
[[nodiscard]] bool groupLocked(const TimelineGroups& groups, const std::string& groupId);

} // namespace avgen::seq
