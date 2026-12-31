#include "ai/performance_check.hpp"

#include "ai/performance_format.hpp"

#include "assets/gltf_loader.hpp"
#include "contact/planned.hpp"
#include "scene/animation.hpp"
#include "scene/scene.hpp"
#include "scene/skeleton.hpp"

#include <fmt/format.h>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/quaternion.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <set>

namespace avgen::ai {
namespace {

using nlohmann::json;
namespace fs = std::filesystem;

constexpr int kMostFrames = 2000;
constexpr std::size_t kMostJoints = 400;

// Limits, in metres of a body with 0.9 m legs, and degrees. Each has a broken clip that fails it in tests/unit/test_performance_check.cpp.
constexpr float kDown = 0.025f;          // a foot this near the lowest it ever gets is down ...
constexpr float kRising = 0.12f;         // ... when it rises or falls slower than this, metres a second
constexpr float kSlide = 0.03f;          // how far a foot that is down may drift before it lifts
constexpr float kHover = 0.015f;         // a foot that stays still this far over the floor hangs there ...
constexpr float kHeld = 0.060f;          // ... and higher than this it is held up
constexpr double kHoverSeconds = 0.5;
constexpr float kStandDrift = 0.010f;    // how far a foot may move while the performance says it stands
constexpr float kTurn = 40.0f;           // degrees in one frame of 1/30 s, away from a strike
constexpr float kStrikeNear = 0.2f;      // seconds either side of a strike
// One frame that moves much further than the frames beside it is a jump, however fast the move: a real one gathers and spends its speed.
constexpr float kFootJump = 0.035f; // metres in 1/30 s
constexpr float kJump = 0.070f;
constexpr float kTurnJump = 25.0f; // degrees
// A shake: this far off the line through the frames beside it, and this much of the way the joint goes, for most of 0.7 s ...
constexpr float kShake = 0.0005f;
constexpr float kShakeShare = 0.12f;
constexpr double kShakeFor = 0.5; // ... for this long in all
constexpr float kInside = 0.060f;
constexpr float kThroughShare = 0.2f; // of a hand or a forearm in a leg: more than a thumb or an edge that lies against it (ADR-3441)
constexpr float kBehind = 0.35f;     // of a hand's skin, behind the leg it hangs at ...
constexpr double kBehindFor = 0.25; // ... for this long: a hand that swings past is there for less
constexpr float kStretch = 0.001f;
constexpr float kFloor = 0.010f;
constexpr float kReach = 0.010f;
constexpr float kLoopPlace = 0.010f;
constexpr float kLoopTurn = 3.0f;
constexpr float kEngine = 0.0001f;
constexpr float kGaze = 25.0f; // degrees between where a face points and what it was to look at
constexpr float kEyes = 0.07f; // above the head's joint
constexpr float kFace = 0.02f;
// An arm's own limits (ADR-3291). A forearm turns about 85 degrees either way; the palm read off the fingers' first joints leans some 20 to one side.
constexpr float kPalmDown = -115.0f;
constexpr float kPalmUp = 130.0f;
constexpr float kWrist = 95.0f;
constexpr float kElbowBack = -15.0f;
constexpr float kElbowRound = 130.0f; // degrees round the line from shoulder to wrist ...
constexpr double kElbowSeconds = 0.4; // ... in this time, ...
constexpr float kElbowOwn = 90.0f;    // ... and degrees for each arm's length the hand goes: a big fast stroke takes the elbow with it, a fling is the elbow's own
constexpr float kElbowBent = 0.12f;   // of the arm's length off that line: a straighter arm has no side to its elbow
constexpr float kHeadStep = 12.0f;    // degrees in 1/30 s: how much a head's turning on the chest may change in 1/30 s (ADR-3292)
constexpr float kAlike = 15.0f;       // two arms this alike, degrees, and with the hands this near to mirrored, of the arm's length ...
constexpr float kAlikePlace = 0.12f;
constexpr float kPart = 45.0f;        // ... that are this far apart between
constexpr double kPartSeconds = 1.5;

// A hand that goes somewhere and a body that has no part in it (ADR-3387). Metres of a body with 0.9 m legs; the least is over what a breath gives.
constexpr float kFarHand = 0.25f;     // from where it set off: less asks nothing of a body
constexpr float kHandGoes = 0.05f;    // a second: slower is standing
constexpr float kHeadPart = 0.03f;    // the head or ...
constexpr float kHipsPart = 0.015f;   // ... the hips somewhere else, or ...
constexpr float kTurnPart = 4.0f;     // ... the chest or the head turned, degrees
constexpr double kPartAround = 0.25;  // seconds before the hand sets off and after it arrives that count

// A hand at rest (ADR-3422). Metres of a body with 0.9 m legs, and degrees.
constexpr double kRestFor = 0.35;      // seconds it lies there
constexpr float kRestStill = 0.06f;    // a second, on what it lies on: slower is lying
constexpr float kRestNear = 0.02f;     // the nearest of it to what it lies on ...
constexpr float kRestDeep = 0.06f;     // ... and deeper than this it is in it, which `inside` says
constexpr float kRestAir = 0.018f;     // under the palm or the fingers
constexpr float kRestTilt = 40.0f;
constexpr float kRestOut = 20.0f;      // fingers out from straight ahead ...
constexpr float kRestOffLeg = 8.0f;    // ... and from the leg they lie on
constexpr float kLevelThigh = 0.7f;    // the sine of how far a thigh may be from level
constexpr float kBroad = 0.12f;        // metres: what is narrower is held and not lain on
constexpr float kThin = 0.05f;
constexpr float kRestAway = 110.0f;    // degrees: a palm that looks away from the thing carries it, or only touches it
constexpr float kSitBehind = 0.25f;    // metres the hips of a seated body are behind its feet; one that crouches has them over the feet
constexpr float kSitDrop = 0.2f;       // how far the hips come down in a sit
constexpr double kSettle = 0.3;        // seconds a body that has sat down takes to be at rest
constexpr float kBesideSeat = 0.03f;   // a wrist lower than this over the hips is down at the seat
constexpr float kHandUp = 0.05f;       // it has left

struct Loaded {
    scene::Scene scene;
    [[nodiscard]] const scene::SkinnedRig& rig() const { return scene.rigs.front(); }
};

Result<std::unique_ptr<Loaded>> load(const fs::path& glb) {
    auto out = std::make_unique<Loaded>();
    assets::GltfLoadOptions options;
    options.loadImages = false;
    const auto ok = assets::loadGltf(glb, out->scene, options);
    if (!ok) {
        return std::unexpected(ok.error());
    }
    if (out->scene.rigs.empty()) {
        return fail("'{}' has no skeleton", glb.filename().string());
    }
    return out;
}

const scene::AnimationClip* findClip(const scene::SkinnedRig& rig, const std::string& name) {
    const auto it = std::ranges::find(rig.clips, name, &scene::AnimationClip::name);
    return it == rig.clips.end() ? nullptr : &*it;
}

std::vector<std::vector<glm::mat4>> sample(const scene::SkinnedRig& rig, const scene::AnimationClip& clip, double fps, int frames) {
    std::vector<std::vector<glm::mat4>> out(static_cast<std::size_t>(frames));
    scene::Pose pose = scene::restPose(rig.skeleton);
    for (int f = 0; f < frames; ++f) {
        scene::setRestPose(rig.skeleton, pose);
        scene::sampleClip(clip, clip.start + static_cast<float>(f / fps), pose);
        scene::poseToModel(rig.skeleton, pose, out[static_cast<std::size_t>(f)]);
    }
    return out;
}

glm::quat turnOf(const glm::mat4& m) {
    glm::mat3 r(m);
    for (int i = 0; i < 3; ++i) {
        r[i] = glm::normalize(r[i]);
    }
    return glm::normalize(glm::quat_cast(r));
}

float degreesBetween(const glm::quat& a, const glm::quat& b) {
    return glm::degrees(2.0f * std::acos(std::clamp(std::abs(glm::dot(a, b)), 0.0f, 1.0f)));
}

std::optional<float> lowestSkin(const scene::Scene& scene, const std::vector<glm::mat4>& palette) {
    std::optional<float> low;
    for (const scene::MeshData& mesh : scene.meshes) {
        if (const auto box = scene::skinnedVertexBounds(mesh, palette)) {
            low = std::min(low.value_or(std::numeric_limits<float>::max()), box->min.y);
        }
    }
    return low;
}

float median(std::vector<float> v) {
    const auto mid = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
    std::ranges::nth_element(v, mid);
    return *mid;
}

// How much further each step goes than the steps either side of it, and how far off a smooth line each place is.
struct Jerk {
    float most = 0.0f;
    std::size_t at = 0;
};
Jerk jumpOf(const std::vector<float>& steps, const auto& excused) { // steps[i]: from frame i to frame i + 1
    Jerk out;
    for (std::size_t i = 0; i < steps.size() && steps.size() > 2; ++i) {
        const float before = i > 0 ? steps[i - 1] : steps[1];
        const float after = i + 1 < steps.size() ? steps[i + 1] : steps[i - 1];
        if (const float over = steps[i] - std::max(before, after); over > out.most && !excused(i + 1)) {
            out = {over, i + 1};
        }
    }
    return out;
}

// The frames on which a joint shakes.
std::vector<bool> shaking(const std::vector<glm::vec3>& p, const std::vector<float>& steps, float least, int reach) {
    std::vector<bool> out(p.size(), false);
    if (p.size() < static_cast<std::size_t>(2 * reach) + 5) {
        return out;
    }
    std::vector<float> off(p.size(), 0.0f);
    for (std::size_t f = 2; f + 2 < p.size(); ++f) {
        off[f] = glm::length(p[f - 2] - 4.0f * p[f - 1] + 6.0f * p[f] - 4.0f * p[f + 1] + p[f + 2]) / 16.0f;
    }
    for (std::size_t f = 2; f + 2 < p.size(); ++f) {
        const std::size_t a = std::max<std::size_t>(2, f > static_cast<std::size_t>(reach) ? f - static_cast<std::size_t>(reach) : 0);
        const std::size_t b = std::min(p.size() - 3, f + static_cast<std::size_t>(reach));
        const float shake = median({off.begin() + static_cast<std::ptrdiff_t>(a), off.begin() + static_cast<std::ptrdiff_t>(b) + 1});
        const float way = median({steps.begin() + static_cast<std::ptrdiff_t>(a) - 1, steps.begin() + static_cast<std::ptrdiff_t>(b) + 1});
        out[f] = shake > least && shake > kShakeShare * way;
    }
    return out;
}

std::string mm(float metres) { return fmt::format("{:.0f} mm", metres * 1000.0f); }

} // namespace

json PerformanceFinding::toJson() const {
    json out{{"code", code}, {"what", what}, {"at", std::round(at * 1000.0) / 1000.0}};
    if (!joint.empty()) {
        out["joint"] = joint;
    }
    return out;
}

json PerformanceReport::toJson() const {
    json list = json::array();
    for (const PerformanceFinding& f : findings) {
        list.push_back(f.toJson());
    }
    return json{{"clean", findings.empty()}, {"findings", std::move(list)}, {"notes", notes}, {"measured", measured}};
}

Result<MadeTake> readMadeTake(const json& doc) try {
    const auto finite = [](const json& v) {
        const double x = v.get<double>();
        if (!std::isfinite(x) || std::abs(x) > 1.0e5) {
            throw std::runtime_error("a number is out of range");
        }
        return x;
    };
    const auto name = [](const json& v) {
        auto s = v.get<std::string>();
        if (s.empty() || s.size() > 200) {
            throw std::runtime_error("a name is too long or empty");
        }
        return s;
    };
    const auto place = [&](const json& v) {
        return glm::vec3(static_cast<float>(finite(v.at(0))), static_cast<float>(finite(v.at(1))), static_cast<float>(finite(v.at(2))));
    };
    const auto most = [](const json& v, std::size_t n) -> const json& {
        if (v.size() > n) {
            throw std::runtime_error("a list is too long");
        }
        return v;
    };
    MadeTake m;
    m.clip = name(doc.at("clip"));
    m.fps = finite(doc.at("fps"));
    m.frames = doc.at("frames").get<int>();
    m.seconds = finite(doc.at("seconds"));
    m.facing = static_cast<float>(finite(doc.at("facing")));
    m.unit = static_cast<float>(finite(doc.at("unit")));
    if (m.fps < 1.0 || m.fps > 240.0 || m.frames < 2 || m.frames > kMostFrames || m.unit < 1.0e-4f || m.seconds <= 0.0) {
        return fail("the take's own notes do not make sense");
    }
    for (const json& p : most(doc.at("path"), kMostFrames)) {
        m.path.push_back({finite(p.at(0)), glm::vec2(static_cast<float>(finite(p.at(1))), static_cast<float>(finite(p.at(2)))),
                          static_cast<float>(finite(p.at(3)))});
    }
    if (!m.path.empty() && m.path.size() != static_cast<std::size_t>(m.frames)) {
        return fail("the take's path has {} places for {} frames", m.path.size(), m.frames);
    }
    for (const json& c : most(doc.at("contacts"), 1000)) {
        m.stands.push_back({name(c.at("joint")), finite(c.at("from")), finite(c.at("to"))});
    }
    for (const json& a : most(doc.at("asked"), 1000)) {
        m.reaches.push_back({name(a.at("joint")), name(a.at("side")), finite(a.at("at")), a.at("frame").get<int>(), place(a.at("point"))});
    }
    for (const json& l : most(doc.value("looks", json::array()), 1000)) { // absent in takes from before ADR-3286
        m.looks.push_back({name(l.at("joint")), name(l.at("what")), finite(l.at("at")), l.at("frame").get<int>(), place(l.at("point"))});
    }
    for (const auto& [shape, weights] : most(doc.value("face", json::object()), 200).items()) {
        if (weights.size() != static_cast<std::size_t>(m.frames)) {
            return fail("the take has {} weights of the face's '{}' for {} frames", weights.size(), shortText(shape, 60), m.frames);
        }
        for (const json& w : weights) {
            m.face[shape].push_back(static_cast<float>(finite(w)));
        }
    }
    for (const auto& [side, joints] : most(doc.at("feet"), 2).items()) {
        for (const json& j : most(joints, 2)) {
            m.feet[side].push_back(name(j));
        }
    }
    for (const json& l : most(doc.at("limbs"), 64)) {
        m.limbs.emplace_back(name(l.at(0)), name(l.at(1)));
    }
    for (const auto& [j, places] : most(doc.at("joints"), kMostJoints).items()) {
        if (places.size() != static_cast<std::size_t>(m.frames)) {
            return fail("the take has {} places of '{}' for {} frames", places.size(), shortText(j, 60), m.frames);
        }
        std::vector<glm::vec3>& to = m.joints[j];
        to.reserve(places.size());
        for (const json& p : places) {
            to.push_back(place(p));
        }
    }
    return m;
} catch (const std::exception& e) {
    return fail("the take's own notes cannot be read: {}", e.what());
}

Result<PerformanceReport> checkTake(const fs::path& glb, const MadeTake& made, const Meant& meant) {
    auto loaded = load(glb);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    const scene::Scene& scene = (*loaded)->scene;
    const scene::SkinnedRig& rig = (*loaded)->rig();
    PerformanceReport report;
    const auto find = [&](std::string code, std::string what, double at = 0.0, std::string joint = {}) {
        report.findings.push_back({std::move(code), std::move(what), at, std::move(joint)});
    };
    const scene::AnimationClip* clip = findClip(rig, made.clip);
    if (clip == nullptr || rig.clips.size() != 1) {
        find("length", fmt::format("the file should hold one clip, '{}'; it holds {}", made.clip, rig.clips.size()));
        return report;
    }
    const double length = (made.frames - 1) / made.fps;
    if (std::abs(clip->length() - length) > 0.002 || std::abs(length - made.seconds) > 0.5 / made.fps + 0.002) {
        find("length", fmt::format("the clip is {:.3f} s long and the performance {:.3f} s", clip->length(), made.seconds));
    }

    const auto model = sample(rig, *clip, made.fps, made.frames);
    const std::size_t frames = model.size();
    const float unit = made.unit;
    std::map<std::string, std::size_t> index;
    for (std::size_t j = 0; j < rig.skeleton.joints.size(); ++j) {
        index.emplace(rig.skeleton.joints[j].name, j);
    }
    const auto joint = [&](const std::string& n) -> std::optional<std::size_t> {
        const auto it = index.find(n);
        return it == index.end() ? std::nullopt : std::optional<std::size_t>(it->second);
    };

    // The engine puts every joint where Blender did.
    float worst = 0.0f;
    std::string worstJoint;
    double worstAt = 0.0;
    for (const auto& [name, places] : made.joints) {
        const auto j = joint(name);
        if (!j) {
            find("engine", fmt::format("the file has no joint '{}'", name), 0.0, name);
            continue;
        }
        for (std::size_t f = 0; f < frames; ++f) {
            const float d = glm::length(glm::vec3(model[f][*j][3]) - places[f]);
            if (d > worst) {
                worst = d;
                worstJoint = name;
                worstAt = static_cast<double>(f) / made.fps;
            }
        }
    }
    report.measured["engineMm"] = std::round(static_cast<double>(worst) * 1.0e6) / 1000.0;
    if (worst > kEngine * std::max(unit, 1.0f)) {
        find("engine", fmt::format("the engine puts '{}' {:.2f} mm from where it was made", worstJoint, worst * 1000.0f), worstAt, worstJoint);
    }

    std::vector<glm::mat4> rest;
    scene::poseToModel(rig.skeleton, scene::restPose(rig.skeleton), rest);

    // Feet, in the world the performance walks through.
    const auto world = [&](std::size_t f, std::size_t j) {
        const glm::vec3 p(model[f][j][3]);
        if (made.path.empty()) {
            return p;
        }
        const MadeTake::PathPoint& at = made.path[f];
        const float a = glm::radians(at.turn);
        return glm::vec3(at.at.x + (std::cos(a) * p.x) + (std::sin(a) * p.z), p.y, at.at.y - (std::sin(a) * p.x) + (std::cos(a) * p.z));
    };
    float slideWorst = 0.0f;
    int steps = 0;
    for (const auto& [side, joints] : made.feet) {
        std::vector<std::vector<glm::vec3>> parts;
        std::vector<float> low;
        for (const std::string& n : joints) {
            if (const auto j = joint(n)) {
                std::vector<glm::vec3>& p = parts.emplace_back(frames);
                std::vector<float> heights(frames);
                for (std::size_t f = 0; f < frames; ++f) {
                    p[f] = world(f, *j);
                    heights[f] = p[f].y;
                }
                std::ranges::sort(heights);
                low.push_back(heights[frames / 50]);
            }
        }
        if (parts.empty()) {
            continue;
        }
        // A foot rolls: over any frame, whichever part of it moves less is the part it stands on. What counts is how far that has carried it from
        // where it came down, not every hair's breadth to and fro through a long stand.
        const float rising = kRising * unit / static_cast<float>(made.fps);
        glm::vec2 drift{0.0f};
        float most = 0.0f;
        double mostAt = 0.0;
        bool wasDown = true;
        for (std::size_t f = 1; f < frames; ++f) {
            glm::vec2 moved{std::numeric_limits<float>::max(), 0.0f};
            for (std::size_t k = 0; k < parts.size(); ++k) {
                const glm::vec3 d = parts[k][f] - parts[k][f - 1];
                if (parts[k][f].y < low[k] + (kDown * unit) && parts[k][f - 1].y < low[k] + (kDown * unit) && std::abs(d.y) < rising) {
                    if (const glm::vec2 flat{d.x, d.z}; glm::length(flat) < glm::length(moved)) {
                        moved = flat;
                    }
                }
            }
            const bool down = moved.x < std::numeric_limits<float>::max();
            if (!down) {
                drift = glm::vec2{0.0f};
                steps += wasDown ? 1 : 0;
            } else {
                drift += moved;
                if (const float far = glm::length(drift); far > most) {
                    most = far;
                    mostAt = static_cast<double>(f) / made.fps;
                }
            }
            wasDown = down;
        }
        slideWorst = std::max(slideWorst, most);
        if (most > kSlide * unit) {
            find("foot_slide", fmt::format("the {} foot slides {} along the ground without lifting", side == "L" ? "left" : "right", mm(most)),
                 mostAt, joints.back());
        }
    }
    // A foot that is still, and near the floor but not on it: a filmed clip's idea of the floor is not this body's.
    float hover = 0.0f;
    for (const auto& [side, joints] : made.feet) {
        const float still = kRising * unit / static_cast<float>(made.fps);
        std::vector<float> run;
        float most = 0.0f;
        double mostAt = 0.0;
        for (std::size_t f = 1; f <= frames; ++f) {
            float over = std::numeric_limits<float>::max();
            float moved = std::numeric_limits<float>::max();
            for (const std::string& n : joints) {
                if (const auto j = joint(n); j && f < frames) {
                    over = std::min(over, model[f][*j][3].y - rest[*j][3].y);
                    moved = std::min(moved, glm::length(world(f, *j) - world(f - 1, *j)));
                }
            }
            if (moved < still && over > kHover * unit && over < kHeld * unit) {
                run.push_back(over);
                continue;
            }
            if (static_cast<double>(run.size()) >= kHoverSeconds * made.fps) {
                std::ranges::sort(run);
                if (const float usual = run[run.size() / 2]; usual > most) {
                    most = usual;
                    mostAt = static_cast<double>(f - (run.size() / 2)) / made.fps;
                }
            }
            run.clear();
        }
        hover = std::max(hover, most);
        if (most > 0.0f) {
            find("hover", fmt::format("the {} foot stands {} over the floor", side == "L" ? "left" : "right", mm(most)), mostAt, joints.back());
        }
    }
    report.measured["hoverMm"] = std::round(hover * 1000.0f);
    report.measured["footSlideMm"] = std::round(slideWorst * 1000.0f);
    report.measured["stepsTaken"] = steps;
    std::set<std::string> said;
    for (const MadeTake::Stand& s : made.stands) {
        const auto j = joint(s.joint);
        const auto a = static_cast<std::size_t>(std::clamp(std::lround(s.from * made.fps), 0L, static_cast<long>(frames) - 1));
        const auto b = static_cast<std::size_t>(std::clamp(std::lround(s.to * made.fps), 0L, static_cast<long>(frames) - 1));
        if (!j || b <= a) {
            continue;
        }
        const glm::vec3 mid = world((a + b) / 2, *j);
        float far = 0.0f;
        std::size_t farAt = a;
        for (std::size_t f = a; f <= b; ++f) {
            const glm::vec3 d = world(f, *j) - mid;
            if (const float h = std::hypot(d.x, d.z); h > far) {
                far = h;
                farAt = f;
            }
        }
        if (far > kStandDrift * unit && said.insert(s.joint).second) {
            find("foot_moves", fmt::format("'{}' stands from {:.2f} s to {:.2f} s and moves {} meanwhile", s.joint, s.from, s.to, mm(far)),
                 static_cast<double>(farAt) / made.fps, s.joint);
        }
    }

    // Sudden turns. The joints are the body's own parts, so a loose antenna may whip.
    const float turnLimit = kTurn * static_cast<float>(30.0 / made.fps);
    const auto nearStrike = [&](double t) {
        return std::ranges::any_of(meant.strikes, [&](double s) { return std::abs(s - t) <= kStrikeNear; });
    };
    float turnWorst = 0.0f;
    std::set<std::string> snapped;
    for (const auto& [name, unused] : made.joints) {
        const auto j = joint(name);
        if (!j) {
            continue;
        }
        float most = 0.0f;
        std::size_t at = 0;
        glm::quat before = turnOf(model[0][*j]);
        for (std::size_t f = 1; f < frames; ++f) {
            const glm::quat now = turnOf(model[f][*j]);
            const float d = degreesBetween(before, now);
            before = now;
            if (d > most && !nearStrike(static_cast<double>(f) / made.fps)) {
                most = d;
                at = f;
            }
        }
        turnWorst = std::max(turnWorst, most);
        if (most > turnLimit) {
            snapped.insert(name);
            find("turn", fmt::format("'{}' turns {:.0f} degrees in one frame", name, most), static_cast<double>(at) / made.fps, name);
        }
    }
    report.measured["turnDegreesPerFrame"] = std::round(turnWorst);

    // Jumps and shakes: what a hand-made movement has none of, and a filmed or badly blended one is full of.
    const float tick = static_cast<float>(30.0 / made.fps);
    std::set<std::string> ankles;
    for (const auto& [side, joints] : made.feet) {
        ankles.insert(joints.begin(), joints.end());
    }
    std::string jumpNames;
    std::size_t jumpers = 0;
    PerformanceFinding jump{"jump", {}, 0.0, {}};
    float jumpMost = 0.0f; // of its own limit
    std::string shakeNames;
    std::size_t shakers = 0;
    PerformanceFinding shake{"shake", {}, 0.0, {}};
    double shakeMost = 0.0;
    for (const auto& [name, unused] : made.joints) {
        const auto j = joint(name);
        if (!j) {
            continue;
        }
        std::vector<glm::vec3> places(frames);
        std::vector<float> steps(frames - 1);
        std::vector<float> turns(frames - 1);
        for (std::size_t f = 0; f < frames; ++f) {
            places[f] = world(f, *j);
            if (f > 0) {
                steps[f - 1] = glm::length(places[f] - places[f - 1]);
                turns[f - 1] = degreesBetween(turnOf(model[f - 1][*j]), turnOf(model[f][*j]));
            }
        }
        const bool foot = ankles.contains(name);
        const auto excused = [&](std::size_t f) { return !foot && nearStrike(static_cast<double>(f) / made.fps); };
        const Jerk far = jumpOf(steps, excused);
        const Jerk round = snapped.contains(name) ? Jerk{} : jumpOf(turns, excused); // said already
        const float limit = (foot ? kFootJump : kJump) * unit * tick;
        const float over = std::max(far.most / limit, round.most / (kTurnJump * tick));
        report.measured["jumpMm"] = std::max(report.measured.value("jumpMm", 0.0), std::round(static_cast<double>(far.most) * 1000.0));
        if (over > 1.0f) {
            ++jumpers;
            jumpNames += (jumpNames.empty() ? "" : ", ") + name;
            if (over > jumpMost) {
                jumpMost = over;
                const bool moves = far.most / limit >= round.most / (kTurnJump * tick);
                jump.joint = name;
                jump.at = static_cast<double>(moves ? far.at : round.at) / made.fps;
                jump.what = moves ? fmt::format("'{}' goes {} further in one frame than in the frames beside it", name, mm(far.most))
                                  : fmt::format("'{}' turns {:.0f} degrees more in one frame than in the frames beside it", name, round.most);
            }
        }
        const std::vector<bool> on = shaking(places, steps, kShake * unit, static_cast<int>(std::lround(made.fps / 3.0)));
        double shakes = 0.0;
        double since = -1.0;
        for (std::size_t f = 0; f < frames; ++f) {
            const double t = static_cast<double>(f) / made.fps;
            if (on[f] && std::ranges::none_of(meant.trembles, [&](const auto& s) { return t > s.first - 0.4 && t < s.second + 0.4; })) {
                shakes += 1.0 / made.fps;
                since = since < 0.0 ? t : since;
            }
        }
        report.measured["shakeSeconds"] = std::max(report.measured.value("shakeSeconds", 0.0), std::round(shakes * 10.0) / 10.0);
        if (shakes > kShakeFor) {
            ++shakers;
            shakeNames += (shakeNames.empty() ? "" : ", ") + name;
            if (shakes > shakeMost) {
                shakeMost = shakes;
                shake.joint = name;
                shake.at = since;
                shake.what = fmt::format("'{}' shakes for {:.1f} s in all, from {:.2f} s", name, shakes, since);
            }
        }
    }
    if (jumpers > 0) {
        find("jump", jump.what + (jumpers > 1 ? fmt::format("; these jump somewhere: {}", jumpNames) : ""), jump.at, jump.joint);
    }
    if (shakers > 0) {
        find("shake", shake.what + (shakers > 1 ? fmt::format("; all that shake: {}", shakeNames) : "") + ": a filmed clip wants `smooth`", shake.at, shake.joint);
    }

    // Limbs keep their length.
    float stretch = 0.0f;
    for (const auto& [from, to] : made.limbs) {
        const auto a = joint(from);
        const auto b = joint(to);
        if (!a || !b) {
            continue;
        }
        const float own = glm::length(glm::vec3(rest[*b][3]) - glm::vec3(rest[*a][3]));
        float most = 0.0f;
        std::size_t at = 0;
        for (std::size_t f = 0; f < frames; ++f) {
            if (const float d = std::abs(glm::length(glm::vec3(model[f][*b][3]) - glm::vec3(model[f][*a][3])) - own); d > most) {
                most = d;
                at = f;
            }
        }
        stretch = std::max(stretch, most);
        if (most > kStretch * unit) {
            find("stretch", fmt::format("'{}' to '{}' changes length by {:.1f} mm", from, to, most * 1000.0f),
                 static_cast<double>(at) / made.fps, from);
        }
    }
    report.measured["stretchMm"] = std::round(static_cast<double>(stretch) * 1.0e6) / 1000.0;

    // The skin and the floor: the floor is the model's own, or as far under it as the body already stands at rest.
    std::vector<glm::mat4> palette;
    scene::jointPalette(rig.skeleton, rest, palette);
    if (const auto restLow = lowestSkin(scene, palette)) {
        const float floor = std::min(0.0f, *restLow);
        float deepest = 0.0f;
        std::size_t at = 0;
        for (std::size_t f = 0; f < frames; f += 2) {
            scene::jointPalette(rig.skeleton, model[f], palette);
            if (const auto low = lowestSkin(scene, palette); low && floor - *low > deepest) {
                deepest = floor - *low;
                at = f;
            }
        }
        report.measured["belowFloorMm"] = std::round(deepest * 1000.0f);
        if (deepest > kFloor * unit) {
            find("floor", fmt::format("the body goes {} into the floor", mm(deepest)), static_cast<double>(at) / made.fps);
        }
    }

    // Hands that were put on something and did not get there.
    float missWorst = 0.0f;
    for (const MadeTake::Reach& r : made.reaches) {
        const auto j = joint(r.joint);
        if (!j || r.frame < 0 || static_cast<std::size_t>(r.frame) >= frames) {
            continue;
        }
        const float miss = glm::length(glm::vec3(model[static_cast<std::size_t>(r.frame)][*j][3]) - r.point);
        missWorst = std::max(missWorst, miss);
        if (miss > kReach * unit) {
            find("reach", fmt::format("the {} hand ends {} from where it was put: too far for the arm, or too close to its own shoulder: move the trunk, or choose another place",
                                      r.side == "L" ? "left" : "right", mm(miss)),
                 r.at, r.joint);
        }
    }
    report.measured["reachMissMm"] = std::round(missWorst * 1000.0f);

    // A head that was turned to somebody.
    float gazeWorst = 0.0f;
    for (const MadeTake::Look& l : made.looks) {
        const auto j = joint(l.joint);
        if (!j || l.frame < 0 || static_cast<std::size_t>(l.frame) >= frames) {
            continue;
        }
        const glm::mat4& head = model[static_cast<std::size_t>(l.frame)][*j];
        const float a = glm::radians(made.facing);
        const glm::vec3 looks = turnOf(head) * glm::inverse(turnOf(rest[*j])) * glm::vec3(std::sin(a), 0.0f, std::cos(a));
        const glm::vec3 to = l.point - (glm::vec3(head[3]) + glm::vec3(0.0f, kEyes * unit, 0.0f));
        if (glm::length(to) < 1.0e-4f) {
            continue;
        }
        const float off = glm::degrees(std::acos(std::clamp(glm::dot(looks, glm::normalize(to)), -1.0f, 1.0f)));
        gazeWorst = std::max(gazeWorst, off);
        if (off > kGaze) {
            find("gaze", fmt::format("the face points {:.0f} degrees away from {} at {:.2f} s: a neck turns only so far, turn the trunk or the hips too", off, l.what, l.at),
                 l.at, l.joint);
        }
    }
    if (!made.looks.empty()) {
        report.measured["gazeOffDegrees"] = std::round(gazeWorst);
    }

    // The face, as the engine will weigh its shapes.
    if (!made.face.empty()) {
        float off = 0.0f;
        std::string shape;
        double at = 0.0;
        scene::Pose pose = scene::restPose(rig.skeleton);
        for (std::size_t f = 0; f < frames; ++f) {
            scene::setRestPose(rig.skeleton, pose);
            scene::sampleClip(*clip, clip->start + static_cast<float>(static_cast<double>(f) / made.fps), pose);
            for (const auto& [name, weights] : made.face) {
                bool found = false;
                for (std::size_t m = 0; m < rig.skeleton.morphNames.size() && m < pose.weights.size(); ++m) {
                    if (rig.skeleton.morphNames[m] == name) {
                        found = true;
                        if (const float d = std::abs(pose.weights[m] - weights[f]); d > off) {
                            off = d;
                            shape = name;
                            at = static_cast<double>(f) / made.fps;
                        }
                    }
                }
                if (!found && off < 1.0f) {
                    off = 1.0f;
                    shape = name;
                }
            }
        }
        report.measured["faceOff"] = std::round(off * 1000.0f) / 1000.0f;
        if (off > kFace) {
            find("face", fmt::format("the engine's '{}' is {:.2f} away from what was asked", shape, off), at);
        }
    }

    if (meant.loop) {
        float place = 0.0f;
        float turn = 0.0f;
        std::string who;
        for (const auto& [name, unused] : made.joints) {
            if (const auto j = joint(name)) {
                const float d = glm::length(glm::vec3(model.back()[*j][3]) - glm::vec3(model.front()[*j][3]));
                const float t = degreesBetween(turnOf(model.front()[*j]), turnOf(model.back()[*j]));
                if (d > place) {
                    place = d;
                    who = name;
                }
                turn = std::max(turn, t);
            }
        }
        if (place > kLoopPlace * unit || turn > kLoopTurn) {
            find("loop", fmt::format("it is meant to repeat, and its last frame is {} and {:.0f} degrees from its first: end on the first pose",
                                     mm(place), turn),
                 made.seconds, who);
        }
    }

    // Not a fault, and seldom meant: a body that never moves its weight looks bolted down.
    if (made.seconds > 4.0 && steps == 0 && made.path.empty() && !made.limbs.empty()) {
        const auto thigh = std::ranges::find_if(made.limbs, [&](const auto& l) {
            for (const auto& [side, joints] : made.feet) {
                if (!joints.empty() && l.second == joints.front()) {
                    return true;
                }
            }
            return false;
        });
        if (thigh != made.limbs.end()) {
            // The hip joint: the limb whose far end is this shin.
            const auto upper = std::ranges::find_if(made.limbs, [&](const auto& l) { return l.second == thigh->first; });
            if (const auto j = upper != made.limbs.end() ? joint(upper->first) : std::nullopt) {
                glm::vec3 lo(1.0e9f);
                glm::vec3 hi(-1.0e9f);
                for (std::size_t f = 0; f < frames; ++f) {
                    lo = glm::min(lo, glm::vec3(model[f][*j][3]));
                    hi = glm::max(hi, glm::vec3(model[f][*j][3]));
                }
                if (std::hypot(hi.x - lo.x, hi.z - lo.z) < 0.04f * unit) {
                    report.notes.push_back(fmt::format("the feet never lift and the hips hardly move in {:.0f} s: a person would shift their weight, "
                                                       "take a step or bend their knees",
                                                       made.seconds));
                }
            }
        }
    }
    return report;
}

Result<double> compareClips(const fs::path& a, const fs::path& b, const std::string& clip, double fps) {
    auto first = load(a);
    if (!first) {
        return std::unexpected(first.error());
    }
    auto second = load(b);
    if (!second) {
        return std::unexpected(second.error());
    }
    const scene::AnimationClip* ca = findClip((*first)->rig(), clip);
    const scene::AnimationClip* cb = findClip((*second)->rig(), clip);
    if (ca == nullptr || cb == nullptr) {
        return fail("'{}' has no clip '{}'", (ca == nullptr ? a : b).filename().string(), clip);
    }
    if (std::abs(ca->length() - cb->length()) > 0.002f) {
        return fail("the clip '{}' is {:.3f} s long in one file and {:.3f} s in the other", clip, ca->length(), cb->length());
    }
    const int frames = std::clamp(static_cast<int>(std::lround(ca->length() * fps)) + 1, 1, kMostFrames);
    const auto pa = sample((*first)->rig(), *ca, fps, frames);
    const auto pb = sample((*second)->rig(), *cb, fps, frames);
    std::map<std::string, std::size_t> index;
    const auto& joints = (*second)->rig().skeleton.joints;
    for (std::size_t j = 0; j < joints.size(); ++j) {
        index.emplace(joints[j].name, j);
    }
    double worst = 0.0;
    const auto& mine = (*first)->rig().skeleton.joints;
    const std::set<std::uint32_t> skinned((*first)->rig().skeleton.palette.begin(), (*first)->rig().skeleton.palette.end());
    for (const std::uint32_t j : skinned) {
        const auto it = index.find(mine[j].name);
        if (it == index.end()) {
            return fail("'{}' has no joint '{}'", b.filename().string(), mine[j].name);
        }
        for (std::size_t f = 0; f < pa.size(); ++f) {
            worst = std::max(worst, static_cast<double>(glm::length(glm::vec3(pa[f][j][3]) - glm::vec3(pb[f][it->second][3]))));
        }
    }
    // A face that got lost or changed on the way is another performance, however well the joints agree.
    const auto faces = [&](const scene::SkinnedRig& rig, const scene::AnimationClip& c) {
        std::vector<std::multimap<std::string, float>> out; // by frame: two meshes may each have a "Smile"
        scene::Pose pose = scene::restPose(rig.skeleton);
        for (int f = 0; f < frames; ++f) {
            scene::setRestPose(rig.skeleton, pose);
            scene::sampleClip(c, c.start + static_cast<float>(f / fps), pose);
            auto& now = out.emplace_back();
            for (std::size_t m = 0; m < rig.skeleton.morphNames.size() && m < pose.weights.size(); ++m) {
                now.emplace(rig.skeleton.morphNames[m], pose.weights[m]);
            }
        }
        return out;
    };
    const auto fa = faces((*first)->rig(), *ca);
    const auto fb = faces((*second)->rig(), *cb);
    for (std::size_t f = 0; f < fa.size(); ++f) {
        if (!std::ranges::equal(fa[f], fb[f], [](const auto& x, const auto& y) { return x.first == y.first; })) {
            return fail("the face has other shapes in '{}'", b.filename().string());
        }
        for (auto x = fa[f].begin(); x != fa[f].end(); x = fa[f].upper_bound(x->first)) {
            std::vector<float> wa;
            std::vector<float> wb;
            for (auto [i, end] = fa[f].equal_range(x->first); i != end; ++i) {
                wa.push_back(i->second);
            }
            for (auto [i, end] = fb[f].equal_range(x->first); i != end; ++i) {
                wb.push_back(i->second);
            }
            std::ranges::sort(wa); // the meshes may come in another order
            std::ranges::sort(wb);
            for (std::size_t k = 0; k < wa.size(); ++k) {
                if (std::abs(wa[k] - wb[k]) > kFace) {
                    return fail("the face's '{}' is {:.2f} in one file and {:.2f} in the other at {:.2f} s of '{}'", x->first, wa[k], wb[k], static_cast<double>(f) / fps, clip);
                }
            }
        }
    }
    return worst * 1000.0;
}

float palmReach(float height) { return contact::plannedReach(height); }

namespace {

struct HandSkin {
    std::vector<glm::vec3> points;                     // on the stage
    std::vector<std::array<std::uint32_t, 3>> faces;
};

// A take, ready to be asked where a hand is at any second.
struct Posed {
    std::unique_ptr<Loaded> loaded;
    const scene::AnimationClip* clip = nullptr;
    const Palm* palm = nullptr;
    std::size_t joint = 0;
    struct Part {
        const scene::MeshData* mesh = nullptr;
        std::vector<std::uint32_t> vertices;
        std::vector<std::array<std::uint32_t, 3>> faces; // into `vertices`
    };
    std::vector<Part> parts;

