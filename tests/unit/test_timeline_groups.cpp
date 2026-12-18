// The timeline's track groups (ADR-2900): the pure model behind the project's `timelineGroups` block.

#include "seq/timeline_groups.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::seq;
using nlohmann::json;

namespace {

const std::vector<std::string> kActors{"a0", "a1", "a2", "a3", "a4"};

GroupMember A(const char* id) { return GroupMember::actor(id); }
GroupMember G(const char* id) { return GroupMember::group(id); }

TimelineGroups must(Result<TimelineGroups> r) {
    INFO((r ? std::string() : r.error().message));
    REQUIRE(r.has_value());
    REQUIRE(r->validate().has_value());
    return std::move(*r);
}

std::vector<std::string> rowIds(const std::vector<GroupRow>& rows) {
    std::vector<std::string> out;
    for (const GroupRow& r : rows) {
        out.push_back((r.kind == GroupRow::Kind::Group ? "g:" : "") + r.id + "@" + std::to_string(r.depth));
    }
    return out;
}

// Characters > { Main > a0, a1 ; Background > a2 } ; then a3, a4 unlisted.
TimelineGroups example() {
    TimelineGroups g;
    g = must(createGroup(g, kActors, "c0000001", "Characters", {"", 0}));
    g = must(createGroup(g, kActors, "c0000002", "Main", {"c0000001", 0}, std::vector{A("a0"), A("a1")}));
    g = must(createGroup(g, kActors, "c0000003", "Background", {"c0000001", 1}, std::vector{A("a2")}));
    return g;
}

} // namespace

TEST_CASE("an empty organisation draws every actor at the top level, in sequence order", "[timeline-groups]") {
    const TimelineGroups none;
    CHECK(none.empty());
    CHECK(rowIds(groupRows(none, kActors, {})) == std::vector<std::string>{"a0@0", "a1@0", "a2@0", "a3@0", "a4@0"});
    CHECK(groupRows(none, kActors, {})[3].actorIndex == 3);
}

TEST_CASE("groups nest to any depth and draw in tree order", "[timeline-groups]") {
    const TimelineGroups g = example();
    CHECK(rowIds(groupRows(g, kActors, {})) ==
          std::vector<std::string>{"g:c0000001@0", "g:c0000002@1", "a0@2", "a1@2", "g:c0000003@1", "a2@2", "a3@0", "a4@0"});
    const auto rows = groupRows(g, kActors, {});
    CHECK(rows[0].trackCount == 3);
    CHECK(rows[1].trackCount == 2);
    CHECK(rows[2].parent == "c0000002");
    CHECK(rows[2].actorIndex == 0);

    // Five levels deep.
    TimelineGroups deep;
    std::string parent;
    for (int i = 0; i < 6; ++i) {
        const std::string id = "d000000" + std::to_string(i);
        deep = must(createGroup(deep, kActors, id, "L" + std::to_string(i), {parent, 0}));
        parent = id;
    }
    deep = must(moveMembers(deep, kActors, std::vector{A("a4")}, {parent, 0}));
    const auto deepRows = groupRows(deep, kActors, {});
    CHECK(deepRows[6].id == "a4");
    CHECK(deepRows[6].depth == 6);
}

TEST_CASE("a collapsed group hides its descendants and keeps its count", "[timeline-groups]") {
    const TimelineGroups g = example();
    const std::vector<std::string> collapsed{"c0000002"};
    const auto rows = groupRows(g, kActors, collapsed);
    CHECK(rowIds(rows) == std::vector<std::string>{"g:c0000001@0", "g:c0000002@1", "g:c0000003@1", "a2@2", "a3@0", "a4@0"});
    CHECK(rows[1].collapsed);
    CHECK(rows[1].trackCount == 2);
    const std::vector<std::string> outer{"c0000001"};
    CHECK(rowIds(groupRows(g, kActors, outer)) == std::vector<std::string>{"g:c0000001@0", "a3@0", "a4@0"});
}

