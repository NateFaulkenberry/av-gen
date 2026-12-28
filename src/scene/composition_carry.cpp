// ADR-3254: what a hand takes with it. A plan that carries says from which second to which a thing goes with a joint, and
// everything here follows from that and the second that is asked for. Nothing is remembered from frame to frame, and
// nothing is written to a parameter: a play, a scrub and a render from part-way have the thing in the same place.

#include "contact/recorder.hpp"
#include "core/log.hpp"
#include "params/modulation.hpp"
#include "scene/composition.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include <fmt/format.h>

namespace avgen::scene {

namespace {

constexpr float kFarDown = 50.0f; // metres under a thing in which its ground is looked for

} // namespace

bool Composition::carryTracksEdited() const {
    const world::HistoryAutomation* const automation = plansCarry_ && historyBank_ != nullptr ? historyBank_->automation() : nullptr;
    return automation != nullptr && automation->key() != carryTracks_;
}

const Composition::Carry* Composition::carryOf(const std::string& thing, double seconds) const {
    const Carry* found = nullptr;
    for (const Carry& c : carries_) {
        if (c.from <= seconds && c.thing == thing) {
            found = &c;
        }
    }
    return found;
}

Transform Composition::putAt(Transform own, const Place& world, const Transform& parent) {
    const glm::vec3 s = parent.scale;
    own.position = s.x == s.y && s.x == s.z && s.x != 0.0f ? glm::inverse(parent.rotation) * (world.position - parent.position) / s.x
                                                          : glm::vec3(glm::inverse(parent.matrix()) * glm::vec4(world.position, 1.0f));
    own.rotation = glm::normalize(glm::inverse(parent.rotation) * world.rotation);
    return own;
}

std::optional<Composition::Place> Composition::handAt(const contact::PlannedSide& who, const contact::Carrying& clip, double seconds,
                                                      const Transform& body) const {
    const CompositionNode* const node = findNode(who.node);
    if (node == nullptr || node->rigs.empty() || node->rigs.front() >= scene_.rigs.size()) {
        return std::nullopt;
    }
    const SkinnedRig& rig = scene_.rigs[node->rigs.front()];
    const int state = rig.player.stateIndex(clip.clip);
    if (state < 0) {
        return std::nullopt;
    }
    const std::size_t index = rig.player.states()[static_cast<std::size_t>(state)].clip;
    if (index >= rig.clips.size()) {
        return std::nullopt;
    }
    const AnimationClip& played = rig.clips.get()[index];
    const auto into = static_cast<float>(std::max(0.0, (seconds - clip.origin) * clip.speed));
    const std::optional<glm::mat4> joint = contact::plannedJoint(rig.skeleton, played, played.start + std::min(into, played.length()), who.joint);
    if (!joint) {
        return std::nullopt;
    }
    const glm::mat4 world = body.matrix() * *joint;
    glm::mat3 axes(world);
    for (int k = 0; k < 3; ++k) {
        const float length = glm::length(axes[k]);
        if (length < 1e-9f) {
            return std::nullopt;
        }
        axes[k] /= length;
    }
    if (glm::determinant(axes) < 0.0f) { // a mirrored body
        axes[0] = -axes[0];
    }
    return Place{glm::vec3(world[3]), glm::normalize(glm::quat_cast(axes))};
}

// Where the piece has a body at a second that is not the drawn one, from what is authored.
Transform Composition::carrierAt(const CompositionNode& node, double seconds, const world::HistoryAutomation& automation) const {
    Transform out = automatedWorldTransform(node, automation, seconds);
    for (const Performer& p : performers_) {
        const entity::Entity* const e = p.pose ? entityWorld_.find(p.entity) : nullptr;
        if (e != nullptr && e->desc().driven() == node.name) {
            const PerformerPose pose = p.pose(std::min(seconds, std::nextafter(p.to, p.from)));
            out.position = pose.position;
            if (pose.yawRadians) {
                out.rotation = glm::angleAxis(*pose.yawRadians, glm::vec3(0.0f, 1.0f, 0.0f));
            }
        }
    }
    return out;
}

void Composition::placeCarried(double seconds) {
    carriedNow_.clear(); // the places asked for below are the authored ones
    carriedSerial_ = carriesSerial_;
    std::vector<std::pair<std::string, Place>> now;
    for (const Carry& c : carries_) {
        if (c.from > seconds || carryOf(c.thing, seconds) != &c) {
            continue;
        }
        Place place = leftAt(c, seconds);
        if (seconds < c.to) {
            const CompositionNode* const body = findNode(c.who.node);
            // The parameters are this frame's already, so the body is where the frame has it.
            const std::optional<Place> hand = body != nullptr ? handAt(c.who, c.clip, seconds, nodeWorldTransform(*body)) : std::nullopt;
            if (!hand) {
                continue;
            }
            place = {hand->position + hand->rotation * c.grip.position, hand->rotation * c.grip.rotation};
        }
        now.emplace_back(c.thing, place);
    }
    carriedNow_ = std::move(now);
}

void Composition::resolveCarries(const world::HistoryAutomation* automation, const contact::SolidMeshes& solids, std::span<const contact::Body> bodies) {
    const std::vector<Carry> before = std::exchange(carries_, {});
    carrySaid_ = std::exchange(carryReports_, {});
    const std::vector<std::pair<std::string, Place>> drawn = std::exchange(carriedNow_, {}); // authored places are asked for here
    carryReached_.clear();
    carryTracks_ = automation != nullptr ? automation->key() : 0;
    flightsBefore_ = std::exchange(flights_, {});
    std::vector<const contact::Plan*> plans;
    for (const contact::Plan& p : plannedContacts_) {
        if (p.carry.is) {
            plans.push_back(&p);
        }
    }
    std::stable_sort(plans.begin(), plans.end(), [](const contact::Plan* a, const contact::Plan* b) { return a->from < b->from; });

    const auto parentOf = [&](const CompositionNode& n) -> const CompositionNode* { return n.parent.empty() ? nullptr : findNode(n.parent); };
    const auto entityOf = [&](const CompositionNode& n) -> const entity::EntityDesc* {
        for (const entity::EntityDesc& d : entities()) {
            if (d.driven() == n.name) {
                return &d;
            }
        }
        return nullptr;
    };
    const auto keyed = [&](const CompositionNode& n) {
        glm::vec3 delta(0.0f);
        return (n.positionParam != nullptr && automation->transformOfBase(*n.positionParam, 0.0, delta)) ||
               (n.rotationParam != nullptr && automation->transformOfBase(*n.rotationParam, 0.0, delta));
    };
    const auto routed = [&](const CompositionNode& n) {
        return modulator_ != nullptr && std::any_of(modulator_->routes().begin(), modulator_->routes().end(), [&](const params::ModRoute& r) {
                   return r.enabled && ((n.positionParam != nullptr && r.target == n.positionParam->path()) ||
                                        (n.rotationParam != nullptr && r.target == n.rotationParam->path()));
               });
    };
    const auto upwards = [&](const CompositionNode& n, const auto& is) { // it, and what it hangs from
        const CompositionNode* at = &n;
        for (std::size_t guard = 0; at != nullptr && guard <= nodes_.size(); ++guard) {
            if (is(*at)) {
                return at;
            }
            at = parentOf(*at);
        }
        return static_cast<const CompositionNode*>(nullptr);
    };

    for (const contact::Plan* const plan : plans) {
        const contact::Plan& p = *plan;
        CarryReport report;
        report.who = p.who.node;
        report.entity = p.who.node;
        report.joint = p.who.joint;
        report.part = p.part.empty() ? contact::partName(p.who.joint) : p.part;
        report.thing = p.with.node;
        report.from = p.from;
        report.to = p.to;
        const auto refuse = [&](std::string why) {
            report.why = std::move(why);
            carryReports_.push_back(report);
        };
        const CompositionNode* const thing = findNode(p.with.node);
        const CompositionNode* const body = findNode(p.who.node);
        if (automation == nullptr || body == nullptr) {
            refuse("the character is not in the scene");
            continue;
        }
        if (const entity::EntityDesc* const drives = entityOf(*body)) {
            report.entity = drives->name;
        }
        if (thing == nullptr) {
            refuse("only a node of its own can be carried, and there is none of that name");
            continue;
        }
        if (upwards(*body, [&](const CompositionNode& n) { return n.name == thing->name; }) != nullptr) {
            refuse("the character hangs from it");
            continue;
        }
        if (upwards(*body, [&](const CompositionNode& n) {
                return std::any_of(plans.begin(), plans.end(), [&](const contact::Plan* o) { return o->with.node == n.name; });
            }) != nullptr) {
            refuse("the character is carried itself");
            continue;
        }
        // Its place then depends on more than the second, or on a second that is not the one asked about.
        const auto adrift = [&](const CompositionNode& n, const char* who) {
            const CompositionNode* const at = upwards(n, [](const CompositionNode& o) { return !o.bob.empty() || o.journeyAnchor.has_value(); });
            if (at == nullptr) {
                return false;
            }
            const char* const does = at->journeyAnchor ? "travels by itself" : "floats by itself";
            refuse(at == &n ? fmt::format("{} {}", who, does) : fmt::format("{} hangs from {}, which {}", who, at->name, does));
            return true;
        };
        if (adrift(*thing, "it") || adrift(*body, "the character")) {
            continue;
        }
        if (entityOf(*thing) != nullptr) {
            refuse("it moves by itself: an entity drives it");
            continue;
        }
        if (upwards(*thing, routed) != nullptr) {
            refuse("a signal drives its position or rotation, or that of what it hangs from");
            continue;
        }
        if (upwards(*body, routed) != nullptr) {
            refuse("a signal drives the character's position or rotation");
            continue;
        }
        if (!p.exact) {
            refuse("the character does not draw its clip exactly as made at that second: the cue needs adjust final, and to be blended in by then");
            continue;
        }
        const Transform stands = carrierAt(*body, p.from, *automation);
        const std::optional<Place> hand = handAt(p.who, p.carry, p.from, stands);
        const std::optional<Place> last = handAt(p.who, p.carry, p.to, carrierAt(*body, p.to, *automation));
        if (!hand || !last) {
            refuse("the character has no such joint or clip");
            continue;
        }

        // ---- did the hand reach it, at that very second? ----
        const SkinnedRig& rig = scene_.rigs[body->rigs.front()];
        const AnimationClip& clip = rig.clips.get()[rig.player.states()[static_cast<std::size_t>(rig.player.stateIndex(p.carry.clip))].clip];
        const auto into = static_cast<float>(std::max(0.0, (p.from - p.carry.origin) * p.carry.speed));
        const std::optional<glm::vec3> point = contact::plannedPoint(rig.skeleton, clip, clip.start + std::min(into, clip.length()), p.who);
        const Transform root = rootFold();
        const glm::vec3 palm(composed(root, stands).matrix() * glm::vec4(point.value_or(glm::vec3(0.0f)), 1.0f));
        contact::Surface surface = surfaceOf(p, palm, p.from, automation);
        const float height = contact::plannedHeight(rig.skeleton) * std::abs(stands.scale.y * root.scale.y);
        if (surface.found) {
            surface.gap = contact::surfaceGap(surface, palm, p.thing.placed && p.thing.normal != glm::vec3(0.0f), height);
            surface.reached = *surface.gap <= contact::surfaceReach(height);
        }
        carryReached_.push_back({report.entity, p.with, p.who.joint, p.from, surface});
        if (!surface.there) {
            refuse("it is not shown at that second, or has no size");
            continue;
        }
        if (!surface.found) {
            refuse("it has no surface to take hold of");
            continue;
        }
        if (!surface.reached) {
            refuse(fmt::format("the hand stopped {:.1f} cm from it", 100.0f * *surface.gap));
            continue;
        }

        // ---- it goes with the hand ----
        const Transform was = automatedWorldTransform(*thing, *automation, p.from);
        const Place there{was.position, was.rotation};
        for (Carry& c : carries_) { // out of another hand: that one lets go now
            if (c.thing != thing->name) {
                continue;
            }
            if (c.to <= p.from) {
                for (CarryReport& r : carryReports_) {
                    if (c.flight != nullptr && r.flight.flies && r.thing == c.thing && r.from == c.from && r.who == c.who.node && p.from < r.flight.rests) {
                        r.notes.push_back(fmt::format("{} of {} takes it on its way, at {:.2f} s", p.who.joint, p.who.node, p.from));
                        r.flight.taken = true;
                        std::erase_if(r.flight.later, [&](const auto& note) { return note.first >= p.from; }); // it does not come to that
                    }
                }
                continue;
            }
            for (CarryReport& r : carryReports_) {
                if (r.carried && r.thing == c.thing && r.from == c.from && r.who == c.who.node && r.joint == c.who.joint) {
                    r.notes.push_back(fmt::format("{} of {} takes it at {:.2f} s, before the {:.2f} s at which this hand would have let go", p.who.joint,
                                                  p.who.node, p.from, c.to));
                    r.to = p.from;
                    r.flight = {}; // it does not let go of it
                }
            }
            c.to = p.from;
            c.left = there;
            c.flight = nullptr;
        }
        Carry carry;
        carry.thing = thing->name;
        carry.who = p.who;
        carry.clip = p.carry;
        carry.from = p.from;
        carry.to = p.to;
        const glm::quat back = glm::inverse(hand->rotation);
        carry.grip = {back * (there.position - hand->position), back * there.rotation};
        carry.left = {last->position + last->rotation * carry.grip.position, glm::normalize(last->rotation * carry.grip.rotation)};
        carries_.push_back(carry); // where the thing is at any second can be asked from here on
        report.carried = true;
        if (p.carry.release.how != contact::LettingGo::How::Stays) {
            letGo(carry, report, *automation, solids, bodies);
            carries_.back() = std::move(carry);
        }
        if (keyed(*thing)) {
            report.notes.push_back(fmt::format("its own keys move it until {:.2f} s and not after", p.from));
        }
        if (const CompositionNode* const above = parentOf(*thing); above != nullptr) {
            const CompositionNode* const moves = upwards(*above, [&](const CompositionNode& n) { return keyed(n) || entityOf(n) != nullptr; });
            if (moves != nullptr) {
                report.notes.push_back(fmt::format("it hangs from {}, which moves: once let go it does not go along", moves->name));
            }
        }
        const char* const early = p.carry.ends == contact::Carrying::Ends::NextClip    ? "the next clip begins"
                                  : p.carry.ends == contact::Carrying::Ends::Loops     ? "the clip starts over"
                                  : p.carry.ends == contact::Carrying::Ends::HandsBack ? "the clip is over and something else plays"
                                                                                       : nullptr;
        const double over = p.carry.origin + p.carry.length / p.carry.speed;
        if (early != nullptr) {
            report.notes.push_back(fmt::format("it is let go at {:.2f} s and not at {:.2f} s: {}", p.to, p.carry.asked, early));
        } else if (p.carry.length > 0.0 && p.to > over + 1e-3) {
            report.notes.push_back(fmt::format("the clip ends at {:.2f} s: from there to {:.2f} s the hand holds its last pose", over, p.to));
        }
        carryReports_.push_back(std::move(report));
    }
    flightsBefore_.clear();
    for (CarryReport& r : carryReports_) {
        for (auto& [at, note] : r.flight.later) {
            r.notes.push_back(std::move(note));
        }
        r.flight.later.clear();
    }
    carriedNow_ = drawn;
    if (carries_ != before) {
        ++carriesSerial_;
    }
}

// How a thing lies where it was let go, on the ground as the contacts know it. Then what is worth knowing is logged, once.
void Composition::measurePutDowns(const world::HistoryAutomation* automation) {
    const Transform root = rootFold();
    for (CarryReport& report : carryReports_) {
        const auto thing = touchedThings_.find(report.thing);
        const double when = report.flight.flies ? report.flight.rests : report.to; // it lies where the hand left it, or where it came to
        const Carry* const after = report.carried ? carryOf(report.thing, when) : nullptr;
        if (automation == nullptr || thing == touchedThings_.end() || after == nullptr || after->from != report.from || after->who.node != report.who ||
            after->who.joint != report.joint) {
            continue; // nobody had it, or another hand has it now
        }
        std::vector<glm::vec3> corners;
        for (const TouchedPart& part : thing->second.parts) {
            const MeshData* const mesh = part.model != nullptr ? part.model.get() : part.mesh < scene_.meshes.size() ? &scene_.meshes[part.mesh] : nullptr;
            if (mesh == nullptr || part.node < 0) {
                continue;
            }
            const glm::mat4 m = composed(root, automatedWorldTransform(*nodes_[static_cast<std::size_t>(part.node)], *automation, when)).matrix() * part.local;
            for (const auto& v : mesh->vertices) {
                corners.emplace_back(m * glm::vec4(v.position, 1.0f));
            }
        }
        if (corners.empty()) {
            continue;
        }
        const auto [low, high] = std::minmax_element(corners.begin(), corners.end(), [](const glm::vec3& a, const glm::vec3& b) { return a.y < b.y; });
        const float lowest = low->y;
        const float size = high->y - lowest;
        std::erase_if(corners, [&](const glm::vec3& c) { return c.y > lowest + 0.05f * size; }); // what it would stand on
        constexpr std::size_t kMost = 64;
        const std::size_t step = std::max<std::size_t>(corners.size() / kMost, 1);
        const float up = std::max(size, 0.5f);
        for (std::size_t i = 0; i < corners.size(); i += step) {
            const contact::Ground under = contactGround(corners[i] + glm::vec3(0.0f, up, 0.0f), up + kFarDown);
            const float below = corners[i].y - under.point.y;
            if (under.found && (!report.below || below < *report.below)) {
                report.below = below;
                report.ground = std::string(under.node);
            }
        }
        if (!report.below) {
            continue; // nothing under it
        }
        const float touch = std::clamp(0.01f * size, 0.01f, 0.08f);
        report.down = *report.below > touch                            ? CarryReport::Down::InTheAir
                      : *report.below < -std::max(touch, 0.05f * size) ? CarryReport::Down::InTheGround
                                                                       : CarryReport::Down::Rests;
    }
    if (std::exchange(carrySaid_, {}) == carryReports_) {
        return;
    }
    for (const CarryReport& r : carryReports_) {
        if (!r.carried) {
            log::warn("{} was to carry '{}' from {:.2f} s, and does not: {}", r.who, r.thing, r.from, r.why);
            continue;
        }
        for (const std::string& note : r.notes) {
            log::warn("{} carries '{}' from {:.2f} s: {}", r.who, r.thing, r.from, note);
        }
        if (r.flight.asked && !r.flight.flies) {
            log::warn("{} was to let go of '{}' at {:.2f} s, and it stays where the hand leaves it: {}", r.who, r.thing, r.to, r.flight.why);
        }
        if (r.flight.flies) {
            continue;
        }
        if (r.down == CarryReport::Down::InTheAir || r.down == CarryReport::Down::InTheGround) {
            log::warn("{} lets go of '{}' at {:.2f} s {:.1f} cm {} {}", r.who, r.thing, r.to, 100.0f * std::abs(*r.below),
                      *r.below > 0.0f ? "above" : "inside", r.ground);
        }
    }
}

Transform Composition::nodeUncarriedWorldTransform(const CompositionNode& node) const {
    Transform world = nodeUncarriedTransform(node);
    const CompositionNode* current = &node;
    for (std::size_t guard = 0; !current->parent.empty() && guard < nodes_.size(); ++guard) {
        const CompositionNode* parent = findNode(current->parent);
        if (parent == nullptr || parent == &node) {
            break;
        }
        world = composed(nodeUncarriedTransform(*parent), world);
        current = parent;
    }
    return world;
}

} // namespace avgen::scene