    // The model's space to the stage's at `t`, the performance's own path included.
    [[nodiscard]] glm::mat4 stage(double t) const {
        glm::mat4 m = glm::translate(glm::mat4(1.0f), glm::vec3(palm->at.x, 0.0f, palm->at.y));
        m = glm::rotate(m, glm::radians(palm->turn), glm::vec3(0.0f, 1.0f, 0.0f));
        m = glm::scale(m, glm::vec3(palm->scale));
        const auto& path = palm->made->path;
        if (!path.empty()) {
            const double f = std::clamp(t * palm->made->fps, 0.0, static_cast<double>(path.size() - 1));
            const auto a = static_cast<std::size_t>(f);
            const std::size_t b = std::min(a + 1, path.size() - 1);
            const auto w = static_cast<float>(f - static_cast<double>(a));
            const glm::vec2 at = glm::mix(path[a].at, path[b].at, w);
            m = glm::translate(m, glm::vec3(at.x, 0.0f, at.y));
            m = glm::rotate(m, glm::radians(glm::mix(path[a].turn, path[b].turn, w)), glm::vec3(0.0f, 1.0f, 0.0f));
        }
        return m;
    }
    [[nodiscard]] std::vector<glm::mat4> pose(double t) const {
        const scene::Skeleton& skeleton = loaded->rig().skeleton;
        scene::Pose p = scene::restPose(skeleton);
        scene::sampleClip(*clip, clip->start + static_cast<float>(t), p);
        std::vector<glm::mat4> model;
        scene::poseToModel(skeleton, p, model);
        return model;
    }
    [[nodiscard]] HandSkin skin(double t) const {
        const scene::Skeleton& skeleton = loaded->rig().skeleton;
        std::vector<glm::mat4> palette;
        scene::jointPalette(skeleton, pose(t), palette);
        const glm::mat4 to = stage(t);
        HandSkin out;
        for (const Part& part : parts) {
            const auto base = static_cast<std::uint32_t>(out.points.size());
            for (const std::uint32_t v : part.vertices) {
                const scene::SkinInfluence& s = part.mesh->skin[v];
                glm::vec4 p(0.0f);
                for (std::size_t k = 0; k < scene::kJointInfluences; ++k) {
                    if (s.weights[k] > 0.0f && s.joints[k] < palette.size()) {
                        p += palette[s.joints[k]] * glm::vec4(part.mesh->vertices[v].position, 1.0f) * s.weights[k];
                    }
                }
                out.points.emplace_back(to * glm::vec4(glm::vec3(p) / std::max(p.w, 1.0e-6f), 1.0f));
            }
            for (const auto& f : part.faces) {
                out.faces.push_back({base + f[0], base + f[1], base + f[2]});
            }
        }
        return out;
    }
};

Result<Posed> posed(const Palm& palm, bool whole = false) {
    auto loaded = load(palm.glb);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    Posed out;
    out.loaded = std::move(*loaded);
    out.palm = &palm;
    const scene::SkinnedRig& rig = out.loaded->rig();
    out.clip = findClip(rig, palm.made->clip);
    const int joint = rig.skeleton.find(palm.joint);
    if (out.clip == nullptr || joint < 0) {
        return fail("'{}' has no clip '{}' or no joint '{}'", palm.glb.filename().string(), palm.made->clip, palm.joint);
    }
    out.joint = static_cast<std::size_t>(joint);
    std::vector<std::uint8_t> hand(rig.skeleton.palette.size(), 0);
    const auto among = [](const std::vector<std::string>& names, const std::string& name) { return std::ranges::find(names, name) != names.end(); };
    for (std::size_t k = 0; k < hand.size(); ++k) {
        int j = static_cast<int>(rig.skeleton.palette[k]);
        const auto name = [&] { return rig.skeleton.joints[static_cast<std::size_t>(j)].name; };
        while (among(palm.known, palm.joint) && !among(palm.known, name()) && rig.skeleton.joints[static_cast<std::size_t>(j)].parent >= 0) {
            j = rig.skeleton.joints[static_cast<std::size_t>(j)].parent;
        }
        hand[k] = whole || among(palm.joints, name()) ? 1 : 0;
    }
    std::set<scene::MeshId> seen;
    for (const scene::Entity& e : out.loaded->scene.entities) {
        const std::string own = e.name.substr(e.name.rfind('/') == std::string::npos ? 0 : e.name.rfind('/') + 1);
        if (e.mesh >= out.loaded->scene.meshes.size() || !seen.insert(e.mesh).second ||
            (!palm.skin.empty() && std::ranges::find(palm.skin, own) == palm.skin.end())) {
            continue;
        }
        const scene::MeshData& mesh = out.loaded->scene.meshes[e.mesh];
        Posed::Part part;
        part.mesh = &mesh;
        std::map<std::uint32_t, std::uint32_t> index;
        for (std::uint32_t v = 0; v < mesh.vertices.size() && v < mesh.skin.size(); ++v) {
            float w = 0.0f;
            for (std::size_t k = 0; k < scene::kJointInfluences; ++k) {
                w += mesh.skin[v].joints[k] < hand.size() && hand[mesh.skin[v].joints[k]] != 0 ? mesh.skin[v].weights[k] : 0.0f;
            }
            if (w > 0.5f) {
                index.emplace(v, static_cast<std::uint32_t>(part.vertices.size()));
                part.vertices.push_back(v);
            }
        }
        for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
            const auto a = index.find(mesh.indices[i]);
            const auto b = index.find(mesh.indices[i + 1]);
            const auto c = index.find(mesh.indices[i + 2]);
            if (a != index.end() && b != index.end() && c != index.end()) {
                part.faces.push_back({a->second, b->second, c->second});
            }
        }
        if (!part.faces.empty()) {
            out.parts.push_back(std::move(part));
        }
    }
    if (out.parts.empty()) {
        return fail("no skin of '{}' belongs to '{}'", palm.glb.filename().string(), palm.joint);
    }
    return out;
}

glm::vec3 nearestOn(const glm::vec3& p, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
    const glm::vec3 ab = b - a;
    const glm::vec3 ac = c - a;
    const glm::vec3 ap = p - a;
    const float d1 = glm::dot(ab, ap);
    const float d2 = glm::dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f) {
        return a;
    }
    const glm::vec3 bp = p - b;
    const float d3 = glm::dot(ab, bp);
    const float d4 = glm::dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3) {
        return b;
    }
    const float vc = (d1 * d4) - (d3 * d2);
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
        return a + ab * (d1 / (d1 - d3));
    }
    const glm::vec3 cp = p - c;
    const float d5 = glm::dot(ab, cp);
    const float d6 = glm::dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6) {
        return c;
    }
    const float vb = (d5 * d2) - (d1 * d6);
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
        return a + ac * (d2 / (d2 - d6));
    }
    const float va = (d3 * d6) - (d5 * d4);
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
        return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    }
    const float all = va + vb + vc;
    return all > 1.0e-20f ? a + ab * (vb / all) + ac * (vc / all) : a;
}

