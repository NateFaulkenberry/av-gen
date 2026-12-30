// ADR-3397: the colours that follow the chord held. Played here frame by frame through HarmonyPalette::step, with no engine.

#include "params/harmony_palette.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
using params::HarmonyColor;
using params::HarmonyPalette;

namespace {

constexpr double kFps = 60.0;

sonic::HeldNotes keys(const std::vector<int>& notes) {
    sonic::HeldNotes h;
    int lowest = 1000;
    for (const int n : notes) {
        h.level[static_cast<std::size_t>(n % 12)] = 0.8f;
        if (n < lowest) {
            lowest = n;
            h.lowest = n % 12;
        }
    }
    return h;
}

HarmonyPalette made(json extra = json::object()) {
    json j{{"wheels", {{{"builtIn", "semitones"}}, {{"builtIn", "mono"}}}}, {"transition", 0.5}, {"hold", 0.4}, {"wheelTransition", 1.0}};
    j.update(extra);
    auto p = HarmonyPalette::fromJson(j);
    INFO((p ? std::string() : p.error().message));
    REQUIRE(p.has_value());
    return *p;
}

struct Player {
    HarmonyPalette palette;
    int frame = 0;
    float largestStep = 0.0f; // of any colour in one frame, in OKLab
    int changes = 0;

    void hold(const std::vector<int>& notes, double seconds, const HarmonyPalette::ReadControl& read = nullptr) {
        const auto h = keys(notes);
        for (int n = static_cast<int>(std::lround(seconds * kFps)); n > 0; --n) {
            std::array<glm::vec3, 3> was{};
            for (std::size_t i = 0; i < 3; ++i) {
                was[i] = params::Palette::toOklab(palette.color(static_cast<HarmonyColor>(i)));
            }
            const bool first = palette.state().wheel < 0;
            palette.step(frame++ == 0 ? 0.0 : 1.0 / kFps, h, read);
            changes += palette.state().changed ? 1 : 0;
            for (std::size_t i = 0; i < 3 && !first; ++i) {
                largestStep = std::max(largestStep,
                                       glm::length(params::Palette::toOklab(palette.color(static_cast<HarmonyColor>(i))) - was[i]));
            }
        }
    }
    bool shows(int wheel, int root, int third, int fifth) const {
        const auto& w = palette.wheels[static_cast<std::size_t>(wheel)].colors;
        const auto is = [&](HarmonyColor c, int k) {
            return glm::length(palette.color(c) - w[static_cast<std::size_t>(k % 12)]) < 1e-3f;
        };
        return is(HarmonyColor::Root, root) && is(HarmonyColor::Third, third) && is(HarmonyColor::Fifth, fifth);
    }
};

} // namespace

TEST_CASE("A chord held picks its root, third and fifth from the wheel", "[harmony][palette][adr3397]") {
    Player p{made()};
    p.hold({}, 0.5);
    CHECK(p.shows(0, 0, 4, 7)); // before anything is played: C
    CHECK(p.changes == 0);
    p.hold({57, 60, 64}, 1.0); // A minor
    CHECK(p.shows(0, 9, 0, 4));
    CHECK(p.palette.state().chord.minor());
    p.hold({53, 57, 60}, 1.0); // F
    CHECK(p.shows(0, 5, 9, 0));
    p.hold({62}, 1.0); // one note: D with its major third
    CHECK(p.shows(0, 2, 6, 9));
    p.hold({}, 20.0); // and it stays
    CHECK(p.shows(0, 2, 6, 9));
    CHECK(p.changes == 3);
}

TEST_CASE("Colours never jump: a change in the middle of a change goes on from there", "[harmony][palette][adr3397]") {
    Player p{made({{"hold", 0.0}})};
    p.hold({}, 0.1);
    p.hold({60, 64, 67}, 0.2);
    p.hold({54, 58, 61}, 0.2); // F# major, the far side of the wheel
    p.hold({57, 60, 64}, 0.2);
    CHECK(p.changes == 3);
    // Half a second across the whole wheel is 0.34 in OKLab: at its fastest 1.5 / 30 of it a frame.
    CHECK(p.largestStep < 0.03f);
    CHECK(p.largestStep > 0.0f);
}

