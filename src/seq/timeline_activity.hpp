#pragma once

// What a folded group's row shows on the time axis (ADR-2970): where the tracks inside it are doing something, and how
// many of them. ImGui-free, so the drawing, the hover count and the click read one answer and a test can check it.
//
// Activity is what the strip itself shows of an actor plus the motion it is given anywhere (owner, 2026-12-18):
//   - a clip cue's span (a named clip, from its time to the next cue or the end of the piece: the drawn block);
//   - the actor's path, from its start to its end, when it is on;
//   - its keys, from the first to the last, when there are two or more at different times;
//   - the parameter timeline's tracks on the actor's node (`nodes/<node>/...`, its children's included): wherever the
//     value moves, from a key to the next one that differs from it. Neon Dreams' walkers move this way.
//
// The piece is cut into a power of two of equal bins. Each group gets the number of its tracks (nested groups
// included, each track once however many of its spans touch the bin) active in every bin, and a max pyramid over the
// bins, so the largest count under one pixel is a handful of lookups at any zoom. Everything is built at once and kept
// until the sequence, the groups, the project (any authored edit: the parameter timeline has no revision of its own) or
// the length of the piece changes: a frame that changes none of them builds nothing.

#include "params/timeline.hpp"
#include "seq/sequence.hpp"
#include "seq/timeline_groups.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::seq {

struct ActivitySpan {
    double from = 0.0; // seconds
    double to = 0.0;
    friend bool operator==(const ActivitySpan&, const ActivitySpan&) = default;
};

// ADR-3050: what the timeline needs of a modulation route: the seq layer does not see the modulator.
struct RouteInfo {
    std::string source;
    std::string target;
    int component = -1;
    float amount = 1.0f;
    bool enabled = true;
    friend bool operator==(const RouteInfo&, const RouteInfo&) = default;
};

// ADR-3050: the parameter tracks and routes that are rows of their own, as the lanes and the search read them: which of
// the timeline's tracks (`paramAt`, indices into the parameters passed beside it; the tracks a sequence bakes for its
// actors are not rows, their actors are), each one's key, and the authored routes with theirs. Views: the caller owns
// the lists (`app::TimelineItems`).
struct TimelineItemsView {
    std::span<const std::size_t> paramAt;
    std::span<const std::string> paramKeys;
    std::span<const RouteInfo> routes;
    std::span<const std::string> routeKeys;
};

// The spans in which an actor is active, in no particular order and possibly overlapping. `endOfPiece` closes the
// last clip cue.
[[nodiscard]] std::vector<ActivitySpan> actorActivity(const seq::Actor& actor, double endOfPiece);

// The spans in which a parameter track's value moves: from each key to the next where any keyed component differs,
// runs merged. A disabled track has none. A looping track whose value moves is active from its first key to
// `endOfPiece`. A track timed in beats is not counted (the bins are seconds and the tempo map is not here).
[[nodiscard]] std::vector<ActivitySpan> parameterActivity(const params::Track& track, double endOfPiece);

// The composition node a parameter path animates (`nodes/<node>/...` gives `<node>`), or "" for any other path.
[[nodiscard]] std::string_view parameterNode(std::string_view target);

// One group's counts per bin, and the max pyramid over them.
class ActivityLane {
public:
    // Built from per-bin counts; `bins.size()` is a power of two.
    explicit ActivityLane(std::vector<std::uint32_t> bins = {});

    [[nodiscard]] std::size_t bins() const { return levels_.empty() ? 0 : levels_.front().size(); }
    [[nodiscard]] std::uint32_t bin(std::size_t i) const { return levels_.front()[i]; }
    // The largest count of bins [b0, b1) (clamped to the lane; 0 for an empty range).
    [[nodiscard]] std::uint32_t maxIn(std::size_t b0, std::size_t b1) const;
    // The largest count anywhere.
    [[nodiscard]] std::uint32_t peak() const { return levels_.empty() ? 0 : levels_.back().front(); }
    // How many levels the pyramid has (bins, bins/2, ..., 1).
    [[nodiscard]] std::size_t levels() const { return levels_.size(); }

private:
    std::vector<std::vector<std::uint32_t>> levels_; // [0] the bins, each next one the max of pairs, the last one entry
};

// Every group's lane, cached.
class GroupActivity {
public:
    struct Key {
        std::uint64_t sequence = 0; // `Engine::sequenceRevision`
        std::uint64_t groups = 0;   // `Engine::timelineGroupsRevision`
        std::uint64_t project = 0;  // `Engine::revisions().project`: every authored edit, the parameter timeline's too
        std::size_t actors = 0;     // actors can be added in place, without a new revision
        std::string firstActor;
        std::string lastActor;
        double duration = 0.0;      // the strip's length: what the bins cover
        double endOfPiece = 0.0;    // where the last clip cue ends
        friend bool operator==(const Key&, const Key&) = default;
    };

    // Rebuilds every lane when the key changed (or nothing was built yet); says whether it did. With `items`
    // (ADR-3050) the parameter tracks and routes it names are tracks of their own: a group counts those it lists, and
    // the sections `kSectionParams` and `kSectionRoutes` get lanes over the ones no group lists.
    bool refresh(const Key& key, std::span<const seq::Actor> actors, const seq::TimelineGroups& groups,
                 std::span<const params::Track> parameters = {}, const TimelineItemsView* items = nullptr);
    void invalidate() { valid_ = false; }
    [[nodiscard]] bool current(const Key& key) const { return valid_ && key == key_; }

    // How many times the lanes were built (a frame that changed nothing adds none).
    [[nodiscard]] std::uint64_t builds() const { return builds_; }

    // A group's lane, or null for a group it does not know.
    [[nodiscard]] const ActivityLane* lane(std::string_view group) const;
    [[nodiscard]] std::size_t bins() const { return bins_; }
    [[nodiscard]] double duration() const { return key_.duration; }
    // The bins [b0, b1) that seconds [from, to) touch, at least one; clamped to the lanes.
    [[nodiscard]] std::pair<std::size_t, std::size_t> binsOf(double from, double to) const;
    // The largest count of a group's tracks active anywhere in [from, to) (one pixel's worth of time); 0 for an unknown
    // group.
    [[nodiscard]] std::uint32_t countIn(std::string_view group, double from, double to) const;

private:
    bool valid_ = false;
    Key key_;
    std::uint64_t builds_ = 0;
    std::size_t bins_ = 0;
    std::map<std::string, ActivityLane, std::less<>> lanes_;
};

// How many bins a piece of `duration` seconds is cut into: about eight a second, a power of two from 64 to 4096.
[[nodiscard]] std::size_t activityBinsFor(double duration);

// A run of pixel columns with the same count, for drawing: columns [first, last) of a lane `columns` wide covering
// seconds [from, from + span).
struct ActivityRun {
    int first = 0;
    int last = 0;
    std::uint32_t count = 0;
    friend bool operator==(const ActivityRun&, const ActivityRun&) = default;
};
// The runs of columns where the group has activity (count > 0), left to right, into `out` (cleared first; its capacity
// is kept, so a frame allocates nothing).
void activityRuns(const GroupActivity& activity, std::string_view group, double from, double span, int columns,
                  std::vector<ActivityRun>& out);

} // namespace avgen::seq
