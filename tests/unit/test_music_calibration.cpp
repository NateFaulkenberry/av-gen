// ADR-3211: a confidence an agent is told of 0.8 or more is right at least four times in five on songs that had no part
// in setting it. The counts are tests/data/music/confidence.json, written by tools/music_lab/score/confidence.py.

#include "music/calibration.hpp"
#include "music/song_answers.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <string>

using namespace avgen;
using music::Claim;
using nlohmann::json;

namespace {

json counts() {
    std::ifstream in(std::string(AVGEN_SOURCE_DIR) + "/tests/data/music/confidence.json");
    REQUIRE(in.good());
    return json::parse(in);
}

using Told = std::function<double(double)>;

// What the tools say for each claim, from the number its source gave.
std::map<std::string, Told> told() {
    analysis::TrackedGrid engine;
    analysis::TrackedGrid beatThis;
    beatThis.stored = music::kSourceBeatThis;
    return {
        {"engine beats", [engine](double raw) { return music::toldBeats(engine, raw); }},
        {"engine tempo", [engine](double raw) { return music::toldBeats(engine, raw); }},
        {"engine bars", [engine](double raw) { return music::toldBarLines(engine, raw); }},
        {"engine section start", [](double raw) { return music::toldConfidence(Claim::SectionStart, raw); }},
        {"engine key", [](double raw) { return music::toldConfidence(Claim::Key, raw); }},
        {"steady beat", [](double raw) { return raw; }},
        {"beat-this beats", [beatThis](double raw) { return music::toldBeats(beatThis, raw); }},
        {"beat-this tempo", [beatThis](double raw) { return music::toldBeats(beatThis, raw); }},
        {"beat-this bars", [beatThis](double raw) { return music::toldBarLines(beatThis, raw); }},
        {"apple section start", [](double) { return music::toldAppleSectionStart(); }},
        {"apple key", [](double agrees) { return agrees > 0.5 ? music::kAppleKeyAgreed : music::kAppleKeyAlone; }},
    };
}

} // namespace

TEST_CASE("told confidence: 0.8 or more is right four times in five on songs that did not set it", "[music][calibration]") {
    const json held = counts().at("held");
    const auto rules = told();
    REQUIRE(held.size() == rules.size());
    int high = 0;
    for (const auto& [claim, rows] : held.items()) {
        INFO(claim);
        REQUIRE(rules.contains(claim));
        double n = 0.0;
        double right = 0.0;
        double all = 0.0;
        double allRight = 0.0;
        double stated = 0.0;
        for (const json& r : rows) {
            const double c = rules.at(claim)(r.at(0).get<double>());
            CHECK(c >= 0.0);
            CHECK(c <= 1.0);
            const double answers = r.at(1).get<double>();
            all += answers;
            allRight += r.at(2).get<double>();
            stated += c * answers;
            if (c >= music::kHighConfidence) {
                n += answers;
                right += r.at(2).get<double>();
            }
        }
        REQUIRE(all > 0.0);
        INFO("high: " << right << " of " << n << "; stated on average " << stated / all << ", right " << allRight / all);
        if (n > 0.0) {
            ++high;
            CHECK(right / n >= 0.8);
        }
    }
    CHECK(high >= 4); // not kept by never saying "high": Beat This!'s beats, tempo and bars, and the steady beat are
}

TEST_CASE("told confidence: the engine's own margin never makes a claim it has not earned", "[music][calibration]") {
    for (const Claim c : {Claim::Beats, Claim::BarLines, Claim::SectionStart, Claim::SectionLabel, Claim::Key,
                          Claim::StructuralEvent, Claim::StemRelation}) {
        double before = -1.0;
        for (int i = 0; i <= 100; ++i) {
            const double t = music::toldConfidence(c, i / 100.0);
            CHECK(t < music::kHighConfidence);
            CHECK(t >= before); // a larger margin is never told as less sure
            before = t;
        }
        CHECK(music::toldConfidence(c, 7.0) == music::toldConfidence(c, 1.0));
        CHECK(music::toldConfidence(c, std::numeric_limits<double>::quiet_NaN()) == 0.0);
    }
}

TEST_CASE("told confidence: a marked beat and Beat This!'s beats keep their own number", "[music][calibration]") {
    analysis::TrackedGrid grid;
    CHECK(music::toldBeats(grid, 1.0) < music::kHighConfidence);
    CHECK(music::toldBarLines(grid, 1.0) < music::kHighConfidence);
    grid.stored = music::kSourceEngine; // stored in the project, still the engine's
    CHECK(music::toldBarLines(grid, 1.0) < music::kHighConfidence);
    grid.stored = music::kSourceBeatThis;
    CHECK(music::toldBeats(grid, 0.93) == 0.93);
    CHECK(music::toldBarLines(grid, 0.41) == 0.41);
    grid = {};
    grid.manual = true;
    CHECK(music::toldBeats(grid, 1.0) == 1.0);
}
