// What a finished performance is measured for (ADR-3282): each finding has a clip broken in that one way, and is the only one it gets.

#include "ai/performance_check.hpp"
#include "support/made_up_take.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <functional>
#include <set>

using namespace avgen;
using nlohmann::json;
using namespace testsupport;

namespace {

constexpr int kFrames = 61;

struct Broken {
    PoseAt pose = [](double t) { return atEase(t); };
    int frames = kFrames;
    std::function<void(json&)> notes = [](json&) {};
    std::vector<double> strikes;
    bool loop = false;
};

ai::PerformanceReport check(const std::string& name, const Broken& b) {
    const auto glb = writeRigGlb("check_" + name, biped::joints(), {clipOf("act", b.pose, b.frames)});
    json notes = notesOf("act", b.pose, b.frames);
    b.notes(notes);
    const auto made = ai::readMadeTake(notes);
    INFO((made ? std::string{} : made.error().message));
    REQUIRE(made.has_value());
    auto r = ai::checkTake(glb, *made, b.strikes, b.loop);
    std::filesystem::remove(glb);
    INFO((r ? std::string{} : r.error().message));
    REQUIRE(r.has_value());
    return *r;
}

std::set<std::string> codes(const ai::PerformanceReport& r) {
    std::set<std::string> out;
    for (const auto& f : r.findings) {
        out.insert(f.code);
    }
    return out;
}

void only(const std::string& code, const Broken& b) {
    const ai::PerformanceReport r = check(code, b);
    INFO(r.toJson().dump(1));
    CHECK(codes(r) == std::set<std::string>{code});
}

} // namespace

TEST_CASE("a sound performance has no findings", "[ai][performance][adr3282]") {
    Broken b;
    b.notes = [](json& n) { n["contacts"] = {{{"joint", "foot.l"}, {"kind", "foot"}, {"from", 0.0}, {"to", 2.0}}}; };
    b.loop = true; // it ends as it began
    const ai::PerformanceReport r = check("sound", b);
    INFO(r.toJson().dump(1));
    CHECK(r.findings.empty());
    CHECK(r.notes.empty());
    CHECK(r.toJson().at("clean") == true);
}

TEST_CASE("each fault is found, and nothing else is", "[ai][performance][adr3282]") {
    SECTION("a foot that slides") {
        Broken b;
        b.pose = [](double t) {
            Stander s;
            s.left.x += 0.05f * static_cast<float>(t);
            return stand(s);
        };
        only("foot_slide", b);
    }
    SECTION("a foot that leaves the place it is said to stand on") {
        Broken b;
        b.pose = [](double t) {
            Stander s;
            s.left.x += 0.012f * static_cast<float>(t);
            return stand(s);
        };
        b.notes = [](json& n) { n["contacts"] = {{{"joint", "foot.l"}, {"from", 0.0}, {"to", 2.0}}}; };
        only("foot_moves", b);
    }
    SECTION("feet that stand in the clip and slide along its path") {
        Broken b;
        b.notes = [](json& n) {
            for (int f = 0; f < kFrames; ++f) {
                n["path"].push_back({f / 30.0, 0.0, 0.05 * f / 30.0, 0.0});
            }
        };
        only("foot_slide", b);
    }
    SECTION("a head that snaps round") {
        Broken b;
        b.pose = [](double t) {
            auto p = atEase(t);
            p[biped::Head].rotation = glm::angleAxis(t > 1.0 ? 1.2f : 0.0f, glm::vec3(0.0f, 1.0f, 0.0f));
            return p;
        };
        only("turn", b);
        b.strikes = {1.05}; // a sudden move the performance asks for
        CHECK(check("strike", b).findings.empty());
        b.strikes = {1.6};
        CHECK(codes(check("strike_elsewhere", b)) == std::set<std::string>{"turn"});
    }
    SECTION("an arm that grows") {
        Broken b;
        b.pose = [](double t) {
            auto p = atEase(t);
            p[biped::HandL].position.y -= 0.02f * static_cast<float>(t);
            return p;
        };
        only("stretch", b);
    }
    SECTION("a foot through the floor") {
        Broken b;
        b.pose = [](double t) {
            Stander s;
            const float down = 0.09f * static_cast<float>(std::min(t, 1.0));
            s.left.y -= down;
            s.right.y -= down;
            s.hips.y -= down;
            return stand(s);
        };
        only("floor", b);
    }
    SECTION("a hand that does not get there") {
        Broken b;
        b.notes = [](json& n) {
            const json at = n["joints"]["hand.l"][30];
            n["asked"] = {{{"joint", "hand.l"}, {"side", "L"}, {"at", 1.0}, {"frame", 30}, {"point", {at[0].get<double>() + 0.05, at[1], at[2]}}}};
        };
        only("reach", b);
    }
    SECTION("a loop that jumps") {
        Broken b;
        b.pose = [](double t) { return atEase(0.25 * t); };
        CHECK(check("no_loop", b).findings.empty());
        b.loop = true;
        only("loop", b);
    }
    SECTION("a clip of another length") {
        Broken b;
        b.notes = [](json& n) { n["seconds"] = 3.0; };
        only("length", b);
    }
    SECTION("a joint that is not where it was made") {
        Broken b;
        b.notes = [](json& n) { n["joints"]["head"][20][0] = n["joints"]["head"][20][0].get<double>() + 0.001; };
        only("engine", b);
    }
}

TEST_CASE("a body that never moves its weight is a note, not a finding", "[ai][performance][adr3282]") {
    Broken b;
    b.frames = 151;
    b.pose = [](double t) {
        auto p = atEase(t, 0.0f);
        p[biped::ArmL].rotation = glm::angleAxis(0.5f * static_cast<float>(std::sin(t)), glm::vec3(1.0f, 0.0f, 0.0f));
        return p;
    };
    const ai::PerformanceReport r = check("bolted", b);
    INFO(r.toJson().dump(1));
    CHECK(r.findings.empty());
    REQUIRE(r.notes.size() == 1);
    CHECK(r.notes[0].find("weight") != std::string::npos);
    b.pose = [](double t) { return atEase(t, 0.05f); };
    CHECK(check("shifting", b).notes.empty());
}

TEST_CASE("a take's notes are read as untrusted", "[ai][performance][adr3282]") {
    const json good = notesOf("act", [](double t) { return atEase(t); }, 5);
    REQUIRE(ai::readMadeTake(good).has_value());
    const auto bad = [&](const std::function<void(json&)>& change) {
        json n = good;
        change(n);
        CHECK_FALSE(ai::readMadeTake(n).has_value());
    };
    bad([](json& n) { n["frames"] = 2000000000; });
    bad([](json& n) { n["frames"] = -4; });
    bad([](json& n) { n["fps"] = 0; });
    bad([](json& n) { n["unit"] = 0; });
    bad([](json& n) { n["joints"]["head"].push_back({0, 0, 0}); });
    bad([](json& n) { n["joints"]["head"][2] = {0, 0}; });
    bad([](json& n) { n["joints"]["head"][2] = {0, 0, 1e300}; });
    bad([](json& n) { n["path"] = {{0, 0, 0, 0}}; });
    bad([](json& n) { n["clip"] = std::string(5000, 'a'); });
    bad([](json& n) { n.erase("feet"); });
    bad([](json& n) { n = json::array(); });
    bad([](json& n) { n["asked"] = {{{"joint", 3}}}; });
}
