#include "seq/timeline_organise.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <map>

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

// A group named `name`: under `parent` when one is given and holds it, else anywhere. The agent's first.
std::optional<std::string> groupNamed(const TimelineGroups& g, const std::string& name, const std::string* parent) {
    std::optional<std::string> found;
    for (const auto& [id, group] : g.groups) {
        if (group.name != name) {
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
        if (groupNamed(groups, name, nullptr)) {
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

Result<OrganiseOutcome> applyOrganisePlan(const TimelineGroups& in, std::span<const std::string> actors,
                                          const OrganisePlan& plan, std::uint64_t seed) {
    OrganiseOutcome out;
    TimelineGroups g = in;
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
            if (const auto p = groupNamed(g, want.parent, nullptr); p && g.find(*p)->byAgent) {
                parent = *p;
            } else if (!p) {
                auto made = make(want.parent, "", std::nullopt);
                if (!made) {
                    return std::unexpected(made.error());
                }
                parent = *made;
            }
        }
        std::optional<std::string> target = groupNamed(g, want.name, &parent);
        if (!target) {
            target = groupNamed(g, want.name, nullptr);
        }
        if (!target) {
            auto made = make(want.name, parent, want.color);
            if (!made) {
                return std::unexpected(made.error());
            }
            target = *made;
        }
        const bool ownersGroup = !g.find(*target)->byAgent;
        for (const std::string& track : want.tracks) {
            if (std::find(actors.begin(), actors.end(), track) == actors.end()) {
                out.skipped.push_back(fmt::format("{}: there is no such track", track));
                continue;
            }
            const GroupMember m = GroupMember::actor(track);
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
