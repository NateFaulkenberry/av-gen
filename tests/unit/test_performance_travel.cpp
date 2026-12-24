// A performance that travels, cut into a clip in place and keys on the actor (ADR-3281), put back together by the engine.
//
// The performance is made here, in the world: a made-up character walks, turns a quarter round while walking, turns on
// the spot, steps back and stands. Every foot is held at one point of the ground for the whole of its stance. What is
// asked of the engine is that those points are still where they were: at every published frame, between them, at three
// frame rates, after a seek, in a render that starts part-way, from a start away from the origin at a heading of its own.

#include "app/engine.hpp"
#include "core/time.hpp"
#include "entity/entity.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "seq/travel.hpp"
#include "support/made_up_rig.hpp"

#include <glm/gtx/quaternion.hpp>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace biped = testsupport::biped;

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr double kLength = 5.0;
constexpr double kClipFps = 30.0;

float smooth(double x) {
    const auto t = static_cast<float>(std::clamp(x, 0.0, 1.0));
    return t * t * (3.0f - (2.0f * t));
}

// The body's path: ahead at 1 m/s, a quarter turn to the left from 1.0 to 2.2 s without stopping, a half turn the other
// way on the spot, a step back.
struct Place {
    glm::vec2 at{0.0f}; // x, z
    float yaw = 0.0f;
};
Place pathAt(double t) {
    Place p;
    constexpr double h = 1.0 / 480.0;
    for (double s = 0.0; s < t; s += h) {
        const double step = std::min(h, t - s);
        const double m = s + (step * 0.5);
        const float yaw = (0.5f * kPi * smooth((m - 1.0) / 1.2)) - (kPi * smooth((m - 3.0) / 0.9));
        const float speed = (1.0f * smooth(m / 0.3) * (1.0f - smooth((m - 2.6) / 0.4))) - (0.5f * smooth((m - 4.1) / 0.2) * (1.0f - smooth((m - 4.6) / 0.2)));
        p.at += glm::vec2(std::sin(yaw), std::cos(yaw)) * speed * static_cast<float>(step);
    }
    p.yaw = (0.5f * kPi * smooth((t - 1.0) / 1.2)) - (kPi * smooth((t - 3.0) / 0.9));
    return p;
}

struct Stance {
    double from;
    double to;
    glm::vec3 ankle;
    float yaw;
};

// Each foot's stances: it stands at the place beside the path half-way through them.
std::vector<Stance> stancesOf(int side) {
    std::vector<Stance> out;
    constexpr double kHalf = 0.32;
    std::vector<std::pair<double, double>> spans{{-1.0, side == 0 ? 0.15 : 0.15 + kHalf}};
    for (double from = side == 0 ? 0.15 + kHalf : 0.15 + (2.0 * kHalf); from < kLength - 0.4; from += 2.0 * kHalf) {
        spans.emplace_back(from, from + kHalf + 0.05);
    }
    spans.back().second = kLength + 1.0;
    for (const auto& [from, to] : spans) {
        const Place p = pathAt(from < 0.0 ? 0.0 : (to > kLength ? kLength : 0.5 * (from + to)));
        const float x = side == 0 ? 0.10f : -0.10f;
        out.push_back({from, to, glm::vec3(p.at.x + (x * std::cos(p.yaw)), biped::kAnkle, p.at.y - (x * std::sin(p.yaw))), p.yaw});
    }
    return out;
}

struct Foot {
    glm::vec3 ankle;
    float yaw;
};
Foot footAt(const std::vector<Stance>& stances, double t) {
    for (std::size_t i = 0; i < stances.size(); ++i) {
        if (t <= stances[i].to) {
            if (t >= stances[i].from || i == 0) {
                return {stances[i].ankle, stances[i].yaw};
            }
            const Stance& a = stances[i - 1];
            const Stance& b = stances[i];
            const double x = (t - a.to) / (b.from - a.to);
            const float w = smooth(x);
            glm::vec3 p = glm::mix(a.ankle, b.ankle, w);
            p.y += 0.09f * std::sin(kPi * static_cast<float>(x));
            return {p, std::lerp(a.yaw, b.yaw, w)};
        }
    }
    return {stances.back().ankle, stances.back().yaw};
}

