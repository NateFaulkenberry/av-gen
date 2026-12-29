#include "contact/planned.hpp"

#include "contact/plant_lean.hpp"
#include "contact/recorder.hpp"
#include "scene/animation.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace avgen::contact {

namespace {

glm::vec2 xz(const glm::vec3& v) { return {v.x, v.z}; }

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
            m.plant = -1;
            if (r.state == State::Touched && r.with == With::Plant && r.kind == Kind::Hand && !plan.carry.is && mine) {
                m.plant = plantAt(plan.with.node, r.instance, r.point);
                m.began = *mine;
            }
        }
        if (m.open && m.plant >= 0 && here) {
            const Playing& play = bodies[static_cast<std::size_t>(who)].playing;
            const std::optional<glm::vec3> hand = play.clips != nullptr && play.clip < play.clips->size()
                                                      ? plannedPoint(*bodies_[static_cast<std::size_t>(who)].skeleton, (*play.clips)[play.clip], play.time, plan.who)
                                                      : std::nullopt;
            if (hand && now < plan.to) { // what is past the plan's end is the hand leaving
                pushPlant(now, m, glm::vec3(bodies[static_cast<std::size_t>(who)].world * glm::vec4(*hand, 1.0f)));
            }
        }
        if (m.open && (plan.to <= now || !here || (with >= 0 && !there && !begins))) {
            log_.end(m.record, std::min(plan.to, now));
            m.open = false;
        }
    }
}

std::int32_t Recorder::plantAt(const std::string& node, std::int32_t instance, const glm::vec3& point) const {
    std::int32_t found = -1;
    float best = std::numeric_limits<float>::max();
    for (std::uint32_t i = 0; i < plants_.size(); ++i) {
        const Plant& plant = plants_[i];
        const std::string& name = plants_.kind(plant).node;
        if (instance >= 0 && plant.instance >= 0 && plant.instance != instance) {
            continue;
        }
        if (name != node && !name.starts_with(node + "/")) { // one part of a model with several
            continue;
        }
        const float away = glm::length(xz(point) - xz(plant.root + driftOf(driftsBefore_, plants_.kind(plant).floats.drift)));
        if (away < best) {
            best = away;
            found = static_cast<std::int32_t>(i);
        }
    }
    return found;
}

// The plant is where the hand has it: it leans as far as brings it, at the height of the hand, as far over as the hand has gone since
// it met it. A hand that goes away from the plant lets it come after, and does not pull it.
void Recorder::pushPlant(double now, const PlanMemory& m, const glm::vec3& hand) {
    const Plant& plant = plants_[static_cast<std::uint32_t>(m.plant)];
    const PlantField::Kind& kind = plants_.kind(plant);
    const glm::vec2 root = xz(plant.root + driftOf(driftsBefore_, kind.floats.drift));
    glm::vec2 gone = xz(hand - m.began);
    const glm::vec2 toRoot = root - xz(m.began);
    if (glm::length(toRoot) > 0.02f) {
        const glm::vec2 inward = glm::normalize(toRoot);
        gone -= inward * std::min(glm::dot(gone, inward), 0.0f);
    }
    const float far = glm::length(gone);
    Push p;
    p.at = now;
    p.record = m.record;
    p.place = glm::mix(root, xz(hand), plantParts(plant.spread));
    p.radius = std::max(0.5f, plant.radius);
    if (far > 1e-4f) {
        p.over = gone / far * pushFor(far, hand.y - plant.root.y, plant.height, kind.givesWay);
    }
    log_.push(p);
}

} // namespace avgen::contact
