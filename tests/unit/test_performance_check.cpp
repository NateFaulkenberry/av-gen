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
    std::vector<float> smile;
    std::function<void(json&)> notes = [](json&) {};
    std::vector<double> strikes;
    bool loop = false;
};

ai::PerformanceReport check(const std::string& name, const Broken& b) {
    RigClip clip = clipOf("act", b.pose, b.frames);
    clip.smile = b.smile;
    const auto glb = writeRigGlb("check_" + name, biped::joints(), {clip});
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
    // Somebody it looks at, three metres in front, a little to the side.
    const auto looksAt = [](const glm::vec3& place) {
        return [place](json& n) {
            n["looks"] = {{{"joint", "head"}, {"what", "somebody"}, {"at", 1.0}, {"frame", 30}, {"point", {place.x, place.y, place.z}}}};
        };
    };
    SECTION("a head turned away from what it looks at") {
        Broken b;
        b.notes = looksAt({0.3f, 1.4f, 3.0f});
        CHECK(check("looking", b).findings.empty());
        b.notes = looksAt({3.0f, 1.4f, 3.0f});
        only("gaze", b);
    }
    SECTION("a face that does something else") {
        Broken b;
        std::vector<float> weights;
        for (int f = 0; f < kFrames; ++f) {
            weights.push_back(f < 30 ? 0.0f : 0.8f);
        }
        b.smile = weights;
        b.notes = [&](json& n) { n["face"]["Smile"] = weights; };
        const auto good = check("smiling", b);
        CHECK(good.findings.empty());
        CHECK(good.measured.at("faceOff") == 0.0);
        b.notes = [&](json& n) { n["face"]["Frown"] = weights; }; // the clip has no such shape
        only("face", b);
        b.smile[40] = 0.5f;
        b.notes = [&](json& n) { n["face"]["Smile"] = weights; };
        only("face", b);
        b.smile.clear(); // the face was lost on the way
        only("face", b);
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

TEST_CASE("a published clip whose face is not the take's is not the same clip", "[ai][performance][adr3286]") {
    const PoseAt still = [](double t) { return atEase(t); };
    RigClip clip = clipOf("act", still, 31);
    const auto bare = writeRigGlb("face_bare", biped::joints(), {clip});
    clip.smile.assign(31, 0.0f);
    clip.smile[20] = 0.7f;
    const auto take = writeRigGlb("face_take", biped::joints(), {clip});
    const auto same = writeRigGlb("face_same", biped::joints(), {clip});
    clip.smile[20] = 0.6f;
    const auto other = writeRigGlb("face_other", biped::joints(), {clip});
    REQUIRE(ai::compareClips(take, same, "act", 30.0).has_value());
    CHECK(*ai::compareClips(take, same, "act", 30.0) < 0.001);
    const auto lost = ai::compareClips(take, bare, "act", 30.0);
    REQUIRE_FALSE(lost.has_value());
    CHECK(lost.error().message.find("other shapes") != std::string::npos);
    const auto changed = ai::compareClips(take, other, "act", 30.0);
    REQUIRE_FALSE(changed.has_value());
    CHECK(changed.error().message.find("'Smile'") != std::string::npos);
    for (const auto& f : {bare, take, same, other}) {
        std::filesystem::remove(f);
    }
}

TEST_CASE("two hands that meet are measured skin to skin", "[ai][performance][adr3285]") {
    // Two of the same body face to face; the second a little lower. A hand is a box 6 cm across.
    const PoseAt still = [](double) { return stand(Stander{}); };
    const PoseAt lower = [](double) {
        Stander s;
        s.hips.y -= 0.015f;
        return stand(s);
    };
    const glm::vec3 hand = placesOf(still(0.0))[biped::HandR];
    const auto one = writeRigGlb("palm_one", biped::joints(), {clipOf("act", still, 31)});
    const auto two = writeRigGlb("palm_two", biped::joints(), {clipOf("act", lower, 31)});
    const auto notesOne = ai::readMadeTake(notesOf("act", still, 31));
    const auto notesTwo = ai::readMadeTake(notesOf("act", lower, 31));
    REQUIRE((notesOne && notesTwo));
    const auto meet = [&](float between) {
        const ai::Palm a{one, &*notesOne, "hand.r", {"hand.r"}, {}, {}, 0.0f, 1.0f};
        const ai::Palm b{two, &*notesTwo, "hand.r", {"hand.r"}, {}, {2.0f * hand.x + 0.015f, 2.0f * hand.z + between}, 180.0f, 1.0f};
        auto r = ai::measurePalms(a, b, 0.4, 0.55);
        INFO((r ? std::string{} : r.error().message));
        REQUIRE(r.has_value());
        return *r;
    };
    const ai::PalmMeeting met = meet(0.06f);
    CHECK(met.moments.size() == 6); // both ends, and every frame between
    CHECK(met.moments.front().at == 0.4);
    CHECK(met.moments.back().at == 0.55);
    CHECK(met.height > 1.2f);
    const float reach = ai::palmReach(met.height);
    for (const auto& m : met.moments) {
        CHECK(m.apart < 0.001f);
        CHECK(m.inside < 0.001f);
    }
    // Where they touch, in the hand's own space: on the side that faces the other.
    CHECK(std::abs(met.first.z - 0.03f) < 0.001f);
    CHECK(std::abs(met.second.z - 0.03f) < 0.001f);
    const auto apart = meet(0.08f).moments.front();
    CHECK(std::abs(apart.apart - 0.02f) < 0.001f);
    CHECK(apart.apart > reach);
    const auto inside = meet(0.03f).moments.front();
    CHECK(std::abs(inside.inside - 0.015f) < 0.001f); // the shortest way out
    CHECK(inside.apart == 0.0f);
    CHECK(inside.inside > reach);
    std::filesystem::remove(one);
    std::filesystem::remove(two);
}

TEST_CASE("a hand on a thing: how near, how deep, and whether it lies still", "[ai][performance][adr3287]") {
    const PoseAt still = [](double) { return stand(Stander{}); };
    const PoseAt drifts = [](double u) {
        Stander s;
        s.hips.x += static_cast<float>(0.1 * u);
        return stand(s);
    };
    const glm::vec3 hand = placesOf(still(0.0))[biped::HandR];
    const auto rests = writeRigGlb("rest_still", biped::joints(), {clipOf("act", still, 31)});
    const auto slides = writeRigGlb("rest_slides", biped::joints(), {clipOf("act", drifts, 31)});
    const auto notesStill = ai::readMadeTake(notesOf("act", still, 31));
    const auto notesSlides = ai::readMadeTake(notesOf("act", drifts, 31));
    REQUIRE((notesStill && notesSlides));
    const ai::Palm palm{rests, &*notesStill, "hand.r", {"hand.r"}, {}, {}, 0.0f, 1.0f};
    // The front of the hand's box is 3 cm before the joint; the wall's back is `off` further.
    const auto wall = [&](float off) { return ai::StageBox{.at = {hand.x, hand.z + 0.03f + off + 0.05f}, .size = {4.0f, 3.0f, 0.1f}}; };
    const auto on = [&](const ai::Palm& p, const ai::StageBox& box) {
        const auto r = ai::measurePalm(p, box, 0.1, 0.9);
        INFO((r ? std::string{} : r.error().message));
        REQUIRE(r.has_value());
        CHECK(r->moments.size() >= 24);
        return *r;
    };
    const auto lies = on(palm, wall(0.0f));
    for (const auto& m : lies.moments) {
        CHECK(m.apart < 0.001f);
        CHECK(m.inside < 0.001f);
        CHECK(m.moved < 0.001f);
    }
    CHECK(std::abs(on(palm, wall(0.02f)).moments.front().apart - 0.02f) < 0.001f);
    CHECK(std::abs(on(palm, wall(-0.02f)).moments.front().inside - 0.02f) < 0.001f);
    // The same wall, made along the other axis and turned.
    ai::StageBox turned = wall(-0.02f);
    turned.size = {0.1f, 3.0f, 4.0f};
    turned.turn = 90.0f;
    CHECK(std::abs(on(palm, turned).moments.front().inside - 0.02f) < 0.001f);
    const ai::Palm moving{slides, &*notesSlides, "hand.r", {"hand.r"}, {}, {}, 0.0f, 1.0f};
    CHECK(on(moving, wall(0.0f)).moments.back().moved > 0.05f);
    // The body in it, though the hand is not looked at.
    const auto clear = ai::measureThrough(palm, ai::StageBox{.at = {0.0f, 3.0f}, .size = {1.0f, 3.0f, 0.1f}});
    const auto in = ai::measureThrough(palm, ai::StageBox{.at = {0.0f, 0.0f}, .size = {4.0f, 3.0f, 0.1f}});
    REQUIRE((clear && in));
    CHECK(clear->inside == 0.0f);
    CHECK(in->inside > 0.02f);
    std::filesystem::remove(rests);
    std::filesystem::remove(slides);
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
    bad([](json& n) { n["looks"] = {{{"joint", "head"}, {"what", "x"}, {"at", 0}, {"frame", 1}, {"point", {0, 0}}}}; });
    bad([](json& n) { n["face"] = {{"Smile", {0, 1}}}; }); // two weights for five frames
}
