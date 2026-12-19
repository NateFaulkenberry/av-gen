#include "seq/timeline_groups.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <functional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace avgen::seq {

using nlohmann::json;

const TrackGroup* TimelineGroups::find(std::string_view id) const {
    const auto it = groups.find(std::string(id));
    return it == groups.end() ? nullptr : &it->second;
}

TrackGroup* TimelineGroups::find(std::string_view id) {
    const auto it = groups.find(std::string(id));
    return it == groups.end() ? nullptr : &it->second;
}

const std::vector<GroupMember>* TimelineGroups::children(std::string_view group) const {
    if (group.empty()) {
        return &root;
    }
    const TrackGroup* g = find(group);
    return g == nullptr ? nullptr : &g->children;
}

std::vector<GroupMember>* TimelineGroups::children(std::string_view group) {
    if (group.empty()) {
        return &root;
    }
    TrackGroup* g = find(group);
    return g == nullptr ? nullptr : &g->children;
}

std::optional<GroupSlot> TimelineGroups::slotOf(const GroupMember& member) const {
    const auto inList = [&](const std::vector<GroupMember>& list) -> std::optional<std::size_t> {
        const auto it = std::find(list.begin(), list.end(), member);
        if (it == list.end()) {
            return std::nullopt;
        }
        return static_cast<std::size_t>(it - list.begin());
    };
    if (const auto i = inList(root)) {
        return GroupSlot{"", *i};
    }
    for (const auto& [id, g] : groups) {
        if (const auto i = inList(g.children)) {
            return GroupSlot{id, *i};
        }
    }
    return std::nullopt;
}

std::optional<std::string> TimelineGroups::parentOf(const GroupMember& member) const {
    if (const auto slot = slotOf(member)) {
        return slot->group;
    }
    return std::nullopt;
}

bool TimelineGroups::isWithin(std::string_view group, std::string_view ancestor) const {
    // Walk up from `group`; bounded by the number of groups so a malformed tree cannot loop.
    std::string at(group);
    for (std::size_t steps = 0; steps <= groups.size() && !at.empty(); ++steps) {
        if (at == ancestor) {
            return true;
        }
        const auto parent = parentOf(GroupMember::group(at));
        if (!parent) {
            return false;
        }
        at = *parent;
    }
    return false;
}

std::vector<GroupMember> TimelineGroups::tracksIn(std::string_view group) const {
    std::vector<GroupMember> out;
    std::set<std::string> seen; // cycle guard
    const std::function<void(std::string_view)> walk = [&](std::string_view id) {
        if (!seen.insert(std::string(id)).second) {
            return;
        }
        const auto* list = children(id);
        if (list == nullptr) {
            return;
        }
        for (const GroupMember& m : *list) {
            if (m.isGroup()) {
                walk(m.id);
            } else {
                out.push_back(m);
            }
        }
    };
    walk(group);
    return out;
}

Result<void> TimelineGroups::validate() const {
    for (const auto& [id, g] : groups) {
        if (id.empty()) {
            return fail("timelineGroups: a group has no id");
        }
        if (g.name.empty()) {
            return fail("timelineGroups: group '{}' has no name", id);
        }
        if (g.color && *g.color > 0xFFFFFFu) {
            return fail("timelineGroups: group '{}' has a colour out of range", id);
        }
    }
    // Every member once in the whole tree; every group listed exactly once and reachable from the top level.
    std::set<std::pair<std::string, std::string>> members;
    std::map<std::string, int> listed;
    const auto note = [&](const std::vector<GroupMember>& list, std::string_view where) -> Result<void> {
        for (const GroupMember& m : list) {
            if (m.kind.empty() || m.id.empty()) {
                return fail("timelineGroups: {} lists a member with no kind or no id", where);
            }
            if (!members.insert({m.kind, m.id}).second) {
                return fail("timelineGroups: {} '{}' is listed more than once", m.kind, m.id);
            }
            if (m.isGroup()) {
                if (find(m.id) == nullptr) {
                    return fail("timelineGroups: {} lists group '{}', which does not exist", where, m.id);
                }
                ++listed[m.id];
            }
        }
        return {};
    };
    if (auto r = note(root, "the top level"); !r) {
        return r;
    }
    for (const auto& [id, g] : groups) {
        if (auto r = note(g.children, fmt::format("group '{}'", id)); !r) {
            return r;
        }
    }
    std::set<std::string> reached;
    const std::function<void(const std::vector<GroupMember>&)> reach = [&](const std::vector<GroupMember>& list) {
        for (const GroupMember& m : list) {
            if (m.isGroup() && reached.insert(m.id).second) {
                reach(find(m.id)->children);
            }
        }
    };
    reach(root);
    for (const auto& [id, g] : groups) {
        if (!reached.contains(id)) {
            return fail("timelineGroups: group '{}' ('{}') is not inside the timeline (a cycle, or listed nowhere)", id,
                        g.name);
        }
    }
    return {};
}

