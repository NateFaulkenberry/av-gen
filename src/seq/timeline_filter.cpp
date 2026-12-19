#include "seq/timeline_filter.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <unordered_map>

namespace avgen::seq {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::vector<std::string> wordsOf(std::string_view text) {
    std::vector<std::string> out;
    std::string word;
    for (const char c : text) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            if (!word.empty()) {
                out.push_back(lower(word));
                word.clear();
            }
        } else {
            word += c;
        }
    }
    if (!word.empty()) {
        out.push_back(lower(word));
    }
    return out;
}

bool covers(const std::vector<ActivitySpan>& spans, double t) {
    return std::any_of(spans.begin(), spans.end(), [t](const ActivitySpan& s) { return s.from <= t && t < s.to; });
}

bool overlaps(const std::vector<ActivitySpan>& spans, double from, double to) {
    return std::any_of(spans.begin(), spans.end(), [&](const ActivitySpan& s) { return s.from < to && from < s.to; });
}

} // namespace

bool TrackFilter::empty() const {
    return wordsOf(text).empty() && !activeAtPlayhead && !clipsInRange && !selectedOnly;
}

bool TrackIndex::refresh(const Key& key, std::span<const Actor> actors, const TimelineGroups& groups,
                         std::span<const params::Track> parameters, const TimelineItemsView* items) {
    if (current(key)) {
        return false;
    }
    ++builds_;
    entries_.clear();
    entries_.resize(actors.size());

    // The groups above every listed actor, outermost first.
    std::unordered_map<std::string, std::vector<std::string>> above;
    const std::function<void(const std::vector<GroupMember>&, std::vector<std::string>&, int)> walk =
        [&](const std::vector<GroupMember>& list, std::vector<std::string>& path, int depth) {
            if (depth > 256) {
                return; // a malformed tree
            }
            for (const GroupMember& m : list) {
                if (m.isTrack()) {
                    above[m.kind + ":" + m.id] = path;
                } else if (const TrackGroup* g = m.isGroup() ? groups.find(m.id) : nullptr) {
                    path.push_back(g->name);
                    walk(g->children, path, depth + 1);
                    path.pop_back();
                }
            }
        };
    std::vector<std::string> path;
    walk(groups.root, path, 0);

    std::unordered_map<std::string_view, std::vector<std::size_t>> byNode;
    for (std::size_t i = 0; i < actors.size(); ++i) {
        const Actor& a = actors[i];
        Entry& e = entries_[i];
        e.id = a.id;
        e.node = a.nodeName();
        if (const auto it = above.find("actor:" + a.id); it != above.end()) {
            e.groups = it->second;
        }
        for (std::size_t c = 0; c < a.clips.size(); ++c) {
            const ClipCue& cue = a.clips[c];
            if (cue.clip.empty()) {
                continue;
            }
            if (std::find(e.clips.begin(), e.clips.end(), cue.clip) == e.clips.end()) {
                e.clips.push_back(cue.clip);
            }
            const double to = c + 1 < a.clips.size() ? a.clips[c + 1].timeSeconds : key.endOfPiece;
            if (to > cue.timeSeconds) {
                e.clipSpans.push_back({cue.timeSeconds, to});
            }
        }
        e.active = actorActivity(a, key.endOfPiece);
        e.words = lower(e.id) + "\n" + lower(e.node);
        for (const std::string& g : e.groups) {
            e.words += "\n" + lower(g);
        }
        for (const std::string& c : e.clips) {
            e.words += "\n" + lower(c);
        }
        byNode[e.node].push_back(i);
    }
    for (const params::Track& track : parameters) {
        const std::string_view node = parameterNode(track.target);
        if (node.empty()) {
            continue;
        }
        const auto who = byNode.find(node);
        if (who == byNode.end()) {
            continue;
        }
        const std::vector<ActivitySpan> spans = parameterActivity(track, key.endOfPiece);
        for (const std::size_t i : who->second) {
            entries_[i].active.insert(entries_[i].active.end(), spans.begin(), spans.end());
        }
    }
    // ADR-3050: the parameter tracks and routes, after the actors.
    if (items != nullptr) {
        const auto addItem = [&](std::string id, std::string_view kind, std::string node,
                                 std::vector<std::string> names, std::vector<ActivitySpan> active) {
            Entry e;
            e.id = std::move(id);
            e.node = std::move(node);
            if (const auto it = above.find(std::string(kind) + ":" + e.id); it != above.end()) {
                e.groups = it->second;
            }
            e.active = std::move(active);
            e.words = lower(e.id) + "\n" + lower(e.node);
            for (const std::string& n : names) {
                e.words += "\n" + lower(n);
            }
            for (const std::string& g : e.groups) {
                e.words += "\n" + lower(g);
            }
            entries_.push_back(std::move(e));
        };
        for (std::size_t i = 0; i < items->paramKeys.size() && i < items->paramAt.size(); ++i) {
            if (items->paramAt[i] >= parameters.size()) {
                addItem(items->paramKeys[i], kMemberParam, {}, {}, {});
                continue;
            }
            const params::Track& t = parameters[items->paramAt[i]];
            addItem(items->paramKeys[i], kMemberParam, std::string(parameterNode(t.target)), {t.target, parameterLabel(t)},
                    parameterActivity(t, key.endOfPiece));
        }
        for (std::size_t i = 0; i < items->routeKeys.size() && i < items->routes.size(); ++i) {
            const RouteInfo& r = items->routes[i];
            addItem(items->routeKeys[i], kMemberRoute, std::string(parameterNode(r.target)),
                    {r.source, r.target, routeLabel(r)}, routeActivity(r, key.endOfPiece));
        }
    }
    key_ = key;
    valid_ = true;
    return true;
}

