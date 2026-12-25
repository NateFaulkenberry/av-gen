// The sounds a contact makes (ADR-3241): repeatable, never quite alike, without clicks, and softer for a softer touch.

#include "contact/rules.hpp"
#include "contact/sounds.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>

using namespace avgen;
using contact::Sound;

namespace {
// Where the sound's energy lies, from how fast it moves: higher is brighter.
double brightness(const std::vector<float>& s) {
    double all = 0.0, moves = 0.0;
    for (std::size_t i = 1; i < s.size(); ++i) {
        all += static_cast<double>(s[i]) * s[i];
        moves += std::pow(static_cast<double>(s[i]) - s[i - 1], 2.0);
    }
    return moves / all;
}
} // namespace

TEST_CASE("each contact sound repeats, differs a little and begins and ends in silence", "[contact][audio][adr3241]") {
    for (std::size_t i = 0; i < contact::kSoundCount; ++i) {
        const auto kind = static_cast<Sound>(i);
        INFO(contact::soundName(kind));
        for (const std::uint32_t rate : {44100u, 48000u}) {
            for (const float hardness : {0.0f, 0.5f, 1.0f}) {
                const contact::SoundShape shape{.sound = kind, .hardness = hardness, .seed = 7};
                const auto s = contact::makeSound(shape, rate);
                CHECK(s.size() == static_cast<std::size_t>(contact::soundSeconds(kind) * rate));
                CHECK(s == contact::makeSound(shape, rate));
                auto other = shape;
                other.seed = 8;
                CHECK(s != contact::makeSound(other, rate));
                float most = 0.0f;
                for (const float v : s) {
                    REQUIRE(std::isfinite(v));
                    most = std::max(most, std::abs(v));
                }
                CHECK(most > 0.05f);
                CHECK(std::abs(s.front()) < 0.02f * most);
                CHECK(std::abs(s.back()) < 0.001f * most);
            }
        }
    }
}

TEST_CASE("stone is brighter than moss, and a hard touch than a light one", "[contact][audio][adr3241]") {
    const auto mean = [](contact::SoundShape shape) {
        double sum = 0.0;
        for (shape.seed = 0; shape.seed < 12; ++shape.seed) {
            sum += brightness(contact::makeSound(shape, 48000));
        }
        return sum;
    };
    for (const Sound kind : {Sound::Step, Sound::Thud, Sound::Chime}) {
        INFO(contact::soundName(kind));
        CHECK(mean({.sound = kind, .hardness = 1.0f}) > 1.2 * mean({.sound = kind, .hardness = 0.0f}));
    }
    for (const Sound kind : {Sound::Step, Sound::Rustle, Sound::Splash, Sound::Chime}) {
        INFO(contact::soundName(kind));
        CHECK(mean({.sound = kind, .force = 1.0f}) > 1.05 * mean({.sound = kind, .force = 0.1f}));
    }
}

TEST_CASE("only so many contact sounds play at once, and one that plays is not cut off", "[contact][audio][adr3241]") {
    const auto rules = contact::rulesFromJson(nlohmann::json::parse(
        R"({"rules": [{"name": "steps", "do": [{"sound": {"play": "step"}}]}], "budgets": {"sound": {"featured": 2, "crowd": 1}}})"));
    REQUIRE(rules.has_value());
    contact::Responder responder;
    responder.set(*rules, {});
    constexpr std::array<const char*, 5> kWho = {"a", "b", "c", "d", "e"};
    std::vector<contact::Cause> causes;
    for (int i = 0; i < 20; ++i) {
        causes.push_back({.at = 0.05 * (i + 1), .intensity = 1.0f, .crowd = i % 2 == 1, .index = static_cast<std::uint32_t>(i), .entity = kWho[static_cast<std::size_t>(i % 5)]});
    }
    std::vector<contact::Answer> all;
    responder.all(causes, all);
    REQUIRE(all.size() == 20);
    for (const bool crowd : {false, true}) {
        std::size_t played = 0;
        for (const contact::Answer& a : all) {
            if (a.cause.crowd != crowd || a.held != contact::Held::No) {
                continue;
            }
            ++played;
            CHECK(a.until == a.cause.at + contact::soundSeconds(Sound::Step));
            CHECK(std::count_if(all.begin(), all.end(), [&](const contact::Answer& b) {
                      return b.cause.crowd == crowd && b.held == contact::Held::No && b.cause.at <= a.cause.at && b.until > a.cause.at;
                  }) <= (crowd ? 1 : 2));
        }
        CHECK(played > 1);
        CHECK(played < 10);
    }
    std::vector<contact::Answer> drawn;
    responder.at(causes, 0.5, drawn);
    CHECK(drawn.empty()); // nothing to see
}

TEST_CASE("a body among many blades rustles once at a time and leaves room for its steps", "[contact][audio][adr3241]") {
    const auto rules = contact::rulesFromJson(nlohmann::json::parse(
        R"({"rules": [{"name": "brush", "when": {"with": "plant"}, "do": [{"sound": {"play": "rustle"}}]},
                      {"name": "steps", "when": {"kind": "foot"}, "do": [{"sound": {"play": "step"}}]}]})"));
    REQUIRE(rules.has_value());
    contact::Responder responder;
    responder.set(*rules, {});
    std::vector<contact::Cause> causes;
    for (std::uint32_t i = 0; i < 400; ++i) { // from the first instant on
        causes.push_back({.at = 0.01 * i, .intensity = 0.4f, .kind = contact::Kind::Body, .with = contact::With::Plant, .index = i, .entity = "visitor"});
    }
    for (std::uint32_t i = 0; i < 8; ++i) {
        causes.push_back({.at = 0.255 + 0.5 * i, .intensity = 0.1f, .index = 400 + i, .entity = "visitor"});
    }
    std::vector<contact::Answer> all;
    responder.all(causes, all);
    std::size_t steps = 0, rustles = 0;
    for (const contact::Answer& a : all) {
        if (a.cause.at == 0.0) {
            CHECK(a.held == contact::Held::Already);
        } else if (a.held == contact::Held::No) {
            ++(a.cause.kind == contact::Kind::Foot ? steps : rustles);
        } else {
            CHECK(a.held == contact::Held::Again);
        }
    }
    CHECK(steps == 8);
    CHECK(rustles >= 10);
    CHECK(rustles <= 13);
}
