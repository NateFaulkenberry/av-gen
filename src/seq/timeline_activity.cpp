#include "seq/timeline_activity.hpp"

#include "seq/timeline_items.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace avgen::seq {

std::vector<ActivitySpan> actorActivity(const seq::Actor& actor, double endOfPiece) {
    std::vector<ActivitySpan> out;
    // The clip cues, exactly as the strip draws them: a named clip until the next cue or the end of the piece.
    for (std::size_t c = 0; c < actor.clips.size(); ++c) {
        const seq::ClipCue& cue = actor.clips[c];
        const double to = c + 1 < actor.clips.size() ? actor.clips[c + 1].timeSeconds : endOfPiece;
        if (!cue.clip.empty() && to > cue.timeSeconds) {
            out.push_back({cue.timeSeconds, to});
        }
    }
    if (actor.path.active && actor.path.endSeconds > actor.path.startSeconds) {
        out.push_back({actor.path.startSeconds, actor.path.endSeconds});
    }
    if (actor.keys.size() >= 2) {
        const auto [lo, hi] = std::minmax_element(actor.keys.begin(), actor.keys.end(),
                                                  [](const seq::ActorKey& a, const seq::ActorKey& b) {
                                                      return a.timeSeconds < b.timeSeconds;
                                                  });
        if (hi->timeSeconds > lo->timeSeconds) {
            out.push_back({lo->timeSeconds, hi->timeSeconds});
        }
    }
    return out;
}

std::string_view parameterNode(std::string_view target) {
    constexpr std::string_view kNodes = "nodes/";
    if (!target.starts_with(kNodes)) {
        return {};
    }
    target.remove_prefix(kNodes.size());
    const std::size_t slash = target.find('/');
    return slash == std::string_view::npos ? std::string_view{} : target.substr(0, slash);
}

std::vector<ActivitySpan> parameterActivity(const params::Track& track, double endOfPiece) {
    std::vector<ActivitySpan> out;
    if (!track.enabled || track.timeBase != params::TimeBase::Seconds || track.keys.size() < 2) {
        return out;
    }
    // A bound track says how many components it keys; an unbound one (no parameter yet) is read whole.
    const std::size_t components =
        track.component >= 0 ? 1 : (track.param != nullptr ? std::clamp<std::size_t>(track.keyedComponents(), 1, 4) : 4);
    const auto moves = [&](const params::Key& a, const params::Key& b) {
        for (std::size_t c = 0; c < components; ++c) {
            if (a.value[c] != b.value[c]) {
                return true;
            }
        }
        return false;
    };
    for (std::size_t k = 0; k + 1 < track.keys.size(); ++k) {
        const params::Key& a = track.keys[k];
        const params::Key& b = track.keys[k + 1];
        if (b.time <= a.time || !moves(a, b)) {
            continue;
        }
        if (!out.empty() && a.time <= out.back().to) {
            out.back().to = std::max(out.back().to, b.time);
        } else {
            out.push_back({a.time, b.time});
        }
    }
    if (track.loopLength > 0.0 && !out.empty()) {
        // It plays over and over: moving from its first key on.
        const double from = out.front().from;
        out.assign(1, ActivitySpan{from, std::max(endOfPiece, from)});
    }
    return out;
}

// ---- the pyramid ----------------------------------------------------------------------------------------------------

ActivityLane::ActivityLane(std::vector<std::uint32_t> bins) {
    if (bins.empty()) {
        return;
    }
    bins.resize(std::bit_ceil(bins.size()), 0u);
    levels_.push_back(std::move(bins));
    while (levels_.back().size() > 1) {
        const std::vector<std::uint32_t>& below = levels_.back();
        std::vector<std::uint32_t> up(below.size() / 2);
        for (std::size_t i = 0; i < up.size(); ++i) {
            up[i] = std::max(below[2 * i], below[2 * i + 1]);
        }
        levels_.push_back(std::move(up));
    }
}

std::uint32_t ActivityLane::maxIn(std::size_t b0, std::size_t b1) const {
    if (levels_.empty()) {
        return 0;
    }
    b1 = std::min(b1, bins());
    std::uint32_t m = 0;
    // Bottom up, as a segment tree is read: an odd end at one level is a whole entry there, the rest is the level above.
    for (std::size_t level = 0; b0 < b1; ++level) {
        const std::vector<std::uint32_t>& v = levels_[level];
        if ((b0 & 1u) != 0) {
            m = std::max(m, v[b0++]);
        }
        if ((b1 & 1u) != 0) {
            m = std::max(m, v[--b1]);
        }
        b0 >>= 1;
        b1 >>= 1;
    }
    return m;
}

// ---- the cache ------------------------------------------------------------------------------------------------------

