// ADR-2971: the timeline domain -- `timeline.*` tools over the project's `timelineGroups` block (ADR-2900) and the
// folded-group overview (ADR-2970). They do what the Sequence panel's group menu does, one call per edit: list the
// groups, make one from tracks, move tracks and groups in, out and between them, rename, fold, delete one (its tracks
// stay), read a group's activity, and organise many tracks at once (ADR-2973). ADR-3050/3051: parameter animation tracks
// and modulation routes are tracks too, named by key (`params`, `routes`), and the organising pass places them.
//
// Every edit is the block computed by the pure operations in `seq/timeline_groups.hpp`, stamped with who arranged it and
// checked against the owner's arrangement (ADR-2972) before it is installed. A Claude role never changes a group the
// owner arranged, except to add a new or top-level track at its end. Presentation only: nothing that plays the piece
// reads the block, so an edit re-bakes nothing.

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/answer_parts.hpp"
#include "api/schema_types.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "app/timeline_items.hpp"
#include "seq/timeline_activity.hpp"
#include "seq/timeline_filter.hpp"
#include "seq/timeline_groups.hpp"
#include "seq/timeline_organise.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <limits>
#include <set>
#include <unordered_map>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;

namespace {

constexpr const char* kWhyGroups = "each edit costs a whole-document snapshot for its undo entry, which stalls the live frame";

ai::ToolAnnotations readAnn() {
    ai::ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = true;
    return ai::withLive(a, ai::LiveShow::Safe);
}

ai::ToolAnnotations editAnn() {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.undoable = true;
    a.requiresMainThread = true;
    return ai::withLive(a, ai::LiveShow::Paused, kWhyGroups);
}

ai::ToolAnnotations foldAnn() {
    ai::ToolAnnotations a;
    a.mutatesSession = true;
    a.idempotent = true;
    a.requiresMainThread = true;
    return ai::withLive(a, ai::LiveShow::Safe);
}

void add(ai::ToolRegistry& r, std::string name, std::string title, std::string description, json input,
         ai::ToolAnnotations annotations, json output, ai::ToolFn fn) {
    ai::Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = std::move(annotations);
    tool.definition.since = kApiLevel;
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

json anything(std::string description) { return json{{"description", std::move(description)}}; }

ai::ToolResult invalid(std::string message, std::string recovery, std::string field = {}) {
    return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments, std::move(message), std::move(recovery),
                                   field.empty() ? json::object() : json{{"field", std::move(field)}});
}

std::vector<std::string> actorIds(const app::Engine& engine) {
    std::vector<std::string> ids;
    ids.reserve(engine.sequence().actors.size());
    for (const auto& a : engine.sequence().actors) {
        ids.push_back(a.id);
    }
    return ids;
}

bool isAgent(const ai::ToolContext& ctx) { return timelineArranger(ctx.actor()) == seq::Arranger::Agent; }

// ADR-3013: a colour argument: a palette name, "#rrggbb", or "none".
constexpr const char* kColourHelp = "A colour: blue, green, orange, violet, yellow, teal, rose or slate, a \"#rrggbb\", or "
                                    "\"none\"";
bool readColour(const json& args, const char* field, std::optional<std::uint32_t>& out, std::optional<ai::ToolResult>& bad) {
    if (!args.contains(field)) {
        return false;
    }
    const std::string text = args.at(field).get<std::string>();
    if (text == "none") {
        out.reset();
        return true;
    }
    out = seq::parseGroupColor(text);
    if (!out) {
        bad = invalid(fmt::format("'{}' is not a colour", text), kColourHelp, field);
    }
    return true;
}

std::uint64_t seedNow() {
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
}

// A group named by its id, or by a name only one group has.
std::optional<std::string> resolveGroup(const seq::TimelineGroups& g, const std::string& ref) {
    if (g.find(ref) != nullptr) {
        return ref;
    }
    std::optional<std::string> found;
    for (const auto& [id, group] : g.groups) {
        if (group.name == ref) {
            if (found) {
                return std::nullopt; // two groups have the name: the id is needed
            }
            found = id;
        }
    }
    return found;
}

ai::ToolResult unknownGroup(const std::string& ref, const char* field) {
    return ai::ToolResult::failure(ai::ToolErrorCode::NotFound,
                                   fmt::format("no group has the id '{}', and no single group has that name", ref),
                                   "timeline.list_groups lists every group with its id", json{{"field", field}});
}

// "" for the top level; otherwise the group's id, or a refusal.
std::optional<ai::ToolResult> pickParent(const seq::TimelineGroups& g, const json& args, const char* field,
                                         std::string& out) {
    out.clear();
    const std::string ref = args.value(field, std::string{});
    if (ref.empty()) {
        return std::nullopt;
    }
    const auto id = resolveGroup(g, ref);
    if (!id) {
        return unknownGroup(ref, field);
    }
    out = *id;
    return std::nullopt;
}

// The members `tracks`, `params`, `routes` and `groups` name, in that order. Refused for a track that does not exist or
// an unknown group.
std::optional<ai::ToolResult> pickMembers(const seq::TimelineGroups& g, const seq::TrackIds& tracks, const json& args,
                                          std::vector<seq::GroupMember>& out) {
    const auto pick = [&](const char* field, seq::GroupMember (*make)(std::string),
                          const char* what) -> std::optional<ai::ToolResult> {
        for (const json& t : args.value(field, json::array())) {
            const seq::GroupMember m = make(t.get<std::string>());
            if (!tracks.exists(m) && !g.slotOf(m)) {
                return ai::ToolResult::failure(ai::ToolErrorCode::NotFound, fmt::format("there is no {} '{}'", what, m.id),
                                               "timeline.find_tracks finds tracks, parameter tracks and routes by name",
                                               json{{"field", field}});
            }
            out.push_back(m);
        }
        return std::nullopt;
    };
    if (auto bad = pick("tracks", &seq::GroupMember::actor, "track")) {
        return bad;
    }
    if (auto bad = pick("params", &seq::GroupMember::param, "parameter track")) {
        return bad;
    }
    if (auto bad = pick("routes", &seq::GroupMember::route, "route")) {
        return bad;
    }
    for (const json& r : args.value("groups", json::array())) {
        const std::string ref = r.get<std::string>();
        const auto id = resolveGroup(g, ref);
        if (!id) {
            return unknownGroup(ref, "groups");
        }
        out.push_back(seq::GroupMember::group(*id));
    }
    return std::nullopt;
}

std::size_t slotIndex(const seq::TimelineGroups& g, const std::string& parent, const json& args) {
    if (args.contains("index")) {
        return static_cast<std::size_t>(std::max<long long>(0, args.at("index").get<long long>()));
    }
    // The end of the group; the end of the top level is past every unlisted track too.
    if (parent.empty()) {
        return std::numeric_limits<std::size_t>::max();
    }
    const auto* children = g.children(parent);
    return children != nullptr ? children->size() : 0;
}

// ADR-3001: the tracks a search keeps, as the Sequence panel's Find does (text words, active at a moment, a named clip
// in a range).
// ADR-3050: what was found, as group members (an actor, a parameter track or a route), in index order.
std::vector<seq::GroupMember> findTracks(app::Engine& engine, const seq::TrackFilter& filter, double at, double from,
                                         double to, seq::TrackIndex* out = nullptr) {
    const auto& actors = engine.sequence().actors;
    const app::TimelineItems items = app::timelineItems(engine);
    seq::TrackIndex local;
    seq::TrackIndex& index = out != nullptr ? *out : local;
    const seq::TimelineItemsView view = items.view();
    (void)index.refresh(seq::TrackIndex::Key{0, 0, 0, actors.size(), {}, {}, engine.sequence().duration()}, actors,
                        engine.timelineGroups(), engine.timeline().tracks(), &view);
    const std::vector<char> keep = index.match(filter, seq::FilterContext{at, from, to, {}});
    std::vector<seq::GroupMember> found;
    const std::size_t nActors = actors.size();
    const std::size_t nParams = items.paramKeys.size();
    for (std::size_t i = 0; i < keep.size(); ++i) {
        if (keep[i] == 0) {
            continue;
        }
        const std::string& id = index.entries()[i].id;
        found.push_back(i < nActors             ? seq::GroupMember::actor(id)
                        : i < nActors + nParams ? seq::GroupMember::param(id)
                                                : seq::GroupMember::route(id));
    }
    return found;
}

json memberJson(const seq::GroupMember& m) { return json{{m.kind, m.id}}; }

json groupsJson(app::Engine& engine) {
    const seq::TimelineGroups& g = engine.timelineGroups();
    const std::vector<std::string> actors = actorIds(engine);
    const app::TimelineItems items = app::timelineItems(engine);
    const seq::TrackIds tracks = items.ids(actors);
    const auto& collapsed = engine.timelineCollapsed();
    json groups = json::array();
    const std::vector<seq::GroupRow> rows = seq::groupRows(g, tracks, {});
    for (const seq::GroupRow& row : rows) {
        if (row.kind != seq::GroupRow::Kind::Group) {
            continue;
        }
        const seq::TrackGroup& group = *g.find(row.id);
        json members = json::array();
        for (const seq::GroupMember& m : group.children) {
            if (!m.isTrack() || tracks.exists(m)) {
                members.push_back(memberJson(m));
            }
        }
        json entry{{"id", row.id},
                   {"name", group.name},
                   {"parent", row.parent.empty() ? json(nullptr) : json(row.parent)},
                   {"depth", row.depth},
                   {"members", std::move(members)},
                   {"trackCount", row.trackCount},
                   {"folded", std::find(collapsed.begin(), collapsed.end(), row.id) != collapsed.end()},
                   {"arrangedBy", group.byAgent ? "agent" : "owner"}};
        if (group.color) {
            entry["color"] = fmt::format("#{:06x}", *group.color);
        }
        if (group.locked) {
            entry["locked"] = true; // ADR-3011: the owner protected it
        }
        groups.push_back(std::move(entry));
    }
    json top = json::array();
    json ungrouped = json::array();
    std::size_t ungroupedParams = 0;
    std::size_t ungroupedRoutes = 0;
    for (const seq::GroupRow& row : rows) {
        if (row.depth != 0) {
            continue;
        }
        if (row.kind == seq::GroupRow::Kind::Section) {
            // ADR-3050: the parameter tracks and routes in no group, counted (Neon Dreams has hundreds).
            (row.id == seq::kSectionParams ? ungroupedParams : ungroupedRoutes) = row.trackCount;
            continue;
        }
        top.push_back(memberJson(row.kind == seq::GroupRow::Kind::Group ? seq::GroupMember::group(row.id)
                                                                       : seq::GroupMember::actor(row.id)));
        if (row.kind == seq::GroupRow::Kind::Actor) {
            ungrouped.push_back(row.id);
        }
    }
    return json{{"groups", std::move(groups)},
                {"top", std::move(top)},
                {"ungrouped", std::move(ungrouped)},
                {"tracks", actors.size()},
                {"params", items.paramKeys.size()},
                {"routes", items.routeKeys.size()},
                {"ungroupedParams", ungroupedParams},
                {"ungroupedRoutes", ungroupedRoutes},
                {"revision", engine.timelineGroupsRevision()}};
}

// Stamp, check and install. Null on success.
std::optional<ai::ToolResult> commit(ai::ToolContext& ctx, const seq::TimelineGroups& before,
                                     seq::TimelineGroups after, const std::string& what) {
    app::Engine& engine = ctx.engine();
    json block = after.toJson();
    if (auto refused = arrangeTimelineGroups(ctx, before, block)) {
        return refused;
    }
    if (auto ok = engine.applyProjectBlocks({{"timelineGroups", block}}); !ok) {
        return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments, ok.error().message,
                                       "the groups are unchanged; timeline.list_groups shows them");
    }
    ctx.changes().note("project/timelineGroups", what);
    return std::nullopt;
}

