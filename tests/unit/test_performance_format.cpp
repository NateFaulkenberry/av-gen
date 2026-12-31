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
    bad("poses[1].body", [](json& p) { p["poses"][1]["body"] = 2; });
    bad("style.body", [](json& p) { p["style"]["body"] = false; });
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
    bad("clips[1].wrists", [](json& p) { p["clips"][1]["wrists"] = 5; });
    bad("clips[1].filmed", [](json& p) { p["clips"][1]["filmed"] = "yes"; });
    bad("path[1].at", [](json& p) { p["path"][1]["at"] = 0; });
    bad("path", [](json& p) { p["path"].erase(1); });
    bad("layers[0]", [](json& p) { p["layers"][0]["laugh"] = {0, 1}; });
    bad("layers[0].breath", [](json& p) { p["layers"][0]["breath"] = {2, 1}; });
    bad("loose[0].bones", [](json& p) { p["loose"][0]["bones"] = {"tail1", "head"}; });
}

TEST_CASE("how much of a part the body has in what the hands do is said for a pose or for all of it", "[ai][performance][adr3387]") {
    json p = good();
    p["style"]["body"] = 0;
    p["poses"][1]["body"] = 0.5;
    const auto r = ai::checkPerformance(p, kRules);
    INFO(fmt::format("{}", fmt::join(r.problems, "\n")));
    REQUIRE(r.problems.empty());
    CHECK(r.value.at("style").at("body") == 0.0);
    CHECK(r.value.at("poses").at(1).at("body") == 0.5);
    CHECK_FALSE(r.value.at("poses").at(0).contains("body")); // it has its part unless somebody says otherwise
}

TEST_CASE("a clip from a film takes its clean-up, and one that repeats says what it ends on", "[ai][performance][adr3297]") {
    ai::PerformanceRules rules;
    rules.motions = {"take"};
    const json fine = json::parse(R"({"seconds": 4, "why": "It looks for its keys.", "poses": [{"at": 0}], "loop": true,
        "clips": [{"clip": "take", "at": 0, "until": 4, "from": 0.6, "filmed": true, "wrists": 50, "clear": false, "loop": 0.5, "air": [[1, 1.4, 0.2], [2, 2.5, 0.3]]}]})");
    const auto r = ai::checkPerformance(fine, rules);
    INFO(fmt::format("{}", fmt::join(r.problems, "\n")));
    REQUIRE(r.problems.empty());
    CHECK(r.value.at("clips") == fine.at("clips"));
    const auto bad = [&](const std::function<void(json&)>& change) {
        json p = fine;
        change(p["clips"][0]);
        const auto now = ai::checkPerformance(p, rules);
        INFO(fmt::format("{}", fmt::join(now.problems, "\n")));
        REQUIRE_FALSE(now.problems.empty());
        CHECK(now.problems.front().find("clips[0].loop") != std::string::npos);
    };
    bad([](json& c) { c["from"] = 0.4; });
    bad([](json& c) { c.erase("from"); });
    bad([](json& c) { c["speed"] = 1.5; }); // half a second of the performance is then 0.75 s of the clip
    bad([](json& c) { c["until"] = 0.9; });
    bad([](json& c) { c["hold"] = true; });
    bad([](json& c) { c["time"] = {{0, 0}, {4, 4}}; });
    bad([](json& c) { c["loop"] = 5; });
    for (const json& air : {json::array(), json{{1.0, 1.4}}, json{{2.0, 2.5, 0.2}, {1.0, 1.4, 0.2}}, json{{1.0, 1.05, 0.2}}, json{{3.0, 4.5, 0.2}}, json{{1.0, 1.4, 3.0}}, json{{1.0, 1.4, "high"}}}) {
        json p = fine;
        p["clips"][0]["air"] = air;
        const auto now = ai::checkPerformance(p, rules);
        INFO(air.dump());
        REQUIRE_FALSE(now.problems.empty());
        CHECK(now.problems.front().find("clips[0].air") != std::string::npos);
    }
}