TEST_CASE("Passing notes and fast runs do not change the colours", "[harmony][palette][adr3397]") {
    Player p{made()};
    p.hold({48, 52, 55}, 1.0);
    REQUIRE(p.shows(0, 0, 4, 7));
    const int before = p.changes;
    for (const int n : {74, 76, 77, 79, 78, 76, 74, 71}) { // a line over the chord
        p.hold({48, 52, 55, n}, 0.1);
    }
    CHECK(p.changes == before);
    p.hold({}, 0.2);
    for (int i = 0; i < 40; ++i) { // a run, ten notes a second
        p.hold({60 + (i * 5) % 12}, 0.07);
        p.hold({}, 0.03);
    }
    CHECK(p.changes == before);
    CHECK(p.shows(0, 0, 4, 7));
}

TEST_CASE("Chords that change faster than the least time between changes are taken when it is up", "[harmony][palette][adr3397]") {
    Player p{made({{"hold", 1.0}, {"transition", 0.0}})};
    p.hold({48, 52, 55}, 0.5);
    p.hold({53, 57, 60}, 0.1); // F, a stab while it holds
    p.hold({}, 0.1);
    CHECK(p.shows(0, 0, 4, 7));
    p.hold({}, 0.5);
    CHECK(p.shows(0, 5, 9, 0));
    CHECK(p.changes == 2);
}

TEST_CASE("Letting a chord go a finger at a time does not show the fingers", "[harmony][palette][adr3397]") {
    Player p{made({{"hold", 0.0}})};
    p.hold({48, 52, 55}, 1.0);
    p.hold({52, 55}, 0.05);
    p.hold({55}, 0.05);
    p.hold({}, 1.0);
    CHECK(p.changes == 1);
    // A stab shorter than a chord takes to settle is heard.
    p.hold({53, 57, 60}, 0.02);
    p.hold({}, 1.0);
    CHECK(p.changes == 2);
    CHECK(p.shows(0, 5, 9, 0));
}

TEST_CASE("Another wheel comes in with its own blend, and the lock keeps the colours", "[harmony][palette][adr3397]") {
    HarmonyPalette palette = made();
    params::ParameterSet set;
    palette.attach(set);
    Player p{std::move(palette)};
    const auto wheel = set.findAs<float>("harmony/wheel");
    const auto lock = set.findAs<float>("harmony/lock");
    REQUIRE(wheel != nullptr);
    REQUIRE(lock != nullptr);
    p.hold({48, 52, 55}, 1.0);
    p.largestStep = 0.0f;
    wheel->setBase(1.0f);
    set.resetFinals();
    p.hold({48, 52, 55}, 0.5);
    CHECK_FALSE(p.shows(0, 0, 4, 7));
    CHECK_FALSE(p.shows(1, 0, 4, 7));
    p.hold({48, 52, 55}, 0.6);
    CHECK(p.shows(1, 0, 4, 7));
    CHECK(p.largestStep < 0.02f);
    lock->setBase(1.0f);
    set.resetFinals();
    p.hold({53, 57, 60}, 2.0);
    CHECK(p.shows(1, 0, 4, 7));
    lock->setBase(0.0f);
    set.resetFinals();
    p.hold({53, 57, 60}, 1.0); // still held: followed again
    CHECK(p.shows(1, 5, 9, 0));
}