constexpr std::size_t kWithMembers = 12'000; // characters: groups this small are sent with their members
constexpr std::size_t kListed = 100;          // of the top level's members, and of the tracks in no group
constexpr std::size_t kTold = 20;             // of what an organising pass placed, skipped, made or removed

// A group's row without its members: how many of each kind there are.
json shortRow(json row) {
    json counts{{"tracks", 0}, {"params", 0}, {"routes", 0}, {"groups", 0}};
    for (const json& m : row.at("members")) {
        const std::string kind = m.begin().key();
        json& n = counts[kind == "param" ? "params" : kind == "route" ? "routes" : kind == "group" ? "groups" : "tracks"];
        n = n.get<int>() + 1;
    }
    row.erase("members");
    row["counts"] = std::move(counts);
    return row;
}

// The first `most` of `out[key]`, and how many there were.
void firstOf(json& out, const char* key, std::size_t most) {
    json& list = out[key];
    out[std::string(key) + "Count"] = list.size();
    if (list.size() > most) {
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(most), list.end());
    }
}

// ADR-3420: what an edit says: the groups it changed, not every group there is; how many there are of everything.
ai::ToolResult edited(app::Engine& engine, const seq::TimelineGroups& before, std::string summary, json extra = json::object(),
                      const std::set<std::string>& alsoChanged = {}) {
    json out = groupsJson(engine);
    const seq::TimelineGroups& now = engine.timelineGroups();
    std::vector<json> touched;
    for (json& row : out["groups"]) {
        const std::string id = row.at("id").get<std::string>();
        const seq::TrackGroup* was = before.find(id);
        const seq::TrackGroup* is = now.find(id);
        if (was == nullptr || is == nullptr || !(*was == *is) || alsoChanged.contains(id)) {
            touched.push_back(std::move(row));
        }
    }
    out["groupCount"] = out["groups"].size();
    out["changedCount"] = touched.size();
    if (jsonCharacters(json(touched)) > kWithMembers / 2) {
        for (json& row : touched) {
            row = shortRow(std::move(row));
        }
    }
    out["groups"] = pageOf(touched, 0, touched.size(), kWithMembers).items;
    firstOf(out, "top", kListed);
    firstOf(out, "ungrouped", kListed);
    for (auto it = extra.begin(); it != extra.end(); ++it) {
        out[it.key()] = it.value();
    }
    return ai::ToolResult::ok(std::move(out), std::move(summary));
}

