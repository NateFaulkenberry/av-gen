// ADR-3238: what answers a contact, as a function of the log and the second.

#include "contact/rules.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <iterator>

using namespace avgen::contact;
using Catch::Matchers::ContainsSubstring;
using nlohmann::json;

namespace {

json moss() {
    return json::parse(R"({
      "surfaces": [{"name": "singing moss", "match": {"material": "moss"}}],
      "rules": [{"name": "moss wakes", "when": {"kind": "foot", "surface": "singing moss", "minIntensity": 0.1},
                 "do": [{"glow": {"radius": 0.7, "fade": 5}}, {"burst": {"look": "dust", "count": 20}}, {"signal": {"name": "contact.moss"}}]}],
      "overrides": [{"rule": "moss wakes", "shot": "close-up", "set": {"glow.radius": 2}}]
    })");
}

Cause step(double at, float intensity = 0.5f, bool crowd = false, std::uint32_t index = 0) {
    Cause c;
    c.at = at;
    c.intensity = intensity;
    c.entity = "visitor";
    c.surface = "singing moss";
    c.crowd = crowd;
    c.index = index;
    return c;
}

std::string refusal(const json& j) {
    const auto r = rulesFromJson(j);
    REQUIRE_FALSE(r.has_value());
    return r.error().message;
}

} // namespace

TEST_CASE("the contacts block reads back as it was written", "[contact][adr3238]") {
    const auto rules = rulesFromJson(moss());
    REQUIRE(rules.has_value());
    const json out = rulesToJson(*rules);
    CHECK(out == moss());
    const auto again = rulesFromJson(out);
    REQUIRE(again.has_value());
    CHECK(*again == *rules);
    CHECK(rulesToJson(RuleSet{}) == json::object());
    CHECK(RuleSet{}.empty());
    CHECK_FALSE(rules->empty());
}

TEST_CASE("the contacts block says what is wrong with it, and what is right", "[contact][adr3238]") {
    json j = moss();
    j["rules"][0]["do"][0]["glow"]["size"] = 1;
    CHECK_THAT(refusal(j), ContainsSubstring("'size'") && ContainsSubstring("radius"));
    j = moss();
    j["rules"][0]["do"][0]["glow"]["radius"] = 400;
    CHECK_THAT(refusal(j), ContainsSubstring("0.05 to 10"));
    j = moss();
    j["rules"][0]["do"] = json::array({json{{"sparkle", json::object()}}});
    CHECK_THAT(refusal(j), ContainsSubstring("glow, burst"));
    j = moss();
    j["rules"][0]["when"]["kind"] = "elbow";
    CHECK_THAT(refusal(j), ContainsSubstring("foot, hand"));
    j = moss();
    j["overrides"][0]["rule"] = "moss sleeps";
    CHECK_THAT(refusal(j), ContainsSubstring("moss sleeps"));
    j = moss();
    j["overrides"][0]["set"] = {{"ripple.life", 2}};
    CHECK_THAT(refusal(j), ContainsSubstring("does no ripple"));
    j = moss();
    j["rules"][0]["do"] = json::array({json{{"pulse", {{"parameter", "nodes/lamp/position"}}}}});
    CHECK_THAT(refusal(j), ContainsSubstring("cannot move"));
    j = moss();
    j["rules"][0]["do"] = json::array({json{{"signal", {{"name", "moss"}}}}});
    CHECK_THAT(refusal(j), ContainsSubstring("contact.moss"));
}

TEST_CASE("a look sets what a burst leaves out", "[contact][adr3238]") {
    const auto dust = responseFromJson(json{{"burst", {{"look", "dust"}, {"count", 3}}}}, "r");
    const auto spores = responseFromJson(json{{"burst", json::object()}}, "r");
    REQUIRE((dust.has_value() && spores.has_value()));
    CHECK(dust->number("count") == 3.0f);
    CHECK(dust->number("glow") == 0.0f);
    CHECK(spores->number("glow") > 0.0f);
}

TEST_CASE("a surface a scene names goes by a word of the material or the node, or a tag", "[contact][adr3238]") {
    const auto rules = rulesFromJson(json::parse(R"({"surfaces": [
        {"name": "singing moss", "match": {"material": "moss"}},
        {"name": "deck", "match": {"node": ["bridge", "pier"]}},
        {"name": "ice", "match": {"tag": "slippery", "material": "Snow"}}]})"));
    REQUIRE(rules.has_value());
    const std::vector<std::string> none;
    const std::vector<std::string> slippery{"slippery"};
    CHECK(namedSurface(*rules, "M_Moss.001", "rock", none) == "singing moss");
    CHECK(namedSurface(*rules, "wood", "Old Pier", none) == "deck");
    CHECK(namedSurface(*rules, "snow", "field", none).empty());
    CHECK(namedSurface(*rules, "snow", "field", slippery) == "ice");
}

