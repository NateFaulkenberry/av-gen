#include "ui/timeline_rows.hpp"

#include <algorithm>
#include <limits>

namespace avgen::ui {

bool TrackRows::refresh(const Key& key, const seq::TimelineGroups& groups, const seq::TrackIds& tracks,
                        std::span<const std::string> collapsed, std::span<const std::string> open) {
    if (valid_ && key == key_) {
        return false;
    }
    rows_ = seq::groupRows(groups, tracks, collapsed, open);
    actorRow_.assign(tracks.actors.size(), -1);
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        const seq::GroupRow& r = rows_[i];
        if (r.kind == seq::GroupRow::Kind::Actor && r.actorIndex >= 0 &&
            static_cast<std::size_t>(r.actorIndex) < actorRow_.size()) {
            actorRow_[static_cast<std::size_t>(r.actorIndex)] = static_cast<int>(i);
        }
    }
    key_ = key;
    valid_ = true;
    ++builds_;
    return true;
}

void TrackRows::assign(const Key& key, std::vector<seq::GroupRow> rows, std::size_t actors) {
    rows_ = std::move(rows);
    actorRow_.assign(actors, -1);
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        const seq::GroupRow& r = rows_[i];
        if (r.kind == seq::GroupRow::Kind::Actor && r.actorIndex >= 0 && static_cast<std::size_t>(r.actorIndex) < actors) {
            actorRow_[static_cast<std::size_t>(r.actorIndex)] = static_cast<int>(i);
        }
    }
    key_ = key;
    valid_ = true;
    ++builds_;
}

int TrackRows::rowOfActor(int actorIndex) const {
    if (actorIndex < 0 || static_cast<std::size_t>(actorIndex) >= actorRow_.size()) {
        return -1;
    }
    return actorRow_[static_cast<std::size_t>(actorIndex)];
}

int TrackRows::rowOf(const seq::GroupMember& member) const {
    if (member.isParam() || member.isRoute() || member.kind == "section") {
        for (std::size_t i = 0; i < rows_.size(); ++i) {
            if (memberOf(rows_[i]) == member) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }
    if (member.isActor()) {
        for (std::size_t i = 0; i < rows_.size(); ++i) {
            if (rows_[i].kind == seq::GroupRow::Kind::Actor && rows_[i].id == member.id) {
                return static_cast<int>(i);
            }
        }
    } else if (member.isGroup()) {
        for (std::size_t i = 0; i < rows_.size(); ++i) {
            if (rows_[i].kind == seq::GroupRow::Kind::Group && rows_[i].id == member.id) {
                return static_cast<int>(i);
            }
        }
    }
    return -1;
}

seq::GroupMember memberOf(const seq::GroupRow& row) {
    switch (row.kind) {
    case seq::GroupRow::Kind::Group:
        return seq::GroupMember::group(row.id);
    case seq::GroupRow::Kind::Param:
        return seq::GroupMember::param(row.id);
    case seq::GroupRow::Kind::Route:
        return seq::GroupMember::route(row.id);
    case seq::GroupRow::Kind::Section:
        return seq::GroupMember{"section", row.id};
    case seq::GroupRow::Kind::Actor:
        break;
    }
    return seq::GroupMember::actor(row.id);
}

namespace {

// True when a row sits inside group `g` (at any depth).
bool rowWithin(const seq::GroupRow& row, const seq::TimelineGroups& groups, const std::string& g) {
    return !row.parent.empty() && groups.isWithin(row.parent, g);
}

} // namespace

std::vector<seq::GroupMember> selectedMembers(std::span<const seq::GroupRow> rows, const seq::TimelineGroups& groups,
                                              std::span<const seq::GroupMember> selected) {
    std::vector<std::string> selectedGroups;
    for (const seq::GroupMember& m : selected) {
        if (m.isGroup()) {
            selectedGroups.push_back(m.id);
        }
    }
    std::vector<seq::GroupMember> out;
    for (const seq::GroupRow& r : rows) {
        const seq::GroupMember m = memberOf(r);
        if (std::find(selected.begin(), selected.end(), m) == selected.end()) {
            continue;
        }
        const bool inside = std::any_of(selectedGroups.begin(), selectedGroups.end(),
                                        [&](const std::string& g) { return rowWithin(r, groups, g); });
        if (!inside) {
            out.push_back(m);
        }
    }
    return out;
}

RowDrop rowDrop(std::span<const seq::GroupRow> rows, const seq::TimelineGroups& groups,
                std::span<const seq::GroupMember> dragged, int row, float fraction) {
    RowDrop drop;
    if (dragged.empty() || row < 0) {
        return drop;
    }
    if (static_cast<std::size_t>(row) >= rows.size()) {
        // Below the last row: the end of the top level.
        drop.slot = seq::GroupSlot{"", std::numeric_limits<std::size_t>::max()};
        drop.lineAfter = static_cast<int>(rows.size()) - 1;
        drop.depth = 0;
    } else {
        const seq::GroupRow& r = rows[static_cast<std::size_t>(row)];
        if (r.kind == seq::GroupRow::Kind::Section || r.parent.starts_with('@')) {
            return drop; // ADR-3050: a section is not a place to put rows
        }
        const seq::GroupMember self = memberOf(r);
        // Over one of the rows being dragged, or inside a group being dragged: nowhere to go.
        for (const seq::GroupMember& m : dragged) {
            if (m == self || (m.isGroup() && rowWithin(r, groups, m.id))) {
                return drop;
            }
        }
        const bool isGroup = r.kind == seq::GroupRow::Kind::Group;
        const auto before = [&] {
            drop.slot = seq::GroupSlot{r.parent, r.indexInParent};
            drop.lineAfter = row - 1;
            drop.depth = r.depth;
        };
        const auto after = [&] {
            drop.slot = seq::GroupSlot{r.parent, r.indexInParent + 1};
            drop.lineAfter = row;
            drop.depth = r.depth;
        };
        if (!isGroup) {
            fraction < 0.5f ? before() : after();
        } else if (fraction < 0.25f) {
            before();
        } else if (fraction <= 0.75f) {
            const auto* children = groups.children(r.id);
            drop.slot = seq::GroupSlot{r.id, children != nullptr ? children->size() : 0};
            drop.into = row;
            drop.lineAfter = row;
            drop.depth = r.depth + 1;
        } else {
            const bool showsChildren = !r.collapsed && static_cast<std::size_t>(row) + 1 < rows.size() &&
                                       rows[static_cast<std::size_t>(row) + 1].parent == r.id;
            if (showsChildren) {
                drop.slot = seq::GroupSlot{r.id, 0};
                drop.lineAfter = row;
                drop.depth = r.depth + 1;
            } else {
                after();
            }
        }
    }
    // A group cannot go inside itself or anything in it.
    for (const seq::GroupMember& m : dragged) {
        if (m.isGroup() && !drop.slot.group.empty() && groups.isWithin(drop.slot.group, m.id)) {
            return RowDrop{};
        }
    }
    drop.valid = true;
    return drop;
}

} // namespace avgen::ui