// Whether `p` is in the skin. A hand's is open at the wrist, so this is how much of what is seen from `p` is the skin's inside, over a half (the winding
// number), and not how often a line crosses it.
bool within(const glm::vec3& p, const HandSkin& skin) {
    double turned = 0.0;
    for (const auto& f : skin.faces) {
        const glm::dvec3 a = glm::dvec3(skin.points[f[0]] - p);
        const glm::dvec3 b = glm::dvec3(skin.points[f[1]] - p);
        const glm::dvec3 c = glm::dvec3(skin.points[f[2]] - p);
        const double la = glm::length(a);
        const double lb = glm::length(b);
        const double lc = glm::length(c);
        turned += 2.0 * std::atan2(glm::dot(a, glm::cross(b, c)), (la * lb * lc) + (glm::dot(a, b) * lc) + (glm::dot(b, c) * la) + (glm::dot(c, a) * lb));
    }
    return turned > 2.0 * glm::pi<double>();
}

struct Touch {
    float apart = std::numeric_limits<float>::max();
    float inside = 0.0f;
    glm::vec3 a{0.0f}, b{0.0f};           // the nearest pair
    glm::vec3 deepA{0.0f}, deepB{0.0f};   // the deepest
};

// The points of `a` against the skin of `b`.
Touch against(const HandSkin& a, const HandSkin& b) {
    Touch t;
    for (const glm::vec3& p : a.points) {
        float best = std::numeric_limits<float>::max();
        glm::vec3 at(0.0f);
        for (const auto& f : b.faces) {
            const glm::vec3 q = nearestOn(p, b.points[f[0]], b.points[f[1]], b.points[f[2]]);
            if (const float d = glm::dot(p - q, p - q); d < best) {
                best = d;
                at = q;
            }
        }
        const float d = std::sqrt(best);
        if (d < t.apart) {
            t.apart = d;
            t.a = p;
            t.b = at;
        }
        if (d > t.inside && within(p, b)) {
            t.inside = d;
            t.deepA = p;
            t.deepB = at;
        }
    }
    return t;
}

