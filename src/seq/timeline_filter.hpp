#pragma once

// Finding tracks on the timeline (ADR-3000): the search and filters above the Sequence panel's track headers, and the
// `timeline.find_tracks` tool. Pure and ImGui-free.
//
// `TrackIndex` holds, for every sequence actor, the words a search can find it by: its id, the node it drives, the
// names of every group above it, and the names of its clip cues. It is rebuilt only when the sequence, the groups or
// the project revision changes (the last because the parameter timeline, which "active at the playhead" reads, has
// no revision of its own).
//
// A filter keeps a track when every word of the text is found (case ignored, anywhere in one of those names) and every
// toggle that is on holds: active at the playhead (any clip, path, key span or node parameter motion covers it), has
// a named clip in the range shown, or is selected. The rows it leaves are the kept tracks and the groups above them,
// every group open: the folded set is left as it was, so clearing the filter puts the rows back exactly.
//
// Search state is view state: it is never saved in the project.
//
// ADR-3050: parameter tracks and routes are indexed too, after the actors: a parameter track by its key, its target and
// the node it animates, a route by its key, source and target, each with the names of the groups above it. A
// parameter track is active where its value moves, a route wherever it is enabled; neither has clips.

#include "params/timeline.hpp"
#include "seq/sequence.hpp"
#include "seq/timeline_activity.hpp"
#include "seq/timeline_groups.hpp"
#include "seq/timeline_items.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::seq {

struct TrackFilter {
    std::string text;              // words, all of which must match
    bool activeAtPlayhead = false;
    bool clipsInRange = false;     // a named clip overlapping the range shown
    bool selectedOnly = false;
    [[nodiscard]] bool empty() const;
    friend bool operator==(const TrackFilter&, const TrackFilter&) = default;
};

// What the toggles are measured against.
struct FilterContext {
    double playhead = 0.0;
    double rangeFrom = 0.0;
    double rangeTo = 0.0;
    std::span<const std::string> selected; // track ids (actor ids, parameter track and route keys)
};

class TrackIndex {
public:
    struct Key {
        std::uint64_t sequence = 0; // `Engine::sequenceRevision`
        std::uint64_t groups = 0;   // `Engine::timelineGroupsRevision`
        std::uint64_t project = 0;  // `Engine::revisions().project`
        std::size_t actors = 0;
        std::string firstActor;
        std::string lastActor;
        double endOfPiece = 0.0;
        friend bool operator==(const Key&, const Key&) = default;
    };

    struct Entry {
        std::string id;
        std::string node;
        std::vector<std::string> groups; // the names of the groups above it, outermost first
        std::vector<std::string> clips;  // its named clip cues' names, each once
        std::vector<ActivitySpan> active;    // when it is active (clips, path, keys, its node's parameter motion)
        std::vector<ActivitySpan> clipSpans; // its named clips' spans
        std::string words;                   // every name above, lower case, one per line
    };

    // Rebuilds when the key changed; says whether it did. With `items` (ADR-3050) the parameter tracks and routes it
    // names follow the actors, in its order, so the entries line up with `TrackIds`.
    bool refresh(const Key& key, std::span<const Actor> actors, const TimelineGroups& groups,
                 std::span<const params::Track> parameters = {}, const TimelineItemsView* items = nullptr);
    [[nodiscard]] bool current(const Key& key) const { return valid_ && key == key_; }
    void invalidate() { valid_ = false; }
    [[nodiscard]] std::uint64_t builds() const { return builds_; }
    [[nodiscard]] const std::vector<Entry>& entries() const { return entries_; }

    // Which tracks the filter keeps, by `GroupRow::trackSlot` (actors, then parameter tracks, then routes, when the
    // index holds them). An empty filter keeps them all.
    [[nodiscard]] std::vector<char> match(const TrackFilter& filter, const FilterContext& context) const;

private:
    bool valid_ = false;
    Key key_;
    std::uint64_t builds_ = 0;
    std::vector<Entry> entries_;
};

// The rows a filter leaves: kept tracks and every group or section above one, all open, in tree order. A group's
// `trackCount` is how many kept tracks are below it. `keep` is by `GroupRow::trackSlot` (as `TrackIndex::match` gives
// it).
[[nodiscard]] std::vector<GroupRow> filteredGroupRows(const TimelineGroups& groups, const TrackIds& tracks,
                                                      std::span<const char> keep);

} // namespace avgen::seq