std::size_t activityBinsFor(double duration) {
    const double want = std::clamp(std::ceil(std::max(duration, 0.0) * 8.0), 64.0, 4096.0);
    return std::bit_ceil(static_cast<std::size_t>(want));
}

std::pair<std::size_t, std::size_t> GroupActivity::binsOf(double from, double to) const {
    const double duration = key_.duration;
    if (bins_ == 0 || duration <= 0.0 || to <= 0.0 || from >= duration || to <= from) {
        return {0, 0};
    }
    const double perSecond = static_cast<double>(bins_) / duration;
    const auto b0 = static_cast<std::size_t>(std::floor(std::max(from, 0.0) * perSecond));
    auto b1 = static_cast<std::size_t>(std::ceil(std::min(to, duration) * perSecond));
    const std::size_t first = std::min(b0, bins_ - 1);
    b1 = std::clamp(b1, first + 1, bins_);
    return {first, b1};
}

bool GroupActivity::refresh(const Key& key, std::span<const seq::Actor> actors, const seq::TimelineGroups& groups,
                            std::span<const params::Track> parameters, const TimelineItemsView* items) {
    if (current(key)) {
        return false;
    }
    key_ = key;
    valid_ = true;
    ++builds_;
    bins_ = activityBinsFor(key.duration);
    lanes_.clear();

    // Each actor's activity as bin ranges, merged, so a track counts once in a bin however many of its spans touch it.
    // Only the actors some group lists are worked out, the first time a group asks.
    std::unordered_map<std::string_view, std::size_t> indexOf;
    indexOf.reserve(actors.size());
    for (std::size_t i = 0; i < actors.size(); ++i) {
        indexOf.emplace(actors[i].id, i);
    }
    std::vector<std::vector<std::pair<std::size_t, std::size_t>>> ranges(actors.size());
    const auto addSpan = [&](std::size_t i, const ActivitySpan& s) {
        const auto b = binsOf(s.from, s.to);
        if (b.second > b.first) {
            ranges[i].push_back(b);
        }
    };
    // The parameter timeline's motion, by the node it animates: every actor driving that node gets it.
    if (!parameters.empty()) {
        std::unordered_map<std::string_view, std::vector<std::size_t>> byNode;
        for (std::size_t i = 0; i < actors.size(); ++i) {
            byNode[actors[i].node.empty() ? std::string_view(actors[i].id) : std::string_view(actors[i].node)].push_back(i);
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
            for (const ActivitySpan& s : parameterActivity(track, key.endOfPiece)) {
                for (const std::size_t i : who->second) {
                    addSpan(i, s);
                }
            }
        }
    }
    std::vector<bool> worked(actors.size(), false);
    const auto rangesOf = [&](std::size_t i) -> const std::vector<std::pair<std::size_t, std::size_t>>& {
        if (!worked[i]) {
            worked[i] = true;
            auto& r = ranges[i];
            for (const ActivitySpan& s : actorActivity(actors[i], key.endOfPiece)) {
                addSpan(i, s);
            }
            std::sort(r.begin(), r.end());
            std::size_t kept = 0;
            for (const auto& b : r) {
                if (kept > 0 && b.first <= r[kept - 1].second) {
                    r[kept - 1].second = std::max(r[kept - 1].second, b.second);
                } else {
                    r[kept++] = b;
                }
            }
            r.resize(kept);
        }
        return ranges[i];
    };

    // ADR-3050: parameter tracks and routes are tracks of their own, each with its own activity, by key.
    const std::span<const std::string> paramKeys = items != nullptr ? items->paramKeys : std::span<const std::string>{};
    const std::span<const std::string> routeKeyList = items != nullptr ? items->routeKeys : std::span<const std::string>{};
    const std::span<const RouteInfo> routes = items != nullptr ? items->routes : std::span<const RouteInfo>{};
    std::unordered_map<std::string_view, std::size_t> paramAt; // key -> index into `parameters`
    std::unordered_map<std::string_view, std::size_t> routeAt;
    if (items != nullptr) {
        for (std::size_t i = 0; i < paramKeys.size() && i < items->paramAt.size(); ++i) {
            if (items->paramAt[i] < parameters.size()) {
                paramAt.emplace(paramKeys[i], items->paramAt[i]);
            }
        }
        for (std::size_t i = 0; i < routeKeyList.size() && i < routes.size(); ++i) {
            routeAt.emplace(routeKeyList[i], i);
        }
    }
    const auto spansToRanges = [&](const std::vector<ActivitySpan>& spans) {
        std::vector<std::pair<std::size_t, std::size_t>> r;
        for (const ActivitySpan& sp : spans) {
            const auto b = binsOf(sp.from, sp.to);
            if (b.second > b.first) {
                r.push_back(b);
            }
        }
        std::sort(r.begin(), r.end());
        std::size_t kept = 0;
        for (const auto& b : r) {
            if (kept > 0 && b.first <= r[kept - 1].second) {
                r[kept - 1].second = std::max(r[kept - 1].second, b.second);
            } else {
                r[kept++] = b;
            }
        }
        r.resize(kept);
        return r;
    };

    std::vector<std::int32_t> diff(bins_ + 1);
    const auto addRanges = [&](const std::vector<std::pair<std::size_t, std::size_t>>& r) {
        for (const auto& [b0, b1] : r) {
            ++diff[b0];
            --diff[b1];
        }
    };
    // A member's ranges, or nothing for one that names nothing (listed, but deleted: kept in its group, drawn nowhere).
    const auto addMember = [&](const seq::GroupMember& m) -> bool {
        if (m.isActor()) {
            const auto at = indexOf.find(m.id);
            if (at == indexOf.end()) {
                return false;
            }
            addRanges(rangesOf(at->second));
            return true;
        }
        if (m.isParam()) {
            const auto at = paramAt.find(m.id);
            if (at == paramAt.end()) {
                return false;
            }
            addRanges(spansToRanges(parameterActivity(parameters[at->second], key.endOfPiece)));
            return true;
        }
        if (m.isRoute()) {
            const auto at = routeAt.find(m.id);
            if (at == routeAt.end()) {
                return false;
            }
            addRanges(spansToRanges(routeActivity(routes[at->second], key.endOfPiece)));
            return true;
        }
        return false;
    };
    const auto finish = [&](const std::string& id) {
        std::vector<std::uint32_t> counts(bins_);
        std::int32_t running = 0;
        for (std::size_t b = 0; b < bins_; ++b) {
            running += diff[b];
            counts[b] = static_cast<std::uint32_t>(std::max(running, 0));
        }
        lanes_.emplace(id, ActivityLane(std::move(counts)));
    };
    std::unordered_set<std::string> listed; // "<kind>:<id>" of every track the tree lists
    for (const auto& [id, group] : groups.groups) {
        std::fill(diff.begin(), diff.end(), 0);
        for (const seq::GroupMember& m : groups.tracksIn(id)) {
            addMember(m);
        }
        finish(id);
    }
    // ADR-3050: the sections' lanes, over the parameter tracks and routes no group lists.
    if (items != nullptr) {
        const auto note = [&](const std::vector<seq::GroupMember>& members) {
            for (const seq::GroupMember& m : members) {
                if (m.isParam() || m.isRoute()) {
                    listed.insert(m.kind + ":" + m.id);
                }
            }
        };
        note(groups.root);
        for (const auto& [id, group] : groups.groups) {
            note(group.children);
        }
        std::fill(diff.begin(), diff.end(), 0);
        for (const std::string& k : paramKeys) {
            if (!listed.contains("param:" + k)) {
                addMember(seq::GroupMember::param(k));
            }
        }
        finish(std::string(kSectionParams));
        std::fill(diff.begin(), diff.end(), 0);
        for (const std::string& k : routeKeyList) {
            if (!listed.contains("route:" + k)) {
                addMember(seq::GroupMember::route(k));
            }
        }
        finish(std::string(kSectionRoutes));
    }
    return true;
}