HandSkin skinOf(const StageBox& box) {
    glm::mat4 m = glm::translate(glm::mat4(1.0f), glm::vec3(box.at.x, box.up, box.at.y));
    m = glm::rotate(m, glm::radians(box.turn), glm::vec3(0.0f, 1.0f, 0.0f));
    HandSkin out;
    for (std::uint32_t i = 0; i < 8; ++i) {
        const glm::vec3 corner((i & 1U) != 0 ? 0.5f : -0.5f, (i & 2U) != 0 ? 1.0f : 0.0f, (i & 4U) != 0 ? 0.5f : -0.5f);
        out.points.emplace_back(m * glm::vec4(corner * box.size, 1.0f));
    }
    out.faces = {{0, 2, 3}, {0, 3, 1}, {4, 5, 7}, {4, 7, 6}, {0, 1, 5}, {0, 5, 4}, {2, 6, 7}, {2, 7, 3}, {0, 4, 6}, {0, 6, 2}, {1, 3, 7}, {1, 7, 5}};
    return out;
}

std::vector<double> momentsBetween(double from, double to, double fps) {
    std::vector<double> times{from};
    for (auto f = static_cast<long>(std::floor((from * fps) + 1.0e-3)) + 1; static_cast<double>(f) / fps < to - 1.0e-4; ++f) {
        times.push_back(static_cast<double>(f) / fps);
    }
    times.push_back(to);
    return times;
}

