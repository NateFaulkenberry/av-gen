// ADR-3391: the look picker's choosing and its state machine, with no engine.
#include "params/look_picker.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

using namespace avgen;
using namespace avgen::params;
using Catch::Approx;
using nlohmann::json;

namespace {

LookPickerSpec spec(const json& j) {
    auto made = LookPickerSpec::fromJson(j);
    INFO((made ? std::string() : made.error().message));
    REQUIRE(made.has_value());
    return std::move(*made);
}

json layers(int count, const std::string& name = "world") {
    json options = json::array();
    for (int i = 0; i < count; ++i) {
        options.push_back({{"layer", name + std::to_string(i)}});
    }
    return {{"name", name}, {"kind", "layers"}, {"options", options}};
}

json values(int count, const std::string& name) {
    json options = json::array();
    for (int i = 0; i < count; ++i) {
        options.push_back({{"value", i}});
    }
    return {{"name", name}, {"kind", "values"}, {"parameter", "p/" + name}, {"options", options}};
}

json picker(json slots, json more = json::object()) {
    json j{{"name", "main"}, {"seed", 11}, {"noRepeat", 24}, {"minHold", 0.0}, {"transition", 1.0}, {"slots", std::move(slots)}};
    j.update(more);
    return j;
}

// `count` looks in a row, every one asked for.
std::vector<Look> looksOf(const LookPickerSpec& s, int count, LookMemory memory = {}, std::uint64_t* refused = nullptr) {
    LookSequence sequence;
    sequence.begin(s, std::move(memory), s.start, 0.0);
    std::vector<Look> out{sequence.current()};
    for (int i = 1; i < count; ++i) {
        LookInputs in;
        in.time = i;
        in.dt = 1.0;
        in.next = true;
        const auto change = sequence.step(s, in);
        REQUIRE(change.has_value());
        out.push_back(change->look);
    }
    if (refused != nullptr) {
        *refused = sequence.refused();
    }
    return out;
}

// The nearest two equal looks are to each other; 0 when none are.
int nearestRepeat(const LookPickerSpec& s, const std::vector<Look>& looks) {
    int nearest = 0;
    for (std::size_t i = 0; i < looks.size(); ++i) {
        for (std::size_t j = i + 1; j < looks.size(); ++j) {
            if (sameLook(s, looks[i], looks[j])) {
                const int gap = static_cast<int>(j - i);
                nearest = nearest == 0 ? gap : std::min(nearest, gap);
                break;
            }
        }
    }
    return nearest;
}

} // namespace

TEST_CASE("a look among the last N never comes back while an unused one exists", "[looks][adr3391]") {
    struct Case {
        json slots;
        int noRepeat;
    };
    const std::vector<Case> cases{
        {json::array({layers(30)}), 24},                                     // one slot, barely more looks than N
        {json::array({layers(25)}), 24},                                     // exactly one unused look each time
        {json::array({layers(4), values(8, "colour")}), 24},                 // 32 combinations
        {json::array({layers(3), values(3, "a"), values(3, "b")}), 26},      // 27: one unused each time
        {json::array({layers(20), values(9, "a"), values(5, "b")}), 256},    // the longest memory
        {json::array({layers(2), {{"name", "r"}, {"kind", "range"}, {"parameter", "p/r"}, {"min", -1.0}, {"max", 3.0}, {"steps", 16}}}), 31},
    };
    for (std::size_t c = 0; c < cases.size(); ++c) {
        for (const int candidates : {1, 12}) {
            for (std::uint64_t seed = 1; seed <= 5; ++seed) {
                const auto s = spec(picker(cases[c].slots, {{"noRepeat", cases[c].noRepeat}, {"candidates", candidates}, {"seed", seed}}));
                std::uint64_t refused = 0;
                const auto looks = looksOf(s, 400, {}, &refused);
                INFO("case " << c << ", candidates " << candidates << ", seed " << seed << ", refused " << refused);
                const int nearest = nearestRepeat(s, looks);
                CHECK((nearest == 0 || nearest > cases[c].noRepeat));
                CHECK(refused > 0); // the check is what does it: drawn repeats really were thrown away
            }
        }
    }
}

