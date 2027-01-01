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
    std::vector<std::pair<double, double>> trembles;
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
    auto r = ai::checkTake(glb, *made, {b.strikes, b.trembles, b.loop});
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
    // ADR-3289: what a filmed clip is full of.
    SECTION("a hand that is somewhere else one frame later") {
        Broken b;
        const auto swing = [](float jump) {
            return [jump](double t) {
                auto p = atEase(t);
                p[biped::ArmL].rotation = glm::angleAxis((0.3f * static_cast<float>(std::sin(3.0 * t))) + (t > 1.0 ? jump : 0.0f), glm::vec3(1.0f, 0.0f, 0.0f));
                return p;
            };
        };
        b.pose = swing(0.0f);
        CHECK(check("swing", b).findings.empty());
        b.pose = swing(-0.35f);
        only("jump", b);
        b.strikes = {1.05};
        CHECK(check("jump_strike", b).findings.empty());
    }
    SECTION("a step that takes one frame") {
        Broken b;
        const auto step = [](double seconds) {
            return [seconds](double t) {
                Stander s;
                const double u = std::clamp((t - 1.0) / seconds, 0.0, 1.0);
                s.left.x += 0.10f * static_cast<float>(u * u * (3.0 - (2.0 * u)));
                s.left.y += 0.05f * static_cast<float>(std::sin(3.14159 * u));
                return stand(s);
            };
        };
        b.pose = step(0.3);
        CHECK(check("step", b).findings.empty());
        b.pose = step(0.02);
        b.strikes = {1.0}; // no foot is excused for being quick
        const auto r = check("quick step", b);
        INFO(r.toJson().dump(1));
        CHECK(codes(r) == std::set<std::string>{"foot_slide", "jump"}); // on the floor before it and after it
    }
    SECTION("a foot that stands on air") {
        Broken b;
        const auto over = [](float up) {
            return [up](double) {
                Stander s;
                s.left.y += up;
                return stand(s);
            };
        };
        b.pose = over(0.03f);
        only("hover", b);
        b.pose = over(0.008f); // a sole's own thickness
        CHECK(check("nearly down", b).findings.empty());
        b.pose = over(0.15f); // held up: it is not standing
        CHECK(check("held up", b).findings.empty());
    }
    SECTION("a hand that shakes") {
        Broken b;
        const auto shake = [](float size) {
            return [size](double t) {
                auto p = atEase(t);
                // a different amount each frame, there and back: no wave of its own
                const auto f = static_cast<int>(std::lround(t * 30.0));
                const float wild = static_cast<float>((f * 7919) % 13) / 6.0f - 1.0f;
                p[biped::ArmL].rotation = glm::angleAxis((f % 2 == 0 ? size : -size) * (0.5f + (0.5f * wild)), glm::vec3(1.0f, 0.0f, 0.0f));
                return p;
            };
        };
        b.pose = shake(0.0005f);
        CHECK(check("steady", b).findings.empty());
        b.pose = shake(0.008f);
        only("shake", b);
        b.trembles = {{0.0, 2.0}}; // a performance may say it trembles
        CHECK(check("tremble", b).findings.empty());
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
    // A thing that gives way: a hand that stays is left by it, and one that goes along lies still on it.
    ai::StageBox caught = wall(0.0f);
    caught.gives = {0.0f, 0.0f, 0.2f};
    caught.givesFrom = 0.1;
    caught.givesTo = 0.5;
    const auto left = on(palm, caught);
    CHECK(left.moments.front().apart < 0.001f);
    CHECK(std::abs(left.moments.back().apart - 0.2f) < 0.001f);
    CHECK(std::abs(left.moments.back().moved - 0.2f) < 0.001f);
    const PoseAt goes = [&](double u) {
        Stander s;
        s.hips += caught.gone(u);
        return stand(s);
    };
    const auto along = writeRigGlb("rest_goes", biped::joints(), {clipOf("act", goes, 31)});
    const auto notesGoes = ai::readMadeTake(notesOf("act", goes, 31));
    REQUIRE(notesGoes);
    for (const auto& m : on(ai::Palm{along, &*notesGoes, "hand.r", {"hand.r"}, {}, {}, 0.0f, 1.0f}, caught).moments) {
        CHECK(m.apart < 0.002f);
        CHECK(m.inside < 0.002f);
        CHECK(m.moved < 0.002f);
    }
    std::filesystem::remove(along);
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

TEST_CASE("a hand that goes into the body is found, and how deep", "[ai][performance][adr3289]") {
    const auto at = [](float inwards) {
        return [inwards](double t) {
            auto p = atEase(t);
            // The left hand's box, 6 cm wide, brought to the box at the spine.
            const glm::vec3 to = glm::vec3(0.03f, 0.03f, 0.06f - (inwards * static_cast<float>(std::min(t, 1.0)))) - p[biped::ArmL].position;
            p[biped::HandL].position = to;
            return p;
        };
    };
    const std::vector<ai::BodyPart> arms{{"the left hand", {"hand.l"}}};
    const std::vector<ai::BodyPart> body{{"the trunk", {"hips", "spine"}}, {"the head", {"head"}}};
    const auto measure = [&](const std::string& name, float inwards) {
        const auto glb = writeRigGlb("inside_" + name, biped::joints(), {clipOf("act", at(inwards), 61)});
        const auto made = ai::readMadeTake(notesOf("act", at(inwards), 61));
        REQUIRE(made.has_value());
        auto r = ai::measureInside(glb, *made, {}, arms, body);
        std::filesystem::remove(glb);
        INFO((r ? std::string{} : r.error().message));
        REQUIRE(r.has_value());
        ai::PerformanceReport report;
        ai::findInside(report, *made, *r);
        return std::pair{*r, report};
    };
    const auto [none, clean] = measure("not", -0.01f);
    CHECK(none.empty());
    CHECK(clean.findings.empty());
    const auto [some, touched] = measure("a_little", 0.02f);
    REQUIRE(some.size() == 1);
    CHECK(some.front().in == "the trunk");
    CHECK(some.front().depth > 0.0f);
    CHECK(some.front().depth <= 0.0301f); // the boxes are 6 cm
    CHECK(touched.findings.empty());      // fur and sleeves give that much
    const std::vector<ai::Inside> deep{{"the left hand", "the trunk", "hand.l", 0.08f, 0.5}};
    const auto made = ai::readMadeTake(notesOf("act", at(0.0f), 61));
    REQUIRE(made.has_value());
    ai::PerformanceReport report;
    ai::findInside(report, *made, deep);
    REQUIRE(report.findings.size() == 1);
    CHECK(report.findings.front().code == "inside");
}

TEST_CASE("a hand that goes through its own leg on the way is found, though a hand is thin and is out again", "[ai][performance][adr3388]") {
    // The boxes here are 6 cm wide, about as thick as a hand: nowhere is it 60 mm deep. It goes from in front of the thigh to behind it. The leg is two
    // boxes beside each other, so that a hand can be in it by more than a corner.
    const auto through = [](float beside) {
        return [beside](double t) {
            auto p = atEase(t);
            const float u = std::clamp((static_cast<float>(t) - 0.7f) / 0.6f, 0.0f, 1.0f);
            p[biped::ShinL].position = glm::vec3(0.05f, 0.0f, 0.0f);
            p[biped::HandL].position = p[biped::ThighL].position + glm::vec3(0.025f + beside, 0.03f, 0.23f - (0.40f * u)) - p[biped::Spine].position - p[biped::ArmL].position;
            return p;
        };
    };
    const std::vector<ai::BodyPart> arms{{"the left hand", {"hand.l"}}};
    const std::vector<ai::BodyPart> body{{.name = "the left leg", .joints = {"thigh.l", "shin.l"}, .gives = 0.015f}};
    const auto measure = [&](const std::string& name, float beside) {
        const auto glb = writeRigGlb("through_" + name, biped::joints(), {clipOf("act", through(beside), 61)});
        const auto made = ai::readMadeTake(notesOf("act", through(beside), 61));
        REQUIRE(made.has_value());
        const auto r = ai::measureInside(glb, *made, {}, arms, body);
        std::filesystem::remove(glb);
        INFO((r ? std::string{} : r.error().message));
        REQUIRE(r.has_value());
        ai::PerformanceReport report;
        ai::findInside(report, *made, *r);
        return report;
    };
    const auto hit = measure("it", 0.0f);
    REQUIRE(hit.findings.size() == 1);
    INFO(hit.findings.front().what);
    CHECK(hit.findings.front().code == "inside");
    CHECK(hit.findings.front().what.find("the left leg") != std::string::npos);
    CHECK(hit.findings.front().what.find("from ") != std::string::npos);
    CHECK(hit.findings.front().at > 0.7);
    CHECK(hit.findings.front().at < 1.3);
    CHECK(measure("beside", 0.25f).findings.empty());
    CHECK(measure("edge", 0.055f).findings.empty()); // only its edge goes into the leg
}

TEST_CASE("a hand that hangs behind its own leg is found, and one beside it or swinging past is not", "[ai][performance][adr3299]") {
    // The hand's place from its hip: out, up, forward.
    const auto measure = [](const std::string& name, bool left, const std::function<glm::vec3(double)>& from, float yaw = 0.0f) {
        const float k = left ? 1.0f : -1.0f;
        const PoseAt pose = [=](double t) {
            Stander s;
            s.yaw = yaw;
            const glm::quat turn = glm::angleAxis(yaw, glm::vec3(0.0f, 1.0f, 0.0f));
            s.left = turn * s.left;
            s.right = turn * s.right;
            auto p = stand(s);
            const auto arm = left ? biped::ArmL : biped::ArmR;
            const auto spine = p[biped::Spine].position;
            const glm::vec3 d = from(t);
            p[left ? biped::HandL : biped::HandR].position = p[left ? biped::ThighL : biped::ThighR].position + glm::vec3(k * d.x, d.y, d.z) - spine - p[arm].position;
            return p;
        };
        const auto glb = writeRigGlb("behind_" + name, biped::joints(), {clipOf("act", pose, kFrames)});
        const auto made = ai::readMadeTake(notesOf("act", pose, kFrames));
        REQUIRE(made.has_value());
        const std::vector<ai::HandAndLeg> sides{{{"the left hand", {"hand.l"}}, {"the left leg", {"thigh.l"}}, "shin.l", "thigh.r", true},
                                                {{"the right hand", {"hand.r"}}, {"the right leg", {"thigh.r"}}, "shin.r", "thigh.l", false}};
        const auto r = ai::measureBehind(glb, *made, {}, sides);
        std::filesystem::remove(glb);
        INFO((r ? std::string{} : r.error().message));
        REQUIRE(r.has_value());
        ai::PerformanceReport report;
        ai::findBehind(report, *r);
        return report;
    };
    const auto still = [](glm::vec3 p) { return [p](double) { return p; }; };
    for (const bool left : {true, false}) {
        for (const float yaw : {0.0f, 1.2f}) {
            const std::string who = fmt::format("{}_{}", left, yaw > 0.0f);
            const auto behind = measure("in_" + who, left, still({0.0f, -0.2f, -0.12f}), yaw);
            REQUIRE(behind.findings.size() == 1);
            CHECK(behind.findings.front().code == "behind");
            CHECK(behind.findings.front().joint == (left ? "hand.l" : "hand.r"));
            CHECK(measure("between_" + who, left, still({-0.08f, -0.2f, -0.06f}), yaw).findings.size() == 1);
            CHECK(measure("beside_" + who, left, still({0.14f, -0.2f, -0.05f}), yaw).findings.empty());
            CHECK(measure("front_" + who, left, still({0.0f, -0.2f, 0.12f}), yaw).findings.empty());
            CHECK(measure("seat_" + who, left, still({0.0f, 0.02f, -0.12f}), yaw).findings.empty()); // a back pocket
            CHECK(measure("past_" + who, left, [](double t) { return glm::vec3(t > 1.0 && t < 1.15 ? 0.0f : 0.14f, -0.2f, -0.12f); }, yaw).findings.empty());
        }
    }
}

namespace {

// Two bent arms on one chest, held out to the sides: what `measureArms` reads and nothing else.
struct Arms {
    float turn = 0.0f;  // of the hand on the forearm, degrees, the palm up
    float wrist = 0.0f; // degrees
    float bend = 90.0f; // of the elbow
    float round = 0.0f; // the elbow about the line from shoulder to wrist
    float lift = 0.0f;  // the whole arm, degrees up
};
std::vector<RigJoint> armed() {
    std::vector<RigJoint> out{{"chest", -1, {0.0f, 1.4f, 0.0f}}};
    for (const float k : {1.0f, -1.0f}) {
        const std::string s = k > 0.0f ? ".l" : ".r";
        const int first = static_cast<int>(out.size());
        out.push_back({"upper" + s, 0, {0.18f * k, 0.0f, 0.0f}});
        out.push_back({"fore" + s, first, {0.28f * k, 0.0f, 0.0f}});
        out.push_back({"hand" + s, first + 1, {0.25f * k, 0.0f, 0.0f}});
        out.push_back({"index" + s, first + 2, {0.09f * k, 0.0f, 0.03f}});
        out.push_back({"middle" + s, first + 2, {0.09f * k, 0.0f, 0.0f}});
        out.push_back({"pinky" + s, first + 2, {0.09f * k, 0.0f, -0.03f}});
    }
    return out;
}
ai::PerformanceReport armsOf(const std::string& name, const std::function<std::pair<Arms, Arms>(double)>& way, bool fingers = true) {
    const std::vector<RigJoint> joints = armed();
    const auto pose = [&](double t) {
        std::vector<scene::Transform> p(joints.size());
        for (std::size_t j = 0; j < joints.size(); ++j) {
            p[j].position = joints[j].offset;
        }
        const auto [left, right] = way(t);
        for (const float k : {1.0f, -1.0f}) {
            const Arms& a = k > 0.0f ? left : right;
            const std::size_t u = k > 0.0f ? 1 : 7;
            const glm::vec3 up(0.0f, 1.0f, 0.0f);
            const glm::quat elbow = glm::angleAxis(glm::radians(-k * a.bend), up);
            const glm::vec3 line = glm::normalize(joints[u + 1].offset + (elbow * joints[u + 2].offset));
            p[u].rotation = glm::angleAxis(glm::radians(k * a.lift), glm::vec3(0.0f, 0.0f, 1.0f)) * glm::angleAxis(glm::radians(k * a.round), line);
            p[u + 1].rotation = elbow;
            p[u + 2].rotation = glm::angleAxis(glm::radians(-a.turn), glm::vec3(1.0f, 0.0f, 0.0f)) * glm::angleAxis(glm::radians(k * a.wrist), glm::vec3(0.0f, 0.0f, 1.0f));
        }
        return p;
    };
    constexpr int frames = 61;
    const auto glb = writeRigGlb("arms_" + name, joints, {clipOf("act", pose, frames)});
    ai::MadeTake made;
    made.clip = "act";
    made.frames = frames;
    made.seconds = 2.0;
    std::vector<ai::ArmJoints> arms{{"L", "upper.l", "fore.l", "hand.l", "index.l", "middle.l", "pinky.l", "chest"},
                                    {"R", "upper.r", "fore.r", "hand.r", "index.r", "middle.r", "pinky.r", "chest"}};
    if (!fingers) {
        arms[0].index = arms[0].middle = arms[0].pinky = arms[1].index = arms[1].middle = arms[1].pinky = {};
    }
    const auto r = ai::measureArms(glb, made, arms);
    std::filesystem::remove(glb);
    INFO((r ? std::string{} : r.error().message));
    REQUIRE(r.has_value());
    ai::PerformanceReport report;
    ai::findArms(report, made, *r);
    return report;
}
float eased(double t, double from, double to) {
    const auto u = static_cast<float>(std::clamp((t - from) / (to - from), 0.0, 1.0));
    return u * u * (3.0f - (2.0f * u));
}

} // namespace

TEST_CASE("an arm that does what no arm can is found", "[ai][performance][adr3291]") {
    using Codes = std::set<std::string>;
    const auto both = [](const Arms& a) { return std::pair{a, a}; };
    SECTION("two palms turned over and back, elbows that swing, wrists that bend: sound") {
        for (const bool fingers : {true, false}) {
            const auto r = armsOf("sound", [&](double t) {
                const float u = eased(t, 0.5, 1.2);
                return both({.turn = -70.0f + (160.0f * u), .wrist = 60.0f * u, .bend = 90.0f - (60.0f * u), .round = 80.0f * u});
            }, fingers);
            INFO(r.toJson().dump(1));
            CHECK(r.findings.empty());
            CHECK(std::abs(r.measured.at("arms").at("L").at("turnDegrees").at(0).get<float>() + 70.0f) <= 2.0f);
            CHECK(std::abs(r.measured.at("arms").at("R").at("turnDegrees").at(1).get<float>() - 90.0f) <= 2.0f);
        }
    }
    SECTION("the same two poses, and one arm gets there the wrong way round") {
        const auto r = armsOf("wrong_way", [](double t) {
            const float u = eased(t, 0.5, 1.2);
            return std::pair{Arms{.turn = -70.0f + (160.0f * u)}, Arms{.turn = -70.0f - (200.0f * u)}};
        });
        INFO(r.toJson().dump(1));
        CHECK(codes(r) == Codes{"arm_turn", "arms_part"});
        for (const auto& f : r.findings) {
            CHECK(f.joint == "fore.r");
            CHECK(f.at > 0.5);
            CHECK(f.at < 1.2);
        }
    }
    SECTION("both the wrong way: alike, and no arm does it") {
        CHECK(codes(armsOf("both_wrong", [&](double t) { return both({.turn = -70.0f - (200.0f * eased(t, 0.5, 1.2))}); })) == Codes{"arm_turn"});
    }
    SECTION("one arm strays between two poses they share, inside what an arm can do") {
        CHECK(codes(armsOf("strays", [](double t) {
            return std::pair{Arms{}, Arms{.turn = 70.0f * eased(t, 0.5, 0.9) * (1.0f - eased(t, 0.9, 1.3))}};
        })) == Codes{"arms_part"});
    }
    SECTION("two arms that do different things are not compared") {
        CHECK(armsOf("differ", [](double t) { return std::pair{Arms{}, Arms{.turn = 70.0f * eased(t, 0.2, 0.6)}}; }).findings.empty());
    }
    SECTION("an elbow flung round while the hand hardly moves") {
        CHECK(codes(armsOf("flung", [&](double t) { return both({.round = 175.0f * eased(t, 0.8, 1.1)}); })) == Codes{"elbow_round"});
        CHECK(armsOf("swung", [&](double t) { return both({.round = 175.0f * eased(t, 0.1, 1.9)}); }).findings.empty()); // the same way, in its own time
    }
    SECTION("the same fling hidden in a stroke, as in a real high five that went wrong: 165 degrees while the hand went a little more than an arm's length") {
        const auto r = armsOf("hidden", [&](double t) {
            const float u = eased(t, 0.8, 1.2);
            return std::pair{Arms{}, Arms{.round = 165.0f * u, .lift = -45.0f + (90.0f * u)}};
        });
        INFO(r.toJson().dump(1));
        CHECK(codes(r) == Codes{"elbow_round"});
        CHECK(r.findings.front().joint == "fore.r");
    }
    SECTION("a big fast stroke takes the elbow with it, and two arms that go to different places part") {
        const auto stroke = armsOf("stroke", [&](double t) { return both({.bend = 50.0f, .round = 75.0f * eased(t, 0.8, 1.1), .lift = -75.0f + (150.0f * eased(t, 0.8, 1.1))}); });
        INFO((stroke.findings.empty() ? std::string{} : stroke.findings.front().what));
        CHECK(stroke.findings.empty());
        CHECK(stroke.measured.at("arms").at("L").at("elbowRoundDegrees").get<float>() > 130.0f);
        CHECK(armsOf("rolling", [](double t) {
            const float u = eased(t, 0.5, 0.9) * (1.0f - eased(t, 0.9, 1.3));
            return std::pair{Arms{}, Arms{.turn = 70.0f * u, .lift = 40.0f * u}};
        }).findings.empty());
    }
    SECTION("an elbow that bends backwards") {
        CHECK(codes(armsOf("backwards", [&](double t) { return both({.bend = 90.0f - (130.0f * eased(t, 1.4, 1.9))}); })) == Codes{"elbow"});
    }
    SECTION("a hand folded back on its forearm") {
        CHECK(codes(armsOf("folded", [&](double t) { return both({.wrist = 120.0f * eased(t, 0.5, 1.5)}); })) == Codes{"wrist"});
    }
}

TEST_CASE("a head that steps from one way of looking to another in one frame is found, near a strike too", "[ai][performance][adr3292]") {
    const std::vector<RigJoint> joints{{"chest", -1, {0.0f, 1.4f, 0.0f}}, {"head", 0, {0.0f, 0.3f, 0.0f}}};
    const auto check = [&](const std::string& name, const std::function<float(double)>& looks) {
        const auto pose = [&](double t) {
            std::vector<scene::Transform> p(joints.size());
            p[0].position = joints[0].offset;
            p[1].position = joints[1].offset;
            p[0].rotation = glm::angleAxis(glm::radians(60.0f * eased(t, 0.2, 0.4)), glm::vec3(0.0f, 1.0f, 0.0f)); // the body's own turn is not the head's
            p[1].rotation = glm::angleAxis(glm::radians(looks(t)), glm::vec3(0.0f, 1.0f, 0.0f));
            return p;
        };
        const auto glb = writeRigGlb("head_" + name, joints, {clipOf("act", pose, 61)});
        ai::MadeTake made;
        made.clip = "act";
        made.frames = 61;
        made.seconds = 2.0;
        ai::PerformanceReport report;
        const auto done = ai::findHead(report, glb, made, "head", "chest");
        const auto unknown = ai::findHead(report, glb, made, "head", "trunk");
        std::filesystem::remove(glb);
        CHECK(done.has_value());
        CHECK_FALSE(unknown.has_value());
        return report;
    };
    CHECK(check("over", [](double t) { return 60.0f * eased(t, 0.8, 1.2); }).findings.empty());
    CHECK(check("nods", [](double t) { return 6.0f * static_cast<float>(std::sin(t * 14.0)); }).findings.empty());
    const auto steps = check("steps", [](double t) { return t > 1.0 && t < 1.2 ? 20.0f : 0.0f; });
    CHECK(codes(steps) == std::set<std::string>{"head_step"});
    CHECK(steps.findings.front().joint == "head");
    CHECK(std::abs(steps.findings.front().at - 1.0) < 0.3);
}

TEST_CASE("a hand that goes somewhere while the rest of the body stands dead is pointed out, and is no fault", "[ai][performance][adr3387]") {
    // Head, chest and hips one over the other, and an arm that swings from the chest: 0.6 m long.
    const std::vector<RigJoint> joints{{"hips", -1, {0.0f, 0.9f, 0.0f}}, {"chest", 0, {0.0f, 0.4f, 0.0f}}, {"head", 1, {0.0f, 0.3f, 0.0f}},
                                       {"arm.l", 1, {0.2f, 0.1f, 0.0f}}, {"hand.l", 3, {0.6f, 0.0f, 0.0f}}, {"arm.r", 1, {-0.2f, 0.1f, 0.0f}}, {"hand.r", 5, {-0.6f, 0.0f, 0.0f}}};
    struct Body {
        float left = 0.0f; // degrees each arm swings to the front
        float right = 0.0f;
        float lean = 0.0f;   // of the chest
        float glance = 0.0f; // of the head
        float aside = 0.0f;  // the hips, metres
    };
    const auto check = [&](const std::string& name, const std::function<Body(double)>& at, float unit = 1.0f, const std::vector<std::pair<double, double>>& meant = {}) {
        const auto pose = [&](double t) {
            std::vector<scene::Transform> p(joints.size());
            for (std::size_t j = 0; j < joints.size(); ++j) {
                p[j].position = joints[j].offset;
            }
            const Body b = at(t);
            const auto turn = [](float degrees, const glm::vec3& axis) { return glm::angleAxis(glm::radians(degrees), axis); };
            p[0].position.x += b.aside;
            p[1].rotation = turn(b.lean, {1.0f, 0.0f, 0.0f});
            p[2].rotation = turn(b.glance, {0.0f, 1.0f, 0.0f});
            p[3].rotation = turn(-b.left, {0.0f, 1.0f, 0.0f});
            p[5].rotation = turn(b.right, {0.0f, 1.0f, 0.0f});
            return p;
        };
        const auto glb = writeRigGlb("still_" + name, joints, {clipOf("act", pose, 91)});
        ai::MadeTake made;
        made.clip = "act";
        made.frames = 91;
        made.seconds = 3.0;
        made.unit = unit;
        ai::PerformanceReport report;
        const std::vector<ai::BodyPart> hands{{"the left hand", {"hand.l"}}, {"the right hand", {"hand.r"}}};
        const auto done = ai::findStillBody(report, glb, made, hands, {"hips", "chest", "head"}, meant);
        const auto unknown = ai::findStillBody(report, glb, made, hands, {"hips", "trunk", "head"});
        std::filesystem::remove(glb);
        CHECK(done.has_value());
        CHECK_FALSE(unknown.has_value());
        CHECK(report.findings.empty());
        return report.notes;
    };
    const auto swing = [](double t) { return 90.0f * eased(t, 1.0, 1.6); }; // 0.85 m as the crow flies
    const auto dead = check("dead", [&](double t) { return Body{.right = swing(t)}; });
    CHECK(dead.size() == 1);
    for (const std::string& note : dead) {
        INFO(note);
        CHECK(note.find("the right hand moved 0.8") != std::string::npos);
        CHECK(note.find("nothing else did") != std::string::npos);
    }
    CHECK(check("breath", [&](double t) { return Body{.right = swing(t), .lean = 1.6f * static_cast<float>(std::sin(t * 1.85))}; }).size() == 1); // breathing is not taking part
    CHECK(check("late", [&](double t) { return Body{.right = swing(t), .lean = 12.0f * eased(t, 2.3, 2.8)}; }).size() == 1);                      // nor is what comes long after
    CHECK(check("both", [&](double t) { return Body{.left = swing(t), .right = swing(t)}; }).size() == 1);                                        // two dead arms are one remark
    CHECK(check("there_and_back", [](double t) { return Body{.right = 90.0f * eased(t, 0.5, 1.0) * (1.0f - eased(t, 1.0, 1.5))}; }).size() == 1);
    CHECK(check("leans", [&](double t) { return Body{.right = swing(t), .lean = 7.0f * eased(t, 0.9, 1.5)}; }).empty());
    CHECK(check("glances", [&](double t) { return Body{.right = swing(t), .glance = 9.0f * eased(t, 0.8, 1.2)}; }).empty());
    CHECK(check("shifts", [&](double t) { return Body{.right = swing(t), .aside = 0.04f * eased(t, 0.8, 1.4)}; }).empty());
    CHECK(check("small", [](double t) { return Body{.right = 14.0f * eased(t, 1.0, 1.6)}; }).empty()); // 15 cm asks nothing of a body ...
    CHECK(check("small_body", [](double t) { return Body{.right = 14.0f * eased(t, 1.0, 1.6)}; }, 0.3f).size() == 1); // ... unless it is a little one
    CHECK(check("nothing", [](double) { return Body{}; }).empty());
    CHECK(check("meant", [&](double t) { return Body{.right = swing(t)}; }, 1.0f, {{0.5, 1.6}}).empty()); // the performance says that it stands still there
    CHECK(check("meant_later", [&](double t) { return Body{.right = swing(t)}; }, 1.0f, {{1.9, 2.5}}).size() == 1);
}

namespace {

// Two level thighs and two hands of boxes 6 cm wide: what the resting hands are read from (ADR-3422). The thighs' top is 3 cm over the hips, so a hand
// lies there with its joints 6 cm over them. It faces +Z, the body's left is +X.
struct Lap {
    float hips = 0.5f;
    float down = 0.0f; // degrees the thighs hang from level
    glm::vec3 hand{0.1f, 0.06f, 0.18f}; // of the left hand, from the hips when `rides`, else in the world
    bool rides = true;
    float out = 0.0f; // degrees the fingers point outward
    float tips = 0.0f; // degrees they point down
    float roll = 0.0f; // degrees about the fingers
    float thumb = 0.0f; // metres the thumb goes under the hand
    float feet = 0.4f; // metres they are in front of the hips
};
const std::vector<ai::RestLeg> kThighs{{{"the left thigh", {"thigh.l", "t1.l", "t2.l", "t3.l", "t4.l", "t5.l", "t6.l"}}, "knee.l", "L"},
                                       {{"the right thigh", {"thigh.r", "t1.r", "t2.r", "t3.r", "t4.r", "t5.r", "t6.r"}}, "knee.r", "R"}};
std::vector<ai::HandAtRest> leftHand() { return {{"L", {"the left hand", {"hand.l", "index.l", "middle.l", "pinky.l", "tip.l"}}, {"thumb.l"}, "index.l", "middle.l", "pinky.l", {}}}; }
std::vector<RigJoint> lapped() {
    std::vector<RigJoint> out{{"base", -1, {}}, {"hips", 0, {0.0f, 0.5f, 0.0f}}};
    for (const char* s : {".l", ".r"}) {
        const int thigh = static_cast<int>(out.size());
        out.push_back({std::string("thigh") + s, 1, {s[1] == 'l' ? 0.1f : -0.1f, 0.0f, 0.0f}});
        for (int i = 1; i <= 6; ++i) {
            out.push_back({"t" + std::to_string(i) + s, thigh, {0.0f, 0.0f, 0.055f * static_cast<float>(i)}});
        }
        out.push_back({std::string("knee") + s, thigh, {0.0f, 0.0f, 0.4f}});
    }
    out.push_back({"foot.l", 0, {0.1f, 0.05f, 0.0f}});
    const int hand = static_cast<int>(out.size());
    out.push_back({"hand.l", 0, {0.1f, 0.56f, 0.1f}});
    out.push_back({"index.l", hand, {-0.03f, 0.0f, 0.09f}});
    out.push_back({"middle.l", hand, {0.0f, 0.0f, 0.09f}});
    out.push_back({"pinky.l", hand, {0.03f, 0.0f, 0.09f}});
    out.push_back({"tip.l", hand, {0.0f, 0.0f, 0.15f}});
    out.push_back({"thumb.l", hand, {-0.02f, 0.0f, 0.04f}});
    return out;
}
struct LapClip {
    std::filesystem::path glb;
    ai::MadeTake made;
};
LapClip lapClip(const std::string& name, const std::function<Lap(double)>& way) {
    const std::vector<RigJoint> joints = lapped();
    const auto pose = [&](double t) {
        std::vector<scene::Transform> p(joints.size());
        const Lap lap = way(t);
        const glm::vec3 x(1.0f, 0.0f, 0.0f);
        for (std::size_t j = 0; j < joints.size(); ++j) {
            p[j].position = joints[j].offset;
            if (joints[j].name.starts_with("thigh")) {
                p[j].rotation = glm::angleAxis(glm::radians(lap.down), x);
            } else if (joints[j].name == "hips") {
                p[j].position.y = lap.hips;
            } else if (joints[j].name == "foot.l") {
                p[j].position.z = lap.feet;
            } else if (joints[j].name == "hand.l") {
                p[j].position = lap.hand + glm::vec3(0.0f, lap.rides ? lap.hips : 0.0f, 0.0f);
                p[j].rotation = glm::angleAxis(glm::radians(lap.out), glm::vec3(0.0f, 1.0f, 0.0f)) * glm::angleAxis(glm::radians(lap.tips), x) *
                                glm::angleAxis(glm::radians(lap.roll), glm::vec3(0.0f, 0.0f, 1.0f));
            } else if (joints[j].name == "thumb.l") {
                p[j].position.y -= lap.thumb;
            }
        }
        return p;
    };
    LapClip out{writeRigGlb("lap_" + name, joints, {clipOf("act", pose, 91)}), {}};
    out.made.clip = "act";
    out.made.frames = 91;
    out.made.seconds = 3.0;
    out.made.feet = {{"L", {"foot.l"}}};
    return out;
}
ai::PerformanceReport restsOf(const std::string& name, const std::function<Lap(double)>& way, std::vector<ai::HandAtRest> hands = leftHand(),
                              const std::vector<std::pair<std::string, ai::StageBox>>& things = {}, float heading = 0.0f) {
    const LapClip clip = lapClip(name, way);
    const auto r = ai::measureRests(ai::Palm{clip.glb, &clip.made, "hand.l", {"hand.l"}, {}, {}, heading, 1.0f}, hands, kThighs, things);
    std::filesystem::remove(clip.glb);
    INFO((r ? std::string{} : r.error().message));
    REQUIRE(r.has_value());
    ai::PerformanceReport report;
    ai::findRests(report, clip.made, *r);
    return report;
}
std::function<Lap(double)> lies(Lap lap) {
    return [lap](double) { return lap; };
}

} // namespace

TEST_CASE("a hand that rests is read off the skins: on its palm, or on its thumb, its edge or its fingertips", "[ai][performance][adr3422]") {
    using Codes = std::set<std::string>;
    for (const float heading : {0.0f, 90.0f}) {
        const auto flat = restsOf("flat", lies({}), leftHand(), {}, heading);
        INFO(flat.toJson().dump(1));
        CHECK(flat.findings.empty());
        REQUIRE(flat.measured.at("handsAtRest").size() == 1);
        const json& one = flat.measured.at("handsAtRest").front();
        CHECK(one.at("on") == "the left thigh");
        CHECK(std::abs(one.at("palmMm").get<double>()) <= 1.0);
        CHECK(std::abs(one.at("fingersMm").get<double>()) <= 1.0);
        CHECK(std::abs(one.at("tiltDegrees").get<double>()) <= 1.0);
        CHECK(std::abs(one.at("fingersOutDegrees").get<double>()) <= 1.0);
        CHECK(codes(restsOf("out", lies({.out = 35.0f}), leftHand(), {}, heading)) == Codes{"hand_out"});
    }
    const auto thumb = restsOf("thumb", lies({.hand = {0.1f, 0.1f, 0.18f}, .thumb = 0.04f}));
    REQUIRE(codes(thumb) == Codes{"hand_rest"});
    CHECK(thumb.findings.front().what.contains("its thumb"));
    CHECK(thumb.findings.front().joint == "hand.l");
    const auto tips = restsOf("tips", lies({.hand = {0.1f, 0.12f, 0.14f}, .tips = 25.0f}));
    INFO(tips.toJson().dump(1));
    REQUIRE(codes(tips) == Codes{"hand_rest"});
    CHECK(tips.findings.front().what.contains("fingertips"));
    const auto edge = restsOf("edge", lies({.hand = {0.1f, 0.09f, 0.18f}, .roll = 85.0f}));
    REQUIRE(codes(edge) == Codes{"hand_rest"});
    CHECK(edge.findings.front().what.contains("on its edge"));
    CHECK(restsOf("bent_over", lies({.out = 35.0f, .feet = 0.05f})).findings.empty()); // it stands and leans on its knees
    CHECK(restsOf("in", lies({.out = -20.0f})).findings.empty()); // inward is how a hand lies in a lap

    // What is meant, held in the air, in motion, or on a leg that stands is no rest.
    auto fist = leftHand();
    fist.front().meant = {{0.0, 3.0}};
    CHECK(restsOf("meant", lies({.out = 35.0f, .roll = 85.0f}), fist).measured.at("handsAtRest").empty());
    CHECK(restsOf("air", lies({.hand = {0.1f, 0.2f, 0.18f}})).measured.at("handsAtRest").empty());
    CHECK(restsOf("strokes", [](double t) { return Lap{.hand = {0.1f, 0.06f, 0.05f + (0.08f * static_cast<float>(t))}}; }).measured.at("handsAtRest").empty());
    CHECK(restsOf("stands", lies({.down = 80.0f})).measured.at("handsAtRest").empty());

    // The same on a thing: a table is lain on, a rail is held.
    const Lap beside{.hand = {0.6f, 0.03f, 0.1f}, .out = 35.0f};
    const Lap propped{.hand = {0.6f, 0.07f, 0.1f}, .thumb = 0.04f};
    const std::vector<std::pair<std::string, ai::StageBox>> table{{"table", ai::StageBox{.at = {0.6f, 0.15f}, .size = {0.5f, 0.5f, 0.5f}}}};
    const std::vector<std::pair<std::string, ai::StageBox>> rail{{"rail", ai::StageBox{.at = {0.6f, 0.15f}, .size = {0.05f, 0.5f, 0.05f}}}};
    const auto onTable = restsOf("table", lies(beside), leftHand(), table);
    CHECK(onTable.findings.empty()); // which way fingers point on a table is nobody's business
    CHECK(onTable.measured.at("handsAtRest").size() == 1);
    CHECK(codes(restsOf("propped", lies(propped), leftHand(), table)) == Codes{"hand_rest"});
    CHECK(restsOf("rail", lies(propped), leftHand(), rail).measured.at("handsAtRest").empty());
}

TEST_CASE("a hand that holds the body as it sits down and leaves too early is found", "[ai][performance][adr3422]") {
    // Hips from 0.9 to 0.5 m between 0.5 and 1.5 s; the hand is on the seat beside them from 1.2 s until it comes up.
    const auto sits = [](const std::string& name, double leaves, float low = 0.48f, float to = 0.5f, float feet = 0.4f) {
        const LapClip clip = lapClip(name, [&](double t) {
            const float u = eased(t, 0.5, 1.5);
            const float h = 0.9f - (0.4f * eased(t, 0.6, 1.2)) - (0.02f * (1.0f - eased(t, 1.0, 1.2)));
            return Lap{.hips = 0.9f + ((to - 0.9f) * u), .down = 80.0f * (1.0f - u), .hand = {0.35f, std::max(h, low) + (0.2f * eased(t, leaves, leaves + 0.7)), 0.0f}, .rides = false, .feet = feet};
        });
        ai::PerformanceReport report;
        const auto r = ai::findEarlyHands(report, clip.glb, clip.made, leftHand(), kThighs);
        std::filesystem::remove(clip.glb);
        INFO((r ? std::string{} : r.error().message));
        REQUIRE(r.has_value());
        return report;
    };
    const auto early = sits("early", 1.2);
    REQUIRE(codes(early) == std::set<std::string>{"hand_early"});
    CHECK(early.findings.front().what.contains("the left hand"));
    CHECK(codes(sits("as_it_lands", 1.45)) == std::set<std::string>{"hand_early"});
    CHECK(sits("settled", 2.0).findings.empty());
    CHECK(sits("never_down", 1.2, 0.8f).findings.empty());
    CHECK(sits("crouches", 1.2, 0.48f, 0.5f, 0.05f).findings.empty()); // its hips are over its feet: nothing it sits on
    CHECK(sits("only_dips", 1.2, 0.48f, 0.8f).findings.empty()); // it did not come down far enough to be a sit
}