TEST_CASE("a look, a face and a meeting are checked against who and what is there", "[ai][performance][adr3282][adr3285][adr3286]") {
    ai::PerformanceRules rules;
    rules.shapes = {"Smile", "Sad"};
    rules.others = {"friend"};
    rules.meets["R"]["clap"] = {1.0, 1.2};
    const json fine = json::parse(R"({"seconds": 3, "why": "They have not met for a year.", "poses": [
        {"at": 0, "look": "ahead", "face": {"Sad": 0.3}}, {"at": 0.6, "look": "friend", "face": {"Smile": 1}, "face_takes": 0.4, "hands": {"R": {"meet": "clap", "back": 0.4}}},
        {"at": 1, "look": "friend.hand.L", "hands": {"R": {"meet": "clap"}}}, {"at": 1.2, "hands": {"R": {"meet": "clap", "elbow": [1, 0, 0]}}},
        {"at": 2, "look": [0.5, 2, 0.1], "face": {}}]})");
    const auto r = ai::checkPerformance(fine, rules);
    INFO(fmt::format("{}", fmt::join(r.problems, "\n")));
    REQUIRE(r.problems.empty());
    CHECK(r.value.at("poses") == fine.at("poses"));
    const auto bad = [&](const std::string& where, const std::function<void(json&)>& change) {
        json p = fine;
        change(p["poses"]);
        const auto now = ai::checkPerformance(p, rules);
        INFO(where << " -> " << fmt::format("{}", fmt::join(now.problems, "\n")));
        REQUIRE_FALSE(now.problems.empty());
        CHECK(now.problems.front().find(where) != std::string::npos);
    };
    bad("poses[1].look", [](json& p) { p[1]["look"] = "stranger"; });
    bad("poses[1].look", [](json& p) { p[1]["look"] = "friend.foot"; });
    bad("poses[1].look", [](json& p) { p[1]["look"] = json::array({0, 1}); });
    bad("poses[1].face", [](json& p) { p[1]["face"] = {{"Grin", 1}}; });
    bad("poses[1].face.Smile", [](json& p) { p[1]["face"]["Smile"] = 1.5; });
    bad("poses[1].face_takes", [](json& p) { p[1]["face_takes"] = 60; });
    bad("poses[1].hands.R.meet", [](json& p) { p[1]["hands"]["R"]["meet"] = "hug"; });
    bad("poses[1].hands.L.meet", [](json& p) { p[1]["hands"]["L"] = {{"meet", "clap"}}; });
    bad("poses[1].hands.R", [](json& p) { p[1]["hands"]["R"]["place"] = {0, 0, 0}; });
    bad("begins", [](json& p) { p[2]["hands"].erase("R"); });
    bad("ends", [](json& p) { p[3]["hands"]["R"]["back"] = 0.1; });
}

TEST_CASE("a stage is where each of the cast stands and what their hands do together", "[ai][performance][adr3285]") {
    const std::set<std::string> cast{"one", "two"};
    const json place = json::parse(R"({"one": {"at": [-0.5, 0], "heading": 90}, "two": {"at": [0.8, 0], "heading": -90, "scale": 1.1}})");
    const json meets = json::parse(R"({"clap": {"from": 1, "to": 1.2, "hands": ["one.R", "two.L"], "point": [0, 1.4, 0], "normal": [1, 0, 0]}})");
    const ai::CheckedStage fine = ai::checkStage(place, meets, json(), cast, 3.0);
    INFO(fmt::format("{}", fmt::join(fine.problems, "\n")));
    REQUIRE(fine.problems.empty());
    CHECK(fine.place.at("one").at("scale") == 1.0);
    CHECK(fine.meets.at("clap").at("hands") == json::parse(R"([["one", "R"], ["two", "L"]])"));
    const auto bad = [&](const std::string& where, const std::function<void(json&, json&)>& change) {
        json p = place;
        json m = meets;
        change(p, m);
        const auto now = ai::checkStage(p, m, json(), cast, 3.0);
        INFO(where << " -> " << fmt::format("{}", fmt::join(now.problems, "\n")));
        REQUIRE_FALSE(now.problems.empty());
        CHECK(now.problems.front().find(where) != std::string::npos);
    };
    bad("place", [](json& p, json&) { p.erase("two"); });
    bad("place", [](json& p, json&) { p["three"] = json::object(); });
    bad("place", [](json& p, json&) { p = nullptr; });
    bad("place.one.at", [](json& p, json&) { p["one"]["at"] = {0, 0, 0}; });
    bad("place.two.scale", [](json& p, json&) { p["two"]["scale"] = 0; });
    bad("meets", [](json&, json& m) { m = json::array(); });
    bad("meets", [](json&, json& m) { m["../x"] = m["clap"]; });
    bad("meets.clap.from", [](json&, json& m) { m["clap"]["from"] = -1; });
    bad("meets.clap.to", [](json&, json& m) { m["clap"]["to"] = 9; });
    bad("meets.clap", [](json&, json& m) { m["clap"]["to"] = 1.05; });
    bad("meets.clap", [](json&, json& m) { m["clap"].erase("normal"); });
    bad("meets.clap", [](json&, json& m) { m["clap"]["normal"] = {0, 1, 0}; });
    bad("meets.clap.hands", [](json&, json& m) { m["clap"]["hands"] = {"one.R", "one.L"}; });
    bad("meets.clap.hands", [](json&, json& m) { m["clap"]["hands"] = {"one.R", "nobody.L"}; });
    bad("meets.clap.hands", [](json&, json& m) { m["clap"]["hands"] = {"one.R"}; });
}

