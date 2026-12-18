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
                         std::span<const params::Track> parameters) {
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
                if (m.isActor()) {
                    above[m.id] = path;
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
        if (const auto it = above.find(a.id); it != above.end()) {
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

std::vector<GroupRow> filteredGroupRows(const TimelineGroups& groups, std::span<const std::string> actors,
                                        std::span<const char> keep) {
    const std::vector<GroupRow> all = groupRows(groups, actors, {});
    // Kept tracks below each group row: walk back up from each kept track through the open rows' depths.
    std::vector<std::size_t> kept(all.size(), 0);
    std::vector<std::size_t> stack; // the group rows above the current row
    for (std::size_t i = 0; i < all.size(); ++i) {
        const GroupRow& r = all[i];
        while (!stack.empty() && all[stack.back()].depth >= r.depth) {
            stack.pop_back();
        }
        if (r.kind == GroupRow::Kind::Group) {
            stack.push_back(i);
            continue;
        }
        const bool k = r.actorIndex >= 0 && static_cast<std::size_t>(r.actorIndex) < keep.size() &&
                       keep[static_cast<std::size_t>(r.actorIndex)] != 0;
        if (k) {
            for (const std::size_t g : stack) {
                ++kept[g];
            }
        }
    }
    std::vector<GroupRow> out;
    for (std::size_t i = 0; i < all.size(); ++i) {
        GroupRow r = all[i];
        if (r.kind == GroupRow::Kind::Group) {
            if (kept[i] == 0) {
                continue;
            }
            r.trackCount = kept[i];
            r.collapsed = false;
            out.push_back(std::move(r));
        } else if (r.actorIndex >= 0 && static_cast<std::size_t>(r.actorIndex) < keep.size() &&
                   keep[static_cast<std::size_t>(r.actorIndex)] != 0) {
            out.push_back(std::move(r));
        }
    }
    return out;
}

} // namespace avgen::seq
