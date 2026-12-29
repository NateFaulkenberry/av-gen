// How often the light of a film repeats, and whether places light in turn (the addition to ADR-3206), on made-up light: the
// fault it was made for is a "wave" of zones on one signal whose delays are as long as the gap between the hits.

#include "api/light_repeats.hpp"
#include "params/processor.hpp"
#include "params/serialization.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <regex>
#include <sstream>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;

namespace {

constexpr double kFps = 30.0;

// `seconds` of light in 16 x 9 blocks: `level(block across, second)`.
template <typename Fn> api::LightGrid gridOf(double seconds, Fn&& level) {
    api::LightGrid g{16, 9, {}};
    for (int f = 0; f < static_cast<int>(seconds * kFps); ++f) {
        for (std::size_t b = 0; b < g.blocks(); ++b) {
            g.light.push_back(static_cast<float>(level(b % 16, f / kFps)));
        }
    }
    return g;
}

// What a route's chain gives for a hit every `gap` seconds, a value a frame.
std::vector<float> played(const params::ProcessorChain& chain, double gap, double seconds) {
    params::ProcessorChain::State state;
    std::vector<float> out;
    double next = 0.5;
    for (int f = 0; f < static_cast<int>(seconds * kFps); ++f) {
        const bool hit = f / kFps >= next - 1e-9;
        next += hit ? gap : 0.0;
        out.push_back(chain.process(hit ? 0.8f : 0.0f, hit, 1.0 / kFps, state));
    }
    return out;
}

std::vector<api::LightArea> zones(params::ProcessorChain chain, std::size_t count, float step, double gap) {
    std::vector<api::LightArea> out;
    for (std::size_t k = 0; k < count; ++k) {
        chain.delayMs = static_cast<float>(k) * step;
        std::vector<float> light = played(chain, gap, 20.0);
        for (float& v : light) {
            v = 30.0f + 60.0f * v;
        }
        out.push_back({"zone " + std::to_string(k), std::move(light)});
    }
    return out;
}

api::LightGrid gridOfZones(const std::vector<api::LightArea>& areas) {
    return gridOf(20.0, [&](std::size_t x, double t) {
        return areas[x * areas.size() / 16].light[static_cast<std::size_t>(std::lround(t * kFps))];
    });
}

} // namespace

TEST_CASE("light repeats: a soft swell four times a second is flashing, though each step is small", "[api][light-repeats]") {
    const auto half = [](double hz) {
        return gridOf(12.0, [hz](std::size_t x, double t) {
            return x < 8 && t >= 4.0 && t < 8.0 ? 40.0 + 8.0 * std::sin(2.0 * std::numbers::pi * hz * t) : 40.0;
        });
    };
    const json fast = api::lightRepeatsJson(half(4.0), 100.0, kFps);
    INFO(fast.dump());
    CHECK(fast.at("share") == 50.0);
    CHECK(fast.at("perSecond").get<double>() == Approx(4.0).margin(0.5));
    REQUIRE(fast.at("over").size() == 1); // on the song's clock
    CHECK(fast.at("over")[0].at("start").get<double>() == Approx(103.0).margin(0.6));
    CHECK(fast.at("over")[0].at("end").get<double>() == Approx(109.0).margin(0.6));
    CHECK(api::lightFlashes(fast));
    CHECK(api::lightRepeatsLine(fast).starts_with("FLASHING: 50% of the picture brightens and dims"));

    for (const double hz : {0.25, 0.5, 1.0, 1.4}) {
        const json slow = api::lightRepeatsJson(half(hz), 0.0, kFps);
        INFO(hz << " " << slow.dump());
        CHECK(slow.at("share") == 0.0);
        CHECK_FALSE(api::lightFlashes(slow));
    }
}

TEST_CASE("light repeats: a small lamp may blink, a slow fade and grain are nothing, too short a film is null", "[api][light-repeats]") {
    const json lamp = api::lightRepeatsJson(gridOf(6.0, [](std::size_t x, double t) {
        return x == 3 ? (std::fmod(t, 0.25) < 0.1 ? 90.0 : 40.0) : 40.0; // one column of 16
    }), 0.0, kFps);
    CHECK(lamp.at("share") == Approx(6.3));
    CHECK(lamp.at("over").empty());
    const json fade = api::lightRepeatsJson(gridOf(6.0, [](std::size_t x, double t) {
        return 20.0 + 30.0 * t + (static_cast<int>(t * kFps + static_cast<double>(x)) % 2 == 0 ? 0.8 : -0.8);
    }), 0.0, kFps);
    CHECK(fade.at("share") == 0.0);
    CHECK(api::lightRepeatsJson(gridOf(1.9, [](std::size_t, double) { return 1.0; }), 0.0, kFps).is_null());
    CHECK(api::lightRepeatsJson(gridOf(9.0, [](std::size_t, double) { return 1.0; }), 0.0, 8.0).is_null());
    CHECK(api::lightRepeatsJson({}, 0.0, kFps).is_null());
    CHECK(api::lightRepeatsLine(nullptr).empty());
    CHECK_FALSE(api::lightFlashes(nullptr));
}