ai::ToolResult refusedEdit(const Error& e) {
    return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments, e.message,
                                   "the groups are unchanged; timeline.list_groups shows them");
}

json listOutput() {
    return schema::object({{"groups", anything("[{id, name, parent, depth, members or counts, trackCount, folded, arrangedBy, color?}] in "
                                               "tree order: from an edit, only the groups it changed. `members` when they are few, "
                                               "else `counts` {tracks, params, routes, groups}")},
                           {"groupCount", anything("How many groups there are")},
                           {"changedCount", anything("From an edit: how many groups it changed")},
                           {"nextOffset", anything("Pass as offset for the next page; null when there is no more")},
                           {"memberCount", anything("With `group`: how many members it has")},
                           {"topCount", anything("How many members the top level has; `top` lists the first 100")},
                           {"ungroupedCount", anything("How many tracks are in no group; `ungrouped` lists the first 100")},
                           {"top", anything("The top level's members, in order")},
                           {"ungrouped", anything("Track ids in no group")},
                           {"tracks", anything("How many tracks there are")},
                           {"params", anything("How many parameter animation tracks there are")},
                           {"routes", anything("How many modulation routes there are")},
                           {"ungroupedParams", anything("Parameter tracks in no group (find them with timeline.find_tracks)")},
                           {"ungroupedRoutes", anything("Routes in no group")},
                           {"revision", anything("Moves whenever the groups change")}},
                          {"groups", "top", "ungrouped", "tracks", "revision"}, true);
}

constexpr const char* kParamKey = "A parameter track's key: its target, with #component when it keys one "
                                 "(nodes/walker_3/position, clouds/glow/29/intensity#0), as timeline.find_tracks gives it";
constexpr const char* kRouteKey = "A route's key: source>target, with #component when it drives one and ~n for the n-th "
                                 "route with the same key (stem.kick.onset>clouds/swell), as timeline.find_tracks gives it";

json membersInput(std::string tracksWhat) {
    return json{{"tracks", schema::array(schema::string("A track id (a sequence actor)"), std::move(tracksWhat))},
                {"params", schema::array(schema::string(kParamKey), "Parameter animation tracks, after the tracks")},
                {"routes", schema::array(schema::string(kRouteKey), "Modulation routes, after the parameter tracks")},
                {"groups", schema::array(schema::string("A group id, or a name only one group has"), "Groups to move, after the tracks")}};
}

} // namespace

