// ADR-2771: what a request changed that stays in the project, said in values.

#include "ai/persistent_changes.hpp"
#include "ai/transaction.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen;
using nlohmann::json;

TEST_CASE("affected carries each changed parameter's value before and after", "[ai][adr2771]") {
    const json before{{"parameters", {{"camera/orbitSpeed", 0.0}, {"camera/fov", 50.0}, {"scene/fog", 0.1}}}};
    const json after{{"parameters", {{"camera/orbitSpeed", 0.31416}, {"camera/fov", 50.0}, {"scene/fog", 0.1}}}};
    const json affected = ai::SnapshotStore::affected(before, after);
    REQUIRE(affected.at("values").size() == 1);
    CHECK(affected.at("values")[0] == json{{"target", "camera/orbitSpeed"}, {"before", 0.0}, {"after", 0.31416}});
}

TEST_CASE("the persistent changes read as lines, and the footer names them", "[ai][adr2771]") {
    const json affected{{"parameters", {{"changed", {"camera/orbitSpeed"}}, {"added", json::array()}, {"removed", json::array()}}},
                        {"values", json::array({{{"target", "camera/orbitSpeed"}, {"before", 0.0}, {"after", 0.31416}}})},
                        {"routes", {{"added", json::array({{{"source", "audio.bass"}, {"target", "scene/fog"}, {"component", -1}}})},
                                    {"removed", json::array()},
                                    {"changed", json::array()}}},
                        {"nodes", {{"added", {"Tree"}}, {"removed", json::array()}, {"changed", json::array()}}},
                        {"domains", {"parameters", "routes", "timeline"}},
                        {"files", {{"created", {"renders/x.mp4"}}}},
                        {"jobs", {"job-1"}}};
    const json changes = ai::persistentChanges(affected);
    REQUIRE(changes.size() == 4); // the parameter, the route, the node and the timeline; not the file or the job
    CHECK(changes[0].at("text") == "camera/orbitSpeed 0 -> 0.3142");
    CHECK(changes[1].at("text") == "route audio.bass -> scene/fog added");
    CHECK(changes[2].at("text") == "node 'Tree' added");
    CHECK(changes[3].at("text") == "the timeline changed");
    const std::string footer = ai::persistentChangesFooter(changes);
    CHECK(footer.find("What stays in the project after this request") != std::string::npos);
    CHECK(footer.find("\n- camera/orbitSpeed 0 -> 0.3142") != std::string::npos);
    CHECK(ai::persistentChangesFooter(changes, 2).find("and 2 more") != std::string::npos);
    // nothing stays: nothing is said
    CHECK(ai::persistentChanges(json{{"parameters", {{"changed", json::array()}}}, {"files", {{"created", {"a.png"}}}}}).empty());
    CHECK(ai::persistentChangesFooter(json::array()).empty());
}