namespace {

json memberToJson(const GroupMember& m) { return json{{m.kind, m.id}}; }

Result<GroupMember> memberFromJson(const json& j) {
    if (!j.is_object() || j.size() != 1 || !j.begin().value().is_string()) {
        return fail("timelineGroups: a member must be one {{\"<kind>\": \"<id>\"}} pair, got {}", j.dump());
    }
    return GroupMember{j.begin().key(), j.begin().value().get<std::string>()};
}

Result<std::vector<GroupMember>> membersFromJson(const json& j, std::string_view where) {
    std::vector<GroupMember> out;
    if (j.is_null()) {
        return out;
    }
    if (!j.is_array()) {
        return fail("timelineGroups: {} must be an array of members", where);
    }
    for (const json& e : j) {
        auto m = memberFromJson(e);
        if (!m) {
            return std::unexpected(m.error());
        }
        out.push_back(std::move(*m));
    }
    return out;
}

std::string colorText(std::uint32_t c) { return fmt::format("#{:06x}", c & 0xFFFFFFu); }

std::optional<std::uint32_t> colorFromText(const std::string& s) {
    if (s.size() != 7 || s[0] != '#') {
        return std::nullopt;
    }
    std::uint32_t v = 0;
    for (std::size_t i = 1; i < 7; ++i) {
        const char c = s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') {
            v |= static_cast<std::uint32_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            v |= static_cast<std::uint32_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            v |= static_cast<std::uint32_t>(c - 'A' + 10);
        } else {
            return std::nullopt;
        }
    }
    return v;
}

} // namespace

json TimelineGroups::toJson() const {
    json rootJson = json::array();
    for (const GroupMember& m : root) {
        rootJson.push_back(memberToJson(m));
    }
    json groupsJson = json::object();
    for (const auto& [id, g] : groups) {
        json children = json::array();
        for (const GroupMember& m : g.children) {
            children.push_back(memberToJson(m));
        }
        json one{{"name", g.name}, {"children", std::move(children)}};
        if (g.color) {
            one["color"] = colorText(*g.color);
        }
        if (g.byAgent) {
            one["arrangedBy"] = "agent";
        }
        if (g.locked) {
            one["locked"] = true;
        }
        groupsJson[id] = std::move(one);
    }
    return json{{"version", kTimelineGroupsVersion}, {"root", std::move(rootJson)}, {"groups", std::move(groupsJson)}};
}