TEST_CASE("with every drawn look barred, the unused one is found", "[looks][adr3391]") {
    const auto s = spec(picker(json::array({layers(5), values(5, "a")}), {{"candidates", 1}, {"noRepeat", 24}}));
    LookMemory memory;
    for (int w = 0; w < 5; ++w) {
        for (int v = 0; v < 5; ++v) {
            if (!(w == 3 && v == 1)) {
                memory.add({LookValue{w, {}}, LookValue{v, {}}});
            }
        }
    }
    int searched = 0;
    for (std::uint64_t pick = 0; pick < 200; ++pick) {
        memory.picks = pick;
        const auto choice = chooseLook(s, memory, memory.looks.back(), {}, std::nullopt);
        REQUIRE(choice.has_value());
        CHECK(choice->look == Look{LookValue{3, {}}, LookValue{1, {}}});
        CHECK_FALSE(choice->allUsed);
        CHECK(choice->refused == (choice->searched ? 1 : 0));
        searched += choice->searched ? 1 : 0;
    }
    CHECK(searched > 150);
}

TEST_CASE("when every look was used, none shows twice running and those seen lately stay away", "[looks][adr3391]") {
    const auto s = spec(picker(json::array({layers(6)}), {{"noRepeat", 24}}));
    const auto looks = looksOf(s, 300);
    std::set<int> first;
    for (int i = 0; i < 6; ++i) {
        first.insert(looks[static_cast<std::size_t>(i)][0].option);
    }
    CHECK(first.size() == 6); // each once before any comes again
    CHECK(nearestRepeat(s, looks) == 4); // three of six stay barred
    std::set<std::vector<int>> orders;
    for (std::size_t i = 6; i + 6 <= looks.size(); i += 6) {
        std::vector<int> order;
        for (std::size_t k = 0; k < 6; ++k) {
            order.push_back(looks[i + k][0].option);
        }
        orders.insert(order);
    }
    CHECK(orders.size() > 10); // and not the same round and round
    const auto two = looksOf(spec(picker(json::array({layers(2)}))), 20);
    for (std::size_t i = 1; i < two.size(); ++i) {
        CHECK(two[i][0].option != two[i - 1][0].option);
    }
}

TEST_CASE("the looks are a function of the seed, the memory and the count", "[looks][adr3391]") {
    const json slots = json::array({layers(24), values(6, "a"), {{"name", "r"}, {"kind", "range"}, {"parameter", "p/r"}, {"min", 0.0}, {"max", 1.0}}});
    const auto s = spec(picker(slots));
    CHECK(looksOf(s, 200) == looksOf(s, 200));
    CHECK(looksOf(s, 50) != looksOf(spec(picker(slots, {{"seed", 12}})), 50));
    LookMemory later;
    later.picks = 50;
    CHECK(looksOf(s, 50) != looksOf(s, 50, later)); // another night
}

TEST_CASE("a locked slot stays, and the others still do not repeat", "[looks][adr3391]") {
    const auto s = spec(picker(json::array({layers(4), values(12, "a")}), {{"noRepeat", 11}}));
    LookSequence sequence;
    sequence.begin(s, {}, {LookValue{2, {}}, LookValue{5, {}}}, 0.0);
    std::vector<Look> looks{sequence.current()};
    for (int i = 1; i < 100; ++i) {
        LookInputs in;
        in.time = i;
        in.next = true;
        in.locked = {true, false};
        const auto change = sequence.step(s, in);
        REQUIRE(change.has_value());
        CHECK(change->look[0].option == 2);
        looks.push_back(change->look);
    }
    CHECK(nearestRepeat(s, looks) == 12); // all twelve in turn
    LookInputs in;
    in.time = 200;
    in.next = true;
    in.locked = {true, true};
    CHECK_FALSE(sequence.step(s, in).has_value()); // nothing left to change
    CHECK(sequence.current() == looks.back());
}

TEST_CASE("an option or its family seldom shows twice running", "[looks][adr3391]") {
    json slots = json::array({layers(9), values(40, "a")});
    for (int i = 0; i < 9; ++i) {
        slots[0]["options"][static_cast<std::size_t>(i)]["family"] = i < 3 ? "dark" : i < 6 ? "bright" : "calm";
    }
    const auto s = spec(picker(slots));
    const auto looks = looksOf(s, 600);
    int same = 0;
    int family = 0;
    for (std::size_t i = 1; i < looks.size(); ++i) {
        same += looks[i][0].option == looks[i - 1][0].option ? 1 : 0;
        family += looks[i][0].option / 3 == looks[i - 1][0].option / 3 ? 1 : 0;
    }
    CHECK(same < 6);    // by chance 67
    CHECK(family < 60); // by chance 200
    std::map<int, int> times;
    for (const Look& look : looks) {
        ++times[look[0].option];
    }
    for (const auto& [option, n] : times) {
        CHECK(n > 600 / 9 / 2); // and all of them come
        CHECK(n < 600 / 9 * 2);
    }
}

