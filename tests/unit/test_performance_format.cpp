// The text of a performance is untrusted (ADR-3282): a closed list of fields, each checked, and only checked values go on.

#include "ai/performance_format.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include <functional>

using namespace avgen;
using nlohmann::json;

namespace {

const ai::PerformanceRules kRules{{"walk"}, {"Idle"}, {"tail1", "tail2"}};

json good() {
    return json::parse(R"({"seconds": 4, "why": "It has just heard the news.", "reference": "someone reading a letter", "loop": false,
      "style": {"size": 1.1, "head_lag": 0.1, "laugh": {"chest": 6, "drop": 0.02}},
      "poses": [{"at": 0, "hands": {"L": {"on": "side"}, "R": {"at": "shoulder", "place": [0.2, 0.4, 0.1], "fingers": [0, 1, 0], "palm": [0, 0, -1]}}},
                {"at": 1.5, "say": "sinks", "takes": 0.6, "strike": true, "weight": -0.8, "hips": [0, 0, -0.1], "spine": [20, 0, 0], "head": [10, 0, 5],
                 "shoulders": {"L": [4, 2]}, "curl": {"R": 0.8}, "feet": {"R": {"forward": 0.3, "turn": 10}}}],
      "clips": [{"clip": "walk", "at": 0.5, "until": 3, "parts": ["legs"], "influence": [[0.5, 0], [1, 1]], "pace": "path", "exaggerate": {"arms": 1.3}},
                {"clip": "own:Idle", "at": 3}],
      "path": [{"at": 0, "forward": 0}, {"at": 3, "forward": 2.5, "turn": 90}],
      "layers": [{"breath": [0, 4], "size": 1.2}], "loose": [{"bones": ["tail1", "tail2"], "hz": 2}]})");
}

} // namespace

TEST_CASE("a whole performance passes and is rebuilt from what was checked", "[ai][performance][adr3282]") {
    const auto r = ai::checkPerformance(good(), kRules);
    INFO(fmt::format("{}", fmt::join(r.problems, "\n")));
    CHECK(r.problems.empty());
    CHECK(r.value.at("poses").size() == 2);
    CHECK(r.value.at("path").at(1).at("turn") == 90);
    CHECK(r.clips == std::set<std::string>{"walk", "own:Idle"});
}

TEST_CASE("every bad field is refused with its place", "[ai][performance][adr3282]") {
    const auto bad = [](const std::string& where, const std::function<void(json&)>& change) {
        json p = good();
        change(p);
        const auto r = ai::checkPerformance(p, kRules);
        INFO(where << " -> " << fmt::format("{}", fmt::join(r.problems, "\n")));
        REQUIRE_FALSE(r.problems.empty());
        CHECK(r.value.is_null());
        CHECK(r.problems.front().find(where) != std::string::npos);
        CHECK_NOTHROW(json(r.problems).dump()); // the answer is always a text JSON can carry
    };
    bad("the performance", [](json& p) { p["code"] = "import os"; });
    bad("the performance", [](json& p) { p.erase("why"); });
    bad("the performance", [](json& p) { p = json::array(); });
    bad("the performance", [](json& p) { p["why"] = std::string(5000, 'x'); });
    bad("the performance", [](json& p) { p["reference"] = std::string(400 << 10, 'x'); });
    bad("seconds", [](json& p) { p["seconds"] = 1e9; });
    bad("seconds", [](json& p) { p["seconds"] = "4"; });
    bad("poses", [](json& p) { p["poses"] = json::array(); for (int i = 0; i < 200; ++i) p["poses"].push_back({{"at", i * 0.01}}); });
    bad("poses[0].at", [](json& p) { p["poses"][0]["at"] = 0.5; });
    bad("poses[1].at", [](json& p) { p["poses"][1]["at"] = 0.0; });
    bad("poses[1].at", [](json& p) { p["poses"][1]["at"] = 9; });
    bad("poses[1].hips", [](json& p) { p["poses"][1]["hips"] = {0, 0}; });
    bad("poses[1].hips[2]", [](json& p) { p["poses"][1]["hips"] = {0, 0, 50}; });
    bad("poses[1].spine[0]", [](json& p) { p["poses"][1]["spine"] = {std::numeric_limits<double>::quiet_NaN(), 0, 0}; });
    bad("poses[1].weight", [](json& p) { p["poses"][1]["weight"] = 3; });
    bad("poses[0].hands.L.on", [](json& p) { p["poses"][0]["hands"]["L"]["on"] = "../../etc"; });
    bad("poses[0].hands.L", [](json& p) { p["poses"][0]["hands"]["L"]["bone"] = "x"; });
    bad("poses[0].hands.R", [](json& p) { p["poses"][0]["hands"]["R"].erase("palm"); });
    bad("poses[0].hands.R", [](json& p) { p["poses"][0]["hands"]["R"]["palm"] = {0, -2, 0}; });
    bad("poses[0].hands", [](json& p) { p["poses"][0]["hands"]["X"] = json::object(); });
    bad("clips[0].clip", [](json& p) { p["clips"][0]["clip"] = "run"; });
    bad("clips[0].clip", [](json& p) { p["clips"][0]["clip"] = std::string(59, 'a') + "\xC3\xA9\xC3\xA9"; }); // cut between characters
    bad("clips[1].clip", [](json& p) { p["clips"][1]["clip"] = "own:Walk"; });
    bad("clips[0].until", [](json& p) { p["clips"][0]["until"] = 0.5; });
    bad("clips[0].parts", [](json& p) { p["clips"][0]["parts"] = {"tail"}; });
    bad("clips[0].influence", [](json& p) { p["clips"][0]["influence"] = {{1, 1}, {0.5, 0}}; });
    bad("clips[0].pace", [](json& p) { p.erase("path"); });
    bad("path[1].at", [](json& p) { p["path"][1]["at"] = 0; });
    bad("path", [](json& p) { p["path"].erase(1); });
    bad("layers[0]", [](json& p) { p["layers"][0]["laugh"] = {0, 1}; });
    bad("layers[0].breath", [](json& p) { p["layers"][0]["breath"] = {2, 1}; });
    bad("loose[0].bones", [](json& p) { p["loose"][0]["bones"] = {"tail1", "head"}; });
}

TEST_CASE("many problems are told, but not without end", "[ai][performance][adr3282]") {
    json p = good();
    for (int i = 0; i < 500; ++i) {
        p[fmt::format("field{}", i)] = i;
    }
    CHECK(ai::checkPerformance(p, kRules).problems.size() == 21);
}
