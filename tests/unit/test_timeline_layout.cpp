// The timeline's density, colours, locks and clip labels (ADR-3010..3013): the pure layout and model rules the Sequence
// panel draws from.

#include "seq/timeline_groups.hpp"
#include "seq/timeline_organise.hpp"
#include "ui/timeline_layout.hpp"
#include "ui/ui_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <random>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::seq;
using avgen::ui::ClipLabelTier;
using avgen::ui::TrackDensity;

namespace {

const std::vector<std::string> kActors{"a0", "a1", "a2", "a3", "a4"};

GroupMember A(const char* id) { return GroupMember::actor(id); }

TimelineGroups must(Result<TimelineGroups> r) {
    INFO((r ? std::string() : r.error().message));
    REQUIRE(r.has_value());
    REQUIRE(r->validate().has_value());
    return std::move(*r);
}

// Blue > { Inner > a0 ; a1 } ; Plain > a2 ; a3, a4 unlisted.
TimelineGroups coloured() {
    TimelineGroups g;
    g = must(createGroup(g, kActors, "g0000001", "Blue", {"", 0}));
    g = must(createGroup(g, kActors, "g0000002", "Inner", {"g0000001", 0}, std::vector{A("a0")}));
    g = must(moveMembers(g, kActors, std::vector{A("a1")}, {"g0000001", 1}));
    g = must(createGroup(g, kActors, "g0000003", "Plain", {"", 1}, std::vector{A("a2")}));
    g = must(setGroupColor(g, "g0000001", kGroupPalette[0]));
    return g;
}

const GroupRow& rowOf(const std::vector<GroupRow>& rows, const std::string& id) {
    for (const GroupRow& r : rows) {
        if (r.id == id) {
            return r;
        }
    }
    FAIL("no row " << id);
    return rows.front();
}

// A fixed-width font: every character 7 points.
float mono(std::string_view s) {
    std::size_t chars = 0;
    for (const char c : s) {
        chars += (static_cast<unsigned char>(c) & 0xC0u) != 0x80u ? 1 : 0;
    }
    return 7.0f * static_cast<float>(chars);
}

} // namespace

// ---- density ------------------------------------------------------------------------------------------------------

TEST_CASE("Each density has its row height; a group header stays compact; a track may have its own", "[timeline-layout]") {
    CHECK(ui::densityHeight(TrackDensity::Compact) == 22.0f);
    CHECK(ui::densityHeight(TrackDensity::Normal) == 32.0f);
    CHECK(ui::densityHeight(TrackDensity::Expanded) == 48.0f);
    CHECK(ui::groupHeaderHeight(TrackDensity::Compact) == 22.0f);
    CHECK(ui::groupHeaderHeight(TrackDensity::Expanded) == ui::kGroupHeaderMax);

    const TimelineGroups g = coloured();
    const std::vector<GroupRow> rows = groupRows(g, kActors, {});
    // Rows: Blue, Inner, a0, a1, Plain, a2, a3, a4.
    REQUIRE(rows.size() == 8);
    std::vector<float> offsets;
    const float gap = 3.0f;
    for (const TrackDensity d : ui::kTrackDensities) {
        ui::rowOffsetsFor(rows, d, {}, 1.0f, gap, offsets);
        REQUIRE(offsets.size() == rows.size() + 1);
        ui::StripLanes lanes;
        lanes.actorCount = rows.size();
        lanes.gap = gap;
        lanes.rowOffsets = offsets;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const float want = rows[i].kind == GroupRow::Kind::Group ? ui::groupHeaderHeight(d) : ui::densityHeight(d);
            CHECK(lanes.rowHeight(i) == want);
        }
    }
    // A track's own height outranks the timeline's, and the zoom scales every row.
    const std::map<std::string, std::string> own{{"a3", "expanded"}, {"a4", "nonsense"}};
    ui::rowOffsetsFor(rows, TrackDensity::Compact, own, 2.0f, gap, offsets);
    ui::StripLanes lanes;
    lanes.actorCount = rows.size();
    lanes.gap = gap;
    lanes.rowOffsets = offsets;
    CHECK(lanes.rowHeight(6) == 96.0f); // a3, expanded at 2x
    CHECK(lanes.rowHeight(7) == 44.0f); // a4: an unknown name is the timeline's
    CHECK(lanes.rowHeight(2) == 44.0f);

    CHECK(ui::densityFromName("compact") == TrackDensity::Compact);
    CHECK_FALSE(ui::densityFromName("Compact").has_value());
    CHECK(ui::effectiveDensity("", TrackDensity::Expanded) == TrackDensity::Expanded);
    CHECK(ui::effectiveDensity("compact", TrackDensity::Expanded) == TrackDensity::Compact);
    CHECK(ui::effectiveDensity("huge", TrackDensity::Normal) == TrackDensity::Normal);
}