Result<TimelineGroups> TimelineGroups::fromJson(const json& j) {
    if (!j.is_object()) {
        return fail("timelineGroups must be an object");
    }
    const json version = j.value("version", json(kTimelineGroupsVersion));
    if (!version.is_number_integer()) {
        return fail("timelineGroups.version must be a whole number");
    }
    if (version.get<int>() > kTimelineGroupsVersion) {
        return fail("timelineGroups is version {}; this build reads version {} -- it was saved by a later AV Gen",
                    version.get<int>(), kTimelineGroupsVersion);
    }
    if (version.get<int>() < 1) {
        return fail("timelineGroups.version {} is not a version", version.get<int>());
    }
    TimelineGroups out;
    auto root = membersFromJson(j.value("root", json()), "root");
    if (!root) {
        return std::unexpected(root.error());
    }
    out.root = std::move(*root);
    if (const auto gs = j.find("groups"); gs != j.end() && !gs->is_null()) {
        if (!gs->is_object()) {
            return fail("timelineGroups.groups must be an object of groups by id");
        }
        for (const auto& [id, g] : gs->items()) {
            if (!g.is_object()) {
                return fail("timelineGroups.groups.{} must be an object", id);
            }
            TrackGroup group;
            if (const auto n = g.find("name"); n != g.end() && n->is_string()) {
                group.name = n->get<std::string>();
            }
            if (const auto c = g.find("color"); c != g.end() && !c->is_null()) {
                const auto parsed = c->is_string() ? colorFromText(c->get<std::string>()) : std::nullopt;
                if (!parsed) {
                    return fail("timelineGroups.groups.{}.color must be \"#rrggbb\", got {}", id, c->dump());
                }
                group.color = parsed;
            }
            auto children = membersFromJson(g.value("children", json()), fmt::format("groups.{}.children", id));
            if (!children) {
                return std::unexpected(children.error());
            }
            group.children = std::move(*children);
            if (const auto by = g.find("arrangedBy"); by != g.end() && !by->is_null()) {
                if (!by->is_string() || (by->get<std::string>() != "agent" && by->get<std::string>() != "owner")) {
                    return fail("timelineGroups.groups.{}.arrangedBy must be \"agent\" or \"owner\", got {}", id, by->dump());
                }
                group.byAgent = by->get<std::string>() == "agent";
            }
            if (const auto l = g.find("locked"); l != g.end() && !l->is_null()) {
                if (!l->is_boolean()) {
                    return fail("timelineGroups.groups.{}.locked must be true or false, got {}", id, l->dump());
                }
                group.locked = l->get<bool>();
            }
            out.groups.emplace(id, std::move(group));
        }
    }
    if (auto ok = out.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    return out;
}

// ---- operations -------------------------------------------------------------------------------------------------------

namespace {

Result<void> checkMovable(const TimelineGroups& g, const TrackIds& actors, const GroupMember& m) {
    if (m.isGroup()) {
        return g.find(m.id) != nullptr ? Result<void>{} : fail("there is no group '{}'", m.id);
    }
    if (m.isTrack()) {
        // A listed track may be moved even if it no longer exists; an unlisted one must exist.
        if (g.slotOf(m) || actors.exists(m)) {
            return {};
        }
        if (m.isParam()) {
            return fail("there is no parameter track '{}'", m.id);
        }
        if (m.isRoute()) {
            return fail("there is no route '{}'", m.id);
        }
        return fail("there is no track '{}'", m.id);
    }
    return g.slotOf(m) ? Result<void>{} : fail("there is no {} '{}' in the timeline groups", m.kind, m.id);
}

// A top-level slot past the listed members points among the unlisted actors, which follow them in sequence order; list
// those actors first so the slot's index means the row the author pointed at.
bool listsUnlisted(const TimelineGroups& in, const TrackIds& actors, const GroupSlot& slot,
                   TimelineGroups& listed) {
    if (!slot.group.empty() || slot.index <= in.root.size()) {
        return false;
    }
    listed = listUnlisted(in, actors);
    return listed.root.size() > in.root.size();
}

} // namespace

std::span<const std::string> TrackIds::of(std::string_view kind) const {
    if (kind == kMemberActor) {
        return actors;
    }
    if (kind == kMemberParam) {
        return params;
    }
    if (kind == kMemberRoute) {
        return routes;
    }
    return {};
}

bool TrackIds::exists(const GroupMember& m) const {
    const std::span<const std::string> ids = of(m.kind);
    return std::find(ids.begin(), ids.end(), m.id) != ids.end();
}

int GroupRow::trackSlot(const TrackIds& tracks) const {
    switch (kind) {
    case Kind::Actor:
        return actorIndex;
    case Kind::Param:
        return item < 0 ? -1 : static_cast<int>(tracks.actors.size()) + item;
    case Kind::Route:
        return item < 0 ? -1 : static_cast<int>(tracks.actors.size() + tracks.params.size()) + item;
    default:
        return -1;
    }
}

TimelineGroups listUnlisted(const TimelineGroups& in, const TrackIds& tracks) {
    const std::span<const std::string> actors = tracks.actors;
    std::unordered_set<std::string> listed;
    for (const GroupMember& m : in.root) {
        if (m.isActor()) {
            listed.insert(m.id);
        }
    }
    for (const auto& [id, g] : in.groups) {
        for (const GroupMember& m : g.children) {
            if (m.isActor()) {
                listed.insert(m.id);
            }
        }
    }
    TimelineGroups out = in;
    for (const std::string& a : actors) {
        if (listed.insert(a).second) {
            out.root.push_back(GroupMember::actor(a));
        }
    }
    return out;
}

Result<TimelineGroups> createGroup(const TimelineGroups& in, const TrackIds& actors, const std::string& id,
                                   const std::string& name, GroupSlot slot, std::span<const GroupMember> take) {
    if (id.empty()) {
        return fail("a new group needs an id");
    }
    if (in.find(id) != nullptr) {
        return fail("there is already a group with the id '{}'", id);
    }
    if (name.empty()) {
        return fail("a group needs a name");
    }
    if (TimelineGroups listed; listsUnlisted(in, actors, slot, listed)) {
        return createGroup(listed, actors, id, name, slot, take);
    }
    TimelineGroups out = in;
    std::vector<GroupMember>* dest = out.children(slot.group);
    if (dest == nullptr) {
        return fail("there is no group '{}' to put the new group in", slot.group);
    }
    for (const GroupMember& m : take) {
        if (auto ok = checkMovable(in, actors, m); !ok) {
            return std::unexpected(ok.error());
        }
        if (m.isGroup() && (m.id == slot.group || in.isWithin(slot.group, m.id))) {
            return fail("a group cannot be put inside itself");
        }
    }
    out.groups.emplace(id, TrackGroup{name, std::nullopt, {}});
    dest = out.children(slot.group); // the map grew; the root pointer is stable, a group's may not be
    dest->insert(dest->begin() + static_cast<std::ptrdiff_t>(std::min(slot.index, dest->size())), GroupMember::group(id));
    if (!take.empty()) {
        auto moved = moveMembers(out, actors, take, GroupSlot{id, 0});
        if (!moved) {
            return std::unexpected(moved.error());
        }
        out = std::move(*moved);
    }
    if (auto ok = out.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    return out;
}

Result<TimelineGroups> renameGroup(const TimelineGroups& in, const std::string& id, const std::string& name) {
    if (in.find(id) == nullptr) {
        return fail("there is no group '{}'", id);
    }
    if (name.empty()) {
        return fail("a group needs a name");
    }
    TimelineGroups out = in;
    out.find(id)->name = name;
    return out;
}

Result<TimelineGroups> setGroupColor(const TimelineGroups& in, const std::string& id, std::optional<std::uint32_t> color) {
    if (in.find(id) == nullptr) {
        return fail("there is no group '{}'", id);
    }
    TimelineGroups out = in;
    out.find(id)->color = color ? std::optional<std::uint32_t>(*color & 0xFFFFFFu) : std::nullopt;
    return out;
}

Result<TimelineGroups> setGroupLocked(const TimelineGroups& in, const std::string& id, bool locked) {
    if (in.find(id) == nullptr) {
        return fail("there is no group '{}'", id);
    }
    TimelineGroups out = in;
    out.find(id)->locked = locked;
    return out;
}

std::uint32_t nextPaletteColor(const TimelineGroups& groups) {
    std::array<int, kGroupPalette.size()> uses{};
    for (const auto& [id, g] : groups.groups) {
        for (std::size_t i = 0; i < kGroupPalette.size(); ++i) {
            if (g.color && *g.color == kGroupPalette[i]) {
                ++uses[i];
            }
        }
    }
    std::size_t best = 0;
    for (std::size_t i = 1; i < uses.size(); ++i) {
        if (uses[i] < uses[best]) {
            best = i;
        }
    }
    return kGroupPalette[best];
}

std::optional<std::uint32_t> parseGroupColor(std::string_view text) {
    for (std::size_t i = 0; i < kGroupPaletteNames.size(); ++i) {
        const std::string_view name = kGroupPaletteNames[i];
        if (name.size() == text.size() &&
            std::equal(name.begin(), name.end(), text.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            })) {
            return kGroupPalette[i];
        }
    }
    return colorFromText(std::string(text));
}

std::string groupColorText(std::uint32_t color) { return colorText(color); }

Result<TimelineGroups> deleteGroup(const TimelineGroups& in, const std::string& id) {
    const TrackGroup* g = in.find(id);
    if (g == nullptr) {
        return fail("there is no group '{}'", id);
    }
    const auto slot = in.slotOf(GroupMember::group(id));
    TimelineGroups out = in;
    const std::vector<GroupMember> children = g->children;
    out.groups.erase(id);
    if (slot) {
        std::vector<GroupMember>* list = out.children(slot->group);
        if (list != nullptr) {
            list->erase(list->begin() + static_cast<std::ptrdiff_t>(slot->index));
            list->insert(list->begin() + static_cast<std::ptrdiff_t>(slot->index), children.begin(), children.end());
        }
    }
    if (auto ok = out.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    return out;
}

Result<TimelineGroups> moveMembers(const TimelineGroups& in, const TrackIds& actors,
                                   std::span<const GroupMember> members, GroupSlot slot) {
    if (in.children(slot.group) == nullptr) {
        return fail("there is no group '{}' to move into", slot.group);
    }
    if (TimelineGroups listed; listsUnlisted(in, actors, slot, listed)) {
        return moveMembers(listed, actors, members, slot);
    }
    std::vector<GroupMember> moving;
    for (const GroupMember& m : members) {
        if (std::find(moving.begin(), moving.end(), m) != moving.end()) {
            continue;
        }
        if (auto ok = checkMovable(in, actors, m); !ok) {
            return std::unexpected(ok.error());
        }
        if (m.isGroup() && !slot.group.empty() && (m.id == slot.group || in.isWithin(slot.group, m.id))) {
            return fail("a group cannot be moved inside itself");
        }
        moving.push_back(m);
    }
    TimelineGroups out = in;
    // The drop index counts the destination as it is before the move: every moving member listed before it shifts it.
    std::size_t index = std::min(slot.index, in.children(slot.group)->size());
    for (const GroupMember& m : moving) {
        if (const auto at = in.slotOf(m); at && at->group == slot.group && at->index < slot.index) {
            --index;
        }
    }
    for (const GroupMember& m : moving) {
        if (const auto at = out.slotOf(m)) {
            std::vector<GroupMember>* list = out.children(at->group);
            list->erase(list->begin() + static_cast<std::ptrdiff_t>(at->index));
        }
    }
    std::vector<GroupMember>* dest = out.children(slot.group);
    index = std::min(index, dest->size());
    dest->insert(dest->begin() + static_cast<std::ptrdiff_t>(index), moving.begin(), moving.end());
    if (auto ok = out.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    return out;
}

std::string newGroupId(const TimelineGroups& in, std::uint64_t seed) {
    // splitmix64: a well-mixed sequence from any seed; the first unused value wins.
    std::uint64_t x = seed;
    for (;;) {
        x += 0x9E3779B97F4A7C15ull;
        std::uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        std::string id = fmt::format("{:08x}", static_cast<std::uint32_t>(z));
        if (in.find(id) == nullptr) {
            return id;
        }
    }
}

// ---- the tree as drawn ------------------------------------------------------------------------------------------------

std::vector<GroupRow> groupRows(const TimelineGroups& groups, const TrackIds& tracks,
                                std::span<const std::string> collapsed, std::span<const std::string> open) {
    const auto indexOf = [](std::span<const std::string> ids) {
        std::unordered_map<std::string_view, int> out;
        out.reserve(ids.size());
        for (std::size_t i = 0; i < ids.size(); ++i) {
            out.emplace(ids[i], static_cast<int>(i));
        }
        return out;
    };
    const auto actorIndex = indexOf(tracks.actors);
    const auto paramIndex = indexOf(tracks.params);
    const auto routeIndex = indexOf(tracks.routes);
    const std::unordered_set<std::string> folded(collapsed.begin(), collapsed.end());
    // Which tracks the tree lists, by kind.
    std::unordered_set<std::string_view> listedActors;
    std::unordered_set<std::string_view> listedParams;
    std::unordered_set<std::string_view> listedRoutes;
    const auto list = [&](const GroupMember& m) {
        if (m.isActor()) {
            listedActors.insert(m.id);
        } else if (m.isParam()) {
            listedParams.insert(m.id);
        } else if (m.isRoute()) {
            listedRoutes.insert(m.id);
        }
    };
    for (const GroupMember& m : groups.root) {
        list(m);
    }
    for (const auto& [id, g] : groups.groups) {
        for (const GroupMember& m : g.children) {
            list(m);
        }
    }

    std::vector<GroupRow> rows;
    rows.reserve(tracks.actors.size() + groups.groups.size());
    std::unordered_set<std::string> visited; // a malformed tree cannot recurse forever
    const auto trackRow = [&](const GroupMember& m) -> std::pair<GroupRow::Kind, int> {
        const auto find = [&](const std::unordered_map<std::string_view, int>& index) {
            const auto it = index.find(m.id);
            return it == index.end() ? -1 : it->second;
        };
        if (m.isActor()) {
            return {GroupRow::Kind::Actor, find(actorIndex)};
        }
        if (m.isParam()) {
            return {GroupRow::Kind::Param, find(paramIndex)};
        }
        if (m.isRoute()) {
            return {GroupRow::Kind::Route, find(routeIndex)};
        }
        return {GroupRow::Kind::Group, -1};
    };
    const std::function<std::size_t(const std::vector<GroupMember>&, int, const std::string&, bool)> emit =
        [&](const std::vector<GroupMember>& members, int depth, const std::string& parent, bool hidden) -> std::size_t {
        std::size_t count = 0;
        for (std::size_t i = 0; i < members.size(); ++i) {
            const GroupMember& m = members[i];
            if (m.isTrack()) {
                const auto [kind, index] = trackRow(m);
                if (index < 0) {
                    continue;
                }
                ++count;
                if (!hidden) {
                    GroupRow row{kind, m.id, kind == GroupRow::Kind::Actor ? index : -1, depth, parent, i, false, 0};
                    row.item = kind == GroupRow::Kind::Actor ? -1 : index;
                    rows.push_back(std::move(row));
                }
            } else if (m.isGroup()) {
                const TrackGroup* g = groups.find(m.id);
                if (g == nullptr || !visited.insert(m.id).second) {
                    continue;
                }
                const bool isFolded = folded.contains(m.id);
                std::size_t at = rows.size();
                if (!hidden) {
                    rows.push_back({GroupRow::Kind::Group, m.id, -1, depth, parent, i, isFolded, 0});
                }
                const std::size_t below = emit(g->children, depth + 1, m.id, hidden || isFolded);
                if (!hidden) {
                    rows[at].trackCount = below;
                }
                count += below;
            }
        }
        return count;
    };
    emit(groups.root, 0, "", false);
    std::size_t next = groups.root.size();
    for (std::size_t i = 0; i < tracks.actors.size(); ++i) {
        if (!listedActors.contains(tracks.actors[i])) {
            rows.push_back({GroupRow::Kind::Actor, tracks.actors[i], static_cast<int>(i), 0, "", next++, false, 0});
        }
    }
    // ADR-3050: the ungrouped parameter tracks and routes, each under its fixed section.
    const auto section = [&](std::string_view id, std::span<const std::string> ids,
                             const std::unordered_set<std::string_view>& listed, GroupRow::Kind kind) {
        std::size_t count = 0;
        for (const std::string& k : ids) {
            count += listed.contains(k) ? 0 : 1;
        }
        if (count == 0) {
            return;
        }
        const bool isOpen = std::find(open.begin(), open.end(), id) != open.end();
        GroupRow header{GroupRow::Kind::Section, std::string(id), -1, 0, "", next++, !isOpen, count};
        rows.push_back(std::move(header));
        if (!isOpen) {
            return;
        }
        std::size_t at = 0;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (listed.contains(ids[i])) {
                continue;
            }
            GroupRow row{kind, ids[i], -1, 1, std::string(id), at++, false, 0};
            row.item = static_cast<int>(i);
            rows.push_back(std::move(row));
        }
    };
    section(kSectionParams, tracks.params, listedParams, GroupRow::Kind::Param);
    section(kSectionRoutes, tracks.routes, listedRoutes, GroupRow::Kind::Route);
    styleRows(groups, rows);
    return rows;
}

namespace {

struct GroupStyle {
    std::optional<std::uint32_t> accent;
    int accentDepth = 0;
    bool locked = false;
};

// A group's style from the groups above it, memoised; `parents` maps a group to the group that lists it.
GroupStyle styleOf(const TimelineGroups& groups, const std::unordered_map<std::string, std::string>& parents,
                   const std::string& id, std::unordered_map<std::string, GroupStyle>& memo, int guard = 0) {
    if (const auto it = memo.find(id); it != memo.end()) {
        return it->second;
    }
    GroupStyle style;
    const TrackGroup* g = groups.find(id);
    if (g == nullptr) {
        return style;
    }
    if (const auto p = parents.find(id); p != parents.end() && !p->second.empty() && guard < 256) {
        const GroupStyle above = styleOf(groups, parents, p->second, memo, guard + 1);
        style.accent = above.accent;
        style.accentDepth = above.accent ? above.accentDepth + 1 : 0;
        style.locked = above.locked;
    }
    if (g->color) {
        style.accent = g->color;
        style.accentDepth = 0;
    }
    style.locked = style.locked || g->locked;
    memo.emplace(id, style);
    return style;
}

std::unordered_map<std::string, std::string> groupParents(const TimelineGroups& groups) {
    std::unordered_map<std::string, std::string> parents;
    for (const auto& [id, g] : groups.groups) {
        for (const GroupMember& m : g.children) {
            if (m.isGroup()) {
                parents.emplace(m.id, id);
            }
        }
    }
    return parents;
}

} // namespace

void styleRows(const TimelineGroups& groups, std::span<GroupRow> rows) {
    if (groups.groups.empty()) {
        return;
    }
    const auto parents = groupParents(groups);
    std::unordered_map<std::string, GroupStyle> memo;
    for (GroupRow& row : rows) {
        GroupStyle style;
        if (row.kind == GroupRow::Kind::Group) {
            style = styleOf(groups, parents, row.id, memo);
        } else if (!row.parent.empty()) {
            style = styleOf(groups, parents, row.parent, memo);
            if (style.accent) {
                ++style.accentDepth;
            }
        }
        row.accent = style.accent;
        row.accentDepth = style.accentDepth;
        row.locked = style.locked;
    }
}

bool actorLocked(const TimelineGroups& groups, const std::string& actorId) {
    return memberLocked(groups, GroupMember::actor(actorId));
}

bool memberLocked(const TimelineGroups& groups, const GroupMember& member) {
    const std::optional<std::string> parent = groups.parentOf(member);
    return parent && !parent->empty() && groupLocked(groups, *parent);
}

bool groupLocked(const TimelineGroups& groups, const std::string& groupId) {
    std::optional<std::string> at = groupId;
    for (int guard = 0; at && !at->empty() && guard < 256; ++guard) {
        const TrackGroup* g = groups.find(*at);
        if (g == nullptr) {
            return false;
        }
        if (g->locked) {
            return true;
        }
        at = groups.parentOf(GroupMember::group(*at));
    }
    return false;
}

// ---- who arranged it (ADR-2972) -----------------------------------------------------------------------------------

TimelineGroups stampArrangement(const TimelineGroups& before, TimelineGroups after, Arranger who) {
    for (auto& [id, g] : after.groups) {
        const TrackGroup* was = before.find(id);
        if (was == nullptr) {
            g.byAgent = who == Arranger::Agent; // made by this edit
            continue;
        }
        if (who == Arranger::Agent) {
            g.byAgent = was->byAgent; // an agent never changes whose a group is
            continue;
        }
        const GroupMember self = GroupMember::group(id);
        if (was->name != g.name || was->color != g.color || was->locked != g.locked || was->children != g.children ||
            before.parentOf(self) != after.parentOf(self)) {
            g.byAgent = false; // the owner arranged it last
        }
    }
    return after;
}

std::optional<std::string> agentEditRefusal(const TimelineGroups& before, const TimelineGroups& after) {
    for (const auto& [id, was] : before.groups) {
        if (was.byAgent) {
            continue;
        }
        const TrackGroup* now = after.find(id);
        if (now == nullptr) {
            return fmt::format("'{}' is a group the owner arranged; an agent does not delete it", was.name);
        }
        if (now->byAgent) {
            return fmt::format("'{}' is a group the owner arranged; an agent cannot take it over", was.name);
        }
        if (now->name != was.name || now->color != was.color || now->locked != was.locked) {
            return fmt::format("'{}' is a group the owner arranged; an agent does not rename, recolour or lock it",
                               was.name);
        }
        if (was.locked && now->children != was.children) {
            return fmt::format("'{}' is locked; an agent does not add to it", was.name);
        }
        const GroupMember self = GroupMember::group(id);
        if (before.parentOf(self) != after.parentOf(self)) {
            return fmt::format("'{}' is a group the owner arranged; an agent does not move it", was.name);
        }
        const bool keepsMembers = now->children.size() >= was.children.size() &&
                                  std::equal(was.children.begin(), was.children.end(), now->children.begin());
        if (!keepsMembers) {
            return fmt::format("'{}' is a group the owner arranged; an agent does not take out or reorder its members",
                               was.name);
        }
        for (std::size_t i = was.children.size(); i < now->children.size(); ++i) {
            const GroupMember& added = now->children[i];
            const auto heldBy = before.parentOf(added);
            if (!added.isTrack() || (heldBy && !heldBy->empty())) {
                return fmt::format("'{}' is a group the owner arranged; an agent may only add a new or top-level track to "
                                   "it, at the end",
                                   was.name);
            }
        }
    }
    return std::nullopt;
}

} // namespace avgen::seq