TEST_CASE("With a rest, the colours go back to it after the last note", "[harmony][palette][adr3397]") {
    Player p{made({{"idle", "rest"}, {"idleAfter", 1.0}, {"rest", {{0.1, 0.1, 0.1}, {0.2, 0.0, 0.0}, "#00ff00"}}})};
    const auto resting = [&] {
        return glm::length(p.palette.color(HarmonyColor::Root) - glm::vec3(0.1f)) < 1e-3f &&
               glm::length(p.palette.color(HarmonyColor::Fifth) - glm::vec3(0.0f, 1.0f, 0.0f)) < 1e-3f;
    };
    p.hold({}, 0.1);
    CHECK(resting());
    p.hold({48, 52, 55}, 5.0); // a chord held long is not idle
    CHECK(p.shows(0, 0, 4, 7));
    p.hold({}, 0.9);
    CHECK(p.shows(0, 0, 4, 7));
    p.hold({}, 1.0);
    CHECK(resting());
    p.hold({48, 52, 55}, 1.0); // the same chord again
    CHECK(p.shows(0, 0, 4, 7));
}

TEST_CASE("An edited block goes on with the chord that is played", "[harmony][palette][adr3397]") {
    Player p{made()};
    p.hold({57, 60, 64}, 1.0);
    HarmonyPalette edited = made({{"wheels", {{{"builtIn", "warm"}}}}});
    edited.continueFrom(p.palette.state());
    p.palette = std::move(edited);
    CHECK(p.shows(0, 9, 0, 4));
    p.hold({57, 60, 64}, 1.0);
    CHECK(p.shows(0, 9, 0, 4));
    CHECK(p.changes == 1);
}

TEST_CASE("Colours reach vec3, vec4 and scalar targets, a palette role, and the harmony's own outputs", "[harmony][palette][adr3397]") {
    HarmonyPalette palette = made({{"transition", 0.0},
                                   {"bindings",
                                    {{{"color", "root"}, {"target", "a"}},
                                     {{"color", "third"}, {"target", "b"}, {"gain", 2.0}},
                                     {{"color", "fifth"}, {"target", "c"}, {"component", 1}},
                                     {{"color", "fifth"}, {"target", "palette/role/fog"}},
                                     {{"color", "root"}, {"target", "nowhere"}}}}});
    params::ParameterSet set;
    const auto add3 = [&](const char* path) {
        params::ParamDesc<glm::vec3> d;
        d.path = path;
        d.hardMax = glm::vec3(100.0f);
        set.add(d);
    };
    add3("a");
    add3("fog");
    params::ParamDesc<glm::vec4> four;
    four.path = "b";
    four.defaultValue = glm::vec4(0.0f, 0.0f, 0.0f, 0.7f);
    four.hardMax = glm::vec4(100.0f);
    set.add(four);
    params::ParamDesc<float> one;
    one.path = "c";
    one.hardMax = 100.0f;
    set.add(one);
    palette.attach(set);
    Player p{std::move(palette)};
    p.hold({57, 60, 64}, 1.0); // A minor
    p.palette.apply(set);
    const auto& w = p.palette.wheels[0].colors;
    CHECK(glm::length(set.findAs<glm::vec3>("a")->value() - w[9]) < 1e-3f);
    CHECK(set.findAs<glm::vec4>("b")->value().g == Approx(2.0f * w[0].g).margin(1e-3));
    CHECK(set.findAs<glm::vec4>("b")->value().a == 0.7f);
    CHECK(set.findAs<float>("c")->value() == Approx(w[4].g).margin(1e-3));
    CHECK(glm::length(set.findAs<glm::vec3>("harmony/third")->value() - w[0]) < 1e-3f);
    CHECK(set.findAs<glm::vec3>("a")->base() == glm::vec3(0.0f)); // never a base
    CHECK(set.findAs<glm::vec3>("harmony/third")->base() == glm::vec3(0.0f));
    CHECK_FALSE(set.find("harmony/third")->flags().serialized);
    CHECK(p.palette.unresolved() == std::vector<std::string>{"nowhere"});

    auto project = params::Palette::fromJson(
        {{"states", {{{"name", "s"}, {"colors", {{"fog", {0.5, 0.5, 0.5}}}}}}}, {"bindings", {{{"role", "fog"}, {"target", "fog"}}}}});
    REQUIRE(project.has_value());
    project->apply(set);
    CHECK(set.findAs<glm::vec3>("fog")->value().r == Approx(0.5f).margin(1e-3));
    project->roleColors = p.palette.roleColors();
    project->apply(set);
    CHECK(glm::length(set.findAs<glm::vec3>("fog")->value() - w[4]) < 1e-3f);

    signals::SignalBus bus;
    HarmonyPalette::declare(bus);
    p.palette.publish(bus);
    CHECK(bus.value(*bus.find("chord.root")) == 9.0f);
    CHECK(bus.value(*bus.find("chord.minor")) == 1.0f);
    CHECK(bus.value(*bus.find("chord.confidence")) > 0.8f);
    CHECK(bus.value(*bus.find("harmony.root.g")) == Approx(w[9].g).margin(1e-3));
    p.palette.detach(set);
    CHECK(set.find("harmony/wheel") == nullptr);
    CHECK(set.find("harmony/root") == nullptr);
}