const ActivityLane* GroupActivity::lane(std::string_view group) const {
    const auto it = lanes_.find(group);
    return it == lanes_.end() ? nullptr : &it->second;
}

std::uint32_t GroupActivity::countIn(std::string_view group, double from, double to) const {
    const ActivityLane* l = lane(group);
    if (l == nullptr) {
        return 0;
    }
    const auto [b0, b1] = binsOf(from, to);
    return l->maxIn(b0, b1);
}

void activityRuns(const GroupActivity& activity, std::string_view group, double from, double span, int columns,
                  std::vector<ActivityRun>& out) {
    out.clear();
    const ActivityLane* lane = activity.lane(group);
    if (lane == nullptr || lane->peak() == 0 || columns <= 0 || span <= 0.0) {
        return;
    }
    const double perColumn = span / static_cast<double>(columns);
    for (int c = 0; c < columns; ++c) {
        const double t0 = from + perColumn * static_cast<double>(c);
        const auto [b0, b1] = activity.binsOf(t0, t0 + perColumn);
        const std::uint32_t n = lane->maxIn(b0, b1);
        if (n == 0) {
            continue;
        }
        if (!out.empty() && out.back().last == c && out.back().count == n) {
            out.back().last = c + 1;
        } else {
            out.push_back({c, c + 1, n});
        }
    }
}

} // namespace avgen::seq
