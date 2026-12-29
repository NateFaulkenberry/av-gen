#include "analysis/response_feed.hpp"

#include <algorithm>

namespace avgen::analysis {

ResponseFeed ResponseFeed::fromCausal(const CausalOnsets& c) {
    ResponseFeed f;
    f.valid = c.valid;
    for (std::size_t k = 0; k < kHitClassCount; ++k) {
        f.hit[k] = c.valid && c.hit[k]; // a hit needs the frame it was decided on
    }
    f.strength = c.strength;
    f.onsetRatio = c.ratio[static_cast<std::size_t>(HitClass::Onset)];
    f.levelDb = c.levelDb;
    f.bassDb = c.bassDb;
    f.midDb = c.midDb;   // ADR-1723
    f.highDb = c.highDb;
    f.onsetRegister = c.onsetRegister; // ADR-1604
    return f;
}

ResponseFeed ResponseFeed::inactive() {
    ResponseFeed f;
    f.valid = true;
    return f;
}

bool FeedRouting::any() const {
    return levels >= 0 || std::any_of(hit.begin(), hit.end(), [](int s) { return s != -1; });
}

ResponseFeed FeedFolder::fold(std::span<const TimedFeed> hops, double to, bool active) {
    ResponseFeed out;
    for (const TimedFeed& h : hops) {
        if (!h.feed.valid) {
            continue;
        }
        for (std::size_t k = 0; k < kHitClassCount; ++k) {
            if (!h.feed.hit[k]) {
                continue;
            }
            // The strongest event in the window.
            if (k == static_cast<std::size_t>(HitClass::Onset) && h.feed.strength[k] >= out.strength[k]) {
                out.onsetRegister = h.feed.onsetRegister; // ADR-1604: the strongest onset's register
            }
            out.strength[k] = std::max(out.strength[k], h.feed.strength[k]);
            out.hit[k] = true;
        }
        newest_ = h;
        have_ = true;
    }
    if (!active || !have_ || to - newest_.seconds > kStaleSeconds) {
        return ResponseFeed::inactive();
    }
    out.valid = true;
    out.onsetRatio = newest_.feed.onsetRatio;
    out.levelDb = newest_.feed.levelDb;
    out.bassDb = newest_.feed.bassDb;
    out.midDb = newest_.feed.midDb;   // ADR-1723
    out.highDb = newest_.feed.highDb;
    return out;
}

ResponseFeed mergeFeeds(const ResponseFeed& mix, std::span<const ResponseFeed> sources, const FeedRouting& routing) {
    ResponseFeed out = mix;
    const auto source = [&](int i) -> const ResponseFeed* {
        return i >= 0 && static_cast<std::size_t>(i) < sources.size() ? &sources[static_cast<std::size_t>(i)] : nullptr;
    };
    if (const ResponseFeed* s = source(routing.levels)) {
        out.valid = s->valid;
        out.onsetRatio = s->onsetRatio;
        out.levelDb = s->levelDb;
        out.bassDb = s->bassDb;
        out.midDb = s->midDb;   // ADR-1723
        out.highDb = s->highDb;
    }
    for (std::size_t k = 0; k < kHitClassCount; ++k) {
        if (const ResponseFeed* s = source(routing.hit[k])) {
            out.hit[k] = s->valid && s->hit[k];
            out.strength[k] = s->strength[k];
            if (k == static_cast<std::size_t>(HitClass::Onset)) {
                out.onsetRegister = s->onsetRegister; // ADR-1604: the onset's register comes with it
            }
        } else if (routing.hit[k] == FeedRouting::kElsewhere) {
            out.hit[k] = false;
            out.strength[k] = 0.0f;
        }
    }
    return out;
}

} // namespace avgen::analysis