// The performance: every joint's local pose, with the hips either in the world or in the body's own place.
std::vector<scene::Transform> poseAt(double t, bool inPlace) {
    static const std::array<std::vector<Stance>, 2> kStances{stancesOf(0), stancesOf(1)};
    const std::vector<testsupport::RigJoint> joints = biped::joints();
    std::vector<scene::Transform> pose(joints.size());
    for (std::size_t j = 0; j < joints.size(); ++j) {
        pose[j].position = joints[j].offset;
    }
    const Place path = pathAt(t);
    const glm::quat yaw = glm::angleAxis(path.yaw, glm::vec3(0.0f, 1.0f, 0.0f));
    const auto beat = static_cast<float>(t / 0.64);
    const glm::vec3 sway(0.02f * std::sin(2.0f * kPi * beat), 0.80f + (0.015f * std::cos(4.0f * kPi * beat)), 0.0f);
    const glm::quat roll = glm::angleAxis(0.05f * std::sin(2.0f * kPi * beat), glm::vec3(0.0f, 0.0f, 1.0f));
    const glm::vec3 hips = glm::vec3(path.at.x, 0.0f, path.at.y) + (yaw * sway);
    const glm::quat turn = yaw * roll;
    pose[biped::Hips].position = inPlace ? sway : hips;
    pose[biped::Hips].rotation = inPlace ? roll : turn;
    pose[biped::ArmL].rotation = glm::angleAxis(0.4f * std::sin(2.0f * kPi * beat), glm::vec3(1.0f, 0.0f, 0.0f));
    for (int side = 0; side < 2; ++side) {
        const Foot foot = footAt(kStances[static_cast<std::size_t>(side)], t);
        biped::reach(pose, side == 0 ? biped::ThighL : biped::ThighR, hips, turn, foot.ankle, foot.yaw);
    }
    return pose;
}

struct Made {
    std::string file;
    std::vector<seq::TravelPoint> travel;
};
const Made& made() {
    static const Made out = [] {
        testsupport::RigClip clip{.name = "Performance"};
        testsupport::RigClip idle{.name = "Idle"};
        Made m;
        for (int f = 0; f <= static_cast<int>(kLength * kClipFps); ++f) {
            const double t = static_cast<double>(f) / kClipFps;
            clip.times.push_back(static_cast<float>(t));
            clip.poses.push_back(poseAt(t, true));
            const Place p = pathAt(t);
            m.travel.push_back({t, p.at, glm::degrees(p.yaw)});
        }
        idle.times = {0.0f, 1.0f};
        idle.poses = {clip.poses.front(), clip.poses.front()};
        m.file = testsupport::writeRigGlb("travelling_performance", biped::joints(), {clip, idle}).string();
        return m;
    }();
    return out;
}

const seq::TravelPlace kHere{.startSeconds = 1.0, .position = {0.0f, 0.0f, 0.0f}};
// Away from the origin, turned, and not on any frame's time.
const seq::TravelPlace kThere{.startSeconds = 1.37, .position = {-14.0f, 0.0f, 23.0f}, .headingDegrees = 220.0f, .scale = 1.3f};