TEST_CASE("create a group from the selected tracks", "[timeline-groups]") {
    TimelineGroups g = must(createGroup({}, kActors, "e0000001", "Aliens", {"", 0}, std::vector{A("a3"), A("a1")}));
    // The group is placed where asked; the taken tracks keep the order given; the rest stay unlisted after it.
    CHECK(rowIds(groupRows(g, kActors, {})) == std::vector<std::string>{"g:e0000001@0", "a3@1", "a1@1", "a0@0", "a2@0", "a4@0"});
    // An id in use, an empty name, an unknown parent and an unknown track are refused.
    CHECK_FALSE(createGroup(g, kActors, "e0000001", "Again", {"", 0}).has_value());
    CHECK_FALSE(createGroup(g, kActors, "e0000002", "", {"", 0}).has_value());
    CHECK_FALSE(createGroup(g, kActors, "e0000002", "X", {"nope", 0}).has_value());
    CHECK_FALSE(createGroup(g, kActors, "e0000002", "X", {"", 0}, std::vector{A("ghost")}).has_value());
}

TEST_CASE("rename keeps the id and everything that refers to it", "[timeline-groups]") {
    TimelineGroups g = example();
    const auto before = groupRows(g, kActors, {});
    g = must(renameGroup(g, "c0000002", "Heroes"));
    CHECK(g.find("c0000002")->name == "Heroes");
    CHECK(groupRows(g, kActors, {}) == before); // rows carry ids, not names
    CHECK_FALSE(renameGroup(g, "c0000002", "").has_value());
    CHECK_FALSE(renameGroup(g, "missing", "X").has_value());
}

TEST_CASE("deleting a group keeps its tracks and puts its children where it was", "[timeline-groups]") {
    TimelineGroups g = example();
    g = must(deleteGroup(g, "c0000002")); // Main: a0, a1 move up into Characters, before Background
    CHECK(rowIds(groupRows(g, kActors, {})) ==
          std::vector<std::string>{"g:c0000001@0", "a0@1", "a1@1", "g:c0000003@1", "a2@2", "a3@0", "a4@0"});
    g = must(deleteGroup(g, "c0000001"));
    CHECK(rowIds(groupRows(g, kActors, {})) ==
          std::vector<std::string>{"a0@0", "a1@0", "g:c0000003@0", "a2@1", "a3@0", "a4@0"});
    g = must(deleteGroup(g, "c0000003"));
    CHECK(rowIds(groupRows(g, kActors, {})).size() == 5);
    CHECK_FALSE(deleteGroup(g, "c0000003").has_value());
}

TEST_CASE("moving tracks and groups: into, between, out, and refused moves", "[timeline-groups]") {
    TimelineGroups g = example();
    // An unlisted track into a group, at the front.
    g = must(moveMembers(g, kActors, std::vector{A("a4")}, {"c0000003", 0}));
    CHECK(g.find("c0000003")->children == std::vector{A("a4"), A("a2")});
    // A track between groups.
    g = must(moveMembers(g, kActors, std::vector{A("a0")}, {"c0000003", 2}));
    CHECK(g.find("c0000002")->children == std::vector{A("a1")});
    CHECK(g.find("c0000003")->children == std::vector{A("a4"), A("a2"), A("a0")});
    // Out of a group to the top level, after Characters.
    g = must(moveMembers(g, kActors, std::vector{A("a2")}, {"", 1}));
    CHECK(g.root == std::vector{G("c0000001"), A("a2")});
    // Reorder within one container: the index is the position before the move.
    g = must(moveMembers(g, kActors, std::vector{A("a4")}, {"c0000003", 2}));
    CHECK(g.find("c0000003")->children == std::vector{A("a0"), A("a4")});
    // A group moves with everything in it.
    g = must(moveMembers(g, kActors, std::vector{G("c0000003")}, {"", 0}));
    CHECK(g.root == std::vector{G("c0000003"), G("c0000001"), A("a2")});
    CHECK(g.find("c0000003")->children == std::vector{A("a0"), A("a4")});
    // A group cannot go inside itself or its descendants.
    CHECK_FALSE(moveMembers(g, kActors, std::vector{G("c0000001")}, {"c0000001", 0}).has_value());
    CHECK_FALSE(moveMembers(g, kActors, std::vector{G("c0000001")}, {"c0000002", 0}).has_value());
    // Unknown tracks and unknown destinations are refused.
    CHECK_FALSE(moveMembers(g, kActors, std::vector{A("ghost")}, {"", 0}).has_value());
    CHECK_FALSE(moveMembers(g, kActors, std::vector{A("a1")}, {"nope", 0}).has_value());
    // A move to where it already is changes nothing.
    const TimelineGroups same = must(moveMembers(g, kActors, std::vector{A("a2")}, {"", 2}));
    CHECK(same == g);
}