TEST_CASE("a rule answers the contacts it names, and a shot may change it", "[contact][adr3238]") {
    Responder responder;
    CHECK(responder.idle());
    const std::vector<ShotSpan> shots{{"wide", 0.0, 10.0}, {"close-up", 10.0, 20.0}};
    const auto rules = rulesFromJson(moss());
    REQUIRE(rules.has_value());
    responder.set(*rules, shots);
    CHECK_FALSE(responder.idle());
    CHECK(responder.wants(Do::Glow));
    CHECK_FALSE(responder.wants(Do::Ripple));
    std::vector<Cause> causes{step(1.0), step(2.0, 0.05f), step(12.0)};
    causes.push_back(step(3.0));
    causes.back().surface = "sand";

    std::vector<Answer> all;
    responder.all(causes, all);
    REQUIRE(all.size() == 9); // three each for the two that count and the one that is too light
    CHECK(std::count_if(all.begin(), all.end(), [](const Answer& a) { return a.held == Held::TooLight; }) == 3);
    CHECK(all.front().what.number("radius") == 0.7f);
    CHECK(all[6].what.number("radius") == 2.0f);

    std::vector<Answer> now;
    responder.at(causes, 1.5, now);
    CHECK(now.size() == 2); // the glow and the dust; a signal is over as it starts
    responder.at(causes, 4.9, now);
    REQUIRE(now.size() == 1);
    CHECK(now.front().what.kind == Do::Glow);
    responder.at(causes, 0.9, now);
    CHECK(now.empty());
}

TEST_CASE("the newest keep their place, everything held back says why, and the choice repeats", "[contact][adr3238]") {
    json j = moss();
    j["budgets"]["glow"] = {{"featured", 3}, {"crowd", 2}};
    const auto rules = rulesFromJson(j);
    REQUIRE(rules.has_value());
    Responder responder;
    responder.set(*rules, {});
    std::vector<Cause> causes;
    for (std::uint32_t i = 0; i < 40; ++i) {
        causes.push_back(step(0.1 * i, 0.5f, i % 3 == 0, i));
    }
    std::vector<Answer> all;
    responder.all(causes, all);
    std::vector<Cause> shuffled(causes.rbegin(), causes.rend());
    std::swap(shuffled[3], shuffled[30]);
    std::vector<Answer> again;
    responder.all(shuffled, again);
    REQUIRE(all.size() == again.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        CHECK((all[i].cause.index == again[i].cause.index && all[i].until == again[i].until && all[i].held == again[i].held));
    }
    for (const Answer& a : all) { // cut short is said to be
        CHECK((a.held == Held::Budget) == (a.until < a.cause.at + a.what.seconds()));
    }
    // What is going at any second is the same said either way.
    for (double t = 0.0; t < 9.0; t += 0.037) {
        std::vector<Answer> now;
        responder.at(shuffled, t, now);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> a, b;
        for (const Answer& x : now) {
            a.emplace_back(x.cause.index, x.response);
        }
        for (const Answer& x : all) {
            if (x.cause.at <= t && t < x.until) {
                b.emplace_back(x.cause.index, x.response);
            }
        }
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        CHECK(a == b);
        CHECK(std::count_if(now.begin(), now.end(), [](const Answer& x) { return x.what.kind == Do::Glow; }) <= 5);
    }
    // A crowd takes no place from the ones a scene is about.
    std::vector<Cause> alone;
    std::copy_if(causes.begin(), causes.end(), std::back_inserter(alone), [](const Cause& c) { return !c.crowd; });
    std::vector<Answer> without;
    responder.all(alone, without);
    std::erase_if(all, [](const Answer& a) { return a.cause.crowd; });
    REQUIRE(without.size() == all.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        CHECK((without[i].until == all[i].until && without[i].held == all[i].held));
    }
}

TEST_CASE("a response comes up at once and leaves smoothly", "[contact][adr3238]") {
    CHECK(envelope(-0.1, 4.0) == 0.0f);
    CHECK(envelope(0.08, 4.0) > 0.95f);
    CHECK(envelope(3.99, 4.0) < 1e-3f);
    CHECK(envelope(4.0, 4.0) == 0.0f);
}