TEST_CASE("the energy draws options tagged near it, and a weight of 0 is only by hand", "[looks][adr3391]") {
    json slots = json::array({layers(12)});
    for (int i = 0; i < 12; ++i) {
        slots[0]["options"][static_cast<std::size_t>(i)]["energy"] = i / 11.0;
    }
    slots[0]["options"][11]["weight"] = 0.0;
    const auto s = spec(picker(slots, {{"noRepeat", 2}, {"energy", {{"signal", "audio.energy"}, {"bias", 1.0}}}}));
    const auto mean = [&](std::optional<float> energy) {
        LookMemory memory;
        Look current;
        double sum = 0.0;
        for (int i = 0; i < 300; ++i) {
            const auto choice = chooseLook(s, memory, current, {}, energy);
            REQUIRE(choice.has_value());
            CHECK(choice->look[0].option != 11);
            ++memory.picks;
            memory.add(choice->look);
            current = choice->look;
            sum += current[0].option / 11.0;
        }
        return sum / 300.0;
    };
    CHECK(mean(0.1f) < 0.25);
    CHECK(mean(0.85f) > 0.7);
    CHECK(mean(std::nullopt) == Approx(5.0 / 11.0).margin(0.06));
}

TEST_CASE("the difference between looks is measured slot by slot", "[looks][adr3391]") {
    json slots = json::array({layers(4), {{"name", "r"}, {"kind", "range"}, {"parameter", "p/r"}, {"min", 2.0}, {"max", 6.0}}});
    slots[0]["weight"] = 3.0;
    slots[0]["options"][0]["family"] = "a";
    slots[0]["options"][1]["family"] = "a";
    const auto s = spec(picker(slots));
    const auto look = [](int option, float number) { return Look{LookValue{option, {}}, LookValue{-1, number}}; };
    CHECK(lookDistance(s, look(0, 3.0f), look(0, 3.0f)) == 0.0f);
    CHECK(lookDistance(s, look(0, 2.0f), look(2, 6.0f)) == 1.0f);
    CHECK(lookDistance(s, look(0, 2.0f), look(1, 2.0f)) == Approx(3.0 * 0.5 / 4.0));
    CHECK(lookDistance(s, look(0, 2.0f), look(0, 4.0f)) == Approx(0.5 / 4.0));
    CHECK(lookDistance(s, look(0, 2.0f), look(1, 4.0f), {true, false}) == Approx(0.5));
}

TEST_CASE("triggers, the timer, the least hold, hold and a person's wish", "[looks][adr3391]") {
    const auto s = spec(picker(json::array({layers(24)}), {{"every", 10.0}}));
    LookSequence sequence;
    sequence.begin(s, {}, {}, 0.0);
    const auto step = [&](double time, auto&& set) {
        LookInputs in;
        in.time = time;
        in.dt = 0.5;
        in.minHold = 4.0f;
        in.transition = 2.0f;
        set(in);
        return sequence.step(s, in);
    };
    const auto nothing = [](LookInputs&) {};
    const auto trigger = [](LookInputs& in) { in.triggered = true; };
    CHECK_FALSE(step(3.0, trigger).has_value()); // too soon
    CHECK_FALSE(step(3.9, nothing).has_value()); // and not saved up
    const auto first = step(4.0, trigger);
    REQUIRE(first.has_value());
    CHECK(first->at == 4.0);
    CHECK(first->transition == 2.0f);
    CHECK_FALSE(step(13.5, nothing).has_value());
    CHECK(step(14.0, nothing).has_value()); // the timer, ten seconds after the last change
    CHECK_FALSE(step(30.0, [](LookInputs& in) { in.hold = true; in.triggered = true; }).has_value());
    CHECK(step(30.5, [](LookInputs& in) { in.hold = true; in.next = true; }).has_value()); // by hand it comes
    CHECK(step(30.6, [](LookInputs& in) { in.next = true; }).has_value());                 // at once, whatever the hold
    const auto go = step(31.0, [](LookInputs& in) { in.go = Look{LookValue{7, {}}}; });
    REQUIRE(go.has_value());
    CHECK(go->look[0].option == 7);
    CHECK(sequence.memory().looks.back()[0].option == 7);
}