TEST_CASE("Rows of different heights: drawing and hit testing read the same offsets", "[timeline-layout]") {
    const TimelineGroups g = coloured();
    const std::vector<GroupRow> rows = groupRows(g, kActors, {});
    std::vector<float> offsets;
    ui::rowOffsetsFor(rows, TrackDensity::Normal, {{"a1", "expanded"}, {"a2", "compact"}}, 1.0f, 3.0f, offsets);
    ui::StripLanes lanes;
    lanes.actorCount = rows.size();
    lanes.gap = 3.0f;
    lanes.rowOffsets = offsets;
    REQUIRE_FALSE(lanes.uniformRows());
    CHECK(lanes.rowsHeight() == offsets.back());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const float top = lanes.rowTop(i);
        CHECK(top == lanes.actorsTop() + offsets[i]);
        // The middle of a row is that row; the gap under it is no row, and a drop slot.
        CHECK(lanes.rowAt(top + lanes.rowHeight(i) * 0.5f) == static_cast<int>(i));
        CHECK(lanes.rowAt(top + lanes.rowHeight(i) + 1.0f) == -1);
        float fraction = -1.0f;
        CHECK(lanes.rowSlotAt(top + lanes.rowHeight(i) + 1.0f, &fraction) == static_cast<int>(i));
        CHECK(fraction > 0.5f);
        CHECK(fraction <= 1.0f);
    }
    CHECK(lanes.rowSlotAt(lanes.actorsTop() + lanes.rowsHeight() + 1.0f) == static_cast<int>(rows.size()));

    // A viewport 50 points tall, scrolled to the third row: the rows in view are the ones the offsets put there.
    lanes.trackView = 50.0f;
    lanes.rowScroll = offsets[2];
    const auto [first, last] = lanes.visibleRows();
    CHECK(first == 2);
    std::size_t expectLast = 2;
    while (expectLast < rows.size() && offsets[expectLast] < offsets[2] + 50.0f) {
        ++expectLast;
    }
    CHECK(last == expectLast);

    // With no offsets the arithmetic is the uniform one every older lane test describes.
    ui::StripLanes uniform;
    uniform.actorCount = 4;
    CHECK(uniform.uniformRows());
    CHECK(uniform.rowTop(2) == uniform.actorsTop() + 2.0f * uniform.rowPitch());
    CHECK(uniform.rowAt(uniform.rowTop(3) + 1.0f) == 3);
}

// ---- clip labels --------------------------------------------------------------------------------------------------

TEST_CASE("A clip label says what fits: name and speed, the name, a shortened name, or nothing", "[timeline-layout]") {
    using ui::clipLabelFor;
    CHECK(clipLabelFor("Walk", 1.5f, 200.0f, mono).tier == ClipLabelTier::Full);
    CHECK(clipLabelFor("Walk", 1.5f, 200.0f, mono).text == "Walk  1.5x");
    CHECK(clipLabelFor("Walk", 1.0f, 200.0f, mono).tier == ClipLabelTier::Name); // nothing more to say at 1x
    CHECK(clipLabelFor("Walk", 1.5f, mono("Walk"), mono).tier == ClipLabelTier::Name);
    const auto shortLabel = clipLabelFor("Breakdance", 1.0f, mono("Brea") + 7.0f, mono);
    CHECK(shortLabel.tier == ClipLabelTier::Short);
    CHECK(shortLabel.text == std::string("Brea") + std::string(ui::kEllipsis));
    CHECK(clipLabelFor("Breakdance", 1.0f, 15.0f, mono).tier == ClipLabelTier::None); // under two characters
    CHECK(clipLabelFor("", 1.0f, 500.0f, mono).tier == ClipLabelTier::None);
    // A name of several-byte characters is cut on a character.
    const auto wide = clipLabelFor("\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", 1.0f, 21.0f, mono);
    CHECK(wide.text == std::string("\xc3\xa9\xc3\xa9") + std::string(ui::kEllipsis));
}