TEST_CASE("the other side of a touch can be a thing", "[ai][performance][adr3287]") {
    const std::set<std::string> cast{"one"};
    const json place = json::parse(R"({"one": {"at": [0, -1]}})");
    const json meets = json::parse(R"({"rest": {"from": 1, "to": 2, "hands": ["one.L", "wall"], "point": [0, 1.4, -0.1], "normal": [0, 0, 1]}})");
    const json things = json::parse(R"({"wall": {"size": [2, 2.5, 0.2], "heading": 30}})");
    const ai::CheckedStage fine = ai::checkStage(place, meets, things, cast, 3.0);
    INFO(fmt::format("{}", fmt::join(fine.problems, "\n")));
    REQUIRE(fine.problems.empty());
    CHECK(fine.meets.at("rest").at("hands") == json::parse(R"([["one", "L"], ["wall", ""]])"));
    CHECK(fine.things.at("wall") == json::parse(R"({"at": [0.0, 0.0], "up": 0.0, "heading": 30.0, "size": [2.0, 2.5, 0.2]})"));
    const auto bad = [&](const std::string& where, const std::function<void(json&, json&)>& change) {
        json m = meets;
        json t = things;
        change(m, t);
        const auto now = ai::checkStage(place, m, t, cast, 3.0);
        INFO(where << " -> " << fmt::format("{}", fmt::join(now.problems, "\n")));
        REQUIRE_FALSE(now.problems.empty());
        CHECK(now.problems.front().find(where) != std::string::npos);
    };
    bad("things", [](json&, json& t) { t = 3; });
    bad("things", [](json&, json& t) { t["one"] = t["wall"]; });
    bad("things", [](json&, json& t) { t["../w"] = t["wall"]; });
    bad("things.wall", [](json&, json& t) { t["wall"].erase("size"); });
    bad("things.wall.size", [](json&, json& t) { t["wall"]["size"] = {1, 0, 1}; });
    bad("things.wall", [](json&, json& t) { t["wall"]["file"] = "x"; });
    json caught = things;
    caught["wall"]["gives"] = json::parse(R"({"from": 1, "to": 1.3, "by": [0, -0.1, 0.1]})");
    const auto gives = ai::checkStage(place, meets, caught, cast, 3.0);
    CHECK(gives.problems.empty());
    CHECK(gives.things.at("wall").at("gives") == json::parse(R"({"from": 1.0, "to": 1.3, "by": [0.0, -0.1, 0.1]})"));
    bad("things.wall.gives", [](json&, json& t) { t["wall"]["gives"] = json::parse(R"({"from": 1, "to": 1.05, "by": [0, 0, 0.1]})"); });
    bad("things.wall.gives", [](json&, json& t) { t["wall"]["gives"] = json::parse(R"({"from": 1, "to": 1.3})"); });
    bad("meets.rest.hands", [](json& m, json&) { m["rest"]["hands"] = {"wall", "one.L"}; });
    bad("meets.rest.hands", [](json& m, json&) { m["rest"]["hands"] = {"one.L", "door"}; });
}

TEST_CASE("many problems are told, but not without end", "[ai][performance][adr3282]") {
    json p = good();
    for (int i = 0; i < 500; ++i) {
        p[fmt::format("field{}", i)] = i;
    }
    CHECK(ai::checkPerformance(p, kRules).problems.size() == 21);
}

TEST_CASE("a hand that rests can be told not to lie flat, and how far up the leg", "[ai][performance][adr3422]") {
    json p = good();
    p["poses"][0]["hands"]["L"] = {{"on", "thigh"}, {"along", 0.5}, {"flat", false}};
    p["poses"][0]["hands"]["R"]["flat"] = false;
    const auto r = ai::checkPerformance(p, kRules);
    INFO(fmt::format("{}", fmt::join(r.problems, "\n")));
    REQUIRE(r.problems.empty());
    const json& hands = r.value.at("poses").at(0).at("hands");
    CHECK(hands.at("L").at("along") == 0.5);
    CHECK(hands.at("L").at("flat") == false);
    CHECK(hands.at("R").at("flat") == false);
    for (const json& hand : {json{{"on", "thigh"}, {"along", 2}}, json{{"on", "belly"}, {"along", 0.5}}, json{{"on", "thigh"}, {"flat", 0}}}) {
        p["poses"][0]["hands"]["L"] = hand;
        CHECK_FALSE(ai::checkPerformance(p, kRules).problems.empty());
    }
}