std::unique_ptr<app::Engine> staged(const seq::TravelPlace& place, bool entity, bool layers = false) {
    json anim = {{"state", "Idle"}, {"blend", 0.25}, {"cullDistance", 0.0}};
    if (layers) {
        json leg = {{"name", "left"}, {"kind", "foot"}, {"drive", "ground"}, {"chain", {"thigh.l", "shin.l", "foot.l"}}};
        anim["layers"] = json::array({leg, {{"name", "lean"}, {"kind", "lean"}, {"joints", {"spine"}}, {"degreesPerAccel", 3.0}, {"weight", 1.0}}});
    }
    json doc = {{"format", "avgen-scene"},
                {"version", 1},
                {"name", "travel"},
                {"nodes",
                 {{{"name", "ground"},
                   {"kind", "terrain"},
                   {"terrain", {{"chunkSize", 32.0}, {"resolution", 8}, {"lodLevels", 1}, {"viewDistance", 200.0}}},
                   {"world", {{"name", "travel"}, {"seed", 7u}, {"size", {120.0, 120.0}}, {"baseHeight", 0.0},
                              {"erosion", 0.0}, {"seaLevel", -1000.0}, {"layers", json::array()}, {"features", json::array()}}}},
                  {{"name", "walker"}, {"kind", "gltf"}, {"asset", made().file}, {"position", {0.0, 0.0, 0.0}},
                   {"scale", {place.scale, place.scale, place.scale}}, {"animation", anim}}}}};
    if (entity) {
        doc["entities"] = {{{"name", "walker"}, {"node", "walker"}, {"clips", {{"idle", "Idle"}, {"walk", "Idle"}, {"run", "Idle"}}},
                            {"behaviors", {{{"kind", "ground"}, {"slopeAlign", 0.5}}}}}};
    }
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    const auto set = engine->setCompositionJson(doc);
    INFO((set ? std::string{} : set.error().message));
    REQUIRE(set.has_value());
    seq::Actor actor;
    actor.id = "walker";
    actor.keys = seq::travelKeys(made().travel, place);
    seq::ClipCue cue{.timeSeconds = place.startSeconds, .clip = "Performance", .speed = place.speed, .blendSeconds = 0.0f};
    cue.playback = seq::ClipPlayback::Once;
    cue.adjust = seq::PoseAdjust::Final;
    actor.clips.push_back(cue);
    seq::Sequence piece;
    piece.actors.push_back(actor);
    REQUIRE(engine->setSequence(piece).has_value());
    engine->setDetailLimits(scene::DetailLimits::offlineDefault());
    return engine;
}

void draw(app::Engine& engine, long long frame, double fps, bool landing = false) {
    engine.update(FrameTime{static_cast<double>(frame) / fps, frame == 0 || landing ? 0.0 : 1.0 / fps,
                            static_cast<std::uint64_t>(frame)});
}

// Every joint, in the world, as drawn.
std::vector<glm::vec3> jointsOf(app::Engine& engine) {
    const auto* node = engine.composition()->findNode("walker");
    const scene::SkinnedRig& rig = engine.composition()->scene().rigs[node->rigs.front()];
    std::vector<glm::mat4> model;
    scene::poseToModel(rig.skeleton, rig.pose, model);
    const glm::mat4 world = engine.composition()->nodeWorldTransform(*node).matrix();
    std::vector<glm::vec3> out(biped::Count);
    const auto names = biped::joints();
    for (std::size_t j = 0; j < rig.skeleton.joints.size(); ++j) {
        for (std::size_t n = 0; n < names.size(); ++n) {
            if (names[n].name == rig.skeleton.joints[j].name) {
                out[n] = glm::vec3(world * model[j] * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
            }
        }
    }
    return out;
}

// The same joints of the performance as it was made, put at `place`.
glm::vec3 onStage(const glm::vec3& p, const seq::TravelPlace& place) {
    return place.position + (glm::angleAxis(glm::radians(place.headingDegrees), glm::vec3(0.0f, 1.0f, 0.0f)) * (p * place.scale));
}
std::vector<glm::vec3> madeAt(double t, const seq::TravelPlace& place) {
    const std::vector<scene::Transform> pose = poseAt(t, false);
    const auto joints = biped::joints();
    std::vector<glm::mat4> model(joints.size());
    std::vector<glm::vec3> out;
    for (std::size_t j = 0; j < joints.size(); ++j) {
        model[j] = pose[j].matrix();
        if (joints[j].parent >= 0) {
            model[j] = model[static_cast<std::size_t>(joints[j].parent)] * model[j];
        }
        out.push_back(onStage(glm::vec3(model[j][3]), place));
    }
    return out;
}

struct Worst {
    float joint = 0.0f; // from the performance as made, at the published frames
    float foot = 0.0f;  // of a standing foot from the point it stands on, at any time
};
void measure(app::Engine& engine, double now, const seq::TravelPlace& place, Worst& worst) {
    const double t = (now - place.startSeconds) * static_cast<double>(place.speed);
    if (t < 0.0 || t >= kLength) {
        return;
    }
    const std::vector<glm::vec3> drawn = jointsOf(engine);
    const double frame = t * kClipFps;
    if (std::abs(frame - std::round(frame)) < 1e-4) {
        const std::vector<glm::vec3> truth = madeAt(t, place);
        for (std::size_t j = 0; j < drawn.size(); ++j) {
            worst.joint = std::max(worst.joint, glm::length(drawn[j] - truth[j]));
        }
    }
    for (int side = 0; side < 2; ++side) {
        for (const Stance& s : stancesOf(side)) {
            // A frame of the clip at each end belongs half to the step.
            if (t >= s.from + (1.0 / kClipFps) && t <= s.to - (1.0 / kClipFps)) {
                worst.foot = std::max(worst.foot, glm::length(drawn[side == 0 ? biped::FootL : biped::FootR] - onStage(s.ankle, place)));
            }
        }
    }
}

} // namespace