TEST_CASE("several selected tracks move together and keep their order", "[timeline-groups]") {
    TimelineGroups g = example();
    g = must(moveMembers(g, kActors, std::vector{A("a3"), A("a0"), A("a2")}, {"c0000002", 1}));
    CHECK(g.find("c0000002")->children == std::vector{A("a3"), A("a0"), A("a2"), A("a1")});
    CHECK(g.find("c0000003")->children.empty());
}

TEST_CASE("validate refuses cycles, orphans, duplicates and bad ids", "[timeline-groups]") {
    TimelineGroups ok = example();
    REQUIRE(ok.validate().has_value());

    TimelineGroups cycle = ok;
    cycle.find("c0000003")->children.push_back(G("c0000001")); // Characters listed twice (root and inside a child)
    CHECK_FALSE(cycle.validate().has_value());

    TimelineGroups orphan = ok;
    orphan.groups["c0000009"] = TrackGroup{"Lost", {}, {}};
    CHECK_FALSE(orphan.validate().has_value());

    TimelineGroups loop; // two groups that list each other and are not reachable from the top level
    loop.groups["x0000001"] = TrackGroup{"X", {}, {G("x0000002")}};
    loop.groups["x0000002"] = TrackGroup{"Y", {}, {G("x0000001")}};
    CHECK_FALSE(loop.validate().has_value());

    TimelineGroups twice = ok;
    twice.root.push_back(A("a0")); // a0 is already in Main
    CHECK_FALSE(twice.validate().has_value());

    TimelineGroups unnamed = ok;
    unnamed.find("c0000002")->name.clear();
    CHECK_FALSE(unnamed.validate().has_value());

    TimelineGroups dangling = ok;
    dangling.root.push_back(G("nope"));
    CHECK_FALSE(dangling.validate().has_value());
}

TEST_CASE("the block's JSON round-trips, unknown member kinds included", "[timeline-groups]") {
    TimelineGroups g = example();
    g = must(setGroupColor(g, "c0000001", 0x6f8fb5));
    g.find("c0000003")->children.push_back(GroupMember{"param", "lights/key/intensity#-1"});
    REQUIRE(g.validate().has_value());

    const json j = g.toJson();
    CHECK(j["version"] == kTimelineGroupsVersion);
    CHECK(j["root"][0] == json{{"group", "c0000001"}});
    CHECK(j["groups"]["c0000001"]["color"] == "#6f8fb5");
    CHECK_FALSE(j["groups"]["c0000002"].contains("color"));
    auto back = TimelineGroups::fromJson(j);
    REQUIRE(back.has_value());
    CHECK(*back == g);
    CHECK(back->toJson() == j);
    // A member of a kind this build does not know is kept, and not drawn.
    CHECK(rowIds(groupRows(*back, kActors, {})).size() == 8);
}