// How deep a point is in the box; 0 or less outside.
float depthIn(const StageBox& box, const glm::vec3& p) {
    const float a = glm::radians(box.turn);
    const glm::vec2 d(p.x - box.at.x, p.z - box.at.y);
    const glm::vec3 local((std::cos(a) * d.x) - (std::sin(a) * d.y), p.y - box.up, (std::sin(a) * d.x) + (std::cos(a) * d.y));
    return std::min({(0.5f * box.size.x) - std::abs(local.x), local.y, box.size.y - local.y, (0.5f * box.size.z) - std::abs(local.z)});
}

} // namespace

glm::vec3 StageBox::gone(double t) const {
    if (givesTo <= givesFrom) {
        return glm::vec3(0.0f);
    }
    const double left = 1.0 - std::clamp((t - givesFrom) / (givesTo - givesFrom), 0.0, 1.0);
    return gives * static_cast<float>(1.0 - std::pow(left, 5.0)); // as `given` in acting.py
}

Result<PalmMeeting> measurePalm(const Palm& hand, const StageBox& box, double from, double to) {
    auto a = posed(hand);
    if (!a) {
        return std::unexpected(a.error());
    }
    PalmMeeting out;
    out.height = contact::plannedHeight(a->loaded->rig().skeleton) * hand.scale;
    const HandSkin wall = skinOf(box);
    glm::vec3 first(0.0f);
    const glm::vec3 before = box.gone(from);
    for (const double t : momentsBetween(from, to, hand.made->fps)) {
        HandSkin skin = a->skin(t);
        const glm::vec3 gone = box.gone(t);
        for (glm::vec3& p : skin.points) { // seen from the thing, which may be on its way
            p -= gone;
        }
        const Touch one = against(skin, wall);
        float inside = 0.0f;
        for (const glm::vec3& p : skin.points) {
            inside = std::max(inside, depthIn(box, p));
        }
        const glm::mat4 joint = a->stage(t) * a->pose(t)[a->joint];
        const glm::vec3 at(joint[3]);
        if (t == from) {
            first = at;
            out.first = glm::vec3(glm::inverse(joint) * glm::vec4(one.a + gone, 1.0f));
            out.second = one.b + gone;
        }
        out.moments.push_back({t, inside > 0.0f ? 0.0f : one.apart, inside, glm::length(at - first - (gone - before))});
    }
    return out;
}

Result<PalmMeeting::Moment> measureThrough(const Palm& body, const StageBox& box) {
    const auto a = posed(body, true);
    if (!a) {
        return std::unexpected(a.error());
    }
    PalmMeeting::Moment out;
    for (const double t : momentsBetween(0.0, body.made->seconds, 0.5 * body.made->fps)) {
        const glm::vec3 gone = box.gone(t);
        for (const glm::vec3& p : a->skin(t).points) {
            if (const float d = depthIn(box, p - gone); d > out.inside) {
                out.inside = d;
                out.at = t;
            }
        }
    }
    return out;
}

Result<std::vector<Inside>> measureInside(const fs::path& glb, const MadeTake& made, const std::vector<std::string>& skin,
                                          std::span<const BodyPart> arms, std::span<const BodyPart> body, const std::vector<std::string>& known) {
    std::vector<Palm> palms;
    palms.reserve(arms.size() + body.size());
    std::vector<Posed> all;
    for (const auto& parts : {arms, body}) {
        for (const BodyPart& p : parts) {
            Palm palm;
            palm.glb = glb;
            palm.made = &made;
            palm.joint = p.joints.empty() ? std::string{} : p.joints.front();
            palm.joints = p.joints;
            palm.skin = skin;
            palm.known = known;
            palms.push_back(std::move(palm));
            auto a = posed(palms.back());
            if (!a) {
                return std::unexpected(a.error());
            }
            all.push_back(std::move(*a));
        }
    }
    std::vector<Inside> out;
    for (std::size_t a = 0; a < arms.size(); ++a) {
        for (std::size_t b = 0; b < body.size(); ++b) {
            Inside one{.part = arms[a].name, .in = body[b].name, .joint = arms[a].joints.front(), .gives = std::min(kInside, body[b].gives * arms[a].sleeve)};
            // How deep it is at a moment, when that is deeper than `least`.
            const auto deepest = [&](double t, float least) {
                const HandSkin arm = all[a].skin(t);
                const HandSkin solid = all[arms.size() + b].skin(t);
                glm::vec3 lo(std::numeric_limits<float>::max());
                glm::vec3 hi(-std::numeric_limits<float>::max());
                for (const glm::vec3& p : solid.points) {
                    lo = glm::min(lo, p);
                    hi = glm::max(hi, p);
                }
                float deep = least;
                const std::size_t skip = std::max<std::size_t>(1, arm.points.size() / 60);
                for (std::size_t i = 0; i < arm.points.size(); i += skip) {
                    const glm::vec3& p = arm.points[i];
                    if (glm::any(glm::lessThan(p, lo + deep)) || glm::any(glm::greaterThan(p, hi - deep))) {
                        continue; // no deeper than what is known
                    }
                    float near = std::numeric_limits<float>::max();
                    for (const auto& f : solid.faces) {
                        const glm::vec3 d = p - nearestOn(p, solid.points[f[0]], solid.points[f[1]], solid.points[f[2]]);
                        near = std::min(near, glm::dot(d, d));
                        if (near <= deep * deep) {
                            break;
                        }
                    }
                    if (near > deep * deep && within(p, solid)) {
                        deep = std::sqrt(near);
                    }
                }
                return deep;
            };
            // How much of it is in there at a moment, 0..1. A thumb that brushes the leg a hand hangs beside is as deep as a hand that goes through it.
            const auto share = [&](double t) {
                const HandSkin arm = all[a].skin(t);
                const HandSkin solid = all[arms.size() + b].skin(t);
                const std::size_t skip = std::max<std::size_t>(1, arm.points.size() / 60);
                std::size_t in = 0;
                std::size_t of = 0;
                for (std::size_t i = 0; i < arm.points.size(); i += skip, ++of) {
                    in += within(arm.points[i], solid) ? 1 : 0;
                }
                return of == 0 ? 0.0f : static_cast<float>(in) / static_cast<float>(of);
            };
            const float limit = one.gives * made.unit;
            const std::vector<double> coarse = momentsBetween(0.0, made.seconds, made.fps / 3.0);
            std::vector<double> near;
            for (const double t : coarse) {
                if (const float deep = deepest(t, 0.0f); deep > one.depth) {
                    one.depth = deep;
                    one.at = t;
                }
                if (one.gives < kInside && deepest(t, 0.3f * limit) > 0.3f * limit) { // a hand goes through a leg in a few frames: look at each
                    near.push_back(t);
                }
            }
            for (const double t : momentsBetween(0.0, made.seconds, made.fps)) {
                if (std::ranges::none_of(near, [&](double n) { return std::abs(n - t) < 3.5 / made.fps; })) {
                    continue;
                }
                if (const float deep = deepest(t, 0.0f); deep > kInside * made.unit || (deep > limit && share(t) > kThroughShare)) {
                    one.from = one.through ? one.from : t;
                    one.to = t;
                    if (deep > one.depth || !one.through) {
                        one.depth = deep;
                        one.at = t;
                    }
                    one.through = true;
                }
            }
            if (one.depth > 0.0f) {
                out.push_back(std::move(one));
            }
        }
    }
    std::ranges::sort(out, std::greater{}, &Inside::depth);
    return out;
}

void findInside(PerformanceReport& report, const MadeTake& made, std::span<const Inside> found) {
    report.measured["insideMm"] = found.empty() ? 0.0f : std::round(found.front().depth * 1000.0f);
    std::size_t said = 0;
    for (const Inside& i : found) { // the deepest first
        if ((i.gives < kInside ? !i.through : i.depth <= i.gives * made.unit) || said == 4) {
            continue;
        }
        ++said;
        std::string what = fmt::format("{} goes {} into {}", i.part, mm(i.depth), i.in);
        if (i.gives < kInside) { // a limb, and an arm on its way
            what += fmt::format(", from {:.2f} to {:.2f} s. Take it round: a pose between that has the hand higher and further out, or more time for the way", i.from, i.to);
        }
        report.findings.push_back({"inside", std::move(what), i.at, i.joint});
    }
}

Result<std::vector<Behind>> measureBehind(const fs::path& glb, const MadeTake& made, const std::vector<std::string>& skin,
                                          std::span<const HandAndLeg> sides, const std::vector<std::string>& known) {
    std::vector<Behind> out;
    for (const HandAndLeg& side : sides) {
        std::array<Palm, 2> palms;
        for (const auto& [palm, part] : {std::pair{&palms[0], &side.hand}, std::pair{&palms[1], &side.thigh}}) {
            palm->glb = glb;
            palm->made = &made;
            palm->joint = part->joints.empty() ? std::string{} : part->joints.front();
            palm->joints = part->joints;
            palm->skin = skin;
            palm->known = known;
        }
        const auto hand = posed(palms[0]);
        const auto leg = posed(palms[1]);
        if (!hand || !leg) {
            return std::unexpected(!hand ? hand.error() : leg.error());
        }
        const scene::Skeleton& skeleton = leg->loaded->rig().skeleton;
        const int knee = skeleton.find(side.knee);
        const int other = skeleton.find(side.otherHip);
        if (knee < 0 || other < 0) {
            return fail("no joint '{}' or '{}'", side.knee, side.otherHip);
        }
        Behind one{side.hand.name, side.thigh.name, side.hand.joints.front()};
        double since = -1.0;
        for (const double t : momentsBetween(0.0, made.seconds, made.fps / 2.0)) {
            const glm::mat4 stage = leg->stage(t);
            const std::vector<glm::mat4> pose = leg->pose(t);
            const auto at = [&](std::size_t j) { return glm::vec3(stage * pose[j][3]); };
            const glm::vec3 hip = at(leg->joint);
            const glm::vec3 down = at(static_cast<std::size_t>(knee)) - hip;
            const float length = glm::length(down);
            const glm::vec3 along = down / std::max(length, 1.0e-6f);
            glm::vec3 outward = hip - at(static_cast<std::size_t>(other));
            outward -= along * glm::dot(outward, along);
            outward /= std::max(glm::length(outward), 1.0e-6f);
            // As the knee sees it: under the thigh of a seated body.
            const glm::vec3 back = glm::cross(outward, along) * (side.left ? 1.0f : -1.0f);
            std::vector<float> wide; // how far out the leg's own skin goes
            for (const glm::vec3& p : leg->skin(t).points) {
                if (const float u = glm::dot(p - hip, along); u > 0.3f * length && u < 0.9f * length) {
                    wide.push_back(glm::dot(p - hip, outward));
                }
            }
            if (wide.empty()) {
                wide.push_back(0.15f * length);
            }
            const auto edge = wide.begin() + static_cast<std::ptrdiff_t>(0.9 * static_cast<double>(wide.size() - 1));
            std::ranges::nth_element(wide, edge);
            const std::vector<glm::vec3> points = hand->skin(t).points;
            const auto there = std::ranges::count_if(points, [&](const glm::vec3& p) {
                const glm::vec3 d = p - hip;
                return glm::dot(d, along) > 0.15f * length && glm::dot(d, back) > 0.0f && glm::dot(d, outward) < *edge;
            });
            if (static_cast<float>(there) <= kBehind * static_cast<float>(points.size())) {
                since = -1.0;
            } else if (since < 0.0) {
                since = one.from = one.to = t;
                out.push_back(one);
            } else {
                out.back().to = t;
            }
        }
    }
    return out;
}

void findBehind(PerformanceReport& report, std::span<const Behind> found) {
    double longest = 0.0;
    for (const Behind& b : found) {
        longest = std::max(longest, b.to - b.from);
        if (b.to - b.from >= kBehindFor) {
            report.findings.push_back({"behind", fmt::format("{} is behind {} or through it for {:.1f} s", b.part, b.in, b.to - b.from), b.from, b.joint});
        }
    }
    report.measured["behindLegSeconds"] = std::round(longest * 100.0) / 100.0;
}