TEST_CASE("light in turn: zones delayed by the gap between the hits light together, and the check says so", "[api][light-repeats]") {
    params::ProcessorChain chain;
    chain.attackMs = 130.0f;
    chain.decayMs = 160.0f;
    chain.envelope = params::EnvelopeMode::LinearFall;
    chain.envelopeFallPerSecond = 3.2f;
    const auto areas = zones(chain, 10, 250.0f, 0.25);
    const json turn = api::lightInTurnJson(areas, kFps);
    INFO(turn.dump());
    CHECK(turn.at("verdict") == "together");
    CHECK(turn.at("inTurn").get<double>() < 10.0);
    CHECK(api::lightRepeatsJson(gridOfZones(areas), 0.0, kFps).at("share") == 100.0);
}

TEST_CASE("light in turn: the example in the direction skill travels, at any gap between the hits", "[api][light-repeats][skills]") {
    std::ifstream in(std::filesystem::path(AVGEN_SOURCE_DIR) / "resources/studio-plugin/skills/audio-visual-direction/SKILL.md");
    std::stringstream text;
    text << in.rdbuf();
    const std::string sheet = text.str();
    std::smatch m;
    REQUIRE(std::regex_search(sheet, m, std::regex(R"(`modulation\.create \{source: "response\.low", chain: (\{[^}]*\})\}`)")));
    const json written = json::parse(std::regex_replace(m[1].str(), std::regex(R"(([{,] ?)([A-Za-z]+):)"), "$1\"$2\":"));
    const auto chain = params::chainFromJson(written);
    REQUIRE(chain.has_value());
    CHECK(chain->envelopeRefractoryMs == 4000.0f);
    for (const double gap : {0.25, 0.4, 0.5, 2.0}) {
        const auto areas = zones(*chain, 6, 300.0f, gap);
        const json turn = api::lightInTurnJson(areas, kFps);
        const json repeats = api::lightRepeatsJson(gridOfZones(areas), 0.0, kFps);
        INFO("gap " << gap << " " << turn.dump() << repeats.dump());
        CHECK(turn.at("verdict") == "in turn");
        CHECK(turn.at("travelSeconds").get<double>() == Approx(1.5).margin(0.1));
        CHECK(repeats.at("share") == 0.0);
        // Seen, too: each zone rises by a good part of what a full light would give.
        CHECK(*std::ranges::max_element(areas[3].light) > 30.0f + 0.6f * 60.0f);
    }
    // A slow attack before the wait can hold the hit's first faint moment, as on the first pass here: what the sheet warns of.
    params::ProcessorChain faint = *chain;
    faint.attackMs = 130.0f;
    std::vector<float> first = zones(faint, 1, 0.0f, 2.0)[0].light;
    first.resize(static_cast<std::size_t>(3.0 * kFps));
    CHECK(*std::ranges::max_element(first) < 30.0f + 0.4f * 60.0f);
}

TEST_CASE("light in turn: a dark area, one area, and a film that ends mid-way", "[api][light-repeats]") {
    params::ProcessorChain chain;
    chain.envelope = params::EnvelopeMode::LinearFall;
    chain.envelopeFallPerSecond = 2.0f;
    auto areas = zones(chain, 3, 300.0f, 3.0);
    CHECK(api::lightInTurnJson(areas, kFps).at("verdict") == "in turn");
    std::swap(areas[0], areas[2]);
    CHECK(api::lightInTurnJson(areas, kFps).at("verdict") == "no clear order"); // it runs the other way
    areas[1].light.assign(areas[1].light.size(), 30.0f);
    const json dark = api::lightInTurnJson(areas, kFps);
    CHECK(dark.at("verdict") == "too little to say");
    CHECK(dark.at("says").get<std::string>().find("never brightens") != std::string::npos);
    CHECK(api::lightInTurnJson({areas[0]}, kFps).is_null());
}