TEST_CASE("fromJson refuses what it cannot read and a later version", "[timeline-groups]") {
    CHECK_FALSE(TimelineGroups::fromJson(json::array()).has_value());
    CHECK_FALSE(TimelineGroups::fromJson(json{{"version", 2}, {"root", json::array()}, {"groups", json::object()}}).has_value());
    CHECK_FALSE(TimelineGroups::fromJson(json{{"version", 1}, {"root", json{{"x", 1}}}}).has_value());
    CHECK_FALSE(TimelineGroups::fromJson(json{{"version", 1}, {"root", json::array({json{{"actor", "a"}, {"group", "b"}}})}}).has_value());
    CHECK_FALSE(TimelineGroups::fromJson(json{{"version", 1}, {"root", json::array()},
                                              {"groups", json{{"g", json{{"name", "G"}, {"color", "red"}}}}}}).has_value());
    // A cycle in the file is refused the same way a patch is.
    CHECK_FALSE(TimelineGroups::fromJson(json{{"version", 1}, {"root", json::array({json{{"group", "g"}}})},
                                              {"groups", json{{"g", json{{"name", "G"}, {"children", json::array({json{{"group", "g"}}})}}}}}})
                    .has_value());
    auto empty = TimelineGroups::fromJson(json{{"version", 1}});
    REQUIRE(empty.has_value());
    CHECK(empty->empty());
}

TEST_CASE("a listed actor that no longer exists is kept and not drawn", "[timeline-groups]") {
    const TimelineGroups g = example();
    const std::vector<std::string> fewer{"a1", "a2", "a3", "a4"}; // a0 deleted from the sequence
    CHECK(rowIds(groupRows(g, fewer, {})) ==
          std::vector<std::string>{"g:c0000001@0", "g:c0000002@1", "a1@2", "g:c0000003@1", "a2@2", "a3@0", "a4@0"});
    CHECK(groupRows(g, fewer, {})[0].trackCount == 2);
    // ...and still listed, so the actor comes back in its group when the deletion is undone.
    CHECK(g.slotOf(A("a0")).has_value());
    CHECK(groupRows(g, fewer, {})[2].actorIndex == 0); // indices follow the sequence it was given
}

TEST_CASE("new group ids are fresh and well formed", "[timeline-groups]") {
    TimelineGroups g = example();
    for (std::uint64_t seed = 0; seed < 50; ++seed) {
        const std::string id = newGroupId(g, seed);
        CHECK(id.size() == 8);
        CHECK(g.find(id) == nullptr);
        g = must(createGroup(g, kActors, id, "G", {"", 0}));
    }
}

TEST_CASE("a top-level slot among the unlisted tracks means the row the author pointed at", "[timeline-groups]") {
    // No groups: every row is unlisted. Dropping a4 above a2 (row index 2) must put it there, not at the top.
    TimelineGroups g = must(moveMembers({}, kActors, std::vector{A("a4")}, {"", 2}));
    CHECK(rowIds(groupRows(g, kActors, {})) == std::vector<std::string>{"a0@0", "a1@0", "a4@0", "a2@0", "a3@0"});
    // With a group listed first, the top level reads Characters, a3, a4: a3 dropped after a4 (slot 3).
    g = must(moveMembers(example(), kActors, std::vector{A("a3")}, {"", 3}));
    CHECK(rowIds(groupRows(g, kActors, {})).back() == "a3@0");
    // A new group made among the unlisted tracks lands between them.
    g = must(createGroup({}, kActors, "e0000001", "Mid", {"", 3}));
    CHECK(rowIds(groupRows(g, kActors, {})) ==
          std::vector<std::string>{"a0@0", "a1@0", "a2@0", "g:e0000001@0", "a3@0", "a4@0"});
    // Listing every track changes no row.
    CHECK(groupRows(listUnlisted(example(), kActors), kActors, {}) == groupRows(example(), kActors, {}));
}