TEST_CASE("Clip labels never run past their block, so they never overlap a neighbour", "[timeline-layout]") {
    std::mt19937 rng(7);
    const std::vector<std::string> names{"Walk", "Run", "Breakdance", "Idle_Loop_Long_Name", "Wave", "x"};
    std::uniform_real_distribution<float> gapDist(0.0f, 140.0f);
    std::uniform_real_distribution<float> speedDist(0.25f, 3.0f);
    for (int trial = 0; trial < 200; ++trial) {
        // A lane of clips: each block runs from its cue to the next, and its label starts 6 points in with 3 to spare.
        std::vector<float> starts{0.0f};
        for (int i = 0; i < 8; ++i) {
            starts.push_back(starts.back() + gapDist(rng));
        }
        for (std::size_t i = 0; i + 1 < starts.size(); ++i) {
            const float room = starts[i + 1] - starts[i] - 9.0f;
            const auto label =
                ui::clipLabelFor(names[static_cast<std::size_t>(trial + static_cast<int>(i)) % names.size()],
                                 speedDist(rng), room, mono);
            if (label.tier == ClipLabelTier::None) {
                CHECK(label.text.empty());
                continue;
            }
            const float right = starts[i] + 6.0f + mono(label.text);
            INFO("room " << room << " label '" << label.text << "'");
            CHECK(right <= starts[i + 1] - 3.0f + 1e-3f);
        }
    }
}

// ---- colour -------------------------------------------------------------------------------------------------------

TEST_CASE("A group's colour is inherited down the tree, a shade further at each level", "[timeline-layout]") {
    TimelineGroups g = coloured();
    std::vector<GroupRow> rows = groupRows(g, kActors, {});
    CHECK(rowOf(rows, "g0000001").accent == kGroupPalette[0]);
    CHECK(rowOf(rows, "g0000001").accentDepth == 0);
    CHECK(rowOf(rows, "g0000002").accent == kGroupPalette[0]); // Inner wears Blue's
    CHECK(rowOf(rows, "g0000002").accentDepth == 1);
    CHECK(rowOf(rows, "a0").accentDepth == 2);
    CHECK(rowOf(rows, "a1").accentDepth == 1);
    CHECK_FALSE(rowOf(rows, "g0000003").accent.has_value());
    CHECK_FALSE(rowOf(rows, "a2").accent.has_value());
    CHECK_FALSE(rowOf(rows, "a3").accent.has_value()); // unlisted

    // Its own colour outranks the inherited one, for it and everything under it.
    g = must(setGroupColor(g, "g0000002", kGroupPalette[5]));
    rows = groupRows(g, kActors, {});
    CHECK(rowOf(rows, "g0000002").accent == kGroupPalette[5]);
    CHECK(rowOf(rows, "g0000002").accentDepth == 0);
    CHECK(rowOf(rows, "a0").accent == kGroupPalette[5]);
    CHECK(rowOf(rows, "a0").accentDepth == 1);
    CHECK(rowOf(rows, "a1").accent == kGroupPalette[0]);
}