TEST_CASE("a change waits for the beat or the bar, and not for ever", "[looks][adr3391]") {
    for (const bool bar : {false, true}) {
        const auto s = spec(picker(json::array({layers(24)}), {{"startOn", bar ? "bar" : "beat"}, {"everyBars", 0}}));
        LookSequence sequence;
        sequence.begin(s, {}, {}, 0.0);
        LookInputs in;
        in.time = 5.0;
        in.triggered = true;
        CHECK_FALSE(sequence.step(s, in).has_value());
        CHECK(sequence.waiting());
        in.triggered = false;
        in.time = 5.5;
        in.beat = true;
        CHECK(sequence.step(s, in).has_value() == !bar);
        in.time = 6.0;
        in.bar = true;
        CHECK(sequence.step(s, in).has_value() == bar);
        in = {};
        in.time = 20.0;
        in.triggered = true;
        CHECK_FALSE(sequence.step(s, in).has_value());
        in.triggered = false;
        in.time = 25.9;
        CHECK_FALSE(sequence.step(s, in).has_value());
        in.time = 26.0;
        CHECK(sequence.step(s, in).has_value()); // no tempo: it comes anyway
        // Hold calls off a change of its own that is waiting; not a person's.
        in.time = 40.0;
        in.triggered = true;
        CHECK_FALSE(sequence.step(s, in).has_value());
        in.triggered = false;
        in.hold = true;
        in.time = 40.1;
        CHECK_FALSE(sequence.step(s, in).has_value());
        CHECK_FALSE(sequence.waiting());
        in.next = true;
        CHECK_FALSE(sequence.step(s, in).has_value());
        in.next = false;
        in.bar = true;
        in.time = 41.0;
        CHECK(sequence.step(s, in).has_value());
    }
    const auto s = spec(picker(json::array({layers(24)}), {{"everyBars", 4}}));
    LookSequence sequence;
    sequence.begin(s, {}, {}, 0.0);
    int changes = 0;
    for (int bars = 1; bars <= 12; ++bars) {
        LookInputs in;
        in.time = 2.0 * bars;
        in.bar = true;
        changes += sequence.step(s, in).has_value() ? 1 : 0;
    }
    CHECK(changes == 3);
}

TEST_CASE("the signals: a level rising through the threshold, an event, a bar line", "[looks][adr3391]") {
    signals::SignalBus bus;
    const auto level = bus.declare("audio.bass");
    const auto pad = bus.declare("control.pad", 0.0f, 1.0f, true);
    const auto energy = bus.declare("audio.energy");
    const auto beat = bus.declare("beat.pulse", 0.0f, 1.0f, true);
    const auto bar = bus.declare("beat.bar");
    const auto s = spec(picker(json::array({layers(3)}), {{"triggers", {{{"signal", "audio.bass"}, {"threshold", 0.6}}, {{"signal", "control.pad"}}, {{"signal", "not.there"}}}},
                                                         {"energy", {{"signal", "audio.energy"}}}}));
    LookEars ears;
    const auto hear = [&](float bass, std::optional<float> hit, float phase, const std::vector<bool>& heard = {}) {
        bus.clearEvents();
        bus.set(level, bass);
        bus.set(bar, phase);
        bus.set(energy, 0.7f);
        if (hit) {
            bus.setEvent(pad, true, *hit);
        }
        LookInputs in;
        ears.listen(s, bus, in, heard);
        return in;
    };
    CHECK_FALSE(hear(0.9f, {}, 0.5f).triggered); // it was already up
    CHECK_FALSE(hear(0.2f, {}, 0.9f).triggered);
    const auto up = hear(0.6f, {}, 0.05f);
    CHECK(up.triggered);
    CHECK(up.bar);
    CHECK(up.energy == Approx(0.7f));
    CHECK_FALSE(hear(0.9f, {}, 0.1f).triggered);
    CHECK(hear(0.9f, 0.8f, 0.2f).triggered);
    CHECK_FALSE(hear(0.9f, 0.3f, 0.3f).triggered); // too soft
    CHECK_FALSE(hear(0.9f, 0.8f, 0.4f, {true, false, true}).triggered); // one it is told not to hear
    bus.setEvent(beat, true);
    LookInputs in;
    ears.listen(s, bus, in);
    CHECK(in.beat);
}