Result<std::vector<ArmMotion>> measureArms(const fs::path& glb, const MadeTake& made, std::span<const ArmJoints> arms) {
    auto loaded = load(glb);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    const scene::SkinnedRig& rig = (*loaded)->rig();
    const scene::AnimationClip* clip = findClip(rig, made.clip);
    if (clip == nullptr) {
        return fail("the file has no clip '{}'", made.clip);
    }
    std::map<std::string, std::size_t> index;
    for (std::size_t j = 0; j < rig.skeleton.joints.size(); ++j) {
        index.emplace(rig.skeleton.joints[j].name, j);
    }
    const auto unit = [](const glm::vec3& v) { return v / std::max(glm::length(v), 1.0e-9f); };
    const auto model = sample(rig, *clip, made.fps, made.frames);
    std::vector<glm::mat4> rest;
    scene::poseToModel(rig.skeleton, scene::restPose(rig.skeleton), rest);
    std::vector<ArmMotion> out;
    for (const ArmJoints& a : arms) {
        if (!index.contains(a.upper) || !index.contains(a.lower) || !index.contains(a.hand) || !index.contains(a.chest)) {
            continue;
        }
        const std::size_t u = index.at(a.upper);
        const std::size_t l = index.at(a.lower);
        const std::size_t h = index.at(a.hand);
        const std::size_t c = index.at(a.chest);
        const float side = a.side == "L" ? 1.0f : -1.0f;
        const auto at = [](const std::vector<glm::mat4>& m, std::size_t j) { return glm::vec3(m[j][3]); };
        const auto moved = [&](std::size_t f, std::size_t j) { return turnOf(model[f][j]) * glm::inverse(turnOf(rest[j])); };
        ArmMotion arm;
        arm.side = a.side;
        arm.joint = a.lower;
        arm.length = glm::length(at(rest, l) - at(rest, u)) + glm::length(at(rest, h) - at(rest, l));
        const std::size_t frames = model.size();
        // The line the elbow bends about, in the upper arm's own space: from the frames on which it is bent, as files put it anywhere.
        glm::vec3 hinge{0.0f};
        for (std::size_t f = 0; f < frames; ++f) {
            const glm::vec3 n = glm::cross(unit(at(model[f], h) - at(model[f], l)), unit(at(model[f], l) - at(model[f], u)));
            if (glm::length(n) > 0.4f) {
                hinge += glm::inverse(moved(f, u)) * n;
            }
        }
        const bool bends = glm::length(hinge) > 0.4f;
        hinge = unit(hinge);
        std::optional<glm::vec3> palm;
        glm::vec3 fingers{0.0f};
        if (index.contains(a.index) && index.contains(a.middle) && index.contains(a.pinky)) {
            const glm::vec3 across = at(rest, index.at(a.index)) - at(rest, index.at(a.pinky));
            fingers = unit(at(rest, index.at(a.middle)) - at(rest, h));
            if (const glm::vec3 n = glm::cross(fingers, across) * side; glm::length(n) > 1.0e-5f) {
                palm = unit(n);
            }
        }
        if (!palm) { // a hand with no fingers: from how the arm hangs at rest, down on one held out and in on one held down
            fingers = unit(at(rest, h) - at(rest, l));
            const glm::vec3 n(-side * std::abs(fingers.y), -std::abs(fingers.x) - 1.0e-3f, 0.0f);
            palm = unit(n - fingers * glm::dot(n, fingers));
        }
        glm::vec3 lineBefore{0.0f};
        glm::vec3 elbowBefore{0.0f};
        for (std::size_t f = 0; f < frames; ++f) {
            const glm::vec3 shoulder = at(model[f], u);
            const glm::vec3 elbow = at(model[f], l);
            const glm::vec3 wrist = at(model[f], h);
            const glm::vec3 x = unit(elbow - shoulder);
            const glm::vec3 y = unit(wrist - elbow);
            const glm::quat chest = glm::inverse(moved(f, c));
            const glm::vec3 reach = chest * (wrist - shoulder);
            arm.reach.emplace_back(reach.x * side, reach.y, reach.z);
            const glm::vec3 line = unit(reach);
            glm::vec3 off = chest * (elbow - shoulder);
            off -= line * glm::dot(off, line);
            float swing = 0.0f;
            const bool bent = glm::length(off) > kElbowBent * arm.length;
            if (bent && f > 0 && glm::length(elbowBefore) > 0.0f) {
                const glm::vec3 carried = glm::rotation(lineBefore, line) * elbowBefore;
                swing = glm::degrees(std::atan2(glm::dot(glm::cross(carried, off), line), glm::dot(carried, off)));
            }
            arm.swing.push_back(swing * side);
            lineBefore = line;
            elbowBefore = bent ? unit(off) : glm::vec3(0.0f);
            if (!bends) {
                continue;
            }
            const glm::vec3 n = moved(f, u) * hinge;
            arm.bend.push_back(glm::degrees(std::atan2(glm::dot(glm::cross(y, x), n), glm::dot(x, y))));
            const glm::vec3 to = moved(f, h) * fingers;
            const float bend = glm::degrees(std::acos(std::clamp(glm::dot(to, y), -1.0f, 1.0f)));
            arm.wrist.push_back(bend);
            // Read with the hand in line with the forearm, so that a bent wrist is not taken for a turned one.
            const glm::vec3 faces = (bend < 179.0f ? glm::rotation(to, y) : glm::quat(1.0f, 0.0f, 0.0f, 0.0f)) * (moved(f, h) * *palm);
            const glm::vec3 in = unit(n - y * glm::dot(n, y));
            arm.turn.push_back(glm::degrees(std::atan2(-glm::dot(faces, glm::cross(in, y)), -side * glm::dot(faces, in))));
        }
        out.push_back(std::move(arm));
    }
    return out;
}

void findArms(PerformanceReport& report, const MadeTake& made, std::span<const ArmMotion> arms) {
    const auto second = [&](std::size_t f) { return static_cast<double>(f) / made.fps; };
    const auto say = [&](std::string code, std::string what, std::size_t f, const std::string& joint) {
        report.findings.push_back({std::move(code), std::move(what), second(f), joint});
    };
    json measured = json::object();
    for (const ArmMotion& arm : arms) {
        const std::string name = arm.side == "L" ? "left" : "right";
        json& m = measured[arm.side];
        if (!arm.turn.empty()) {
            const auto [down, up] = std::ranges::minmax_element(arm.turn);
            m["turnDegrees"] = {std::round(*down), std::round(*up)};
            const auto f = kPalmDown - *down > *up - kPalmUp ? down : up;
            if (*down < kPalmDown || *up > kPalmUp) {
                std::size_t past = 0;
                for (const float t : arm.turn) {
                    past += t < kPalmDown || t > kPalmUp ? 1 : 0;
                }
                say("arm_turn",
                    fmt::format("the {} forearm is turned {:.0f} degrees with the palm {}, and for {:.1f} s in all it is past where an arm stops: give the hand a "
                                "direction the arm can reach, or move its elbow",
                                name, std::abs(*f), *f > 0.0f ? "up" : "down", static_cast<double>(past) / made.fps),
                    static_cast<std::size_t>(f - arm.turn.begin()), arm.joint);
            }
            const auto w = std::ranges::max_element(arm.wrist);
            m["wristDegrees"] = std::round(*w);
            if (*w > kWrist) {
                say("wrist", fmt::format("the {} wrist bends {:.0f} degrees: a hand goes no further than a right angle", name, *w),
                    static_cast<std::size_t>(w - arm.wrist.begin()), arm.joint);
            }
        }
        if (!arm.bend.empty()) {
            const auto b = std::ranges::min_element(arm.bend);
            m["elbowLeastDegrees"] = std::round(*b);
            if (*b < kElbowBack) {
                say("elbow", fmt::format("the {} elbow bends {:.0f} degrees the wrong way", name, -*b), static_cast<std::size_t>(b - arm.bend.begin()), arm.joint);
            }
        }
        const auto span = static_cast<std::size_t>(std::max(1L, std::lround(kElbowSeconds * made.fps)));
        float round = 0.0f;
        float flung = 0.0f;
        std::size_t roundAt = 0;
        for (std::size_t f = 0; f < arm.swing.size(); ++f) {
            float sum = 0.0f;
            float went = 0.0f; // the hand's own way, in arm's lengths
            for (std::size_t g = f; g < std::min(arm.swing.size(), f + span); ++g) {
                sum += arm.swing[g];
                went += g > 0 ? glm::length(arm.reach[g] - arm.reach[g - 1]) / std::max(arm.length, 1.0e-4f) : 0.0f;
                round = std::max(round, std::abs(sum));
                if (std::abs(sum) > kElbowRound && std::abs(sum) > kElbowOwn * went && std::abs(sum) > flung) {
                    flung = std::abs(sum);
                    roundAt = (f + g) / 2;
                }
            }
        }
        m["elbowRoundDegrees"] = std::round(round);
        if (flung > 0.0f) {
            say("elbow_round", fmt::format("the {} elbow is flung {:.0f} degrees round in {:.1f} s: take the hand there by another way, or give the elbow a side", name, flung,
                                           kElbowSeconds),
                roundAt, arm.joint);
        }
    }
    // Two arms that start alike and end alike go alike: one of them took another way.
    if (arms.size() == 2 && !arms[0].turn.empty() && arms[0].turn.size() == arms[1].turn.size()) {
        const auto apart = [&](std::size_t f) { return std::abs(std::remainder(arms[0].turn[f] - arms[1].turn[f], 360.0f)); };
        float most = 0.0f;
        std::size_t mostAt = 0;
        std::optional<std::size_t> last;
        for (std::size_t f = 0; f < arms[0].turn.size(); ++f) {
            if (apart(f) > kAlike || glm::length(arms[0].reach[f] - arms[1].reach[f]) > kAlikePlace * arms[0].length) {
                continue;
            }
            for (std::size_t g = last.value_or(f) + 1; g < f && second(f - *last) <= kPartSeconds; ++g) {
                // Hands that also go to different places are at different things, as in a march or a rolling of the hands: no fault.
                if (apart(g) > most && glm::length(arms[0].reach[g] - arms[1].reach[g]) <= 2.0f * kAlikePlace * arms[0].length) {
                    most = apart(g);
                    mostAt = g;
                }
            }
            last = f;
        }
        measured["partDegrees"] = std::round(most);
        if (most > kPart) {
            say("arms_part", fmt::format("the two arms go from one mirrored pose to another and are {:.0f} degrees apart on the way: one of them turns the wrong way round", most),
                mostAt, arms[1].joint);
        }
    }
    report.measured["arms"] = std::move(measured);
}

Result<void> findHead(PerformanceReport& report, const fs::path& glb, const MadeTake& made, const std::string& head, const std::string& chest) {
    auto loaded = load(glb);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    const scene::SkinnedRig& rig = (*loaded)->rig();
    const scene::AnimationClip* clip = findClip(rig, made.clip);
    if (clip == nullptr) {
        return fail("the file has no clip '{}'", made.clip);
    }
    const auto find = [&](const std::string& name) {
        return static_cast<std::size_t>(std::ranges::find(rig.skeleton.joints, name, &scene::Joint::name) - rig.skeleton.joints.begin());
    };
    const std::size_t h = find(head);
    const std::size_t c = find(chest);
    if (h == rig.skeleton.joints.size() || c == rig.skeleton.joints.size()) {
        return fail("the file has no joint '{}'", h == rig.skeleton.joints.size() ? head : chest);
    }
    const auto model = sample(rig, *clip, made.fps, made.frames);
    const auto on = [&](std::size_t f) { return glm::inverse(turnOf(model[f][c])) * turnOf(model[f][h]); };
    const float tick = static_cast<float>(30.0 / made.fps);
    float most = 0.0f;
    std::size_t at = 0;
    glm::vec3 before{0.0f};
    for (std::size_t f = 1; f < model.size(); ++f) {
        glm::quat d = on(f) * glm::inverse(on(f - 1));
        d = d.w < 0.0f ? -d : d;
        const glm::vec3 v(d.x, d.y, d.z);
        const glm::vec3 turn = glm::length(v) > 1.0e-9f ? glm::normalize(v) * glm::degrees(2.0f * std::atan2(glm::length(v), d.w)) / tick : glm::vec3(0.0f);
        if (const float change = glm::length(turn - before) / tick; f > 1 && change > most) {
            most = change;
            at = f;
        }
        before = turn;
    }
    report.measured["headStepDegrees"] = std::round(most * 10.0f) / 10.0f;
    if (most > kHeadStep) {
        report.findings.push_back({"head_step",
                                   fmt::format("the head's turning on the body changes by {:.0f} degrees in one frame: it jitters. Give the move longer (`takes`), or "
                                               "look from one place to the other in one move",
                                               most),
                                   static_cast<double>(at) / made.fps, head});
    }
    return {};
}

