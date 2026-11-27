// ADR-2281 [NEEDS API LEVEL 3]: "what changed", grouped from a transaction's `affected` block (ADR-2174's shape). What
// is checked: the five groups in order, only the ones with something in them; parameters grouped under their node or
// domain; routes as "source -> target"; an overwritten file is a warning; nothing is computed beyond counting.

#include "ui/workspace/change_set_logic.hpp"

#include <catch2/catch_test_macros.hpp>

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
    CHECK(groups[0].name == "Scene");
    CHECK(groups[0].summary == "+2 nodes");
    CHECK(groups[0].rows[0].label == "Glow");
    CHECK(groups[1].name == "Look");
    CHECK(groups[1].summary == "4 values");
    REQUIRE(groups[1].rows.size() == 3);
    CHECK(groups[1].rows[0].label == "scene");
    CHECK(groups[1].rows[1].label == "Glow");
    CHECK(groups[1].rows[1].detail == "2 values");
    CHECK(groups[2].name == "Reactivity");
    CHECK(groups[2].rows[0].label == "audio.bass -> scene/volumeDensity");
    CHECK(groups[2].summary == "+1 route");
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
    CHECK(g[0].summary == "-1 route");
}
