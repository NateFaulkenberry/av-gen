#include "scene/first_step.hpp"

#include "scene/ik.hpp"
#include "scene/retarget.hpp"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace avgen::scene {

namespace {

constexpr double kSeen = 0.1;       // a walk first posed later than this after it began is left alone
constexpr float kLift = 0.12f;      // how high the first foot is lifted, of a leg's length
constexpr float kClear = 0.06f;     // and the second, over what the clip lifts it
constexpr float kBend = 0.95f;      // from here on a leg is kept from straightening ...
constexpr float kStraight = 0.988f; // ... and never gets past this
constexpr float kGives = 0.86f;     // the same as kBend, for one that has left the ground and is still far behind
constexpr float kEarly = 0.3f;      // how much sooner than the clip the planted foot goes, of its time in the air: it has further to go
constexpr float kRoll = 0.87f;      // radians the heel may come up over the ball for that

float smooth(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
float smoother(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * t * (10.0f - 15.0f * t + 6.0f * t * t);
}
float arc(float t) {
    const float s = std::sin(std::numbers::pi_v<float> * std::clamp(t, 0.0f, 1.0f));
    return s * s;
}
double wrapped(double t, double length) {
    const double r = std::fmod(t, length);
    return r < 0.0 ? r + length : r;
}

bool under(const Skeleton& skeleton, int joint, int ancestor) {
    for (int j = joint; j >= 0; j = skeleton.joints[static_cast<std::size_t>(j)].parent) {
        if (j == ancestor) {
            return true;
        }
    }
    return false;
}

glm::mat4 about(const glm::vec3& pivot, const glm::quat& turn) {
    return glm::translate(glm::mat4(1.0f), pivot) * glm::mat4_cast(turn) * glm::translate(glm::mat4(1.0f), -pivot);
}

FirstStep::Leg legOf(const Skeleton& skeleton, const std::string& foot, const std::vector<glm::mat4>& rest) {
    FirstStep::Leg leg;
    leg.foot = skeleton.find(foot);
    if (leg.foot < 0) {
        return leg;
    }
    const HumanoidRole role = roleForJointName(foot);
    const bool left = role == HumanoidRole::LeftFoot;
    const HumanoidRole upper = left ? HumanoidRole::LeftUpperLeg : HumanoidRole::RightUpperLeg;
    const HumanoidRole lower = left ? HumanoidRole::LeftLowerLeg : HumanoidRole::RightLowerLeg;
    const HumanoidRole toe = left ? HumanoidRole::LeftToe : HumanoidRole::RightToe;
    int ball = -1;
    if (left || role == HumanoidRole::RightFoot) {
        for (std::size_t j = 0; j < skeleton.joints.size(); ++j) {
            const HumanoidRole is = roleForJointName(skeleton.joints[j].name);
            const int at = static_cast<int>(j);
            if (skeleton.joints[j].name.find("twist") != std::string::npos) {
                continue;
            }
            if (is == upper && leg.hip < 0) {
                leg.hip = at;
            } else if (is == lower && leg.knee < 0) {
                leg.knee = at;
            } else if (is == toe && ball < 0 && under(skeleton, at, leg.foot)) {
                ball = at;
            }
        }
    }
    if (leg.hip < 0 || leg.knee < 0) { // names that say nothing: the two joints above the foot
        leg.knee = skeleton.joints[static_cast<std::size_t>(leg.foot)].parent;
        leg.hip = leg.knee >= 0 ? skeleton.joints[static_cast<std::size_t>(leg.knee)].parent : -1;
    }
    const auto at = [&](int j) { return glm::vec3(rest[static_cast<std::size_t>(j)][3]); };
    if (leg.hip < 0 || leg.knee < 0 || !(at(leg.hip).y > at(leg.knee).y && at(leg.knee).y > at(leg.foot).y) ||
        glm::distance(at(leg.hip), at(leg.knee)) < 1e-6f) {
        leg.foot = -1;
        return leg;
    }
    float floor = at(leg.foot).y;
    for (const glm::mat4& m : rest) {
        floor = std::min(floor, m[3].y);
    }
    const glm::vec3 ankle = at(leg.foot);
    const glm::vec3 front = ball >= 0 ? at(ball) : glm::vec3(ankle.x, floor, ankle.z + (ankle.y - floor));
    leg.ball = glm::vec3(glm::inverse(rest[static_cast<std::size_t>(leg.foot)]) * glm::vec4(front, 1.0f));
    return leg;
}

// A foot is in the air while it goes forward under the body (the model faces +Z).
FirstStep::Swing swingOf(const Skeleton& skeleton, const AnimationClip& clip, int foot) {
    constexpr int kSamples = 120;
    const float length = clip.length();
    if (length <= 0.0f) {
        return {};
    }
    std::array<float, kSamples> z{};
    Pose pose;
    std::vector<glm::mat4> model;
    for (int i = 0; i < kSamples; ++i) {
        setRestPose(skeleton, pose);
        sampleClip(clip, clip.start + length * static_cast<float>(i) / kSamples, pose);
        poseToModel(skeleton, pose, model);
        z[static_cast<std::size_t>(i)] = model[static_cast<std::size_t>(foot)][3].z;
    }
    const auto forward = [&](int i) {
        const auto at = [&](int k) { return z[static_cast<std::size_t>((k + kSamples) % kSamples)]; };
        return at(i + 1) > at(i - 1);
    };
    int from = 0;
    int best = 0;
    for (int i = 0; i < kSamples; ++i) {
        if (!forward(i) || forward(i - 1)) {
            continue;
        }
        int n = 1;
        while (n < kSamples && forward(i + n)) {
            ++n;
        }
        if (n > best) {
            best = n;
            from = i;
        }
    }
    if (best < kSamples / 10) { // a shuffle and not a step
        return {};
    }
    // On the ground it goes back as fast as the body goes on. At half of that it is on its way.
    const auto at = [&](int k) { return z[static_cast<std::size_t>((k + 2 * kSamples) % kSamples)]; };
    const float back = (at(from + best) - at(from)) / static_cast<float>(kSamples - best); // a sample
    int early = 0;
    while (early < kSamples / 6 && at(from - early - 1) - at(from - early) < 0.5f * back) {
        ++early;
    }
    const float sample = length / kSamples;
    return {sample * static_cast<float>(from), sample * static_cast<float>(best), sample * static_cast<float>(early)};
}

// Where a walk is in the first swing of each foot.
struct Phase {
    bool air = false; // the clip began with it in the air
    float u = 1.0f;   // how far through; below 0, still planted
};
std::array<Phase, 2> phasesOf(const std::array<FirstStep::Swing, 2>& swings, double length, double entry, double played) {
    std::array<Phase, 2> phase;
    for (std::size_t s = 0; s < 2; ++s) {
        const FirstStep::Swing& swing = swings[s];
        if (swing.length <= 0.0f) {
            continue;
        }
        const double into = wrapped(entry - swing.from, length);
        const double since = played - entry;
        if (into < 0.93 * swing.length) {
            phase[s] = {true, static_cast<float>(since / (swing.length - into))};
        } else {
            // Not before the other foot is down.
            const FirstStep::Swing& other = swings[1 - s];
            const double otherInto = wrapped(entry - other.from, length);
            const double down = other.length > 0.0f && otherInto < 0.93 * other.length ? other.length - otherInto : 0.0;
            const double lifts = wrapped(swing.from - entry, length);
            const double until = std::max(lifts - swing.leaves - kEarly * swing.length, std::min(down, std::max(lifts - swing.leaves, 0.0)));
            phase[s] = {false, static_cast<float>((since - until) / (lifts + swing.length - until))};
        }
    }
    return phase;
}

// The walk `memory` is of and how much of it is in the picture: another clip may already be taking over. Null for neither.
const AnimationPlayer::Playing* walkOf(const FirstStepMemory& memory, const AnimationPlayer& player, const AnimationPlayer::Clock& clock,
                                       double now, float& share) {
    share = 1.0f;
    if (memory.on && clock.current.state == memory.state && clock.blendStart == memory.since && now >= memory.since) {
        return &clock.current;
    }
    if (memory.on && clock.previous.state == memory.state && clock.blendStart > memory.since && now >= clock.blendStart) {
        share = 1.0f - player.blendWeight(now);
        return share > 0.0f ? &clock.previous : nullptr;
    }
    return nullptr;
}

bool begins(const FirstStep& step, const FirstStepMemory& memory, const AnimationPlayer::Clock& clock, double now) {
    if (!step.steps(clock.current.state) || clock.previous.state < 0 || step.steps(clock.previous.state)) {
        return false;
    }
    const bool seen = memory.on && memory.since == clock.blendStart && memory.state == clock.current.state;
    return !seen && now >= clock.blendStart && now - clock.blendStart <= kSeen;
}

double lengthOf(const AnimationPlayer& player, const std::vector<AnimationClip>& clips, int state) {
    const std::uint32_t clip = player.states()[static_cast<std::size_t>(state)].clip;
    return clip < clips.size() ? static_cast<double>(clips[clip].length()) : 0.0;
}

} // namespace

FirstStep findFirstStep(const Skeleton& skeleton, const std::vector<AnimationClip>& clips, const std::vector<AnimationState>& states,
                        std::span<const std::string> feet, std::span<const std::string> walks) {
    FirstStep out;
    if (feet.size() != 2) {
        return out;
    }
    std::vector<glm::mat4> rest;
    poseToModel(skeleton, restPose(skeleton), rest);
    for (std::size_t s = 0; s < 2; ++s) {
        out.legs[s] = legOf(skeleton, feet[s], rest);
        if (out.legs[s].foot < 0) {
            return out;
        }
    }
    out.swings.resize(states.size());
    for (std::size_t i = 0; i < states.size(); ++i) {
        if (states[i].clip >= clips.size() || std::find(walks.begin(), walks.end(), states[i].name) == walks.end()) {
            continue;
        }
        for (std::size_t s = 0; s < 2; ++s) {
            out.swings[i][s] = swingOf(skeleton, clips[states[i].clip], out.legs[s].foot);
        }
    }
    return out;
}

bool firstStepRemembers(const FirstStep& step, const FirstStepMemory& memory, const std::vector<AnimationClip>& clips,
                        const AnimationPlayer& player, double now) {
    const AnimationPlayer::Clock clock = player.clock();
    if (begins(step, memory, clock, now)) {
        return true;
    }
    float share = 0.0f;
    const AnimationPlayer::Playing* walk = memory.done ? nullptr : walkOf(memory, player, clock, now, share);
    if (walk == nullptr) {
        return false;
    }
    const double length = lengthOf(player, clips, walk->state);
    if (length <= 0.0) {
        return false;
    }
    const auto phase = phasesOf(step.swings[static_cast<std::size_t>(walk->state)], length, memory.entry, AnimationPlayer::elapsed(*walk, now));
    return std::ranges::any_of(std::array<std::size_t, 2>{0, 1}, [&](std::size_t s) {
        return !phase[s].air && !memory.lifted[s] && phase[s].u >= 0.0f && phase[s].u < 1.0f;
    });
}

void applyFirstStep(const FirstStep& step, FirstStepMemory& memory, const Skeleton& skeleton, const std::vector<AnimationClip>& clips,
                    const AnimationPlayer& player, double now, const glm::mat4& world, Pose& pose, std::vector<glm::mat4>& scratch) {
    if (!step.usable()) {
        return;
    }
    const AnimationPlayer::Clock clock = player.clock();
    const bool begun = begins(step, memory, clock, now);
    float share = 1.0f;
    const AnimationPlayer::Playing* walk = begun ? &clock.current : walkOf(memory, player, clock, now, share);
    const double length = walk != nullptr ? lengthOf(player, clips, walk->state) : 0.0;
    if (length <= 0.0) {
        memory.on = false;
        return;
    }
    const double played = AnimationPlayer::elapsed(*walk, now);
    const double entry = begun ? AnimationPlayer::elapsed(*walk, clock.blendStart) : memory.entry;
    const std::array<Phase, 2> phase = phasesOf(step.swings[static_cast<std::size_t>(walk->state)], length, entry, played);
    if (!begun && phase[0].u >= 1.0f && phase[1].u >= 1.0f) {
        memory.done = true;
        return;
    }

    std::vector<glm::mat4>& model = scratch;
    poseToModel(skeleton, pose, model);
    const auto at = [&](int j) { return glm::vec3(model[static_cast<std::size_t>(j)][3]); };
    const auto ballOf = [&](const FirstStep::Leg& leg) {
        return glm::vec3(model[static_cast<std::size_t>(leg.foot)] * glm::vec4(leg.ball, 1.0f));
    };
    const glm::mat4 local = glm::inverse(world);
    if (begun) {
        memory = {.on = true, .since = clock.blendStart, .state = walk->state, .entry = entry};
        memory.heading = glm::normalize(glm::vec3(world[2]));
        for (std::size_t s = 0; s < 2; ++s) {
            const FirstStep::Leg& leg = step.legs[s];
            memory.ankle[s] = glm::vec3(world * glm::vec4(at(leg.foot), 1.0f));
            memory.ball[s] = glm::vec3(world * glm::vec4(ballOf(leg), 1.0f));
            const float reach = glm::distance(at(leg.hip), at(leg.knee)) + glm::distance(at(leg.knee), at(leg.foot));
            memory.stretch[s] = glm::distance(at(leg.hip), at(leg.foot)) / std::max(reach, 1e-6f);
        }
    }
    const glm::vec3 up = glm::normalize(glm::mat3(local) * glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::vec3 then = glm::normalize(glm::mat3(local) * memory.heading);
    const float turned = std::atan2(glm::dot(up, glm::cross(glm::vec3(0.0f, 0.0f, 1.0f), then)), then.z); // back to how it stood

    std::array<Transform, 6> made;
    std::array<int, 6> joint{};
    std::size_t count = 0;
    for (std::size_t s = 0; s < 2; ++s) {
        const FirstStep::Leg& leg = step.legs[s];
        const float u = phase[s].u;
        if (u >= 1.0f) {
            continue;
        }
        const glm::vec3 hip = at(leg.hip);
        const glm::vec3 knee = at(leg.knee);
        const glm::vec3 ankle = at(leg.foot);
        const glm::vec3 ball = ballOf(leg);
        const float reach = glm::distance(hip, knee) + glm::distance(knee, ankle);
        const float held = 1.0f - smooth(u / 0.8f);
        glm::vec3 to;     // where the ankle goes
        glm::vec3 onto;   // and the ball under it
        glm::quat turn;
        if (phase[s].air) {
            const float gone = smoother(u);
            const glm::vec3 stood = glm::vec3(local * glm::vec4(memory.ankle[s], 1.0f));
            const float far = std::min(glm::distance(ankle, stood) / (0.25f * reach), 1.0f);
            to = glm::mix(stood, ankle, gone) + up * (kLift * reach * arc(u) * far);
            turn = glm::angleAxis(turned * (1.0f - gone) * share, up);
            to = glm::mix(ankle, to, share);
            onto = to + turn * (ball - ankle);
        } else {
            glm::vec3 by = glm::vec3(local * glm::vec4(memory.ball[s], 1.0f)) - ball;
            if (u >= 0.0f && !memory.lifted[s]) {
                memory.lifted[s] = true;
                memory.off[s] = glm::mat3(world) * by;
            }
            if (memory.lifted[s]) {
                by = glm::mat3(local) * memory.off[s];
            }
            by -= up * glm::dot(up, by); // the ground under the body is the clip's floor
            turn = glm::angleAxis(turned * held * share, up);
            onto = ball + (by * held + up * (u > 0.0f ? kClear * reach * arc(u) : 0.0f)) * share;
            to = onto + turn * (ankle - ball);
        }
        // Short of straight. The heel comes up over the ball for it, as a foot left behind does.
        const float own = std::max(glm::distance(hip, ankle) / reach, memory.stretch[s]);
        const float most = std::max(kStraight, std::clamp(own, kBend, std::max(kStraight, own) - 0.004f) + 0.004f);
        // One that is off the ground and still far behind comes out of its stretch over a longer way, or the knee gives at once.
        const float loose = phase[s].air || u <= 0.0f ? 0.0f : smooth(u / 0.25f) * held * share;
        const float from = glm::mix(std::clamp(own, kBend, std::max(kStraight, own) - 0.004f), kGives, loose);
        const auto allowed = [&](const glm::vec3& p) {
            const float d = glm::distance(hip, p) / reach;
            return (d <= from ? d : from + (most - from) * (1.0f - std::exp(-(d - from) / (most - from)))) * reach;
        };
        const float limit = allowed(to);
        if (glm::distance(hip, to) > limit + 1e-6f * reach) {
            // About the line across the foot as it stood: over its toes, a foot's own would turn round.
            glm::vec3 ahead = glm::mat3(local) * (memory.ball[s] - memory.ankle[s]);
            ahead -= up * glm::dot(up, ahead);
            ahead = glm::length(ahead) > 1e-6f * reach ? ahead : then;
            const glm::vec3 side = glm::normalize(glm::cross(up, ahead));
            const glm::vec3 foot = to - onto;
            const auto across = [&](const glm::vec3& v) { return v - side * glm::dot(side, v); };
            const glm::vec3 a = across(foot);
            const glm::vec3 b = across(hip - onto);
            // The roll that brings the heel nearest the hip, and of the ones up to it the least that is near enough.
            float hi = std::clamp(std::atan2(glm::dot(side, glm::cross(a, b)), glm::dot(a, b)), 0.0f, kRoll);
            const auto rolled = [&](float q) { return onto + glm::angleAxis(q, side) * foot; };
            if (glm::distance(hip, rolled(hi)) <= limit) {
                float lo = 0.0f;
                for (int i = 0; i < 24; ++i) {
                    const float mid = 0.5f * (lo + hi);
                    (glm::distance(hip, rolled(mid)) > limit ? lo : hi) = mid;
                }
            }
            to = rolled(hi);
            turn = glm::angleAxis(hi, side) * turn;
            const float d = glm::distance(hip, to);
            if (d > limit) {
                to = hip + (to - hip) * (limit / d);
            }
        }
        const TwoBoneChain chain{hip, knee, ankle};
        TwoBoneSolution solved = solveTwoBone(chain, to, {}, false);
        if (solved.status == IkStatus::DegenerateBend) { // a leg that is quite straight: a knee goes forward
            solved = solveTwoBone(chain, to, knee + glm::vec3(0.0f, 0.0f, reach), true);
        }
        if (solved.status != IkStatus::Solved && solved.status != IkStatus::Clamped) {
            continue;
        }
        const glm::mat4 upper = about(hip, solved.rootDelta);
        const glm::vec3 bent = hip + solved.rootDelta * (knee - hip);
        const glm::mat4 lower = about(bent, solved.rootDelta * solved.midBend * glm::conjugate(solved.rootDelta)) * upper;
        const glm::mat4 sole = glm::translate(glm::mat4(1.0f), to) * glm::mat4_cast(turn) * glm::translate(glm::mat4(1.0f), -ankle);
        // Where each joint ends up, by which of the three it hangs from: a rig's foot need not hang from its shin (ADR-543).
        const auto moved = [&](int j) {
            const glm::mat4& was = model[static_cast<std::size_t>(j)];
            return under(skeleton, j, leg.foot) ? sole * was : under(skeleton, j, leg.knee) ? lower * was : under(skeleton, j, leg.hip) ? upper * was : was;
        };
        for (const int j : {leg.hip, leg.knee, leg.foot}) {
            const int parent = skeleton.joints[static_cast<std::size_t>(j)].parent;
            joint[count] = j;
            made[count++] = Transform::fromMatrix(parent < 0 ? moved(j) : glm::inverse(moved(parent)) * moved(j));
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        pose.local[static_cast<std::size_t>(joint[i])] = made[i];
    }
}

} // namespace avgen::scene
