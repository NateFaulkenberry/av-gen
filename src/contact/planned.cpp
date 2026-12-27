#include "contact/planned.hpp"

#include "contact/recorder.hpp"
#include "scene/animation.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::contact {

namespace {

constexpr const char* kHandWords[] = {"hand", "wrist", "palm", "finger", "thumb", "index", "middle", "ring", "pinky"};

// Two bodies are planned by their hands. What meets a thing may be the back on a wall or the hips on a seat.
Kind kindOf(const Plan& plan) {
    if (!plan.thing.is) {
        return Kind::Hand;
    }
    const std::string part = partName(plan.who.joint);
    const bool hand = std::any_of(std::begin(kHandWords), std::end(kHandWords), [&](const char* w) { return part.find(w) != std::string::npos; });
    return hand ? Kind::Hand : Kind::Body;
}

} // namespace

float plannedReach(float height) { return std::max(0.005f, 0.005f * height); }

float surfaceReach(float height) { return std::max(0.01f, 0.01f * height); }

float surfaceGap(const Surface& surface, const glm::vec3& from, bool placed, float height) {
    const glm::vec3 apart = from - surface.point;
    const float away = glm::length(apart);
    const float hand = 0.05f * height;
    const float out = glm::dot(apart, surface.normal);
    if (placed) { // the place is a mark on a surface: a hand beside it, on the same surface, is on it
        const float beside = glm::length(apart - out * surface.normal);
        return beside > hand || out < -hand ? away : out;
    }
    return out < 0.0f && away <= hand ? -away : away;
}

float plannedHeight(const scene::Skeleton& skeleton) { return bodySize(skeleton).height; }

std::optional<glm::mat4> plannedJoint(const scene::Skeleton& skeleton, const scene::AnimationClip& clip, float time, const std::string& name) {
    const int joint = skeleton.find(name);
    if (joint < 0) {
        return std::nullopt;
    }
    scene::Pose pose;
    scene::setRestPose(skeleton, pose);
    scene::sampleClip(clip, time, pose);
    glm::mat4 model(1.0f);
    for (int j = joint; j >= 0; j = skeleton.joints[static_cast<std::size_t>(j)].parent) {
        model = pose.local[static_cast<std::size_t>(j)].matrix() * model;
    }
    return model;
}

std::optional<glm::vec3> plannedPoint(const scene::Skeleton& skeleton, const scene::AnimationClip& clip, float time, const PlannedSide& side) {
    const std::optional<glm::mat4> model = plannedJoint(skeleton, clip, time, side.joint);
    return model ? std::optional<glm::vec3>(*model * glm::vec4(side.point, 1.0f)) : std::nullopt;
}