TEST_CASE("The built-in wheels are twelve colours a screen has, and tell a chord's notes apart", "[harmony][palette][adr3397]") {
    REQUIRE(params::builtInWheels().size() >= 5);
    for (const auto& b : params::builtInWheels()) {
        const auto w = params::builtInWheel(b.id);
        REQUIRE(w.has_value());
        for (std::size_t k = 0; k < 12; ++k) {
            INFO(b.id << " " << k);
            CHECK(std::min({w->colors[k].r, w->colors[k].g, w->colors[k].b}) >= 0.0f);
            CHECK(std::max({w->colors[k].r, w->colors[k].g, w->colors[k].b}) <= 1.0f);
            for (const std::size_t interval : {std::size_t{3}, std::size_t{4}, std::size_t{7}}) {
                CHECK(glm::length(params::Palette::toOklab(w->colors[k]) -
                                  params::Palette::toOklab(w->colors[(k + interval) % 12])) > 0.03f);
            }
        }
    }
    CHECK_FALSE(params::builtInWheel("nothing").has_value());
}

TEST_CASE("The block reads back as written, and says what is wrong with one that is not right", "[harmony][palette][adr3397]") {
    std::vector<json> twelve(12, json{0.25, 0.5, 0.75});
    const json j{{"source", "notes"},
                 {"wheels", {{{"name", "Mine"}, {"colors", twelve}}, {{"name", "Blue"}, {"builtIn", "mono"}}}},
                 {"wheel", 1}, {"wheelTransition", 3.0}, {"transition", 0.25}, {"hold", 0.75}, {"lock", true},
                 {"idle", "rest"}, {"idleAfter", 6.0}, {"rest", {{0.0, 0.0, 0.0}, {0.5, 0.5, 0.5}, {1.0, 1.0, 1.0}}},
                 {"bindings", {{{"color", "fifth"}, {"target", "fog/color"}, {"component", 2}, {"gain", 0.5}, {"mode", "multiply"}}}}};
    const auto p = HarmonyPalette::fromJson(j);
    REQUIRE(p.has_value());
    CHECK(p->toJson() == j);
    CHECK(HarmonyPalette::fromJson(p->toJson())->toJson() == j);

    const auto refused = [&](const char* key, json value, const char* says) {
        json bad = j;
        bad[key] = std::move(value);
        const auto r = HarmonyPalette::fromJson(bad);
        INFO(key << ": " << says);
        REQUIRE_FALSE(r.has_value());
        INFO(r.error().message);
        CHECK(r.error().message.find(says) != std::string::npos);
    };
    refused("source", "microphone", "source");
    refused("wheels", json::array(), "wheels");
    refused("wheels", {{{"colors", {{1, 1, 1}}}}}, "twelve");
    refused("wheels", {{{"builtIn", "sepia"}}}, "semitones, fifths");
    refused("wheel", 2, "wheel");
    refused("transition", -1.0, "transition");
    refused("hold", "long", "hold");
    refused("idle", "sleep", "idle");
    refused("rest", json::array({json{0, 0, 0}}), "three");
    refused("bindings", {{{"color", "ninth"}, {"target", "x"}}}, "root, third or fifth");
    refused("bindings", {{{"color", "root"}, {"target", "harmony/wheel"}}}, "harmony's own");
}
