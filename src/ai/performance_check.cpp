#include "ai/performance_check.hpp"

#include "ai/performance_format.hpp"

#include "assets/gltf_loader.hpp"
#include "scene/animation.hpp"
#include "scene/scene.hpp"
#include "scene/skeleton.hpp"

#include <fmt/format.h>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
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
constexpr float kStandDrift = 0.010f;    // how far a foot may move while the performance says it stands
constexpr float kTurn = 40.0f;           // degrees in one frame of 1/30 s, away from a strike
constexpr float kStrikeNear = 0.2f;      // seconds either side of a strike
constexpr float kStretch = 0.001f;
constexpr float kFloor = 0.010f;
constexpr float kReach = 0.010f;
constexpr float kLoopPlace = 0.010f;
constexpr float kLoopTurn = 3.0f;
constexpr float kEngine = 0.0001f;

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

Result<PerformanceReport> checkTake(const fs::path& glb, const MadeTake& made, std::span<const double> strikes, bool loop) {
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
        // A foot rolls: over any frame, whichever part of it moves less is the part it stands on.
        const float rising = kRising * unit / static_cast<float>(made.fps);
        float drift = 0.0f;
        float most = 0.0f;
        double mostAt = 0.0;
        bool wasDown = true;
        for (std::size_t f = 1; f < frames; ++f) {
            float moved = std::numeric_limits<float>::max();
            for (std::size_t k = 0; k < parts.size(); ++k) {
                const glm::vec3 d = parts[k][f] - parts[k][f - 1];
                if (parts[k][f].y < low[k] + (kDown * unit) && parts[k][f - 1].y < low[k] + (kDown * unit) && std::abs(d.y) < rising) {
                    moved = std::min(moved, std::hypot(d.x, d.z));
                }
            }
            const bool down = moved < std::numeric_limits<float>::max();
            if (!down) {
                drift = 0.0f;
                steps += wasDown ? 1 : 0;
            } else {
                drift += moved;
                if (drift > most) {
                    most = drift;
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
        return std::ranges::any_of(strikes, [&](double s) { return std::abs(s - t) <= kStrikeNear; });
    };
    float turnWorst = 0.0f;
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
            find("turn", fmt::format("'{}' turns {:.0f} degrees in one frame", name, most), static_cast<double>(at) / made.fps, name);
        }
    }
    report.measured["turnDegreesPerFrame"] = std::round(turnWorst);

    // Limbs keep their length.
    std::vector<glm::mat4> rest;
    scene::poseToModel(rig.skeleton, scene::restPose(rig.skeleton), rest);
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

    if (loop) {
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
    return worst * 1000.0;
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