TEST_CASE("Palette colours: a name or #rrggbb, and a new group takes the one fewest use", "[timeline-layout]") {
    CHECK(parseGroupColor("teal") == kGroupPalette[5]);
    CHECK(parseGroupColor("Rose") == kGroupPalette[6]);
    CHECK(parseGroupColor("#102030") == 0x102030u);
    CHECK_FALSE(parseGroupColor("purple-ish").has_value());
    CHECK(groupColorText(0x6f8fb5) == "#6f8fb5");

    TimelineGroups g;
    CHECK(nextPaletteColor(g) == kGroupPalette[0]);
    g = must(createGroup(g, kActors, "g0000001", "One", {"", 0}));
    g = must(setGroupColor(g, "g0000001", kGroupPalette[0]));
    CHECK(nextPaletteColor(g) == kGroupPalette[1]);
    g = must(createGroup(g, kActors, "g0000002", "Two", {"", 1}));
    g = must(setGroupColor(g, "g0000002", kGroupPalette[1]));
    CHECK(nextPaletteColor(g) == kGroupPalette[2]);
}

TEST_CASE("Organising colours the top-level groups it makes apart; a nested one wears its parent's", "[timeline-layout]") {
    const std::vector<std::string> actors{"alien_pop_01", "alien_pop_02", "alien_drum_01", "alien_drum_02",
                                          "lamp_01",      "lamp_02"};
    const OrganisePlan plan = defaultOrganisePlan({}, actors, actors);
    const auto out = applyOrganisePlan({}, actors, plan, 42);
    REQUIRE(out.has_value());
    std::vector<std::uint32_t> topColours;
    for (const GroupMember& m : out->groups.root) {
        if (!m.isGroup()) {
            continue;
        }
        const TrackGroup* g = out->groups.find(m.id);
        REQUIRE(g->color.has_value());
        topColours.push_back(*g->color);
        for (const GroupMember& c : g->children) {
            if (c.isGroup()) {
                CHECK_FALSE(out->groups.find(c.id)->color.has_value());
            }
        }
    }
    REQUIRE(topColours.size() >= 2);
    for (std::size_t i = 1; i < topColours.size(); ++i) {
        CHECK(topColours[i] != topColours[i - 1]);
    }
}

// ---- locks --------------------------------------------------------------------------------------------------------

TEST_CASE("A locked group: its rows say so, it round-trips, and it is the owner's", "[timeline-layout]") {
    TimelineGroups g = coloured();
    g = must(setGroupLocked(g, "g0000001", true));
    const std::vector<GroupRow> rows = groupRows(g, kActors, {});
    CHECK(rowOf(rows, "g0000001").locked);
    CHECK(rowOf(rows, "g0000002").locked);
    CHECK(rowOf(rows, "a0").locked);
    CHECK(rowOf(rows, "a1").locked);
    CHECK_FALSE(rowOf(rows, "a2").locked);
    CHECK(actorLocked(g, "a0"));
    CHECK_FALSE(actorLocked(g, "a3"));
    CHECK(groupLocked(g, "g0000002"));
    CHECK_FALSE(groupLocked(g, "g0000003"));

    const nlohmann::json j = g.toJson();
    CHECK(j["groups"]["g0000001"]["locked"] == true);
    CHECK_FALSE(j["groups"]["g0000002"].contains("locked"));
    const auto back = TimelineGroups::fromJson(j);
    REQUIRE(back.has_value());
    CHECK(*back == g);
    nlohmann::json bad = j;
    bad["groups"]["g0000001"]["locked"] = "yes";
    CHECK_FALSE(TimelineGroups::fromJson(bad).has_value());

    // An agent's group the owner locks becomes the owner's; an agent may not unlock or add to it.
    TimelineGroups agents = coloured();
    agents.find("g0000003")->byAgent = true;
    const TimelineGroups locked = stampArrangement(agents, must(setGroupLocked(agents, "g0000003", true)), Arranger::Owner);
    CHECK_FALSE(locked.find("g0000003")->byAgent);
    CHECK(agentEditRefusal(locked, must(setGroupLocked(locked, "g0000003", false))).has_value());
    const TimelineGroups added = must(moveMembers(locked, kActors, std::vector{A("a4")}, {"g0000003", 1}));
    CHECK(agentEditRefusal(locked, added).has_value());
    // Unlocked, the same addition of a top-level track is allowed (ADR-2972).
    const TimelineGroups open = must(setGroupLocked(locked, "g0000003", false));
    CHECK_FALSE(agentEditRefusal(open, must(moveMembers(open, kActors, std::vector{A("a4")}, {"g0000003", 1}))).has_value());
}