void Recorder::stepPlans(double now, std::span<const BodyStep> bodies, const SurfaceFn& surface) {
    if (plans_.empty()) {
        return;
    }
    const auto bodyOf = [&](const std::string& name) {
        const auto it = std::find_if(bodies_.begin(), bodies_.end(), [&](const Body& b) { return b.skeleton != nullptr && b.name == name; });
        return it == bodies_.end() ? -1 : static_cast<int>(it - bodies_.begin());
    };
    const double dt = last_ >= 0.0 ? now - last_ : 0.0;
    for (std::size_t p = 0; p < plans_.size(); ++p) {
        const Plan& plan = plans_[p];
        PlanMemory& m = planned_[p];
        const bool begins = last_ < 0.0 ? plan.from <= now && plan.to > now : plan.from > last_ && plan.from <= now;
        if (!m.open && !begins) {
            continue;
        }
        const int who = bodyOf(plan.who.node);
        const int with = plan.thing.is ? -1 : bodyOf(plan.with.node);
        const bool here = who >= 0 && bodies[static_cast<std::size_t>(who)].active;
        const bool there = with >= 0 && bodies[static_cast<std::size_t>(with)].active;
        if (begins && !here) { // a planned touch leaves a record whoever is missing
            Record r;
            r.begin = plan.from;
            r.entity = log_.intern(plan.who.node);
            r.part = log_.intern(plan.part.empty() ? partName(plan.who.joint) : plan.part);
            r.other = log_.intern(plan.with.node);
            r.kind = kindOf(plan);
            r.origin = Origin::Authored;
            r.with = plan.thing.is ? With::Object : With::Character;
            r.state = State::AttemptFailed;
            r.reason = Reason::NotThere;
            if (there) {
                const Shape& s = shapes_[static_cast<std::size_t>(with)];
                r.point = s.base + glm::vec3(0.0f, 0.5f * s.height, 0.0f);
            }
            m.record = log_.begin(r);
            m.open = true;
        } else if (begins) {
            const auto a = static_cast<std::size_t>(who);
            const double back = std::clamp(now - plan.from, 0.0, dt);
            // Where a planned point was `ago` seconds before this step, between the last step's places and this one's.
            const auto at = [&](std::size_t i, const PlannedSide& side, double ago) -> std::optional<glm::vec3> {
                const Playing& play = bodies[i].playing;
                if (play.clips == nullptr || play.clip >= play.clips->size()) {
                    return std::nullopt;
                }
                const scene::AnimationClip& clip = (*play.clips)[play.clip];
                float time = play.time - play.rate * static_cast<float>(ago);
                if (time < clip.start) { // the turn before of a loop, or before the cue: then its first pose
                    time = play.played >= play.rate * static_cast<float>(ago) && clip.length() > 0.0f ? time + clip.length() : clip.start;
                }
                const std::optional<glm::vec3> point = plannedPoint(*bodies_[i].skeleton, clip, time, side);
                if (!point) {
                    return std::nullopt;
                }
                const glm::vec3 is(bodies[i].world * glm::vec4(*point, 1.0f));
                if (!memory_[i].seen || jumped_[i] != 0 || dt <= 0.0) {
                    return is;
                }
                return glm::mix(is, glm::vec3(memory_[i].world * glm::vec4(*point, 1.0f)), static_cast<float>(ago / dt));
            };
            Record r;
            r.begin = plan.from;
            r.entity = log_.intern(bodies_[a].name);
            r.part = log_.intern(plan.part.empty() ? partName(plan.who.joint) : plan.part);
            r.other = log_.intern(there ? bodies_[static_cast<std::size_t>(with)].name : plan.with.node);
            r.direction = shapes_[a].facing;
            r.normal = -r.direction;
            r.kind = kindOf(plan);
            r.origin = Origin::Authored;
            r.with = plan.thing.is ? With::Object : With::Character;
            const std::optional<glm::vec3> mine = at(a, plan.who, back);
            r.point = mine.value_or(shapes_[a].base + glm::vec3(0.0f, 0.5f * shapes_[a].height, 0.0f));
            if (plan.thing.is) {
                const float height = shapes_[a].height;
                const Surface on = surface && mine ? surface(plan, *mine) : Surface{};
                const auto fail = [&](Reason why) {
                    r.state = State::AttemptFailed;
                    r.reason = why;
                };
                if (on.found) {
                    r.point = on.point;
                    r.with = on.with;
                    r.surface = log_.intern(on.material);
                    r.instance = on.instance;
                }
                if (surface && mine && !on.there) {
                    fail(Reason::NotThere);
                } else if (!plan.exact || !mine || !on.found) {
                    fail(Reason::NotMeasured);
                } else {
                    r.gap = on.gap ? *on.gap : surfaceGap(on, *mine, plan.thing.placed && plan.thing.normal != glm::vec3(0.0f), height);
                    r.normal = on.normal;
                    constexpr double kBefore = 1.0 / 60.0;
                    const glm::vec3 closing = *mine - at(a, plan.who, back + kBefore).value_or(*mine);
                    r.speed = glm::length(closing) / static_cast<float>(kBefore);
                    r.intensity = impactIntensity(r.speed, height);
                    if (on.gap ? !on.reached : r.gap > surfaceReach(height)) {
                        fail(Reason::OutOfReach);
                    }
                }
            } else if (!there) {
                r.state = State::AttemptFailed;
                r.reason = Reason::NotThere;
            } else {
                const auto b = static_cast<std::size_t>(with);
                const std::optional<glm::vec3> theirs = at(b, plan.with, back);
                if (!plan.exact || !mine || !theirs) {
                    r.state = State::AttemptFailed;
                    r.reason = Reason::NotMeasured;
                } else {
                    const glm::vec3 apart = *mine - *theirs;
                    r.point = *theirs;
                    r.gap = glm::length(apart);
                    // How fast they came together, over the sixtieth of a second before.
                    constexpr double kBefore = 1.0 / 60.0;
                    const glm::vec3 earlier = at(a, plan.who, back + kBefore).value_or(*mine) - at(b, plan.with, back + kBefore).value_or(*theirs);
                    const glm::vec3 closing = apart - earlier;
                    r.speed = glm::length(closing) / static_cast<float>(kBefore);
                    if (glm::length(closing) > 1e-6f) {
                        r.normal = -glm::normalize(closing);
                    }
                    const float smaller = std::min(shapes_[a].height, shapes_[b].height);
                    r.intensity = impactIntensity(r.speed, smaller);
                    if (r.gap > plannedReach(smaller)) {
                        r.state = State::AttemptFailed;
                        r.reason = Reason::OutOfReach;
                    }
                }
            }
            m.record = log_.begin(r);
            m.open = true;
        }
        if (m.open && (plan.to <= now || !here || (with >= 0 && !there && !begins))) {
            log_.end(m.record, std::min(plan.to, now));
            m.open = false;
        }
    }
}

} // namespace avgen::contact
