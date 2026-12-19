#include "seq/timeline_organise.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <utility>

namespace avgen::seq {

namespace {

bool isSeparator(char c) { return c == '_' || c == '-' || c == '.' || c == ' '; }

// The words of a stem: split at separators and where a lower-case letter meets a capital ("walkerB" -> walker, B).
std::vector<std::string> wordsOf(std::string_view stem) {
    std::vector<std::string> words;
    std::string word;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        const char c = stem[i];
        if (isSeparator(c)) {
            if (!word.empty()) {
                words.push_back(std::move(word));
                word.clear();
            }
            continue;
        }
        if (!word.empty() && std::isupper(static_cast<unsigned char>(c)) != 0 &&
            std::islower(static_cast<unsigned char>(word.back())) != 0) {
            words.push_back(std::move(word));
            word.clear();
        }
        word += c;
    }
    if (!word.empty()) {
        words.push_back(std::move(word));
    }
    return words;
}

std::string wordsName(const std::vector<std::string>& words) {
    std::string out;
    for (const std::string& w : words) {
        out += (out.empty() ? "" : " ") + w;
    }
    if (!out.empty()) {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

// ADR-3051: a group that lists parameter tracks or routes is not where an actor of the same name goes.
bool holdsItems(const TrackGroup& group) {
    return std::any_of(group.children.begin(), group.children.end(),
                       [](const GroupMember& m) { return m.isParam() || m.isRoute(); });
}

// A group named `name`: under `parent` when one is given and holds it, else anywhere. The agent's first. `forActors`
// passes over groups of parameter tracks and routes.
std::optional<std::string> groupNamed(const TimelineGroups& g, const std::string& name, const std::string* parent,
                                      bool forActors = false) {
    std::optional<std::string> found;
    for (const auto& [id, group] : g.groups) {
        if (group.name != name || (forActors && holdsItems(group))) {
            continue;
        }
        if (parent != nullptr && g.parentOf(GroupMember::group(id)).value_or(std::string{}) != *parent) {
            continue;
        }
        if (group.byAgent) {
            return id;
        }
        if (!found) {
            found = id;
        }
    }
    return found;
}

} // namespace

std::string trackStem(std::string_view id) {
    std::size_t end = id.size();
    while (end > 0 && (std::isdigit(static_cast<unsigned char>(id[end - 1])) != 0 || isSeparator(id[end - 1]))) {
        --end;
    }
    return end == 0 ? std::string(id) : std::string(id.substr(0, end));
}

std::string stemName(std::string_view stem) { return wordsName(wordsOf(stem)); }

OrganisePlan defaultOrganisePlan(const TimelineGroups& groups, std::span<const std::string> actors,
                                 std::span<const std::string> fresh) {
    OrganisePlan plan;
    // The tracks to place, by stem, in the order they first appear.
    std::vector<std::string> stems;
    std::map<std::string, std::vector<std::string>> byStem;
    for (const std::string& id : fresh) {
        if (std::find(actors.begin(), actors.end(), id) == actors.end()) {
            continue;
        }
        const auto held = groups.parentOf(GroupMember::actor(id));
        if (held && !held->empty()) {
            continue; // already in a group
        }
        const std::string stem = trackStem(id);
        if (byStem.find(stem) == byStem.end()) {
            stems.push_back(stem);
        }
        byStem[stem].push_back(id);
    }
    // New groups, and which of them share a first word.
    std::vector<std::string> newStems;
    for (const std::string& stem : stems) {
        const std::string name = stemName(stem);
        const auto& tracks = byStem[stem];
        if (groupNamed(groups, name, nullptr, true)) {
            plan.groups.push_back({name, tracks, {}, std::nullopt}); // an exact fit: into the group that has the name
        } else if (tracks.size() >= 2) {
            newStems.push_back(stem);
        }
    }
    std::map<std::string, int> firstWords;
    for (const std::string& stem : newStems) {
        const auto words = wordsOf(stem);
        if (words.size() >= 2) {
            ++firstWords[words.front()];
        }
    }
    for (const std::string& stem : newStems) {
        const auto words = wordsOf(stem);
        std::string parent;
        if (words.size() >= 2 && firstWords[words.front()] >= 2) {
            parent = wordsName({words.front()});
        }
        // An existing parent group is found by name when the plan runs; a missing one is made at the top level.
        plan.groups.push_back({stemName(stem), byStem[stem], parent, std::nullopt});
    }
    return plan;
}

std::pair<std::string, std::string> parameterGroupNames(std::string_view key) {
    // The target: the key without its component and its occurrence number.
    std::string_view target = key.substr(0, std::min(key.find('#'), key.find('~')));
    const std::size_t slash = target.find('/');
    const std::string_view first = target.substr(0, slash);
    std::string outer;
    if (first == "nodes") {
        outer = "Node motion";
    } else if (first == "material") {
        outer = "Materials";
    } else if (first == "fx") {
        outer = "Effects";
    } else {
        outer = stemName(first);
    }
    std::string inner;
    if (slash != std::string_view::npos) {
        std::string_view second = target.substr(slash + 1);
        second = second.substr(0, second.find('/'));
        second = second.substr(0, second.find('_'));
        inner = stemName(trackStem(second));
    }
    return {outer.empty() ? std::string("Other") : outer, inner};
}

std::string routeGroupName(std::string_view key) {
    const std::string_view source = key.substr(0, key.find('>'));
    const std::size_t dot = source.find('.');
    const std::string_view first = source.substr(0, dot);
    if ((first == "stem" || first == "role" || first == "audio") && dot != std::string_view::npos) {
        std::string_view rest = source.substr(dot + 1);
        return stemName(rest.substr(0, rest.find('.')));
    }
    return stemName(first);
}

OrganisePlan defaultItemPlan(const TimelineGroups& groups, const TrackIds& tracks, std::span<const std::string> freshParams,
                             std::span<const std::string> freshRoutes) {
    OrganisePlan plan;
    const auto ungrouped = [&](const GroupMember& m) {
        if (!tracks.exists(m)) {
            return false;
        }
        const auto held = groups.parentOf(m);
        return !held || held->empty();
    };
    // Parameter tracks: by outer group, then by inner name, each in the order first met.
    std::vector<std::string> outers;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> byOuter; // outer -> (inner, key)
    for (const std::string& k : freshParams) {
        if (!ungrouped(GroupMember::param(k))) {
            continue;
        }
        auto [outer, inner] = parameterGroupNames(k);
        if (!byOuter.contains(outer)) {
            outers.push_back(outer);
        }
        byOuter[outer].emplace_back(std::move(inner), k);
    }
    const std::string kParams = "Parameters";
    const std::string kRoutes = "Routes";
    if (!outers.empty()) {
        OrganiseGroup top;
        top.name = kParams;
        top.onlyUnderParent = true;
        top.foldWhenMade = true;
        plan.groups.push_back(std::move(top));
    }
    for (const std::string& outer : outers) {
        const auto& members = byOuter[outer];
        OrganiseGroup og;
        og.name = outer;
        og.parent = kParams;
        og.onlyUnderParent = true;
        std::vector<OrganiseGroup> inners;
        if (members.size() > 12) {
            std::vector<std::string> names;
            std::map<std::string, std::vector<std::string>> byInner;
            for (const auto& [inner, k] : members) {
                if (!byInner.contains(inner)) {
                    names.push_back(inner);
                }
                byInner[inner].push_back(k);
            }
            for (const std::string& n : names) {
                const auto& keys = byInner[n];
                if (n.empty() || keys.size() < 2) {
                    og.params.insert(og.params.end(), keys.begin(), keys.end());
                    continue;
                }
                OrganiseGroup inner;
                inner.name = n;
                inner.parent = outer;
                inner.onlyUnderParent = true;
                inner.params = keys;
                inners.push_back(std::move(inner));
            }
        } else {
            for (const auto& [inner, k] : members) {
                og.params.push_back(k);
            }
        }
        plan.groups.push_back(std::move(og));
        for (OrganiseGroup& inner : inners) {
            plan.groups.push_back(std::move(inner));
        }
    }
    // Routes: by source family.
    std::vector<std::string> families;
    std::map<std::string, std::vector<std::string>> byFamily;
    for (const std::string& k : freshRoutes) {
        if (!ungrouped(GroupMember::route(k))) {
            continue;
        }
        std::string f = routeGroupName(k);
        if (!byFamily.contains(f)) {
            families.push_back(f);
        }
        byFamily[f].push_back(k);
    }
    if (!families.empty()) {
        OrganiseGroup top;
        top.name = kRoutes;
        top.onlyUnderParent = true;
        top.foldWhenMade = true;
        for (const std::string& f : families) {
            if (byFamily[f].size() < 2 || f.empty()) {
                top.routes.insert(top.routes.end(), byFamily[f].begin(), byFamily[f].end());
            }
        }
        plan.groups.push_back(std::move(top));
        for (const std::string& f : families) {
            if (byFamily[f].size() >= 2 && !f.empty()) {
                OrganiseGroup g;
                g.name = f;
                g.parent = kRoutes;
                g.onlyUnderParent = true;
                g.routes = byFamily[f];
                plan.groups.push_back(std::move(g));
            }
        }
    }
    return plan;
}

Result<OrganiseOutcome> applyOrganisePlan(const TimelineGroups& in, const TrackIds& actors,
                                          const OrganisePlan& plan, std::uint64_t seed) {
    OrganiseOutcome out;
    TimelineGroups g = in;
    std::vector<std::pair<std::string, std::string>> madeOrFound; // (name, id) of each plan group, in plan order
    const auto make = [&](const std::string& name, const std::string& parent,
                          std::optional<std::uint32_t> color) -> Result<std::string> {
        if (!color && parent.empty()) {
            color = nextPaletteColor(g); // ADR-3013: groups made side by side come out different
        }
        const std::string id = newGroupId(g, seed++);
        const std::vector<GroupMember>* into = g.children(parent);
        auto next = createGroup(g, actors, id, name, GroupSlot{parent, into != nullptr ? into->size() : 0});
        if (!next) {
            return std::unexpected(next.error());
        }
        g = std::move(*next);
        g.find(id)->byAgent = true;
        g.find(id)->color = color;
        out.made.push_back(id);
        return id;
    };
    for (const OrganiseGroup& want : plan.groups) {
        if (want.name.empty()) {
            return std::unexpected(Error{"a group in the plan has no name"});
        }
        // Where it goes: inside the agent's group of that name, made at the top level when there is none. A new group
        // does not go inside one of the owner's.
        std::string parent;
        if (!want.parent.empty()) {
            // ADR-3051: a parent named by an earlier group of this plan, made or found under its own parent, comes first.
            std::optional<std::string> p;
            for (auto it = madeOrFound.rbegin(); it != madeOrFound.rend() && !p; ++it) {
                if (it->first == want.parent) {
                    p = it->second;
                }
            }
            if (!p) {
                p = groupNamed(g, want.parent, nullptr);
            }
            if (p && g.find(*p)->byAgent) {
                parent = *p;
            } else if (!p) {
                auto made = make(want.parent, "", std::nullopt);
                if (!made) {
                    return std::unexpected(made.error());
                }
                parent = *made;
            }
        }
        const bool forActors = want.params.empty() && want.routes.empty() && !want.tracks.empty();
        std::optional<std::string> target = groupNamed(g, want.name, &parent, forActors);
        if (!target && !want.onlyUnderParent) {
            target = groupNamed(g, want.name, nullptr, forActors);
        }
        if (!target) {
            auto made = make(want.name, parent, want.color);
            if (!made) {
                return std::unexpected(made.error());
            }
            target = *made;
            if (want.foldWhenMade && !want.folded) {
                out.folds.emplace_back(*target, true);
            }
        }
        madeOrFound.emplace_back(want.name, *target);
        const bool ownersGroup = !g.find(*target)->byAgent;
        std::vector<GroupMember> wanted;
        for (const std::string& t : want.tracks) {
            wanted.push_back(GroupMember::actor(t));
        }
        for (const std::string& t : want.params) {
            wanted.push_back(GroupMember::param(t));
        }
        for (const std::string& t : want.routes) {
            wanted.push_back(GroupMember::route(t));
        }
        for (const GroupMember& m : wanted) {
            const std::string& track = m.id;
            if (!actors.exists(m)) {
                out.skipped.push_back(fmt::format("{}: there is no such {}", track,
                                                  m.isParam() ? "parameter track" : (m.isRoute() ? "route" : "track")));
                continue;
            }
            const auto held = g.parentOf(m);
            if (held && *held == *target) {
                continue;
            }
            const bool inAGroup = held && !held->empty();
            if (inAGroup && !g.find(*held)->byAgent) {
                out.skipped.push_back(fmt::format("{}: it is in '{}', which the owner arranged", track, g.find(*held)->name));
                continue;
            }
            if (ownersGroup && inAGroup) {
                out.skipped.push_back(fmt::format("{}: '{}' is the owner's group; only a new or top-level track joins it",
                                                  track, want.name));
                continue;
            }
            auto moved = moveMembers(g, actors, std::vector{m}, GroupSlot{*target, g.find(*target)->children.size()});
            if (!moved) {
                out.skipped.push_back(fmt::format("{}: {}", track, moved.error().message));
                continue;
            }
            g = std::move(*moved);
            out.placed.push_back(track);
        }
        if (want.folded) {
            out.folds.emplace_back(*target, *want.folded);
        }
    }
    if (plan.removeEmpty) {
        for (bool again = true; again;) {
            again = false;
            for (const auto& [id, group] : g.groups) {
                if (group.byAgent && group.children.empty()) {
                    const std::string name = group.name;
                    if (auto next = deleteGroup(g, id)) {
                        g = std::move(*next);
                        out.removed.push_back(name);
                        again = true;
                    }
                    break;
                }
            }
        }
    }
    if (const auto refusal = agentEditRefusal(in, g)) {
        return std::unexpected(Error{*refusal});
    }
    out.groups = std::move(g);
    return out;
}

} // namespace avgen::seq