TEST_CASE("opacities that show shares: no dip, whichever layer is on top and however many are part way", "[looks][adr3391]") {
    const std::vector<int> order{2, 0, 1, 3};
    const std::vector<bool> back(4, true);
    const auto shown = [&](const std::vector<float>& shares, const std::vector<bool>& background) {
        const auto o = layerOpacities(shares, order, background);
        std::vector<float> seen(shares.size(), 0.0f);
        for (std::size_t i = 0; i < shares.size(); ++i) { // drawn in order, each covering what is under it
            seen[i] = o[i];
            for (std::size_t j = 0; j < shares.size(); ++j) {
                if (order[j] > order[i]) {
                    seen[i] *= 1.0f - o[j];
                }
            }
        }
        return seen;
    };
    for (const auto& shares : std::vector<std::vector<float>>{{1, 0, 0, 0}, {0.3f, 0.7f, 0, 0}, {0.7f, 0, 0, 0.3f}, {0.2f, 0.3f, 0.1f, 0.4f}, {0, 0, 0.999f, 0.001f}}) {
        const auto seen = shown(shares, back);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(seen[i] == Approx(shares[i]).margin(1e-5));
        }
    }
    CHECK(layerOpacities({0.25f, 0.75f}, {0, 1}, {true, true}) == std::vector<float>{1.0f, 0.75f}); // the lower one stays whole
    // Going to nothing, or to an effect over the picture, the background layer uncovers what is under it by its share.
    CHECK(layerOpacities({0.4f, 0.6f}, {0, 1}, {true, false}) == std::vector<float>{0.4f, 0.6f});
}

TEST_CASE("a look comes in by its shares and numbers, from wherever the last stood", "[looks][adr3391]") {
    json slots = json::array({layers(3), values(3, "cut"), values(3, "soft"),
                              {{"name", "r"}, {"kind", "range"}, {"parameter", "p/r"}, {"min", 0.0}, {"max", 4.0}}});
    slots[2]["blend"] = true;
    const auto s = spec(picker(slots));
    const Look a = s.lookFromJson({{"world", "world0"}, {"cut", "0"}, {"soft", "0"}, {"r", 0.0}});
    const Look b = s.lookFromJson({{"world", "world1"}, {"cut", "2"}, {"soft", "2"}, {"r", 4.0}});
    const LookMix half = blendMix(s, mixOf(s, a), b, 0.5f);
    CHECK(half[0] == std::vector<float>{0.5f, 0.5f, 0.0f});
    CHECK(half[1] == std::vector<float>{2.0f}); // a choice among values is cut
    CHECK(half[2] == std::vector<float>{1.0f}); // unless it is asked to blend
    CHECK(half[3] == std::vector<float>{2.0f});
    const LookMix on = blendMix(s, half, s.lookFromJson({{"world", "world2"}}), 0.5f);
    CHECK(on[0] == std::vector<float>{0.25f, 0.25f, 0.5f});
    CHECK(on[3] == half[3]); // it says nothing of that slot
    CHECK(blendMix(s, half, b, 1.0f) == mixOf(s, b));
    CHECK(easeLook(0.0, 2.0f) == 0.0f);
    CHECK(easeLook(1.0, 2.0f) == 0.5f);
    CHECK(easeLook(2.0, 2.0f) == 1.0f);
    CHECK(easeLook(0.0, 0.0f) == 1.0f);
}

