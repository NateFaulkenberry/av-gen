// ADR-2281 [NEEDS API LEVEL 3]: "what changed", grouped from a transaction's `affected` block (ADR-2174's shape). What
// is checked: the five groups in order, only the ones with something in them; parameters grouped under their node or
// domain; routes as "source -> target"; an overwritten file is a warning; nothing is computed beyond counting.

#include "ui/workspace/change_set_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <set>
#include <string>

using namespace avgen::ui::workspace;
using nlohmann::json;

TEST_CASE("A transaction's affected block becomes grouped rows", "[ui][create][changeset]") {
    const json affected = {
        {"domains", {"parameters", "routes", "composition"}},
        {"parameters",
         {{"changed", {"scene/volumeDensity"}},
          {"added", {"nodes/Glow/emissiveBoost", "nodes/Glow/opacity", "nodes/Pulse/scale"}},
          {"removed", json::array()}}},
        {"routes",
         {{"added", {{{"source", "audio.bass"}, {"target", "scene/volumeDensity"}, {"component", -1}}}},
          {"removed", json::array()},
          {"changed", json::array()}}},
        {"nodes", {{"added", {"Glow", "Pulse"}}, {"removed", json::array()}, {"changed", json::array()}}},
        {"scene", {{"hashBefore", "sha256:a"}, {"hashAfter", "sha256:b"}}},
        {"files",
         {{"created", {"models/heart-v2.glb"}},
          {"replaced", json::array()},
          {"overwritten", {"renders/it1/onKick.png"}},
          {"deleted", json::array()}}},
        {"jobs", {"s-1/job-5"}},
    };
    const auto groups = groupAffected(affected);
    REQUIRE(groups.size() == 5);
    CHECK(groups[0].name == "Objects");
    CHECK(groups[0].summary == "2 added");
    CHECK(groups[0].rows[0].label == "Glow");
    CHECK(groups[1].name == "Values");
    CHECK(groups[1].summary == "4 values");
    REQUIRE(groups[1].rows.size() == 3);
    CHECK(groups[1].rows[0].label == "scene");
    CHECK(groups[1].rows[1].label == "Glow");
    CHECK(groups[1].rows[1].detail == "2 values");
    CHECK(groups[2].name == "Reactions");
    CHECK(groups[2].rows[0].label == "audio.bass -> scene/volumeDensity");
    CHECK(groups[2].summary == "1 added");
    CHECK(groups[3].name == "Files");
    CHECK_FALSE(groups[3].rows[0].warning);
    CHECK(groups[3].rows[1].warning); // overwritten
    CHECK(groups[4].name == "Renders");
    CHECK(groups[4].rows[0].label == "s-1/job-5");
}

TEST_CASE("Grouping is tolerant and shows only what changed", "[ui][create][changeset]") {
    CHECK(groupAffected(json()).empty());
    CHECK(groupAffected(json::object()).empty());
    CHECK(groupAffected(json{{"nodes", "not an object"}, {"jobs", json::array()}}).empty());
    const auto g = groupAffected(json{{"routes", {{"removed", {{{"source", "audio.high"}, {"target", "a/b"},
                                                                {"component", 2}}}}}}});
    REQUIRE(g.size() == 1);
    CHECK(g[0].rows[0].label == "audio.high -> a/b [2]");
    CHECK(g[0].summary == "1 removed");
}

// ---- C1: rows that select a node in Inspect ----------------------------------------------------------------------

namespace {
const json kAffected = {
    {"parameters",
     {{"changed", {"scene/volumeDensity", "nodes/Glow/opacity"}},
      {"added", {"nodes/Pulse/scale"}},
      {"removed", {"nodes/Old/scale"}}}},
    {"nodes", {{"added", {"Pulse"}}, {"removed", {"Old"}}, {"changed", {"Glow"}}}},
};
const ChangeRow* rowNamed(const std::vector<ChangeGroup>& groups, const char* group, const char* label) {
    for (const ChangeGroup& g : groups) {
        if (g.name == group) {
            for (const ChangeRow& r : g.rows) {
                if (r.label == label) {
                    return &r;
                }
            }
        }
    }
    return nullptr;
}
} // namespace

TEST_CASE("Scene and Look rows name the node a click selects; domains and removed nodes name none",
          "[ui][create][changeset][c1]") {
    const auto groups = groupAffected(kAffected);
    const ChangeRow* pulse = rowNamed(groups, "Objects", "Pulse");
    const ChangeRow* glow = rowNamed(groups, "Objects", "Glow");
    const ChangeRow* old = rowNamed(groups, "Objects", "Old");
    REQUIRE((pulse && glow && old));
    CHECK(pulse->node == "Pulse");
    CHECK(glow->node == "Glow");
    CHECK(old->node.empty()); // removed by this very change: nothing to select
    CHECK_FALSE(selectable(*old));
    // Look: a node's values select the node; the `scene` domain is not a node.
    CHECK(rowNamed(groups, "Values", "Glow")->node == "Glow");
    CHECK(rowNamed(groups, "Values", "scene")->node.empty());
    CHECK_FALSE(selectable(*rowNamed(groups, "Values", "scene")));
    // A route or a file never selects.
    const auto other = groupAffected(json{{"routes", {{"added", {{{"source", "audio.bass"}, {"target", "a/b"}}}}}},
                                          {"files", {{"created", {"models/x.glb"}}}}});
    for (const ChangeGroup& g : other) {
        for (const ChangeRow& r : g.rows) {
            CHECK_FALSE(selectable(r));
        }
    }
}

TEST_CASE("A row whose node no longer exists reads as removed and does not select", "[ui][create][changeset][c1]") {
    auto groups = groupAffected(kAffected);
    const std::set<std::string> live{"Glow"}; // Pulse was added and has since been deleted; Old is long gone
    resolveNodes(groups, [&](const std::string& n) { return live.contains(n); });
    const ChangeRow* glow = rowNamed(groups, "Objects", "Glow");
    const ChangeRow* pulse = rowNamed(groups, "Objects", "Pulse");
    REQUIRE((glow && pulse));
    CHECK(selectable(*glow));
    CHECK_FALSE(glow->gone);
    CHECK(pulse->gone);
    CHECK_FALSE(selectable(*pulse));
    CHECK(pulse->detail == "added, now removed");
    const ChangeRow* pulseValues = rowNamed(groups, "Values", "Pulse");
    REQUIRE(pulseValues);
    CHECK(pulseValues->gone);
    CHECK(pulseValues->detail == "1 value, now removed");
    CHECK(selectable(*rowNamed(groups, "Values", "Glow")));
    // The domain row and the already-removed node row are untouched.
    CHECK_FALSE(rowNamed(groups, "Values", "scene")->gone);
    CHECK_FALSE(rowNamed(groups, "Objects", "Old")->gone);
}

TEST_CASE("With no scene to ask, rows stay selectable", "[ui][create][changeset][c1]") {
    auto groups = groupAffected(kAffected);
    resolveNodes(groups, {});
    CHECK(selectable(*rowNamed(groups, "Objects", "Pulse")));
}