std::vector<char> TrackIndex::match(const TrackFilter& filter, const FilterContext& context) const {
    std::vector<char> keep(entries_.size(), 1);
    const std::vector<std::string> words = wordsOf(filter.text);
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const Entry& e = entries_[i];
        bool ok = std::all_of(words.begin(), words.end(),
                              [&](const std::string& w) { return e.words.find(w) != std::string::npos; });
        if (ok && filter.activeAtPlayhead) {
            ok = covers(e.active, context.playhead);
        }
        if (ok && filter.clipsInRange) {
            ok = overlaps(e.clipSpans, context.rangeFrom, context.rangeTo);
        }
        if (ok && filter.selectedOnly) {
            ok = std::find(context.selected.begin(), context.selected.end(), e.id) != context.selected.end();
        }
        keep[i] = ok ? 1 : 0;
    }
    return keep;
}

std::vector<GroupRow> filteredGroupRows(const TimelineGroups& groups, const TrackIds& tracks,
                                        std::span<const char> keep) {
    static const std::vector<std::string> kBothOpen{std::string(kSectionParams), std::string(kSectionRoutes)};
    const std::vector<GroupRow> all = groupRows(groups, tracks, {}, kBothOpen);
    const auto kept = [&](const GroupRow& r) {
        const int slot = r.trackSlot(tracks);
        return slot >= 0 && static_cast<std::size_t>(slot) < keep.size() && keep[static_cast<std::size_t>(slot)] != 0;
    };
    const auto isHeader = [](const GroupRow& r) {
        return r.kind == GroupRow::Kind::Group || r.kind == GroupRow::Kind::Section;
    };
    // Kept tracks below each group row: walk back up from each kept track through the open rows' depths.
    std::vector<std::size_t> below(all.size(), 0);
    std::vector<std::size_t> stack; // the group rows above the current row
    for (std::size_t i = 0; i < all.size(); ++i) {
        const GroupRow& r = all[i];
        while (!stack.empty() && all[stack.back()].depth >= r.depth) {
            stack.pop_back();
        }
        if (isHeader(r)) {
            stack.push_back(i);
            continue;
        }
        if (kept(r)) {
            for (const std::size_t g : stack) {
                ++below[g];
            }
        }
    }
    std::vector<GroupRow> out;
    for (std::size_t i = 0; i < all.size(); ++i) {
        GroupRow r = all[i];
        if (isHeader(r)) {
            if (below[i] == 0) {
                continue;
            }
            r.trackCount = below[i];
            r.collapsed = false;
            out.push_back(std::move(r));
        } else if (kept(r)) {
            out.push_back(std::move(r));
        }
    }
    return out;
}

} // namespace avgen::seq