TEST_CASE("the memory is written by names and holds 256", "[looks][adr3391]") {
    const auto s = spec(picker(json::array({layers(24), values(20, "a")})));
    LookSequence sequence;
    sequence.begin(s, {}, {}, 0.0);
    for (int i = 0; i < 300; ++i) {
        LookInputs in;
        in.time = i;
        in.next = true;
        REQUIRE(sequence.step(s, in).has_value());
    }
    CHECK(sequence.memory().looks.size() == kMaxLookMemory);
    CHECK(sequence.memory().picks == 301);
    const json written = sequence.memory().toJson(s);
    const LookMemory back = LookMemory::fromJson(s, json::parse(written.dump()));
    CHECK(back.looks == sequence.memory().looks);
    CHECK(back.picks == 301);
    // The slot's options in another order, one gone: the looks are still the same ones.
    json turned = picker(json::array({layers(24), values(20, "a")}));
    std::reverse(turned["slots"][0]["options"].begin(), turned["slots"][0]["options"].end());
    turned["slots"][0]["options"].erase(0); // world23
    const auto s2 = spec(turned);
    const LookMemory moved = LookMemory::fromJson(s2, written);
    CHECK(moved.looks.size() == kMaxLookMemory);
    for (std::size_t i = 0; i < moved.looks.size(); ++i) {
        const json now = s2.lookToJson(moved.looks[i]);
        const json was = s.lookToJson(back.looks[i]);
        CHECK(now.value("world", std::string("world23")) == was.at("world").get<std::string>());
        CHECK(now.at("a") == was.at("a"));
    }
    sequence.forget();
    CHECK(sequence.memory().looks.size() == 1);
    CHECK(LookMemory::fromJson(s, json("junk")).looks.empty());
}

TEST_CASE("a picker's block reads back as it was written, and says what is wrong", "[looks][adr3391]") {
    json full = picker(json::array({layers(3), values(3, "a"),
                                    {{"name", "r"}, {"kind", "range"}, {"parameter", "p/r"}, {"min", 0}, {"max", 5}, {"whole", true}}}),
                       {{"startOn", "bar"}, {"triggers", {{{"signal", "beat.phrasePulse"}, {"threshold", 0.4}}}}, {"every", 30.0}, {"everyBars", 8},
                        {"energy", {{"signal", "audio.energy"}, {"bias", 0.25}}}, {"hold", true}, {"keepMemory", false},
                        {"start", {{"world", "world2"}}}, {"favourites", {{{"name", "opening"}, {"look", {{"world", "world1"}, {"r", 3}}}}}}});
    full["slots"][0]["options"].push_back({{"name", "none"}});
    full["slots"][0]["options"][0]["family"] = "dark";
    full["slots"][0]["options"][0]["energy"] = 0.0;
    const auto s = spec(full);
    CHECK(s.slots[2].choices() == 6);
    CHECK(spec(s.toJson()).toJson() == s.toJson());
    CHECK(s.toJson().at("favourites").at(0).at("look") == json{{"world", "world1"}, {"r", 3.0}});

    const auto refused = [&](auto&& change) {
        json j = full;
        change(j);
        const auto r = lookPickersFromJson(json::array({j}));
        REQUIRE_FALSE(r.has_value());
        return r.error().message;
    };
    CHECK(refused([](json& j) { j["slots"] = json::array(); }).find("slots") != std::string::npos);
    CHECK(refused([](json& j) { j["transitoin"] = 2; }).find("transitoin") != std::string::npos);
    CHECK(refused([](json& j) { j["noRepeat"] = 0; }).find("noRepeat") != std::string::npos);
    CHECK(refused([](json& j) { j["name"] = "a/b"; }).find("name") != std::string::npos);
    CHECK(refused([](json& j) { j["slots"][1].erase("parameter"); }).find("parameter") != std::string::npos);
    CHECK(refused([](json& j) { j["slots"][1]["options"][0]["value"] = {1, 2}; }).find("value") != std::string::npos);
    CHECK(refused([](json& j) { j["slots"][1]["name"] = "world"; }).find("two slots") != std::string::npos);
    CHECK(refused([](json& j) { j["slots"][2]["max"] = 0; }).find("max") != std::string::npos);
    CHECK(refused([](json& j) { j["slots"][2]["parameter"] = "p/a"; }).find("p/a") != std::string::npos);
    CHECK(refused([](json& j) { j["start"]["world"] = "gone"; }).find("gone") != std::string::npos);
    CHECK(refused([](json& j) { j.erase("favourites"); j["slots"][0]["options"][1]["layer"] = "world0"; j["slots"][0]["options"][1]["name"] = "again"; })
              .find("twice") != std::string::npos);
    CHECK_FALSE(lookPickersFromJson(json::array({full, full})).has_value());
    CHECK(lookPickersFromJson(json()).value().empty());
}
