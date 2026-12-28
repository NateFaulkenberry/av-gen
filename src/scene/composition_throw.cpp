// ADR-3255: what a hand lets go falls, or is thrown. When the contacts are set up, the whole of its way is worked out against
// what stays where it is, from the release to rest; from then on where it is at a second is looked up (contact/flight.hpp).
// Nothing runs along with the piece, and nothing is written to a parameter.

#include "contact/flight.hpp"
#include "contact/statics.hpp"
#include "scene/composition.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <unordered_map>

#include <fmt/format.h>

namespace avgen::scene {

namespace {

constexpr double kBefore = 1.0 / 30.0; // seconds before the release from which its speed is taken

// The heights of ground that is not a model, asked once for each corner of a fine grid: a way asks for the same few many times.
class Heights {
public:
    struct At {
        float ground = std::numeric_limits<float>::lowest(); // that: there is none
        float water = std::numeric_limits<float>::lowest();
    };
    using Fn = std::function<At(float x, float z)>;
    explicit Heights(Fn fn) : fn_(std::move(fn)) {}

    struct Here {
        bool ground = false;
        float height = 0.0f;
        glm::vec3 normal{0.0f, 1.0f, 0.0f};
        float water = std::numeric_limits<float>::lowest();
    };
    [[nodiscard]] Here at(const glm::vec3& p) {
        const float gx = p.x / kCell;
        const float gz = p.z / kCell;
        const auto x = static_cast<std::int32_t>(std::floor(gx));
        const auto z = static_cast<std::int32_t>(std::floor(gz));
        const float u = gx - static_cast<float>(x);
        const float v = gz - static_cast<float>(z);
        const At a = corner(x, z);
        const At b = corner(x + 1, z);
        const At c = corner(x, z + 1);
        const At d = corner(x + 1, z + 1);
        Here out;
        out.water = std::max({a.water, b.water, c.water, d.water});
        constexpr float kNone = std::numeric_limits<float>::lowest();
        if (a.ground == kNone || b.ground == kNone || c.ground == kNone || d.ground == kNone) {
            return out;
        }
        out.ground = true;
        out.height = (1.0f - v) * ((1.0f - u) * a.ground + u * b.ground) + v * ((1.0f - u) * c.ground + u * d.ground);
        const float dx = ((1.0f - v) * (b.ground - a.ground) + v * (d.ground - c.ground)) / kCell;
        const float dz = ((1.0f - u) * (c.ground - a.ground) + u * (d.ground - b.ground)) / kCell;
        out.normal = glm::normalize(glm::vec3(-dx, 1.0f, -dz));
        return out;
    }

private:
    static constexpr float kCell = 0.05f;
    [[nodiscard]] At corner(std::int32_t x, std::int32_t z) {
        const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(z);
        if (const auto it = known_.find(key); it != known_.end()) {
            return it->second;
        }
        return known_.emplace(key, fn_(static_cast<float>(x) * kCell, static_cast<float>(z) * kCell)).first->second;
    }
    Fn fn_;
    std::unordered_map<std::uint64_t, At> known_;
};

void mixInto(std::uint64_t& h, std::uint64_t v) {
    h += v + 0x9e3779b97f4a7c15ull;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebull;
    h ^= h >> 31;
}
void mixInto(std::uint64_t& h, std::initializer_list<float> values) {
    for (const float v : values) {
        mixInto(h, std::bit_cast<std::uint32_t>(v));
    }
}

} // namespace

bool Composition::Carry::operator==(const Carry& o) const {
    return thing == o.thing && who == o.who && clip == o.clip && from == o.from && to == o.to && grip == o.grip && left == o.left &&
           (flight == o.flight || (flight != nullptr && o.flight != nullptr && *flight == *o.flight));
}

Composition::Place Composition::leftAt(const Carry& carry, double seconds) const {
    if (carry.flight == nullptr || seconds <= carry.to) {
        return carry.left;
    }
    const contact::Flight::Pose at = carry.flight->at(seconds - carry.to);
    Transform own;
    own = putAt(own, {at.position, at.rotation}, rootFold());
    return {own.position, own.rotation};
}

void Composition::letGo(Carry& carry, CarryReport& report, const world::HistoryAutomation& automation, const contact::SolidMeshes& solids,
                        std::span<const contact::Body> bodies) {
    const contact::LettingGo& how = carry.clip.release;
    CarryReport::Flight& told = report.flight;
    told = {};
    told.asked = true;
    const auto refuse = [&](std::string why) { told.why = std::move(why); };
    const Transform root = rootFold();
    const auto placeOf = [&](const CompositionNode& n, double seconds) { return composed(root, automatedWorldTransform(n, automation, seconds)); };

    if (tileGround_.valid()) {
        refuse("the ground here is tiles that rise and sink, and a thing can only come down on what stays where it is");
        return;
    }

    // ---- what it is ----
    const CompositionNode* const thing = findNode(carry.thing);
    const auto touched = touchedThings_.find(carry.thing);
    if (thing == nullptr || touched == touchedThings_.end()) {
        refuse("it is not in the scene");
        return;
    }
    const auto beneath = [&](const CompositionNode& n, std::string_view above) { // hangs from it, or is it
        const CompositionNode* at = &n;
        for (std::size_t guard = 0; at != nullptr && guard <= nodes_.size(); ++guard) {
            if (at->name == above) {
                return true;
            }
            at = at->parent.empty() ? nullptr : findNode(at->parent);
        }
        return false;
    };
    const Transform lies = placeOf(*thing, carry.to);
    std::vector<glm::vec3> points;
    const glm::quat back = glm::inverse(lies.rotation);
    for (const TouchedPart& part : touched->second.parts) {
        const MeshData* const mesh = part.model != nullptr ? part.model.get() : part.mesh < scene_.meshes.size() ? &scene_.meshes[part.mesh] : nullptr;
        if (mesh == nullptr || part.node < 0) {
            continue;
        }
        const glm::mat4 m = placeOf(*nodes_[static_cast<std::size_t>(part.node)], carry.to).matrix() * part.local;
        for (const Vertex& v : mesh->vertices) {
            points.push_back(back * (glm::vec3(m * glm::vec4(v.position, 1.0f)) - lies.position));
        }
    }
    const contact::Outline outline = contact::outlineOf(points);
    if (!outline.valid()) {
        refuse("it has no shape that could come down on anything");
        return;
    }

    // ---- how it leaves the hand ----
    contact::Release release;
    release.position = lies.position;
    release.rotation = lies.rotation;
    release.bounce = how.bounce;
    const glm::vec3 middle = lies.position + lies.rotation * outline.middle;
    {
        const double since = std::min(kBefore, carry.to - carry.from);
        const Transform was = placeOf(*thing, carry.to - since);
        const auto over = static_cast<float>(1.0 / since);
        release.velocity = (middle - (was.position + was.rotation * outline.middle)) * over;
        glm::quat turn = lies.rotation * glm::inverse(was.rotation);
        turn = turn.w < 0.0f ? -turn : turn;
        const glm::vec3 axis(turn.x, turn.y, turn.z);
        const float s = glm::length(axis);
        release.spin = s > 1e-6f ? axis * (2.0f * std::atan2(s, turn.w) * over / s) : glm::vec3(0.0f);
    }
    const bool thrown = how.how == contact::LettingGo::How::Thrown;
    const glm::vec3 target(root.matrix() * glm::vec4(how.to, 1.0f));
    if (how.spin) {
        glm::vec3 way = thrown ? target - middle : release.velocity;
        way.y = 0.0f;
        way = glm::length(way) > 0.01f ? glm::normalize(way) : lies.rotation * glm::vec3(0.0f, 0.0f, 1.0f);
        const glm::vec3 across = glm::cross(glm::vec3(0.0f, 1.0f, 0.0f), way);
        release.spin = (glm::length(across) > 1e-3f ? glm::normalize(across) : glm::vec3(1.0f, 0.0f, 0.0f)) * (*how.spin * glm::two_pi<float>());
    }

    // ---- what it can come down on: what stays ----
    const world::TerrainQuery terrain = terrainQuery();
    const bool other = groundQuery_ != nullptr;
    Heights heights([&](float x, float z) {
        Heights::At at;
        if (other) {
            if (const GroundSample s = groundQuery().sampleAt({x, middle.y, z}); s.valid) {
                at.ground = s.point.y;
            }
        } else if (terrain.valid()) {
            if (const world::TerrainPoint p = terrain.at({x, z}); p.reject != world::TerrainReject::OutOfBounds) {
                at.ground = p.height;
                at.water = std::isfinite(p.waterSurface) && p.waterSurface > p.height ? p.waterSurface : at.water;
            }
        }
        return at;
    });
    const bool open = other || terrain.valid();
    glm::vec2 lo(std::numeric_limits<float>::max()); // where anything is asked: what is changed elsewhere does not matter to it
    glm::vec2 hi(std::numeric_limits<float>::lowest());
    const auto asks = [&](const glm::vec3& at, float radius) {
        lo = glm::min(lo, glm::vec2(at.x, at.z) - radius);
        hi = glm::max(hi, glm::vec2(at.x, at.z) + radius);
    };
    contact::Surroundings around;
    around.strike = [&](const glm::vec3& from, const glm::vec3& to) {
        asks(from, 0.0f);
        asks(to, 0.0f);
        std::optional<contact::Struck> out;
        glm::vec3 end = to;
        if (const contact::GroundHit hit = solids.along(from, to); hit.found) {
            out = {hit.point, hit.normal};
            end = hit.point;
        }
        if (open) {
            const Heights::Here below = heights.at(end);
            const Heights::Here above = below.ground && end.y < below.height ? heights.at(from) : Heights::Here{};
            if (above.ground) {
                // Straight from one to the other: the heights are nearly so within the size of a thing.
                const float over = std::max(from.y - above.height, 0.0f);
                const float t = over / std::max(over + below.height - end.y, 1e-9f);
                out = {from + t * (end - from), below.normal};
            }
        }
        return out;
    };
    around.clear = [&](const glm::vec3& at, float radius) {
        asks(at, radius);
        if (open) {
            for (const glm::vec2 side : {glm::vec2(0.0f), glm::vec2(1.0f, 0.0f), glm::vec2(-1.0f, 0.0f), glm::vec2(0.0f, 1.0f), glm::vec2(0.0f, -1.0f)}) {
                const Heights::Here here = heights.at(at + glm::vec3(side.x * radius, 0.0f, side.y * radius));
                if (here.ground && here.height > at.y - 2.0f * radius) {
                    return false;
                }
            }
        }
        return solids.clearOf(at, radius);
    };
    const bool pools = solids.anyWater();
    if (pools || (!other && terrain.valid())) {
        around.depth = [&](const glm::vec3& at) {
            asks(at, 0.0f);
            float surface = open ? heights.at(at).water : std::numeric_limits<float>::lowest();
            if (pools) {
                constexpr float kDeepest = 50.0f;
                if (const contact::GroundHit hit = solids.along(at + glm::vec3(0.0f, kDeepest, 0.0f), at, true); hit.found) {
                    surface = std::max(surface, hit.point.y);
                }
            }
            return surface - at.y;
        };
    }

    // ---- its way; the one worked out before, when nothing it hangs on is another ----
    std::uint64_t key = 0x666C69676874ull;
    for (const glm::vec3& p : outline.points) {
        mixInto(key, {p.x, p.y, p.z});
    }
    mixInto(key, {release.position.x, release.position.y, release.position.z, release.rotation.w, release.rotation.x, release.rotation.y, release.rotation.z,
                  release.velocity.x, release.velocity.y, release.velocity.z, release.spin.x, release.spin.y, release.spin.z, release.bounce});
    if (thrown) {
        mixInto(key, {target.x, target.y, target.z, how.height.value_or(-1.0f)});
    }
    for (const auto& node : nodes_) {
        if (node->kind == NodeKind::Terrain) {
            mixInto(key, node->worldMap.structuralHash());
            const Transform at = placeOf(*node, carry.to);
            mixInto(key, {at.position.x, at.position.y, at.position.z, at.scale.x, at.scale.y, at.scale.z});
        }
    }
    std::optional<double> passes; // seconds after the release
    if (const auto known = flightsBefore_.find(key); known != flightsBefore_.end() && !other && known->second.stood == solids.print(known->second.lo, known->second.hi)) {
        carry.flight = known->second.flight;
        passes = known->second.passes;
        flights_[key] = known->second;
    } else {
        // ---- aimed ----
        // Where there is nothing to come down on, its middle goes through the place: a hand can take it there.
        const bool air = thrown && (!around.clear || around.clear(target, 0.1f));
        if (thrown) {
            const glm::vec3 far = target - middle;
            const float height = how.height.value_or(std::max(far.y, 0.0f) + std::max(0.3f, 0.2f * glm::length(glm::vec2(far.x, far.z))));
            const float up = std::sqrt(2.0f * release.gravity * height);
            glm::vec3 aim = target;
            glm::vec3 best = release.velocity;
            float nearest = std::numeric_limits<float>::max();
            for (int round = 0; round < 8; ++round) { // where its middle has to go for its lowest point to come down there
                const float left = up * up - 2.0f * release.gravity * (aim.y - middle.y);
                if (left <= 0.0f) {
                    if (round == 0) {
                        refuse(fmt::format("a throw that rises {:.2f} m over the hand does not get up to a place {:.2f} m over it", height, far.y));
                        return;
                    }
                    break;
                }
                const float takes = (up + std::sqrt(left)) / release.gravity;
                release.velocity = {(aim.x - middle.x) / takes, up, (aim.z - middle.z) / takes};
                if (air) {
                    best = release.velocity;
                    nearest = 0.0f;
                    passes = static_cast<double>(takes);
                    break;
                }
                const contact::Flight tried = contact::fly(outline, release, around, true);
                if (tried.struck() < 0.0) {
                    break;
                }
                const glm::vec3 off = target - tried.struckAt();
                if (glm::length(off) < nearest) {
                    nearest = glm::length(off);
                    best = release.velocity;
                }
                if (nearest < 0.003f || glm::length(off) > 2.0f * nearest) {
                    break;
                }
                aim += off;
            }
            release.velocity = nearest < std::numeric_limits<float>::max() ? best : release.velocity;
        }
        carry.flight = std::make_shared<const contact::Flight>(contact::fly(outline, release, around));
        ++flightsWorkedOut_;
        flights_[key] = {carry.flight, passes, lo, hi, solids.print(lo, hi)};
    }
    const contact::Flight& flight = *carry.flight;

    // ---- what came of it ----
    const double still = carry.to + flight.seconds();
    const auto middleAt = [&](double since) {
        const contact::Flight::Pose at = flight.at(since);
        return at.position + at.rotation * outline.middle;
    };
    const auto under = [&](const glm::vec3& at) { // what is nearest to a point it struck
        std::pair<std::string, const CompositionNode*> found{contactTerrain_.empty() ? "ground" : contactTerrain_, nullptr};
        const float near = std::max(0.02f, 0.05f * outline.reach);
        float least = near;
        for (const glm::vec3& way : {glm::vec3(0, -1, 0), glm::vec3(1, 0, 0), glm::vec3(-1, 0, 0), glm::vec3(0, 0, 1), glm::vec3(0, 0, -1), glm::vec3(0, 1, 0)}) {
            const glm::vec3 from = at - near * way;
            if (const contact::GroundHit hit = solids.along(from, at + near * way); hit.found && glm::length(hit.point - at) < least) {
                least = glm::length(hit.point - at);
                found.first = solids.piece(hit.piece).node;
            }
        }
        found.second = findNode(found.first.substr(0, found.first.find('/')));
        return found;
    };
    told.lands = flight.struck() >= 0.0;
    std::pair<std::string, const CompositionNode*> first;
    if (told.lands) {
        told.landsAt = carry.to + flight.struck();
        const Transform own = putAt({}, {flight.struckAt(), glm::quat(1.0f, 0.0f, 0.0f, 0.0f)}, root);
        told.landsOn = own.position;
        first = under(flight.struckAt());
        told.ground = first.first;
    }
    const auto floats = [&](const CompositionNode* n) {
        for (std::size_t guard = 0; n != nullptr && guard <= nodes_.size(); ++guard) {
            if (!n->bob.empty() || n->floats.has_value() || n->journeyAnchor.has_value()) {
                return true;
            }
            n = n->parent.empty() ? nullptr : findNode(n->parent);
        }
        return false;
    };
    const auto leave = [&](std::string why) {
        carry.flight = nullptr;
        told = {};
        told.asked = true;
        told.why = std::move(why);
    };
    if (floats(first.second)) {
        leave(fmt::format("it would come down on {}, which floats, and it can only lie on what stays where it is", first.first));
        return;
    }
    // Things and characters that move are not in its way, and that is said.
    const auto within = [&](std::size_t i, const CompositionNode& node, double seconds, const glm::vec3& world, float slack) {
        const glm::vec3 p(glm::inverse(placeOf(node, seconds).matrix()) * glm::vec4(world, 1.0f));
        return glm::all(glm::greaterThanEqual(p, bodies[i].lo - slack)) && glm::all(glm::lessThanEqual(p, bodies[i].hi + slack));
    };
    std::optional<double> aimed; // when it is where it was thrown to
    if (thrown && passes && (!told.lands || *passes < flight.struck())) {
        aimed = carry.to + *passes;
    } else if (thrown && told.lands) {
        aimed = told.landsAt;
    }
    std::string through;
    double throughAt = 0.0;
    for (std::size_t i = 0; i < bodies.size() && i < contactSlots_.size(); ++i) {
        const CompositionNode* const node = contactSlots_[i].node;
        if (node == nullptr || beneath(*node, carry.thing) || beneath(*thing, node->name) || node->name == carry.who.node) {
            continue;
        }
        const bool person = contactSlots_[i].rig != kInvalidRig;
        if (aimed && !person && target.y > placeOf(*node, *aimed).position.y && within(i, *node, *aimed, target, 0.05f)) {
            leave(fmt::format("it is to come down on {}, which moves, and it can only lie on what stays where it is", node->name));
            return;
        }
        const double end = std::min(still, carry.to + 12.0);
        for (double t = carry.to; t <= end && through.empty(); t += 1.0 / 30.0) {
            const glm::vec3 at = middleAt(t - carry.to);
            if (person) {
                const Transform stands = composed(root, carrierAt(*node, t, automation));
                const float tall = contact::plannedHeight(*bodies[i].skeleton) * std::abs(stands.scale.y);
                const glm::vec3 off = at - stands.position;
                through = off.y > 0.0f && off.y < tall && glm::length(glm::vec2(off.x, off.z)) < 0.12f * tall ? node->name : "";
                throughAt = t;
                continue;
            }
            through = within(i, *node, t, at, 0.0f) ? node->name : "";
            throughAt = t;
        }
    }
    told.flies = true;
    told.rests = still;
    told.place = putAt({}, {middleAt(flight.seconds()), glm::quat(1.0f, 0.0f, 0.0f, 0.0f)}, root).position;
    if (thrown) {
        if (passes && (!told.lands || *passes < flight.struck())) {
            told.passesAt = carry.to + *passes;
        } else if (told.lands) {
            told.missed = glm::length(flight.struckAt() - target);
        }
        if (told.passesAt) {
            report.notes.push_back(fmt::format("there is nothing to come down on where it is thrown to: its middle passes there at {:.2f} s", *told.passesAt));
        } else if (told.missed.value_or(0.0f) > 0.02f) {
            report.notes.push_back(fmt::format("it does not come down where it was thrown to: it meets {} first, {:.2f} m from there, at {:.2f} s", told.ground, *told.missed, told.landsAt));
        }
    }
    if (flight.sank()) {
        const auto wet = std::find_if(flight.landings().begin(), flight.landings().end(), [](const contact::Flight::Landing& l) { return l.water; });
        told.later.emplace_back(carry.to + (wet != flight.landings().end() ? wet->at : 0.0), "it goes into water and sinks to the bottom: nothing that is let go floats");
    }
    if (!through.empty()) {
        told.later.emplace_back(throughAt, fmt::format("it goes through {}: what moves is not in its way", through));
    }
    if (flight.ends() == contact::Flight::Ends::Lost) {
        told.lands = told.lands && flight.struck() >= 0.0;
        told.later.emplace_back(still, "there is nothing under it that stays: it falls out of the scene");
    } else if (flight.ends() == contact::Flight::Ends::StillMoving) {
        told.later.emplace_back(still, fmt::format("it is still moving {:.0f} s after it was let go, and stops there", flight.seconds()));
    } else if (flight.held()) {
        told.later.emplace_back(still, "on that slope it would go on: it is brought to rest little by little");
    }
}

} // namespace avgen::scene