seq::Arranger timelineArranger(const json& actor) {
    // The person, and a bare context (a test, a headless tool run), arrange as the owner. Every Claude role and every
    // client from outside the process is an agent.
    if (!actor.is_object()) {
        return seq::Arranger::Owner;
    }
    const std::string role = actor.value("role", std::string{});
    return role.empty() || role == "person" ? seq::Arranger::Owner : seq::Arranger::Agent;
}

std::optional<ai::ToolResult> arrangeTimelineGroups(ai::ToolContext& ctx, const seq::TimelineGroups& before, json& block) {
    auto after = seq::TimelineGroups::fromJson(block);
    if (!after) {
        return std::nullopt; // the block's own check reports it
    }
    const seq::Arranger who = timelineArranger(ctx.actor());
    seq::TimelineGroups stamped = seq::stampArrangement(before, std::move(*after), who);
    if (who == seq::Arranger::Agent) {
        if (const auto refusal = seq::agentEditRefusal(before, stamped)) {
            return ai::ToolResult::failure(
                ai::ToolErrorCode::FailedPrecondition, *refusal,
                "leave the owner's groups as they are (a new or top-level track may join the end of one), or ask the "
                "owner first",
                json{{"field", "timelineGroups"}});
        }
        // ADR-2973: an agent's group edits are the request's organising pass, an undo entry of its own.
        ctx.engine().markTimelineOrganise();
    }
    block = stamped.toJson();
    return std::nullopt;
}

