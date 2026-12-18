// The Sequence panel's track rows (ADR-2900): the cache, the selection a drag carries, and where a drop lands.

#include "ui/timeline_rows.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace avgen;
using seq::GroupMember;
using seq::GroupSlot;

namespace {

const std::vector<std::string> kActors{"a0", "a1", "a2", "a3", "a4"};
GroupMember A(const char* id) { return GroupMember::actor(id); }
GroupMember G(const char* id) { return GroupMember::group(id); }

// Rows: 0 Characters, 1 Main, 2 a0, 3 a1, 4 Background, 5 a2, 6 a3, 7 a4.
seq::TimelineGroups example() {
    seq::TimelineGroups g;
    g = *seq::createGroup(g, kActors, "c1", "Characters", {"", 0});
    g = *seq::createGroup(g, kActors, "c2", "Main", {"c1", 0}, std::vector{A("a0"), A("a1")});
    g = *seq::createGroup(g, kActors, "c3", "Background", {"c1", 1}, std::vector{A("a2")});
    return g;
}

ui::TrackRows rowsOf(const seq::TimelineGroups& g, std::vector<std::string> collapsed = {}) {
    ui::TrackRows rows;
    rows.refresh({}, g, kActors, collapsed);
    return rows;
}

} // namespace

TEST_CASE("the row cache rebuilds only when an input changed", "[timeline-groups][timeline-rows]") {
    const seq::TimelineGroups g = example();
    ui::TrackRows rows;
    ui::TrackRows::Key key{1, 1, 0, kActors.size(), "a0", "a4"};
    CHECK(rows.refresh(key, g, kActors, {}));
    CHECK_FALSE(rows.refresh(key, g, kActors, {}));
    CHECK(rows.size() == 8);
    CHECK(rows.rowOfActor(2) == 5);
    CHECK(rows.rowOf(G("c3")) == 4);
    key.collapsed = 1;
    const std::vector<std::string> folded{"c2"};
    CHECK(rows.refresh(key, g, kActors, folded));
    CHECK(rows.size() == 6);
    CHECK(rows.rowOfActor(0) == -1); // folded away
}

TEST_CASE("a selection drags its topmost members, in row order", "[timeline-groups][timeline-rows]") {
    const seq::TimelineGroups g = example();
    const auto rows = rowsOf(g);
    // a0 is inside the selected Main: it moves with it, not on its own.
    const std::vector<GroupMember> picked{A("a3"), A("a0"), G("c2")};
    CHECK(ui::selectedMembers(rows.rows(), g, picked) == std::vector<GroupMember>{G("c2"), A("a3")});
}

TEST_CASE("where a drop of rows lands", "[timeline-groups][timeline-rows]") {
    const seq::TimelineGroups g = example();
    const auto rows = rowsOf(g);
    const std::vector<GroupMember> a4{A("a4")};

    SECTION("a track row's halves are before and after it") {
        auto d = ui::rowDrop(rows.rows(), g, a4, 3, 0.2f); // a1, in Main at 1
        CHECK(d.valid);
        CHECK(d.slot == GroupSlot{"c2", 1});
        CHECK(d.lineAfter == 2);
        CHECK(d.depth == 2);
        d = ui::rowDrop(rows.rows(), g, a4, 3, 0.8f);
        CHECK(d.slot == GroupSlot{"c2", 2});
        CHECK(d.lineAfter == 3);
    }
    SECTION("a group header: before, inside at the end, inside first") {
        auto d = ui::rowDrop(rows.rows(), g, a4, 4, 0.1f); // Background, in Characters at 1
        CHECK(d.slot == GroupSlot{"c1", 1});
        CHECK(d.into == -1);
        d = ui::rowDrop(rows.rows(), g, a4, 4, 0.5f);
        CHECK(d.slot == GroupSlot{"c3", 1});
        CHECK(d.into == 4);
        d = ui::rowDrop(rows.rows(), g, a4, 4, 0.9f); // open, showing a2: first inside
        CHECK(d.slot == GroupSlot{"c3", 0});
        CHECK(d.depth == 2);
    }
    SECTION("the bottom of a folded group is after it") {
        const auto folded = rowsOf(g, {"c3"});
        const auto d = ui::rowDrop(folded.rows(), g, a4, 4, 0.9f);
        CHECK(d.slot == GroupSlot{"c1", 2});
        CHECK(d.lineAfter == 4);
    }
    SECTION("below the last row is the end of the top level") {
        const auto d = ui::rowDrop(rows.rows(), g, std::vector{A("a0")}, static_cast<int>(rows.size()), 0.0f);
        CHECK(d.valid);
        CHECK(d.slot.group.empty());
        const auto moved = seq::moveMembers(g, kActors, std::vector{A("a0")}, d.slot);
        REQUIRE(moved.has_value());
        CHECK(seq::groupRows(*moved, kActors, {}).back().id == "a0");
    }
    SECTION("a group cannot be dropped inside itself or its children") {
        const std::vector<GroupMember> characters{G("c1")};
        CHECK_FALSE(ui::rowDrop(rows.rows(), g, characters, 0, 0.5f).valid); // itself
        CHECK_FALSE(ui::rowDrop(rows.rows(), g, characters, 4, 0.5f).valid); // its child
        CHECK_FALSE(ui::rowDrop(rows.rows(), g, characters, 5, 0.2f).valid); // a track inside it
        CHECK(ui::rowDrop(rows.rows(), g, characters, 6, 0.8f).valid);       // a3, outside it
        const std::vector<GroupMember> main{G("c2")};
        CHECK_FALSE(ui::rowDrop(rows.rows(), g, main, 2, 0.8f).valid);
        CHECK(ui::rowDrop(rows.rows(), g, main, 4, 0.5f).valid); // into its sibling
    }
    SECTION("every valid drop is a move the model accepts") {
        for (int row = 0; row <= static_cast<int>(rows.size()); ++row) {
            for (const float f : {0.1f, 0.5f, 0.9f}) {
                for (const auto& dragged : {std::vector{A("a4")}, std::vector{G("c3")}, std::vector{A("a0"), A("a3")}}) {
                    const auto d = ui::rowDrop(rows.rows(), g, dragged, row, f);
                    if (d.valid) {
                        INFO("row " << row << " f " << f << " into " << d.slot.group << "@" << d.slot.index);
                        CHECK(seq::moveMembers(g, kActors, dragged, d.slot).has_value());
                    }
                }
            }
        }
    }
}
