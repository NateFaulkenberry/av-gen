#pragma once

// The Sequence panel's track rows (ADR-2900, ADR-2901): what is drawn down the track area, and what a drag of rows
// means where it is let go. ImGui-free, so the drawing and the hit test read one answer and a test can check it.
//
// The rows are `seq::groupRows` -- groups and actors in tree order, a collapsed group's children left out -- kept
// between frames and rebuilt only when the sequence, the groups or the collapsed set changes.

#include "seq/timeline_groups.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace avgen::ui {

// The rows, cached. `refresh` rebuilds them when any input changed and says whether it did.
class TrackRows {
public:
    struct Key {
        std::uint64_t sequence = 0;  // `Engine::sequenceRevision`
        std::uint64_t groups = 0;    // `Engine::timelineGroupsRevision`
        std::uint64_t collapsed = 0; // `Engine::timelineCollapsedRevision`
        std::size_t actors = 0;      // actors can be added in place, without a new revision
        std::string firstActor;
        std::string lastActor;
        std::uint64_t filter = 0; // ADR-3000: the panel's count of changes to what its filter keeps
        std::uint64_t view = 0;   // ADR-3012: `Engine::timelineViewRevision` (the flat view, the open sections)
        std::uint64_t items = 0;  // ADR-3050: the panel's count of changes to the parameter track and route keys
        friend bool operator==(const Key&, const Key&) = default;
    };

    bool refresh(const Key& key, const seq::TimelineGroups& groups, const seq::TrackIds& tracks,
                 std::span<const std::string> collapsed, std::span<const std::string> open = {});
    // ADR-3000: rows computed elsewhere (a filter's), cached under `key` like the tree's own.
    void assign(const Key& key, std::vector<seq::GroupRow> rows, std::size_t actors);
    void invalidate() { valid_ = false; }
    [[nodiscard]] bool current(const Key& key) const { return valid_ && key == key_; }
    // How many times the rows were built.
    [[nodiscard]] std::uint64_t builds() const { return builds_; }

    [[nodiscard]] const std::vector<seq::GroupRow>& rows() const { return rows_; }
    [[nodiscard]] std::size_t size() const { return rows_.size(); }
    [[nodiscard]] const seq::GroupRow& operator[](std::size_t i) const { return rows_[i]; }
    // The row that shows actor `actorIndex`, or -1 when it is folded away (or there is no such actor).
    [[nodiscard]] int rowOfActor(int actorIndex) const;
    // The row of a member, or -1.
    [[nodiscard]] int rowOf(const seq::GroupMember& member) const;

private:
    bool valid_ = false;
    std::uint64_t builds_ = 0;
    Key key_;
    std::vector<seq::GroupRow> rows_;
    std::vector<int> actorRow_; // by actor index
};

// The member a row stands for. A section row (ADR-3050) stands for no member: its kind is "section".
[[nodiscard]] seq::GroupMember memberOf(const seq::GroupRow& row);

// A group's colour (0xRRGGBB, the person's choice) as a draw list wants it: opaque, 0xAABBGGRR.
[[nodiscard]] constexpr std::uint32_t groupColourAbgr(std::uint32_t rgb) {
    return 0xFF000000u | ((rgb & 0xFFu) << 16) | (rgb & 0xFF00u) | ((rgb >> 16) & 0xFFu);
}

// The members a set of selected rows stands for, top to bottom, leaving out any row inside a selected group (it
// moves with its group).
[[nodiscard]] std::vector<seq::GroupMember> selectedMembers(std::span<const seq::GroupRow> rows,
                                                            const seq::TimelineGroups& groups,
                                                            std::span<const seq::GroupMember> selected);

// Where a drag of rows lands.
struct RowDrop {
    bool valid = false;
    seq::GroupSlot slot;
    // The insertion line is drawn under row `lineAfter` (-1: above the first row), indented to `depth`; or, when
    // `into` is a row, that group header is lit instead (the rows go inside it, at the end).
    int lineAfter = -1;
    int depth = 0;
    int into = -1;
    friend bool operator==(const RowDrop&, const RowDrop&) = default;
};

// The drop for a pointer over row `row` at `fraction` of the way down it (0 its top, 1 the next row's top); `row` may
// be `rows.size()` for below the last row. On a track row the upper half is "before" and the lower "after". On a
// group header the top quarter is "before", the middle "inside, at the end", and the bottom quarter "after" -- or
// "inside, first" when the group is open and shows its children, since that is where the line is drawn.
// Invalid: dropping a group inside itself or anything in it, dropping rows on themselves, and (ADR-3050) dropping on a
// section header or among the rows of a section: a section is where ungrouped rows are shown, not a place to put one.
[[nodiscard]] RowDrop rowDrop(std::span<const seq::GroupRow> rows, const seq::TimelineGroups& groups,
                              std::span<const seq::GroupMember> dragged, int row, float fraction);

} // namespace avgen::ui