void registerTimelineTools(ai::ToolRegistry& registry) {
    add(registry, "timeline.list_groups", "List the timeline's groups",
        "How the timeline's tracks are organised: every group in tree order with its id, name, parent, members, track "
        "count, whether it is folded and who arranged it (owner or agent), the top level's members, and the tracks in no "
        "group. A track is a sequence actor, named by its id. Parameter animation tracks and modulation routes are "
        "tracks too, named by key in a group's members ({\"param\": key}, {\"route\": key}); those in no group are "
        "counted, not listed. When the groups hold a lot, each comes with `counts` instead of `members`: pass `group` for "
        "one group's members, a page at a time (`nextOffset`).",
        schema::object({{"group", schema::string("One group, with its members: an id, or a name only one group has")},
                        {"offset", schema::integer("Where to go on from: the last page's nextOffset", 0)}}),
        readAnn(), listOutput(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            json out = groupsJson(ctx.engine());
            const std::size_t n = out.at("groups").size();
            const auto offset = static_cast<std::size_t>(std::max(0.0, args.value("offset", 0.0)));
            out["groupCount"] = n;
            const bool whole = jsonCharacters(out) <= kWithMembers;
            firstOf(out, "top", whole ? out["top"].size() : kListed);
            firstOf(out, "ungrouped", whole ? out["ungrouped"].size() : kListed);
            std::vector<json> rows(out["groups"].begin(), out["groups"].end());
            const auto next = [&](const Page& page) { out["nextOffset"] = page.next ? json(*page.next) : json(nullptr); };
            if (args.contains("group")) {
                const std::string ref = args.at("group").get<std::string>();
                const auto id = resolveGroup(ctx.engine().timelineGroups(), ref);
                const auto row = std::ranges::find_if(rows, [&](const json& r) { return id && r.at("id") == *id; });
                if (row == rows.end()) {
                    return unknownGroup(ref, "group");
                }
                const std::vector<json> members(row->at("members").begin(), row->at("members").end());
                Page page = pageOf(members, offset, members.size(), kWithMembers);
                next(page);
                (*row)["members"] = std::move(page.items);
                out["memberCount"] = members.size();
                const std::string summary = fmt::format("'{}': {} member(s){}", row->at("name").get<std::string>(), members.size(),
                                                        page.next ? fmt::format("; the next from offset {}", *page.next) : "");
                out["groups"] = json::array({std::move(*row)});
                return ai::ToolResult::ok(std::move(out), summary);
            }
            if (!whole) {
                for (json& row : rows) {
                    row = shortRow(std::move(row));
                }
            }
            Page page = pageOf(rows, offset, n, whole ? kWithMembers + 1'000 : kWithMembers);
            next(page);
            out["groups"] = std::move(page.items);
            return ai::ToolResult::ok(std::move(out), fmt::format("{} group(s){}", n, page.next ? fmt::format("; the next from offset {}", *page.next) : ""));
        });

    add(registry, "timeline.find_tracks", "Find tracks on the timeline",
        "The tracks a search finds, as the Sequence panel's Find does: every word of `text` (case ignored) in the "
        "track's id, its node, the names of the groups above it or its clip names; optionally only those active at "
        "`activeAt` seconds (clips, path, keys, or their node's parameter animation), or with a named clip between "
        "`clipsFrom` and `clipsTo`. Each with the groups it is in and its clip names. Parameter animation tracks (kind "
        "param, found by target) and modulation routes (kind route, found by source and target) are found too; their "
        "`track` is the key the other timeline tools take in `params` and `routes`.",
        schema::object({{"text", schema::string("Words to find; absent or empty: every track")},
                        {"activeAt", schema::number("Only tracks active at this second", 0)},
                        {"clipsFrom", schema::number("With clipsTo: only tracks with a named clip in this range", 0)},
                        {"clipsTo", schema::number("The range's end", 0)},
                        {"limit", schema::integer("The most tracks to list (default 200, and as many as fit one reply)", 1, 5000)},
                        {"offset", schema::integer("Where to go on from: the last page's nextOffset", 0)}}),
        readAnn(),
        schema::object({{"count", anything("How many tracks match")},
                        {"tracks", anything("[{track, kind, node, groups, clips}], up to limit: actors in sequence order, "
                                            "then parameter tracks, then routes")},
                        {"nextOffset", anything("Pass as offset for the next page; null when there is no more")}},
                       {"count", "tracks"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            app::Engine& engine = ctx.engine();
            seq::TrackFilter filter;
            filter.text = args.value("text", std::string{});
            double at = 0.0;
            double from = 0.0;
            double to = 0.0;
            if (args.contains("activeAt")) {
                filter.activeAtPlayhead = true;
                at = args.at("activeAt").get<double>();
            }
            if (args.contains("clipsFrom") || args.contains("clipsTo")) {
                if (!args.contains("clipsFrom") || !args.contains("clipsTo")) {
                    return invalid("clipsFrom and clipsTo go together", "pass both ends of the range", "clipsTo");
                }
                filter.clipsInRange = true;
                from = args.at("clipsFrom").get<double>();
                to = args.at("clipsTo").get<double>();
            }
            seq::TrackIndex index;
            const std::vector<seq::GroupMember> found = findTracks(engine, filter, at, from, to, &index);
            const std::size_t limit = static_cast<std::size_t>(args.value("limit", 200));
            const auto offset = static_cast<std::size_t>(std::max(0.0, args.value("offset", 0.0)));
            std::vector<json> tracks;
            std::unordered_map<std::string, const seq::TrackIndex::Entry*> byId;
            for (const seq::TrackIndex::Entry& e : index.entries()) {
                byId.emplace(e.id, &e);
            }
            for (std::size_t i = offset; i < found.size() && tracks.size() < limit; ++i) {
                const seq::GroupMember& m = found[i];
                const seq::TrackIndex::Entry& e = *byId.at(m.id);
                tracks.push_back(json{{"track", e.id}, {"kind", m.kind}, {"node", e.node}, {"groups", e.groups}, {"clips", e.clips}});
            }
            Page page = pageOf(tracks, 0, limit, 16'000);
            const std::size_t end = offset + page.items.size();
            const bool more = end < found.size();
            return ai::ToolResult::ok(json{{"count", found.size()}, {"tracks", std::move(page.items)}, {"nextOffset", more ? json(end) : json(nullptr)}},
                                      fmt::format("{} track(s) found{}", found.size(), more ? fmt::format("; the next from offset {}", end) : ""));
        });

    add(registry, "timeline.group_activity", "Read where a group is active",
        "Where a group's tracks are active over the piece, as the folded group's overview lane draws it: spans of time "
        "with the most tracks active at once in each. A track is active through its clips, its path and key spans, and "
        "the parameter animation of its node.",
        schema::object({{"group", schema::string("A group id, or a name only one group has")}}, {"group"}), readAnn(),
        schema::object({{"group", anything("The group's id")},
                        {"trackCount", anything("Tracks below it")},
                        {"peak", anything("The most tracks active at once")},
                        {"spans", anything("[{from, to, active}] seconds, where active is the most at once in the span")}},
                       {"group", "trackCount", "peak", "spans"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            app::Engine& engine = ctx.engine();
            const seq::TimelineGroups& g = engine.timelineGroups();
            const std::string ref = args.at("group").get<std::string>();
            const auto id = resolveGroup(g, ref);
            if (!id) {
                return unknownGroup(ref, "group");
            }
            const auto& piece = engine.sequence();
            const double duration = std::max({piece.duration(), engine.durationSeconds(), 1.0});
            seq::GroupActivity activity;
            const app::TimelineItems items = app::timelineItems(engine);
            const seq::TimelineItemsView view = items.view();
            (void)activity.refresh(seq::GroupActivity::Key{0, 0, 0, piece.actors.size(), {}, {}, duration, piece.duration()},
                                   piece.actors, g, engine.timeline().tracks(), &view);
            const seq::ActivityLane* lane = activity.lane(*id);
            json spans = json::array();
            if (lane != nullptr && lane->bins() > 0) {
                const double per = duration / static_cast<double>(lane->bins());
                std::size_t i = 0;
                while (i < lane->bins()) {
                    if (lane->bin(i) == 0) {
                        ++i;
                        continue;
                    }
                    const std::size_t from = i;
                    std::uint32_t most = 0;
                    while (i < lane->bins() && lane->bin(i) > 0) {
                        most = std::max(most, lane->bin(i));
                        ++i;
                    }
                    spans.push_back(json{{"from", static_cast<double>(from) * per},
                                         {"to", std::min(duration, static_cast<double>(i) * per)},
                                         {"active", most}});
                }
            }
            const std::size_t tracks = g.tracksIn(*id).size();
            const std::uint32_t peak = lane != nullptr ? lane->peak() : 0;
            return ai::ToolResult::ok(json{{"group", *id}, {"trackCount", tracks}, {"peak", peak}, {"spans", spans}},
                                      fmt::format("{} span(s) of activity", spans.size()));
        });

    {
        json input = membersInput("Tracks to put in the new group, in order");
        input["name"] = schema::string("The group's name: what its tracks are (a section, a character, an effect family)");
        input["parent"] = schema::string("The group to make it in (an id, or a name only one group has); absent: the top level");
        input["index"] = schema::integer("Its place among the parent's members; absent: where the first track is, or the end", 0);
        input["color"] = schema::string(std::string(kColourHelp) + "; absent: none (it wears its parent's)");
        add(registry, "timeline.create_group", "Group tracks",
            "Make a group and move the given tracks and groups into it, as one undo step. With no parent it goes where "
            "the first track was (or at the end of the top level). A Claude role may not take a track out of a group the "
            "owner arranged.",
            schema::object(input, {"name"}), editAnn(),
            schema::object({{"id", anything("The new group's id")}, {"groups", anything("The groups it changed, as timeline.list_groups gives them")}},
                           {"id", "groups"}, true),
            [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
                app::Engine& engine = ctx.engine();
                const seq::TimelineGroups before = engine.timelineGroups();
                const std::vector<std::string> actorList = actorIds(engine);
                const app::TimelineItems items = app::timelineItems(engine);
                const seq::TrackIds actors = items.ids(actorList);
                const std::string name = args.at("name").get<std::string>();
                if (name.empty()) {
                    return invalid("a group needs a name", "name it for what its tracks are", "name");
                }
                std::vector<seq::GroupMember> take;
                if (auto bad = pickMembers(before, actors, args, take)) {
                    return *bad;
                }
                std::string parent;
                if (auto bad = pickParent(before, args, "parent", parent)) {
                    return *bad;
                }
                seq::GroupSlot slot{parent, slotIndex(before, parent, args)};
                if (!args.contains("parent") && !args.contains("index") && !take.empty()) {
                    if (const auto at = before.slotOf(take.front())) {
                        slot = *at;
                    }
                }
                std::optional<std::uint32_t> colour;
                std::optional<ai::ToolResult> badColour;
                (void)readColour(args, "color", colour, badColour);
                if (badColour) {
                    return *badColour;
                }
                const std::string id = seq::newGroupId(before, seedNow());
                auto next = seq::createGroup(before, actors, id, name, slot, take);
                if (!next) {
                    return refusedEdit(next.error());
                }
                if (colour) {
                    next->find(id)->color = colour;
                }
                if (auto refused = commit(ctx, before, std::move(*next), fmt::format("made group '{}'", name))) {
                    return *refused;
                }
                return edited(engine, before, fmt::format("made '{}' with {} member(s)", name, take.size()), json{{"id", id}});
            });
    }

    {
        json input = membersInput("Tracks to move, in order");
        input["to"] = schema::string("The group to move them into (an id, or a name only one group has); \"\" or absent: the top level");
        input["index"] = schema::integer("The place in the destination, counted before the move; absent: the end", 0);
        add(registry, "timeline.move", "Move tracks between groups",
            "Move tracks and groups into a group, out to the top level, or to another place, keeping their order, as one "
            "undo step. A group cannot go inside itself.",
            schema::object(input), editAnn(), listOutput(),
            [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
                app::Engine& engine = ctx.engine();
                const seq::TimelineGroups before = engine.timelineGroups();
                const std::vector<std::string> actorList = actorIds(engine);
                const app::TimelineItems items = app::timelineItems(engine);
                const seq::TrackIds actors = items.ids(actorList);
                std::vector<seq::GroupMember> members;
                if (auto bad = pickMembers(before, actors, args, members)) {
                    return *bad;
                }
                if (members.empty()) {
                    return invalid("name at least one track or group to move", "pass tracks, params, routes or groups",
                                   "tracks");
                }
                std::string to;
                if (auto bad = pickParent(before, args, "to", to)) {
                    return *bad;
                }
                auto next = seq::moveMembers(before, actors, members, seq::GroupSlot{to, slotIndex(before, to, args)});
                if (!next) {
                    return refusedEdit(next.error());
                }
                const std::string where = to.empty() ? std::string("the top level") : fmt::format("'{}'", before.find(to)->name);
                if (auto refused = commit(ctx, before, std::move(*next), fmt::format("moved {} member(s) to {}", members.size(), where))) {
                    return *refused;
                }
                return edited(engine, before, fmt::format("moved {} member(s) to {}", members.size(), where));
            });
    }

    add(registry, "timeline.rename_group", "Rename a group", "Give a group a new name, as one undo step.",
        schema::object({{"group", schema::string("A group id, or a name only one group has")},
                        {"name", schema::string("The new name")}},
                       {"group", "name"}),
        editAnn(), listOutput(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            app::Engine& engine = ctx.engine();
            const seq::TimelineGroups before = engine.timelineGroups();
            const std::string ref = args.at("group").get<std::string>();
            const auto id = resolveGroup(before, ref);
            if (!id) {
                return unknownGroup(ref, "group");
            }
            const std::string name = args.at("name").get<std::string>();
            auto next = seq::renameGroup(before, *id, name);
            if (!next) {
                return refusedEdit(next.error());
            }
            if (auto refused = commit(ctx, before, std::move(*next), fmt::format("renamed group to '{}'", name))) {
                return *refused;
            }
            return edited(engine, before, fmt::format("renamed to '{}'", name));
        });

    add(registry, "timeline.color_group", "Colour a group",
        "Give a group a colour, or none, as one undo step. Its tracks and the groups inside it wear it too, a shade "
        "lighter at each level. A colour says what belongs together; the name still says what a group is. A Claude role "
        "colours only groups an agent arranged.",
        schema::object({{"group", schema::string("A group id, or a name only one group has")},
                        {"color", schema::string(kColourHelp)}},
                       {"group", "color"}),
        editAnn(), listOutput(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            app::Engine& engine = ctx.engine();
            const seq::TimelineGroups before = engine.timelineGroups();
            const std::string ref = args.at("group").get<std::string>();
            const auto id = resolveGroup(before, ref);
            if (!id) {
                return unknownGroup(ref, "group");
            }
            std::optional<std::uint32_t> colour;
            std::optional<ai::ToolResult> bad;
            (void)readColour(args, "color", colour, bad);
            if (bad) {
                return *bad;
            }
            auto next = seq::setGroupColor(before, *id, colour);
            if (!next) {
                return refusedEdit(next.error());
            }
            const std::string said = colour ? seq::groupColorText(*colour) : std::string("no colour");
            if (auto refused = commit(ctx, before, std::move(*next), fmt::format("coloured '{}' {}", before.find(*id)->name, said))) {
                return *refused;
            }
            return edited(engine, before, fmt::format("'{}' is {}", before.find(*id)->name, said));
        });

    add(registry, "timeline.delete_group", "Delete a group",
        "Remove a group and put its tracks and groups where it was, in order, as one undo step. No track is removed.",
        schema::object({{"group", schema::string("A group id, or a name only one group has")}}, {"group"}), editAnn(),
        listOutput(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            app::Engine& engine = ctx.engine();
            const seq::TimelineGroups before = engine.timelineGroups();
            const std::string ref = args.at("group").get<std::string>();
            const auto id = resolveGroup(before, ref);
            if (!id) {
                return unknownGroup(ref, "group");
            }
            const std::string name = before.find(*id)->name;
            auto next = seq::deleteGroup(before, *id);
            if (!next) {
                return refusedEdit(next.error());
            }
            if (auto refused = commit(ctx, before, std::move(*next), fmt::format("deleted group '{}'", name))) {
                return *refused;
            }
            std::vector<std::string> collapsed = engine.timelineCollapsed();
            std::erase(collapsed, *id);
            engine.setTimelineCollapsed(std::move(collapsed));
            return edited(engine, before, fmt::format("deleted '{}'; its tracks stay where it was", name));
        });

    add(registry, "timeline.fold", "Fold or unfold groups",
        "Fold groups (drawn as one overview lane) or unfold them. A view setting saved with the project, not an undo "
        "step. A Claude role folds only groups an agent arranged; the owner's stay as the owner left them.",
        schema::object({{"groups", schema::array(schema::string("A group id, or a name only one group has"), "The groups", 1)},
                        {"folded", schema::boolean("true folds, false unfolds")}},
                       {"groups", "folded"}),
        foldAnn(),
        schema::object({{"folded", anything("Every folded group id")}, {"skipped", anything("Groups left as they were, and why")}},
                       {"folded", "skipped"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            app::Engine& engine = ctx.engine();
            const seq::TimelineGroups& g = engine.timelineGroups();
            const bool fold = args.at("folded").get<bool>();
            const bool agent = isAgent(ctx);
            std::vector<std::string> collapsed = engine.timelineCollapsed();
            json skipped = json::array();
            for (const json& r : args.at("groups")) {
                const std::string ref = r.get<std::string>();
                const auto id = resolveGroup(g, ref);
                if (!id) {
                    return unknownGroup(ref, "groups");
                }
                if (agent && !g.find(*id)->byAgent) {
                    skipped.push_back(fmt::format("{}: the owner arranged it", g.find(*id)->name));
                    continue;
                }
                const auto at = std::find(collapsed.begin(), collapsed.end(), *id);
                if (fold && at == collapsed.end()) {
                    collapsed.push_back(*id);
                } else if (!fold && at != collapsed.end()) {
                    collapsed.erase(at);
                }
            }
            engine.setTimelineCollapsed(collapsed);
            return ai::ToolResult::ok(json{{"folded", collapsed}, {"skipped", skipped}},
                                      fmt::format("{} group(s) folded", collapsed.size()));
        });

    {
        const json group = schema::object(
            {{"name", schema::string("The group's name: what its tracks are")},
             {"tracks", schema::array(schema::string("A track id"), "Tracks to put in it, in order")},
             {"params", schema::array(schema::string(kParamKey), "Parameter tracks to put in it, after the tracks")},
             {"routes", schema::array(schema::string(kRouteKey), "Routes to put in it, after the parameter tracks")},
             {"match", schema::string("Words a track search finds (as timeline.find_tracks): those tracks, parameter "
                                      "tracks and routes go in too")},
             {"parent", schema::string("The name of the group to make it in; made at the top level when there is none")},
             {"folded", schema::boolean("Fold it (true) or unfold it (false) afterwards; absent: as it is")},
             {"color", schema::string(std::string(kColourHelp) + "; for a group the plan makes. Absent: a new top-level "
                                                                 "group gets the colour fewest groups use, a nested one "
                                                                 "wears its parent's")}},
            {"name"});
        add(registry, "timeline.organise", "Organise the timeline",
            "Put tracks into clearly named groups in one step: an entry of its own in the undo history, \"Organised the "
            "timeline\". Pass `groups` for your own plan (a group with an existing name takes the tracks), or `auto` "
            "for the default rules: tracks named alike (alien_pop_0013, alien_pop_0014) go in a group named for them "
            "(\"Alien pop\"), groups sharing a first word nest under it, a lone track stays where it is. Parameter "
            "tracks go in a folded \"Parameters\" group, inside it by the part of the scene they animate (\"Camera\", "
            "\"Clouds\", \"Node motion\" > \"Walk A\"); routes go in a folded \"Routes\" group, inside it by source "
            "(\"Kick\", \"Bass\"). Empty groups an agent made are removed. A track in a group the owner arranged is never "
            "moved; a track the plan cannot place is listed in `skipped`.",
            schema::object({{"groups", schema::array(group, "The plan")},
                            {"auto", schema::boolean("Use the default rules")},
                            {"tracks", schema::array(schema::string("A track id"), "With auto: the tracks to place; absent (and no params or routes given): every track in no group")},
                            {"params", schema::array(schema::string(kParamKey), "With auto: the parameter tracks to place; absent (and no tracks or routes given): every one in no group")},
                            {"routes", schema::array(schema::string(kRouteKey), "With auto: the routes to place; absent (and no tracks or params given): every one in no group")},
                            {"removeEmpty", schema::boolean("Remove empty groups an agent made (default true)")}}),
            editAnn(),
            schema::object({{"made", anything("Ids of groups made; the first 20 of `madeCount`")},
                            {"placed", anything("Tracks put into a group; the first 20 of `placedCount`")},
                            {"removed", anything("Names of empty groups removed; the first 20 of `removedCount`")},
                            {"skipped", anything("\"<track>: <why>\" for tracks left where they were; the first 20 of `skippedCount`")},
                            {"groups", anything("The groups it changed, as timeline.list_groups gives them")}},
                           {"made", "placed", "removed", "skipped", "groups"}, true),
            [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
                app::Engine& engine = ctx.engine();
                const seq::TimelineGroups before = engine.timelineGroups();
                const std::vector<std::string> actorList = actorIds(engine);
                const app::TimelineItems items = app::timelineItems(engine);
                const seq::TrackIds actors = items.ids(actorList);
                seq::OrganisePlan plan;
                const bool useDefaults = args.value("auto", false) || !args.contains("groups");
                if (useDefaults) {
                    // Each kind named is placed; with none named, every one of every kind in no group.
                    const bool named = args.contains("tracks") || args.contains("params") || args.contains("routes");
                    const auto list = [&](const char* field, const std::vector<std::string>& all) {
                        std::vector<std::string> out;
                        if (!named) {
                            return all;
                        }
                        for (const json& t : args.value(field, json::array())) {
                            out.push_back(t.get<std::string>());
                        }
                        return out;
                    };
                    plan = seq::defaultOrganisePlan(before, actorList, list("tracks", actorList));
                    seq::OrganisePlan items2 = seq::defaultItemPlan(before, actors, list("params", items.paramKeys),
                                                                    list("routes", items.routeKeys));
                    for (seq::OrganiseGroup& og : items2.groups) {
                        plan.groups.push_back(std::move(og));
                    }
                } else {
                    for (const json& gj : args.at("groups")) {
                        seq::OrganiseGroup want;
                        want.name = gj.at("name").get<std::string>();
                        for (const json& t : gj.value("tracks", json::array())) {
                            want.tracks.push_back(t.get<std::string>());
                        }
                        for (const json& t : gj.value("params", json::array())) {
                            want.params.push_back(t.get<std::string>());
                        }
                        for (const json& t : gj.value("routes", json::array())) {
                            want.routes.push_back(t.get<std::string>());
                        }
                        if (const std::string match = gj.value("match", std::string{}); !match.empty()) {
                            // ADR-3001: the tracks a search for these words finds, after any named ones; ADR-3050:
                            // parameter tracks and routes too.
                            seq::TrackFilter f;
                            f.text = match;
                            for (seq::GroupMember& m : findTracks(engine, f, 0.0, 0.0, 0.0)) {
                                std::vector<std::string>& into = m.isParam()   ? want.params
                                                                 : m.isRoute() ? want.routes
                                                                               : want.tracks;
                                if (std::find(into.begin(), into.end(), m.id) == into.end()) {
                                    into.push_back(std::move(m.id));
                                }
                            }
                        }
                        want.parent = gj.value("parent", std::string{});
                        std::optional<ai::ToolResult> badColour;
                        if (readColour(gj, "color", want.color, badColour) && badColour) {
                            return *badColour;
                        }
                        if (gj.contains("folded")) {
                            want.folded = gj.at("folded").get<bool>();
                        }
                        plan.groups.push_back(std::move(want));
                    }
                }
                plan.removeEmpty = args.value("removeEmpty", true);
                auto outcome = seq::applyOrganisePlan(before, actors, plan, seedNow());
                if (!outcome) {
                    return refusedEdit(outcome.error());
                }
                if (outcome->changed(before)) {
                    if (auto refused = commit(ctx, before, outcome->groups, "organised the timeline")) {
                        return *refused;
                    }
                }
                // Folding is view state, applied after the block is in: only the agent's groups for an agent.
                std::vector<std::string> collapsed = engine.timelineCollapsed();
                std::set<std::string> folded; // folded or unfolded by this call
                for (const auto& [id, fold] : outcome->folds) {
                    const seq::TrackGroup* gp = engine.timelineGroups().find(id);
                    if (gp == nullptr || (isAgent(ctx) && !gp->byAgent)) {
                        continue;
                    }
                    const auto at = std::find(collapsed.begin(), collapsed.end(), id);
                    if (fold && at == collapsed.end()) {
                        collapsed.push_back(id);
                        folded.insert(id);
                    } else if (!fold && at != collapsed.end()) {
                        collapsed.erase(at);
                        folded.insert(id);
                    }
                }
                engine.setTimelineCollapsed(std::move(collapsed));
                json told{{"made", outcome->made}, {"placed", outcome->placed}, {"removed", outcome->removed}, {"skipped", outcome->skipped}};
                for (const char* key : {"made", "placed", "removed", "skipped"}) {
                    firstOf(told, key, kTold);
                }
                return edited(engine, before,
                              fmt::format("placed {} track(s), made {} group(s), removed {}{}", outcome->placed.size(), outcome->made.size(),
                                          outcome->removed.size(),
                                          outcome->skipped.empty() ? "" : fmt::format(", left {} where they were", outcome->skipped.size())),
                              std::move(told), folded);
            });
    }
}

} // namespace avgen::api