Result<void> findStillBody(PerformanceReport& report, const fs::path& glb, const MadeTake& made, std::span<const BodyPart> hands, const TrunkJoints& trunk,
                           std::span<const std::pair<double, double>> meant) {
    auto loaded = load(glb);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    const scene::SkinnedRig& rig = (*loaded)->rig();
    const scene::AnimationClip* clip = findClip(rig, made.clip);
    if (clip == nullptr) {
        return fail("the file has no clip '{}'", made.clip);
    }
    const auto find = [&](const std::string& name) -> Result<std::size_t> {
        const auto it = std::ranges::find(rig.skeleton.joints, name, &scene::Joint::name);
        if (it == rig.skeleton.joints.end()) {
            return fail("the file has no joint '{}'", name);
        }
        return static_cast<std::size_t>(it - rig.skeleton.joints.begin());
    };
    const auto hips = find(trunk.hips);
    const auto chest = find(trunk.chest);
    const auto head = find(trunk.head);
    for (const auto* j : {&hips, &chest, &head}) {
        if (!*j) {
            return std::unexpected(j->error());
        }
    }
    const auto model = sample(rig, *clip, made.fps, made.frames);
    const auto place = [&](std::size_t f, std::size_t j) { return glm::vec3(model[f][j][3]); };
    const auto around = static_cast<std::size_t>(std::lround(kPartAround * made.fps));
    const auto still = [&](std::size_t from, std::size_t to) {
        const std::size_t a = from > around ? from - around : 0;
        const std::size_t b = std::min(model.size() - 1, to + around);
        for (std::size_t f = a; f <= b; ++f) { // each against every other: a body that went and came back took part too
            for (std::size_t g = a; g < f; ++g) {
                if (glm::length(place(f, *head) - place(g, *head)) > kHeadPart * made.unit || glm::length(place(f, *hips) - place(g, *hips)) > kHipsPart * made.unit ||
                    degreesBetween(turnOf(model[f][*chest]), turnOf(model[g][*chest])) > kTurnPart ||
                    degreesBetween(turnOf(model[f][*head]), turnOf(model[g][*head])) > kTurnPart) {
                    return false;
                }
            }
        }
        return true;
    };
    float most = 0.0f;
    std::string who;
    double when = 0.0;
    for (const BodyPart& hand : hands) {
        const auto h = find(hand.joints.empty() ? std::string{} : hand.joints.front());
        if (!h) {
            return std::unexpected(h.error());
        }
        const auto goes = [&](std::size_t f) { return f < model.size() && glm::length(place(f, *h) - place(f - 1, *h)) * made.fps > kHandGoes * made.unit; };
        for (std::size_t f = 1; f < model.size(); ++f) {
            if (!goes(f)) {
                continue;
            }
            const std::size_t from = f - 1;
            float far = 0.0f;
            for (; goes(f); ++f) {
                far = std::max(far, glm::length(place(f, *h) - place(from, *h)));
            }
            const double begins = static_cast<double>(from) / made.fps;
            const bool asked = std::ranges::any_of(meant, [&](const auto& span) { return begins >= span.first && begins <= span.second; });
            if (far > std::max(most, kFarHand * made.unit) && !asked && still(from, f - 1)) {
                most = far;
                who = hand.name;
                when = begins;
            }
        }
    }
    if (most > 0.0f) {
        report.notes.push_back(fmt::format("{} moved {:.2f} m from {:.2f} s on and nothing else did: an arm that goes alone looks like a machine's. Let the weight, the chest "
                                           "or the head have a part in it: a pose that says nothing about them lets them join by themselves. If the stillness is meant, say so with "
                                           "\"body\": 0",
                                           who, most, when));
    }
    return {};
}

namespace {

// Metres over a surface's skin of a place, looking down along `up`; none where nothing is under it.
std::optional<float> over(const glm::vec3& p, const glm::vec3& up, const HandSkin& skin) {
    std::optional<float> best;
    for (const auto& f : skin.faces) {
        const glm::vec3& a = skin.points[f[0]];
        const glm::vec3 ab = skin.points[f[1]] - a;
        const glm::vec3 ac = skin.points[f[2]] - a;
        const glm::vec3 h = glm::cross(up, ac);
        const float d = glm::dot(ab, h);
        if (std::abs(d) < 1.0e-12f) {
            continue;
        }
        const glm::vec3 s = p - a;
        const float u = glm::dot(s, h) / d;
        const glm::vec3 q = glm::cross(s, ab);
        const float v = glm::dot(up, q) / d;
        if (u < 0.0f || v < 0.0f || u + v > 1.0f) {
            continue;
        }
        const float height = -glm::dot(ac, q) / d; // to the face from `p`, down is above 0
        if (!best || height < *best) {             // the upper side: the face the least far down, or the most above
            best = height;
        }
    }
    return best;
}

std::vector<std::size_t> anklesOf(const MadeTake& made, const scene::Skeleton& skeleton) {
    std::vector<std::size_t> out;
    for (const auto& [side, foot] : made.feet) {
        if (const int ankle = foot.empty() ? -1 : skeleton.find(foot.front()); ankle >= 0) {
            out.push_back(static_cast<std::size_t>(ankle));
        }
    }
    return out;
}

// How far the hips are from over the nearer foot and from over the middle of the feet, along the floor: next to nothing for a body that stands, crouches,
// lunges or has its feet wide apart, a thigh's length for one that sits.
float besideFeet(const std::vector<glm::mat4>& pose, const std::vector<std::size_t>& ankles, const glm::vec3& hips) {
    float least = std::numeric_limits<float>::max();
    glm::vec3 middle(0.0f);
    for (const std::size_t ankle : ankles) {
        const glm::vec3 d = glm::vec3(pose[ankle][3]) - hips;
        middle += d / static_cast<float>(ankles.size());
        least = std::min(least, std::hypot(d.x, d.z));
    }
    return ankles.empty() ? least : std::min(least, std::hypot(middle.x, middle.z));
}

float middleOf(std::vector<float> v) { return v.empty() ? std::numeric_limits<float>::quiet_NaN() : median(std::move(v)); }

} // namespace

Result<std::vector<HandRest>> measureRests(const Palm& body, std::span<const HandAtRest> hands, std::span<const RestLeg> legs,
                                           std::span<const std::pair<std::string, StageBox>> things) {
    const auto palmFor = [&](const std::vector<std::string>& joints) {
        Palm p = body;
        p.joint = joints.empty() ? std::string{} : joints.front();
        p.joints = joints;
        return p;
    };
    std::vector<Palm> thighPalms;
    thighPalms.reserve(legs.size());
    std::vector<Posed> thighs;
    for (const RestLeg& leg : legs) {
        thighPalms.push_back(palmFor(leg.thigh.joints));
        auto one = posed(thighPalms.back());
        if (!one) {
            return std::unexpected(one.error());
        }
        thighs.push_back(std::move(*one));
    }
    const auto unit = [](const glm::vec3& v) { return v / std::max(glm::length(v), 1.0e-9f); };
    const float size = body.made->unit * body.scale;
    std::vector<HandRest> out;
    for (const HandAtRest& hand : hands) {
        const Palm handPalm = palmFor(hand.hand.joints);
        const auto own = posed(handPalm);
        if (!own) {
            return std::unexpected(own.error());
        }
        const Palm thumbPalm = palmFor(hand.thumb);
        std::optional<Posed> thumb;
        if (!hand.thumb.empty()) {
            if (auto t = posed(thumbPalm)) { // a hand can have a joint there and no skin on it
                thumb = std::move(*t);
            }
        }
        const scene::Skeleton& skeleton = own->loaded->rig().skeleton;
        std::vector<glm::mat4> rest;
        scene::poseToModel(skeleton, scene::restPose(skeleton), rest);
        const auto restAt = [&](const std::string& name) -> std::optional<glm::vec3> {
            const int j = skeleton.find(name);
            return j < 0 ? std::nullopt : std::optional(glm::vec3(rest[static_cast<std::size_t>(j)][3]));
        };
        const float side = hand.side == "L" ? 1.0f : -1.0f;
        const auto index = restAt(hand.index);
        const auto middle = restAt(hand.middle);
        const auto pinky = restAt(hand.pinky);
        if (!middle) {
            continue; // where such a hand's fingers point cannot be read
        }
        const glm::vec3 wristAtRest(rest[own->joint][3]);
        const glm::vec3 fingersAtRest = unit(*middle - wristAtRest);
        std::optional<glm::vec3> palmAtRest;
        if (index && pinky && glm::length(*index - *pinky) > 1.0e-5f) {
            palmAtRest = unit(glm::cross(fingersAtRest, *index - *pinky) * side);
        }
        const glm::quat restTurn = glm::inverse(turnOf(rest[own->joint]));
        const std::size_t surfaces = legs.size() + things.size();
        struct Open {
            HandRest rest;
            std::vector<float> palm, fingers, thumb, tilt, outward, offLeg;
        };
        std::vector<std::optional<Open>> open(surfaces);
        std::vector<std::size_t> seatedFor(surfaces, 0); // moments of the rest that is open in which the body sits
        const std::vector<std::size_t> ankles = anklesOf(*body.made, skeleton);
        std::vector<glm::vec3> before(surfaces, glm::vec3(std::numeric_limits<float>::quiet_NaN()));
        const auto close = [&](std::size_t k) {
            if (open[k] && open[k]->rest.to - open[k]->rest.from >= kRestFor) {
                HandRest r = open[k]->rest;
                r.palm = middleOf(open[k]->palm);
                r.fingers = middleOf(open[k]->fingers);
                r.thumb = middleOf(open[k]->thumb);
                r.tilt = middleOf(open[k]->tilt);
                r.outward = middleOf(open[k]->outward);
                r.offLeg = middleOf(open[k]->offLeg);
                r.seated = !open[k]->offLeg.empty() && 2 * seatedFor[k] > open[k]->offLeg.size();
                out.push_back(std::move(r));
            }
            open[k].reset();
            seatedFor[k] = 0;
        };
        double timeBefore = 0.0;
        for (const double t : momentsBetween(0.0, body.made->seconds, body.made->fps / 3.0)) {
            const glm::mat4 stage = own->stage(t);
            const std::vector<glm::mat4> pose = own->pose(t);
            const auto at = [&](std::size_t j) { return glm::vec3(stage * pose[j][3]); };
            const glm::vec3 wrist = at(own->joint);
            const glm::quat turn = turnOf(stage) * turnOf(pose[own->joint]) * restTurn;
            const glm::vec3 fingers = turn * fingersAtRest;
            const HandSkin skin = own->skin(t);
            const HandSkin thumbSkin = thumb ? thumb->skin(t) : HandSkin{};
            const bool meant = std::ranges::any_of(hand.meant, [&](const auto& span) { return t >= span.first - 1.0e-6 && t <= span.second + 1.0e-6; });
            for (std::size_t k = 0; k < surfaces; ++k) {
                const bool leg = k < legs.size();
                glm::vec3 up(0.0f, 1.0f, 0.0f);
                glm::vec3 local(0.0f);
                glm::vec3 along(0.0f);
                HandSkin under;
                bool level = !meant;
                if (leg) {
                    const int knee = skeleton.find(legs[k].knee);
                    if (knee < 0) {
                        return fail("no joint '{}'", legs[k].knee);
                    }
                    const glm::vec3 hip = at(thighs[k].joint);
                    along = unit(at(static_cast<std::size_t>(knee)) - hip);
                    level = level && std::abs(along.y) < kLevelThigh;
                    up = unit(up - along * along.y);
                    local = glm::vec3(glm::inverse(stage * pose[thighs[k].joint]) * glm::vec4(wrist, 1.0f)) *
                            glm::length(glm::vec3((stage * pose[thighs[k].joint])[0]));
                    if (level && glm::length(wrist - hip) < 3.0f * glm::length(at(static_cast<std::size_t>(knee)) - hip)) {
                        under = thighs[k].skin(t);
                    }
                } else {
                    StageBox box = things[k - legs.size()].second;
                    const glm::vec3 gone = box.gone(t);
                    level = level && std::max(box.size.x, box.size.z) >= kBroad && std::min(box.size.x, box.size.z) >= kThin && glm::length(box.gives) < 1.0e-6f;
                    under = skinOf(box);
                    for (glm::vec3& p : under.points) {
                        p += gone;
                    }
                    local = wrist - gone;
                }
                const float gone = glm::length(local - before[k]);
                const bool still = t > timeBefore && gone <= kRestStill * size * static_cast<float>(t - timeBefore); // false on the first
                before[k] = local;
                const glm::vec3 flat = unit(fingers - up * glm::dot(fingers, up));
                float lo = std::numeric_limits<float>::max();
                float hi = -lo;
                for (const glm::vec3& p : skin.points) {
                    lo = std::min(lo, glm::dot(p - wrist, flat));
                    hi = std::max(hi, glm::dot(p - wrist, flat));
                }
                constexpr float kNone = std::numeric_limits<float>::max();
                float palmAir = kNone;
                float fingerAir = kNone;
                float thumbAir = kNone;
                if (level && still && !under.faces.empty()) {
                    const std::size_t skip = std::max<std::size_t>(1, skin.points.size() / 160);
                    for (std::size_t i = 0; i < skin.points.size(); i += skip) {
                        const float u = (glm::dot(skin.points[i] - wrist, flat) - lo) / std::max(hi - lo, 1.0e-6f);
                        if (u > 0.5f && u < 0.65f) {
                            continue;
                        }
                        if (const auto h = over(skin.points[i], up, under)) {
                            float& to = u <= 0.5f ? palmAir : fingerAir;
                            to = std::min(to, *h);
                        }
                    }
                    for (std::size_t i = 0; i < thumbSkin.points.size(); i += std::max<std::size_t>(1, thumbSkin.points.size() / 60)) {
                        if (const auto h = over(thumbSkin.points[i], up, under)) {
                            thumbAir = std::min(thumbAir, *h);
                        }
                    }
                }
                const float least = std::min({palmAir, fingerAir, thumbAir});
                if (least > kRestNear * size || least < -kRestDeep * size) {
                    close(k);
                    continue;
                }
                if (!open[k]) {
                    open[k] = Open{};
                    open[k]->rest.hand = hand.hand.name;
                    open[k]->rest.on = leg ? legs[k].thigh.name : fmt::format("'{}'", things[k - legs.size()].first);
                    open[k]->rest.joint = hand.hand.joints.front();
                    open[k]->rest.from = t;
                    open[k]->rest.ownLeg = leg && legs[k].side == hand.side;
                }
                Open& o = *open[k];
                o.rest.to = t;
                const auto keep = [](std::vector<float>& to, float v) {
                    if (v < kNone) {
                        to.push_back(v);
                    }
                };
                keep(o.palm, palmAir);
                keep(o.fingers, fingerAir);
                keep(o.thumb, thumbAir);
                if (palmAtRest) {
                    o.tilt.push_back(glm::degrees(std::acos(std::clamp(-glm::dot(turn * *palmAtRest, up), -1.0f, 1.0f))));
                }
                if (o.rest.ownLeg && legs.size() == 2) {
                    const glm::vec3 across = (at(thighs[k].joint) - at(thighs[1 - k].joint)) * side; // to the body's left
                    const glm::vec3 left = unit(glm::vec3(across.x, 0.0f, across.z));
                    const glm::vec3 ahead = glm::cross(left, glm::vec3(0.0f, 1.0f, 0.0f));
                    const auto out_ = [&](const glm::vec3& v) { return glm::degrees(std::atan2(side * glm::dot(v, left), glm::dot(v, ahead))); };
                    o.outward.push_back(out_(fingers));
                    seatedFor[k] += besideFeet(pose, ankles, 0.5f * (glm::vec3(pose[thighs[k].joint][3]) + glm::vec3(pose[thighs[1 - k].joint][3]))) > kSitBehind * body.made->unit ? 1 : 0;
                    o.offLeg.push_back(std::remainder(out_(fingers) - out_(along), 360.0f));
                }
            }
            timeBefore = t;
        }
        for (std::size_t k = 0; k < surfaces; ++k) {
            close(k);
        }
    }
    std::ranges::sort(out, {}, &HandRest::from);
    return out;
}