TEST_CASE("travel keys: the line keeps to the path, and the place moves all of it", "[seq][animation][adr3281]") {
    const auto& travel = made().travel;
    const std::vector<seq::ActorKey> keys = seq::travelKeys(travel, kThere);
    REQUIRE(keys.size() >= 2);
    CHECK(keys.size() < travel.size()); // a standing start and a straight walk need few
    CHECK(keys.front().timeSeconds == kThere.startSeconds);
    CHECK(std::abs(keys.back().timeSeconds - (kThere.startSeconds + kLength)) < 1e-9);
    seq::Actor actor;
    actor.keys = keys;
    for (const seq::TravelPoint& p : travel) {
        const glm::vec3 want = onStage({p.at.x, 0.0f, p.at.y}, kThere);
        CHECK(glm::length(actor.positionAt(kThere.startSeconds + p.time) - want) < 0.0006f);
    }
    for (const seq::ActorKey& k : keys) {
        REQUIRE(k.rotationDegrees.has_value());
        CHECK(std::abs(k.rotationDegrees->y) <= 360.0f); // what a node's rotation holds
        CHECK(k.interp == params::KeyInterp::Linear);
    }
    CHECK(seq::travelKeys({}, kThere).empty());
    // Twice as fast, half as long.
    seq::TravelPlace quick = kHere;
    quick.speed = 2.0f;
    CHECK(std::abs(seq::travelKeys(travel, quick).back().timeSeconds - (kHere.startSeconds + (kLength / 2.0))) < 1e-9);
}

TEST_CASE("a travelling performance keeps its feet where they stand, at any frame rate", "[seq][animation][adr3281]") {
    for (const bool entity : {false, true}) {
        for (const seq::TravelPlace& place : {kHere, kThere}) {
            for (const double fps : {24.0, 30.0, 60.0}) {
                const auto engine = staged(place, entity, entity);
                Worst worst;
                for (long long f = 0; static_cast<double>(f) / fps < place.startSeconds + kLength; ++f) {
                    draw(*engine, f, fps);
                    measure(*engine, static_cast<double>(f) / fps, place, worst);
                }
                INFO((entity ? "a character" : "a plain node") << " from " << place.position.x << ", " << place.position.z
                     << " at " << fps << " a second: worst joint " << worst.joint * 1000.0f << " mm, worst standing foot "
                     << worst.foot * 1000.0f << " mm");
                CHECK(worst.joint < 0.001f * place.scale);
                CHECK(worst.foot < 0.002f * place.scale);
                CHECK(worst.foot > 0.0f);
            }
        }
    }
}

TEST_CASE("a travelling performance is the same played, sought and rendered from part-way",
          "[seq][animation][seek][determinism][adr3281]") {
    for (const bool entity : {false, true}) {
        for (const double fps : {24.0, 60.0}) {
            const auto play = staged(kThere, entity, entity);
            const auto seek = staged(kThere, entity, entity);
            const auto range = staged(kThere, entity, entity);
            const long long start = std::llround(3.1 * fps); // in the turn
            draw(*seek, 0, fps);
            range->seekSeconds(static_cast<double>(start) / fps);
            for (long long f = 0; static_cast<double>(f) / fps < kThere.startSeconds + kLength; ++f) {
                draw(*play, f, fps);
                const std::vector<glm::vec3> played = jointsOf(*play);
                INFO((entity ? "a character" : "a plain node") << ", frame " << f << " at " << fps << " a second");
                if (f % 17 == 11) {
                    seek->seekSeconds(static_cast<double>(f) / fps);
                    draw(*seek, f, fps, true);
                    CHECK(jointsOf(*seek) == played);
                }
                if (f >= start) {
                    draw(*range, f, fps, f == start);
                    CHECK(jointsOf(*range) == played);
                }
            }
        }
    }
}