void findRests(PerformanceReport& report, const MadeTake& made, std::span<const HandRest> found) {
    json all = json::array();
    const auto rounded = [](float metres) { return std::isfinite(metres) ? json(std::round(metres * 1000.0f)) : json(); };
    std::set<std::string> said;
    for (const HandRest& r : found) {
        json one{{"hand", r.hand}, {"on", r.on}, {"from", std::round(r.from * 100.0) / 100.0}, {"to", std::round(r.to * 100.0) / 100.0}, {"palmMm", rounded(r.palm)},
                 {"fingersMm", rounded(r.fingers)}, {"thumbMm", rounded(r.thumb)}};
        if (std::isfinite(r.tilt)) {
            one["tiltDegrees"] = std::round(r.tilt);
        }
        if (std::isfinite(r.outward)) {
            one["fingersOutDegrees"] = std::round(r.outward);
        }
        all.push_back(std::move(one));
        if (std::isfinite(r.tilt) && r.tilt > kRestAway) {
            continue;
        }
        const float limit = kRestAir * made.unit;
        const float air = std::max(std::isfinite(r.palm) ? r.palm : -1.0f, std::isfinite(r.fingers) ? r.fingers : -1.0f);
        const float least = std::min(std::isfinite(r.palm) ? r.palm : 1.0f, std::isfinite(r.fingers) ? r.fingers : 1.0f);
        const std::string when = fmt::format("from {:.1f} to {:.1f} s", r.from, r.to);
        const char* mend = "Lay it down: on a leg say \"on\": \"thigh\" or \"knee\" without a `palm`, on a thing use a meeting whose `normal` points into it, and leave "
                           "`curl` low. If it is meant, say \"flat\": false on that hand";
        std::string what;
        if (std::isfinite(r.tilt) && r.tilt > kRestTilt) {
            what = fmt::format("{} rests on {} on its edge, {}: the palm is turned {:.0f} degrees away from what it lies on. {}", r.hand, r.on, when, r.tilt, mend);
        } else if (air > limit) {
            const bool thumb = std::isfinite(r.thumb) && r.thumb < least - 0.004f * made.unit;
            const char* part = thumb ? "its thumb" : r.fingers < r.palm ? "its fingertips" : "the heel of the hand";
            what = fmt::format("{} stands on {} on {}, {}, with {} under the {}. {}", r.hand, part, r.on, when, mm(air), r.fingers < r.palm ? "palm" : "fingers", mend);
        }
        if (!what.empty() && said.insert("hand_rest" + r.hand + r.on).second) {
            report.findings.push_back({"hand_rest", std::move(what), r.from, r.joint});
        }
        if (r.ownLeg && r.seated && std::isfinite(r.outward) && r.outward > kRestOut && r.offLeg > kRestOffLeg && said.insert("hand_out" + r.hand).second) {
            report.findings.push_back({"hand_out",
                                       fmt::format("{} lies on {} with its fingers {:.0f} degrees out from the body, {}: a hand in the lap points along the leg and a little "
                                                   "inward, with the elbow down. Say \"on\": \"thigh\" or \"knee\" without `fingers` and `elbow`. If it is meant, say \"flat\": false",
                                                   r.hand, r.on, r.outward, when),
                                       r.from, r.joint});
        }
    }
    report.measured["handsAtRest"] = std::move(all);
}

Result<void> findEarlyHands(PerformanceReport& report, const fs::path& glb, const MadeTake& made, std::span<const HandAtRest> hands, std::span<const RestLeg> legs) {
    auto loaded = load(glb);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    const scene::SkinnedRig& rig = (*loaded)->rig();
    const scene::AnimationClip* clip = findClip(rig, made.clip);
    if (clip == nullptr) {
        return fail("the file has no clip '{}'", made.clip);
    }
    const auto joint = [&](const std::string& name) { return rig.skeleton.find(name); };
    std::vector<std::array<std::size_t, 2>> thighs;
    for (const RestLeg& leg : legs) {
        const int hip = joint(leg.thigh.joints.empty() ? std::string{} : leg.thigh.joints.front());
        const int knee = joint(leg.knee);
        if (hip < 0 || knee < 0) {
            return fail("no joint '{}'", leg.knee);
        }
        thighs.push_back({static_cast<std::size_t>(hip), static_cast<std::size_t>(knee)});
    }
    if (thighs.empty()) {
        return {};
    }
    const auto model = sample(rig, *clip, made.fps, made.frames);
    const std::size_t frames = model.size();
    const std::vector<std::size_t> ankles = anklesOf(made, rig.skeleton);
    std::vector<float> high(frames); // of the hips' joints
    std::vector<bool> sits(frames);
    for (std::size_t f = 0; f < frames; ++f) {
        float level = 1.0f;
        for (const auto& [hip, knee] : thighs) {
            const glm::vec3 d = glm::vec3(model[f][knee][3]) - glm::vec3(model[f][hip][3]);
            high[f] += model[f][hip][3].y / static_cast<float>(thighs.size());
            level = std::min(level, std::abs(d.y) / std::max(glm::length(d), 1.0e-6f));
        }
        glm::vec3 hips(0.0f);
        for (const auto& thigh : thighs) {
            hips += glm::vec3(model[f][thigh[0]][3]) / static_cast<float>(thighs.size());
        }
        sits[f] = level < kLevelThigh && besideFeet(model[f], ankles, hips) > kSitBehind * made.unit;
    }
    const auto count = [&](double seconds) { return static_cast<std::size_t>(std::lround(seconds * made.fps)); };
    for (std::size_t f = 1; f < frames; ++f) {
        // The hips are down: seated, no lower for a while to come, and from well above.
        const std::size_t later = std::min(frames - 1, f + count(0.4));
        const auto lowest = std::min_element(high.begin() + static_cast<std::ptrdiff_t>(f), high.begin() + static_cast<std::ptrdiff_t>(later) + 1);
        const std::size_t since = f > count(1.5) ? f - count(1.5) : 0;
        const float from = *std::max_element(high.begin() + static_cast<std::ptrdiff_t>(since), high.begin() + static_cast<std::ptrdiff_t>(f));
        if (!sits[f] || later == f || high[f] - *lowest > 0.01f * made.unit || from - high[f] < kSitDrop * made.unit) {
            continue;
        }
        const std::size_t settled = std::min(frames - 1, f + count(kSettle));
        for (const HandAtRest& hand : hands) {
            const int h = joint(hand.hand.joints.empty() ? std::string{} : hand.hand.joints.front());
            if (h < 0) {
                continue;
            }
            const auto at = [&](std::size_t g) { return model[g][static_cast<std::size_t>(h)][3].y; };
            std::size_t low = since;
            for (std::size_t g = since; g <= f; ++g) {
                low = at(g) <= at(low) ? g : low;
            }
            if (at(low) > high[f] + kBesideSeat * made.unit) {
                continue; // it never was down at the seat
            }
            for (std::size_t g = low; g <= settled; ++g) {
                if (at(g) - at(low) <= kHandUp * made.unit) {
                    continue;
                }
                const double leaves = static_cast<double>(g) / made.fps;
                const double down = static_cast<double>(f) / made.fps;
                report.findings.push_back({"hand_early",
                                           fmt::format("{} comes up at {:.2f} s, {}: a hand that is down at the seat carries the body until it sits. Keep it there, in a meeting with the "
                                                       "seat, to {:.1f} s or later, then lift one hand after the other, 0.7 s or more for each",
                                                       hand.hand.name, leaves,
                                                       leaves < down ? fmt::format("and the hips are only down at {:.2f} s", down)
                                                                     : fmt::format("only {:.2f} s after the hips are down", leaves - down),
                                                       down + kSettle + 0.2),
                                           leaves, hand.hand.joints.front()});
                break;
            }
        }
        f = settled; // the next time it sits down
        while (f < frames && sits[f]) {
            ++f;
        }
    }
    return {};
}

Result<PalmMeeting> measurePalms(const Palm& first, const Palm& second, double from, double to) {
    auto a = posed(first);
    if (!a) {
        return std::unexpected(a.error());
    }
    auto b = posed(second);
    if (!b) {
        return std::unexpected(b.error());
    }
    PalmMeeting out;
    out.height = std::min(contact::plannedHeight(a->loaded->rig().skeleton) * first.scale, contact::plannedHeight(b->loaded->rig().skeleton) * second.scale);
    for (const double t : momentsBetween(from, to, first.made->fps)) {
        const HandSkin sa = a->skin(t);
        const HandSkin sb = b->skin(t);
        Touch one = against(sa, sb);
        const Touch other = against(sb, sa);
        if (other.apart < one.apart) {
            one.apart = other.apart;
            one.a = other.b;
            one.b = other.a;
        }
        if (other.inside > one.inside) {
            one.inside = other.inside;
            one.deepA = other.deepB;
            one.deepB = other.deepA;
        }
        out.moments.push_back({t, one.inside > 0.0f ? 0.0f : one.apart, one.inside});
        if (t == from) {
            const auto local = [t](const Posed& p, const glm::vec3& at) {
                return glm::vec3(glm::inverse(p.stage(t) * p.pose(t)[p.joint]) * glm::vec4(at, 1.0f));
            };
            out.first = local(*a, one.inside > 0.0f ? one.deepA : one.a);
            out.second = local(*b, one.inside > 0.0f ? one.deepB : one.b);
        }
    }
    return out;
}

Result<std::map<std::string, double>> clipLengths(const fs::path& glb) {
    auto loaded = load(glb);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    std::map<std::string, double> out;
    for (const scene::AnimationClip& c : (*loaded)->rig().clips) {
        out[c.name] = c.length();
    }
    return out;
}

} // namespace avgen::ai
