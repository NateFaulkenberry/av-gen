#include "contact/recorder.hpp"

#include "scene/animation.hpp"
#include "scene/scene_types.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <limits>

namespace avgen::contact {

namespace {

constexpr float kSampleEvery = 0.25f; // metres between path samples

glm::vec3 level(const glm::vec3& v) {
    const glm::vec3 flat(v.x, 0.0f, v.z);
    const float len = glm::length(flat);
    return len > 1e-6f ? flat / len : glm::vec3(0.0f, 0.0f, 1.0f);
}

// The fraction of the way from `a` to `b` at which a point first comes within `r` of `c`, level. 0 when it starts there.
float entersAt(glm::vec2 a, glm::vec2 b, glm::vec2 c, float r) {
    const glm::vec2 d = b - a;
    const glm::vec2 f = a - c;
    const float qa = glm::dot(d, d);
    const float qb = 2.0f * glm::dot(f, d);
    const float qc = glm::dot(f, f) - (r * r);
    if (qc <= 0.0f || qa < 1e-12f) {
        return 0.0f;
    }
    const float disc = (qb * qb) - (4.0f * qa * qc);
    return disc < 0.0f ? 0.0f : std::clamp((-qb - std::sqrt(disc)) / (2.0f * qa), 0.0f, 1.0f);
}

float distanceToSegment(glm::vec2 a, glm::vec2 b, glm::vec2 c) {
    const glm::vec2 d = b - a;
    const float len = glm::dot(d, d);
    const float t = len > 1e-12f ? std::clamp(glm::dot(c - a, d) / len, 0.0f, 1.0f) : 0.0f;
    return glm::length(a + d * t - c);
}

glm::vec2 xz(const glm::vec3& v) { return {v.x, v.z}; }

bool sameBones(const scene::Skeleton& a, const scene::Skeleton& b) {
    return std::equal(a.joints.begin(), a.joints.end(), b.joints.begin(), b.joints.end(), [](const scene::Joint& x, const scene::Joint& y) {
        return x.parent == y.parent && x.rest.position == y.rest.position && x.rest.rotation == y.rest.rotation && x.rest.scale == y.rest.scale &&
               x.name == y.name;
    });
}

std::uint64_t bonesOf(const Body& body) {
    std::uint64_t h = 0;
    const auto mix = [&h](const void* from, std::size_t bytes) {
        const auto* b = static_cast<const unsigned char*>(from);
        for (std::size_t i = 0; i < bytes; ++i) {
            h = (h ^ b[i]) * 1099511628211ull;
        }
        h ^= h >> 29;
    };
    if (body.skeleton == nullptr) {
        return 0;
    }
    h = 1469598103934665603ull;
    for (const scene::Joint& j : body.skeleton->joints) {
        mix(j.name.data(), j.name.size());
        mix(&j.parent, sizeof(j.parent));
        mix(&j.rest.position, sizeof(j.rest.position));
        mix(&j.rest.rotation, sizeof(j.rest.rotation));
        mix(&j.rest.scale, sizeof(j.rest.scale));
    }
    return h;
}

} // namespace

float impactIntensity(float speed, float height) {
    // What it would reach falling a sixth of its own height.
    const float full = std::sqrt(2.0f * 9.81f * std::max(height, 0.01f) / 6.0f);
    return std::clamp(speed / full, 0.05f, 1.0f);
}

static bool sameSkins(const std::vector<const scene::MeshData*>& a, const std::vector<const scene::MeshData*>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const scene::MeshData* x, const scene::MeshData* y) {
        return x == y || (x->vertices.size() == y->vertices.size() && x->indices.size() == y->indices.size() && x->bounds() == y->bounds());
    });
}

std::size_t Recorder::Snapshot::bytes() const {
    std::size_t n = sizeof(Snapshot) + log.snapshotBytes() + bodies.size() * sizeof(BodyMemory) + plans.size() * sizeof(PlanMemory);
    for (const BodyMemory& b : bodies) {
        n += b.feet.size() * sizeof(FootMemory) + (b.plants.size() + b.bodies.size()) * sizeof(Touching);
    }
    return n + drifts.size() * sizeof(glm::vec3);
}

// `ago` before `now`, inside the step that ends there: the instant it begins at was the step before's to note, and what
// is answered a frame later must find each contact in one step and not between two.
static double within(double now, double dt, double ago) { return now - std::clamp(ago, 0.0, 0.999 * dt); }

void Recorder::clear() {
    const std::uint64_t generation = generation_ + 1;
    *this = Recorder{};
    generation_ = generation;
}

void Recorder::configure(std::vector<Body> bodies, PlantField plants, SolidMeshes solids, std::vector<Plan> plans, const Among& among) {
    std::vector<std::uint64_t> bones;
    for (const Body& b : bodies) {
        bones.push_back(bonesOf(b));
    }
    const bool goesOn = begun() && among.others == others_ && plans == plans_ && bones == bones_ &&
                        std::equal(bodies.begin(), bodies.end(), bodies_.begin(), bodies_.end(), [](const Body& a, const Body& b) {
                            return a.name == b.name && a.feet == b.feet && a.lo == b.lo && a.hi == b.hi;
                        });
    Fingerprints things;
    plants.fingerprint(things);
    solids.fingerprint(things);
    if (!among.ground.empty()) {
        things[among.ground] ^= among.groundShape;
    }
    const Fingerprints before = std::exchange(things_, std::move(things));
    const Fingerprints plannedBefore = std::exchange(plannedThings_, among.planned);
    const PlantField plantsBefore = std::exchange(plants_, std::move(plants));
    bones_ = std::move(bones);
    others_ = among.others;
    bodies_ = std::move(bodies);
    plans_ = std::move(plans);
    solids_ = std::move(solids);
    driftsBefore_.clear(); // they may be numbered otherwise
    feet_.clear();
    sizes_.clear();
    shape_.clear();
    soles_.clear();
    parts_.clear();
    for (const Body& b : bodies_) {
        const auto alike = std::find_if(bodies_.begin(), bodies_.begin() + static_cast<std::ptrdiff_t>(shape_.size()), [&](const Body& o) {
            return b.skeleton != nullptr && o.skeleton != nullptr && o.feet == b.feet && sameSkins(o.skins, b.skins) && sameBones(*o.skeleton, *b.skeleton);
        });
        const auto at = static_cast<std::size_t>(alike - bodies_.begin());
        if (at < shape_.size()) {
            sizes_.push_back(sizes_[at]);
            shape_.push_back(shape_[at]);
            soles_.push_back(soles_[at]);
        } else {
            sizes_.push_back(b.skeleton != nullptr ? bodySize(*b.skeleton) : BodySize{});
            shape_.push_back(b.skeleton);
            soles_.push_back(b.skeleton != nullptr ? std::make_shared<const Soles>(solesOf(*b.skeleton, b.feet, b.skins)) : nullptr);
        }
        std::vector<std::string>& parts = parts_.emplace_back();
        for (const std::string& joint : b.feet) {
            std::string part = partName(joint);
            // Four legs named alike are still four legs.
            const auto same = std::count_if(parts.begin(), parts.end(), [&](const std::string& p) { return p.starts_with(part); });
            parts.push_back(same > 0 ? part + "_" + std::to_string(same + 1) : part);
        }
    }
    for (Body& b : bodies_) {
        b.skins.clear();
    }
    if (goesOn) {
        carryOn(before, plannedBefore, plantsBefore);
    } else {
        reset();
    }
}

void Recorder::carryOn(const Fingerprints& before, const Fingerprints& plannedBefore, const PlantField& plantsBefore) {
    const auto stays = [&](const Record& r) {
        if (r.origin == Origin::Authored && r.other != kNoName) {
            const auto was = plannedBefore.find(log_.name(r.other));
            const auto is = plannedThings_.find(log_.name(r.other));
            return is == plannedThings_.end() || (was != plannedBefore.end() && was->second == is->second); // no thing: another body
        }
        if (r.other == kNoName || r.with == With::Character || r.with == With::Object) {
            return true; // nothing, or another body: those are the same
        }
        const auto was = before.find(log_.name(r.other));
        const auto is = things_.find(log_.name(r.other));
        return was != before.end() && is != things_.end() && was->second == is->second;
    };
    std::vector<std::uint32_t> went;
    for (std::size_t i = 0; i < log_.records().size() && went.empty(); ++i) {
        if (!stays(log_.records()[i])) {
            went = log_.keepOnly(stays);
            ++generation_;
        }
    }
    const auto still = [&](std::uint32_t& record) {
        record = went.empty() ? record : went[record];
        return record != ContactLog::kForgotten;
    };
    for (BodyMemory& m : memory_) {
        for (FootMemory& f : m.feet) {
            if (f.recorded && !still(f.record)) {
                f = FootMemory{}; // it comes down on what is there now
            }
        }
        if (m.resting && !still(m.restingRecord)) {
            m.resting = false;
            m.anew = true;
        }
        // The plants are numbered afresh. One that has not changed is where it was, under its name and number.
        std::erase_if(m.plants, [&](Touching& t) {
            if (!still(t.record)) {
                return true;
            }
            const Plant& was = plantsBefore[t.what];
            const glm::vec2 at = xz(was.root);
            bool found = false;
            plants_.near(at, at, [&](std::uint32_t p) {
                const Plant& is = plants_[p];
                if (!found && is.instance == was.instance && is.root == was.root && plants_.kind(is).node == plantsBefore.kind(was).node) {
                    t.what = p;
                    found = true;
                }
            });
            if (!found) {
                log_.end(t.record, last_);
            }
            return !found;
        });
        std::sort(m.plants.begin(), m.plants.end(), [](const Touching& a, const Touching& b) { return a.what < b.what; });
        std::erase_if(m.bodies, [&](Touching& t) { return !still(t.record); });
    }
    for (PlanMemory& p : planned_) {
        if (p.open && !still(p.record)) {
            p = {};
        }
        if (p.open && p.plant >= 0) { // the plants are numbered afresh
            const Record& r = log_.records()[p.record];
            p.plant = plantAt(log_.name(r.other), r.instance, r.point);
        }
    }
}

void Recorder::reset() {
    ++generation_;
    log_.clear();
    memory_.assign(bodies_.size(), BodyMemory{});
    planned_.assign(plans_.size(), PlanMemory{});
    for (std::size_t i = 0; i < bodies_.size(); ++i) {
        memory_[i].feet.resize(bodies_[i].feet.size());
    }
    last_ = -1.0;
    driftsBefore_.clear();
}

void Recorder::floatTo(const std::vector<glm::vec3>& drifts) {
    drifts_ = drifts;
    solids_.floatTo(drifts_);
}

glm::vec3 Recorder::wentBy(std::uint32_t drift) const {
    return driftsBefore_.size() == drifts_.size() ? driftOf(drifts_, drift) - driftOf(driftsBefore_, drift) : glm::vec3(0.0f);
}

void Recorder::restore(const Snapshot& s) {
    ++generation_;
    log_ = s.log;
    memory_ = s.bodies;
    planned_ = s.plans;
    last_ = s.last;
    driftsBefore_ = s.drifts;
}

Recorder::Shape Recorder::shapeOf(std::size_t i, const glm::mat4& world) const {
    Shape out;
    out.facing = level(glm::vec3(world[2]));
    const float up = glm::length(glm::vec3(world[1]));
    const float across = std::min(glm::length(glm::vec3(world[0])), glm::length(glm::vec3(world[2])));
    const Body& b = bodies_[i];
    if (b.skeleton != nullptr) {
        out.base = glm::vec3(world * glm::vec4(0.0f, sizes_[i].floor, 0.0f, 1.0f));
        out.height = sizes_[i].height * up;
        out.radius = sizes_[i].radius * across;
        return out;
    }
    const glm::vec3 middle(world * glm::vec4(0.5f * (b.lo + b.hi), 1.0f));
    float lowest = std::numeric_limits<float>::max();
    float highest = std::numeric_limits<float>::lowest();
    for (int k = 0; k < 8; ++k) {
        const glm::vec4 corner((k & 1) != 0 ? b.hi.x : b.lo.x, (k & 2) != 0 ? b.hi.y : b.lo.y, (k & 4) != 0 ? b.hi.z : b.lo.z, 1.0f);
        const float y = (world * corner).y;
        lowest = std::min(lowest, y);
        highest = std::max(highest, y);
    }
    out.base = glm::vec3(middle.x, lowest, middle.z);
    out.height = highest - lowest;
    out.radius = 0.5f * std::min(b.hi.x - b.lo.x, b.hi.z - b.lo.z) * across;
    return out;
}

void Recorder::step(double now, std::span<const BodyStep> bodies, const GroundFn& ground, const SurfaceFn& surface) {
    if (now <= last_ || bodies.size() != bodies_.size()) {
        return;
    }
    const std::size_t n = bodies_.size();
    shapes_.resize(n);
    before_.resize(n);
    jumped_.assign(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        shapes_[i] = shapeOf(i, bodies[i].world);
        const BodyMemory& m = memory_[i];
        before_[i] = m.seen ? shapeOf(i, m.world) : shapes_[i];
        const float moved = glm::length(shapes_[i].base - before_[i].base);
        // Put somewhere else rather than travelling there: it brushed nothing on the way.
        if (moved > std::max(1.0f, 60.0f * static_cast<float>(now - last_))) {
            jumped_[i] = 1;
            before_[i] = shapes_[i];
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (!bodies[i].active) {
            leave(i, now);
            continue;
        }
        if (bodies_[i].skeleton != nullptr) {
            stepFeet(i, now, bodies[i], shapes_[i], ground);
        } else {
            stepThing(i, now, bodies[i], shapes_[i], ground);
        }
        stepPlants(i, now, before_[i], shapes_[i]);
        samplePath(i, now, shapes_[i], ground);
    }
    stepBodies(now, bodies);
    stepPlans(now, bodies, surface);
    for (std::size_t i = 0; i < n; ++i) {
        memory_[i].seen = bodies[i].active;
        memory_[i].world = bodies[i].world;
    }
    last_ = now;
    driftsBefore_ = drifts_;
}

void Recorder::leave(std::size_t i, double now) {
    BodyMemory& m = memory_[i];
    for (FootMemory& f : m.feet) {
        if (f.recorded) {
            log_.end(f.record, now);
        }
        f = FootMemory{};
    }
    for (const Touching& t : m.plants) {
        log_.end(t.record, now);
    }
    m.plants.clear();
    if (m.resting) {
        log_.end(m.restingRecord, now);
        m.resting = false;
    }
    m.sampled = false;
}

// ---- feet ------------------------------------------------------------------------------------

void Recorder::stepFeet(std::size_t i, double now, const BodyStep& in, const Shape& shape, const GroundFn& ground) {
    BodyMemory& m = memory_[i];
    const Playing& play = in.playing;
    if (bodies_[i].feet.empty() || play.clips == nullptr || play.clip >= play.clips->size()) {
        return;
    }
    const std::vector<FootTrack>& tracks =
        feet_.tracks(*shape_[i], *play.clips, play.clip, bodies_[i].feet, play.contacts, soles_[i].get());
    const double dt = m.seen ? now - last_ : 0.0;
    const float rate = std::abs(play.rate) > 1e-4f ? std::abs(play.rate) : 0.0f;
    // The instant, inside this step, that was `clipSeconds` of the clip ago.
    const auto ago = [&](float clipSeconds) {
        const double back = rate > 0.0f ? static_cast<double>(clipSeconds / rate) : 0.0;
        return within(now, dt, back);
    };
    for (std::size_t k = 0; k < tracks.size(); ++k) {
        const FootTrack& track = tracks[k];
        FootMemory& foot = m.feet[k];
        const FootSpan* in_ = nullptr;
        float elapsed = 0.0f;
        float since = std::numeric_limits<float>::max(); // since the nearest span before this ended
        for (const FootSpan& s : track.spans) {
            const scene::ContactSpan& span = s.span;
            const float length = std::max(span.clipLength, 1e-6f);
            const bool inside = track.always || (span.wraps() ? (play.time >= span.start || play.time <= span.end)
                                                              : (play.time >= span.start && play.time <= span.end));
            if (inside) {
                in_ = &s;
                elapsed = play.time >= span.start ? play.time - span.start : play.time - span.start + length;
                break;
            }
            since = std::min(since, play.time >= span.end ? play.time - span.end : play.time - span.end + length);
        }
        if (in_ == nullptr) {
            if (foot.recorded) {
                log_.end(foot.record, ago(since));
            }
            foot = FootMemory{};
            continue;
        }
        if (!play.settled) {
            foot.waits = true;
            foot.printed = false;
        }
        if (foot.down) {
            layPrint(i, now, in, foot, *in_, elapsed, shape, ground);
            continue;
        }
        foot.down = true;
        const double at = track.always ? now : ago(elapsed);
        const float part = dt > 0.0 && jumped_[i] == 0 ? static_cast<float>((at - last_) / dt) : 1.0f;
        const glm::vec3 here(in.world * glm::vec4(in_->joint, 1.0f));
        const glm::vec3 was = m.seen ? glm::vec3(m.world * glm::vec4(in_->joint, 1.0f)) : here;
        const glm::vec3 sole = glm::mix(was, here, part);
        // From the knee: a kerb or a step above the sole is ground, the underside of a table is not reached.
        const float knee = 0.3f * shape.height;
        // Ground that floats is told as it is at the end of the step; the foot came down within it.
        const auto then = [&](Ground under) {
            under.point -= (1.0f - part) * wentBy(under.drift);
            return under;
        };
        const Ground g = then(ground(sole + glm::vec3(0.0f, knee, 0.0f), knee + 0.5f * shape.height));
        Record r;
        r.begin = at;
        r.entity = log_.intern(bodies_[i].name);
        r.part = log_.intern(parts_[i][k]);
        r.direction = shape.facing;
        r.size = shape.height;
        r.kind = Kind::Foot;
        if (!g.found) { // the clip takes a step and nothing is under it
            r.point = sole;
            r.gap = 0.5f * shape.height; // as far as was looked
            r.state = State::NearMiss;
            r.reason = Reason::NoGround;
            foot.record = log_.begin(r);
            foot.recorded = true;
            continue;
        }
        r.other = log_.intern(g.node);
        r.surface = log_.intern(g.surface);
        r.instance = g.instance;
        r.point = g.point;
        r.normal = g.normal;
        r.with = g.water ? With::Water : With::Ground;
        r.gap = sole.y - g.point.y;
        // Whatever answers it starts under the middle of the sole. Its height was told from under the joint, as the clip has it.
        const glm::vec3 middle(in.world * glm::vec4(in_->middle(0.0f), 1.0f));
        const glm::vec3 middleWas = m.seen ? glm::vec3(m.world * glm::vec4(in_->middle(0.0f), 1.0f)) : middle;
        const glm::vec3 spot = glm::mix(middleWas, middle, part);
        if (const Ground s = then(ground(spot + glm::vec3(0.0f, knee, 0.0f), knee + 0.5f * shape.height));
            s.found && std::abs(s.point.y - g.point.y) < 0.1f * shape.height) {
            r.point = s.point;
            r.normal = s.normal;
            r.other = log_.intern(s.node);
            r.surface = log_.intern(s.surface);
            r.instance = s.instance;
            r.with = s.water ? With::Water : With::Ground;
        }
        const glm::vec3 falling = glm::mat3(in.world) * in_->falling * rate;
        r.speed = track.always ? 0.0f : std::max(0.0f, -glm::dot(falling, g.normal));
        r.intensity = track.always ? 0.05f : impactIntensity(r.speed, shape.height);
        // A clip knows nothing of slopes: a foot a few centimetres off uneven ground is standing on it.
        const float close = std::max(0.02f, 0.05f * shape.height);
        if (r.gap > close && !in.feetPlanted) {
            r.state = State::NearMiss;
            r.reason = Reason::AboveGround;
        } else if (r.gap > knee) {
            r.state = State::NearMiss; // further than the leg can be moved
            r.reason = Reason::LegAtFullReach;
        }
        foot.record = log_.begin(r);
        foot.recorded = true;
        layPrint(i, now, in, foot, *in_, elapsed, shape, ground);
    }
}

void Recorder::layPrint(std::size_t i, double now, const BodyStep& in, FootMemory& foot, const FootSpan& span, float elapsed,
                        const Shape& shape, const GroundFn& ground) {
    if (foot.printed || !foot.recorded || !in.playing.settled || elapsed < span.flatFrom) {
        return;
    }
    const Record& r = log_.records()[foot.record];
    // The instant all of it was down, or if it was half another clip's until then, that ended: between two steps, either way.
    const BodyMemory& m = memory_[i];
    const float rate = std::max(std::abs(in.playing.rate), 1e-4f);
    const double dt = m.seen ? now - last_ : 0.0;
    const double since = in.playing.settledAt >= 0.0 ? within(now, dt, now - in.playing.settledAt) : now;
    const float after = foot.waits ? std::max(span.flatFrom, elapsed - static_cast<float>(now - since) * rate) : span.flatFrom;
    foot.waits = false;
    foot.printed = true;
    if (r.state != State::Touched || r.with != With::Ground || after > span.flatTo) {
        return; // it leaves none
    }
    Print p;
    p.at = std::max(within(now, dt, static_cast<double>((elapsed - after) / rate)), r.begin);
    const float part = dt > 0.0 && jumped_[i] == 0 ? static_cast<float>((p.at - last_) / dt) : 1.0f;
    const glm::vec4 middle(span.middle(after), 1.0f);
    const glm::vec3 here(in.world * middle);
    const glm::vec3 sole = glm::mix(m.seen ? glm::vec3(m.world * middle) : here, here, part);
    const float across = std::min(glm::length(glm::vec3(in.world[0])), glm::length(glm::vec3(in.world[2])));
    p.size = span.size * across;
    if (foot.any && glm::length(xz(sole - foot.last)) < 0.15f * std::max(p.size.x, 0.15f * shape.height)) {
        return; // it stands where it stood
    }
    // The ground it is known to be on, as far as the sole reaches; what is under its middle, where that is the same height.
    const glm::vec3 from = sole - r.point;
    p.point = {sole.x, r.point.y - (from.x * r.normal.x + from.z * r.normal.z) / std::max(r.normal.y, 0.1f), sole.z};
    p.normal = r.normal;
    const float knee = 0.3f * shape.height;
    if (const Ground g = ground(p.point + glm::vec3(0.0f, knee, 0.0f), 2.0f * knee); g.found && !g.water && std::abs(g.point.y - p.point.y) < 0.1f * shape.height) {
        p.point = g.point - (1.0f - part) * wentBy(g.drift);
        p.normal = g.normal;
    }
    p.record = foot.record;
    p.direction = level(glm::mat3(in.world) * span.toes);
    foot.last = sole;
    foot.any = true;
    log_.print(p);
}

// ---- plants ----------------------------------------------------------------------------------

void Recorder::measure(std::size_t i, const BodyStep& in, std::span<const glm::vec3> joints,
                       std::span<const std::uint8_t> straight, std::vector<DrawnFoot>& out) {
    const Playing& play = in.playing;
    if (play.clips == nullptr || play.clip >= play.clips->size()) {
        return;
    }
    const std::vector<FootTrack>& tracks =
        feet_.tracks(*shape_[i], *play.clips, play.clip, bodies_[i].feet, play.contacts, soles_[i].get());
    const float up = glm::length(glm::vec3(in.world[1]));
    for (std::size_t k = 0; k < tracks.size() && k < joints.size(); ++k) {
        const FootMemory& foot = memory_[i].feet[k];
        if (!foot.recorded) {
            continue;
        }
        // The ground it was put on, as a plane: a planted foot goes nowhere, and the ground is dear to ask.
        const Record& r = log_.records()[foot.record];
        if (r.reason == Reason::NoGround || r.normal.y < 0.1f) {
            continue;
        }
        const glm::vec3 from = joints[k] - r.point;
        const float under = r.point.y - (from.x * r.normal.x + from.z * r.normal.z) / r.normal.y;
        const float gap = joints[k].y - tracks[k].ankle * up - under;
        out.resize(std::max<std::size_t>(out.size(), log_.records().size()));
        DrawnFoot& drawn = out[foot.record];
        if (!drawn.measured || std::abs(gap) < std::abs(drawn.gap)) {
            drawn = {true, gap, k < straight.size() && straight[k] != 0};
        }
    }
}

void Recorder::stepPlants(std::size_t i, double now, const Shape& from, const Shape& to) {
    BodyMemory& m = memory_[i];
    if (plants_.empty()) {
        return;
    }
    if (m.seen && jumped_[i] == 0 && from.base == to.base && !plants_.floats()) {
        return; // it has not moved, and neither have they
    }
    const double dt = m.seen ? now - last_ : 0.0;
    touching_.clear();
    const glm::vec2 pad(to.radius);
    plants_.near(glm::min(xz(from.base), xz(to.base)) - pad, glm::max(xz(from.base), xz(to.base)) + pad, [&](std::uint32_t p) {
        const Plant& plant = plants_[p];
        // Beside a plant that floats the body goes the way it goes from where that is.
        const std::uint32_t floats = plants_.kind(plant).floats.drift;
        const glm::vec3 drift = driftOf(drifts_, floats);
        const glm::vec3 came = from.base - (drift - wentBy(floats));
        const glm::vec3 is = to.base - drift;
        const glm::vec2 a = xz(came);
        const glm::vec2 b = xz(is);
        const float speed = dt > 0.0 ? glm::length(is - came) / static_cast<float>(dt) : 0.0f;
        const float reach = to.radius + plant.radius;
        const glm::vec2 c = xz(plant.root);
        const float bottom = std::min(came.y, is.y);
        if (distanceToSegment(a, b, c) > reach || bottom > plant.root.y + plant.height ||
            std::max(came.y, is.y) + to.height < plant.root.y) {
            return;
        }
        const auto known = std::lower_bound(m.plants.begin(), m.plants.end(), p,
                                            [](const Touching& t, std::uint32_t v) { return t.what < v; });
        const bool still = glm::length(b - c) <= reach;
        if (known != m.plants.end() && known->what == p) {
            if (still) {
                touching_.push_back(*known);
            }
            return;
        }
        const float part = entersAt(a, b, c, reach);
        Record r;
        r.begin = within(now, dt, dt * static_cast<double>(1.0f - part));
        r.entity = log_.intern(bodies_[i].name);
        r.part = log_.intern("body");
        r.other = log_.intern(plants_.kind(plant).node);
        r.surface = log_.intern(plants_.kind(plant).surface);
        r.instance = plant.instance;
        const glm::vec2 at = glm::mix(a, b, part);
        const glm::vec2 away = glm::length(at - c) > 1e-5f ? glm::normalize(at - c) : glm::vec2(0.0f, 1.0f);
        r.point = glm::vec3(c.x + away.x * plant.radius, std::clamp(is.y + 0.5f * to.height, plant.root.y, plant.root.y + plant.height),
                            c.y + away.y * plant.radius) +
                  drift - (1.0f - part) * wentBy(floats);
        r.normal = glm::vec3(away.x, 0.0f, away.y);
        r.direction = speed > 1e-3f ? level(is - came) : to.facing;
        r.kind = Kind::Body;
        r.with = With::Plant;
        r.speed = speed;
        r.intensity = std::clamp(speed / 3.0f, 0.05f, 1.0f);
        r.gap = 0.0f;
        const std::uint32_t record = log_.begin(r);
        if (still) {
            touching_.push_back({p, record});
        } else {
            log_.end(record, now); // through it and past it inside one step
        }
    });
    for (const Touching& t : m.plants) {
        if (!std::binary_search(touching_.begin(), touching_.end(), t,
                                [](const Touching& x, const Touching& y) { return x.what < y.what; })) {
            log_.end(t.record, now);
        }
    }
    m.plants.assign(touching_.begin(), touching_.end());
}

// ---- bodies against each other ----------------------------------------------------------------

void Recorder::stepBodies(double now, std::span<const BodyStep> bodies) {
    const double dt = last_ >= 0.0 ? now - last_ : 0.0;
    for (std::size_t i = 0; i < bodies_.size(); ++i) {
        BodyMemory& m = memory_[i];
        touching_.clear();
        for (std::size_t j = i + 1; bodies[i].active && j < bodies_.size(); ++j) {
            if (!bodies[j].active) {
                continue;
            }
            const Shape& a = shapes_[i];
            const Shape& b = shapes_[j];
            const float reach = a.radius + b.radius;
            const glm::vec2 apart = xz(a.base) - xz(b.base);
            if (std::abs(apart.x) > reach || std::abs(apart.y) > reach || glm::length(apart) > reach ||
                a.base.y > b.base.y + b.height || b.base.y > a.base.y + a.height) {
                continue;
            }
            const auto what = static_cast<std::uint32_t>(j);
            const auto known = std::find_if(m.bodies.begin(), m.bodies.end(), [&](const Touching& t) { return t.what == what; });
            if (known != m.bodies.end()) {
                touching_.push_back(*known);
                continue;
            }
            const glm::vec3 closing = (a.base - before_[i].base) - (b.base - before_[j].base);
            // In the other's frame, this one travels a straight line through the step.
            const glm::vec2 to = apart;
            const glm::vec2 from = to - xz(closing);
            const float part = dt > 0.0 && memory_[i].seen && memory_[j].seen ? entersAt(from, to, glm::vec2(0.0f), reach) : 1.0f;
            Record r;
            r.begin = within(now, dt, dt * static_cast<double>(1.0f - part));
            r.entity = log_.intern(bodies_[i].name);
            r.part = log_.intern("body");
            r.other = log_.intern(bodies_[j].name);
            const glm::vec2 away = glm::length(apart) > 1e-5f ? glm::normalize(apart) : glm::vec2(0.0f, 1.0f);
            const float middle = 0.5f * (std::max(a.base.y, b.base.y) + std::min(a.base.y + a.height, b.base.y + b.height));
            r.point = glm::vec3(b.base.x + away.x * b.radius, middle, b.base.z + away.y * b.radius);
            r.normal = glm::vec3(away.x, 0.0f, away.y);
            r.direction = glm::length(xz(closing)) > 1e-5f ? level(closing) : a.facing;
            r.kind = Kind::Body;
            r.with = bodies_[j].skeleton != nullptr ? With::Character : With::Object;
            r.speed = dt > 0.0 ? std::max(0.0f, -glm::dot(xz(closing), away)) / static_cast<float>(dt) : 0.0f;
            r.intensity = std::clamp(r.speed / 3.0f, 0.05f, 1.0f);
            touching_.push_back({what, log_.begin(r)});
        }
        for (const Touching& t : m.bodies) {
            if (std::none_of(touching_.begin(), touching_.end(), [&](const Touching& x) { return x.what == t.what; })) {
                log_.end(t.record, now);
            }
        }
        m.bodies.assign(touching_.begin(), touching_.end());
    }
}

// ---- things coming to rest --------------------------------------------------------------------

void Recorder::stepThing(std::size_t i, double now, const BodyStep& in, const Shape& shape, const GroundFn& ground) {
    BodyMemory& m = memory_[i];
    if (m.seen && !m.anew && jumped_[i] == 0 && m.world == in.world && !solids_.floats()) {
        return;
    }
    m.anew = false;
    const float size = std::max(shape.height, 2.0f * shape.radius);
    const float touch = std::clamp(0.01f * size, 0.01f, 0.08f);
    const float up = 0.3f * shape.height;
    // Under the middle and under four points of its footprint: a craft stands on the highest ground beneath it.
    Ground best;
    float gap = std::numeric_limits<float>::max();
    constexpr std::array<glm::vec2, 5> kAt{{{0.0f, 0.0f}, {0.7f, 0.0f}, {-0.7f, 0.0f}, {0.0f, 0.7f}, {0.0f, -0.7f}}};
    for (const glm::vec2& at : kAt) {
        const glm::vec3 from = shape.base + glm::vec3(at.x * shape.radius, up, at.y * shape.radius);
        // The rim matters only as it comes to touch, and asking about ground that is out of reach is cheap.
        const Ground g = ground(from, up + (at == kAt.front() ? size : 0.1f * size));
        if (g.found && shape.base.y - g.point.y < gap) {
            gap = shape.base.y - g.point.y;
            best = g;
        }
        if (!g.found && at == kAt.front()) {
            break; // nothing under its middle within its own size: it is in the air, or hangs over an edge
        }
    }
    const double dt = m.seen && jumped_[i] == 0 ? now - last_ : 0.0;
    const bool touching = best.found && gap <= (m.resting ? 3.0f * touch : touch);
    if (in.flight != nullptr) {
        stepFlight(i, now, in, shape, ground, touching);
        m.gap = gap;
        return;
    }
    if (touching && !m.resting) {
        const bool fell = dt > 0.0 && m.gap > gap;
        // Where in the step it came within reach of the ground.
        const float part = fell && m.gap > touch && m.gap < 1.0e6f ? std::clamp((m.gap - touch) / (m.gap - gap), 0.0f, 1.0f) : 1.0f;
        Record r;
        r.begin = within(now, dt, dt * static_cast<double>(1.0f - part));
        r.entity = log_.intern(bodies_[i].name);
        r.part = log_.intern("base");
        r.other = log_.intern(best.node);
        r.surface = log_.intern(best.surface);
        r.instance = best.instance;
        const glm::vec3 went = wentBy(best.drift);
        r.point = best.point - (1.0f - part) * went;
        r.normal = best.normal;
        r.direction = shape.facing;
        r.size = 2.0f * shape.radius;
        r.kind = fell ? Kind::Landing : Kind::Object;
        r.with = best.water ? With::Water : With::Ground;
        r.gap = gap;
        r.speed = fell ? std::max(0.0f, before_[i].base.y - shape.base.y + went.y) / static_cast<float>(dt) : 0.0f;
        r.intensity = impactIntensity(r.speed, shape.height);
        m.restingRecord = log_.begin(r);
        m.resting = true;
    } else if (!touching && m.resting) {
        log_.end(m.restingRecord, now);
        m.resting = false;
    }
    m.gap = gap;
}

// What was let go comes down when its way says so: it can be down and up again between two steps.
void Recorder::stepFlight(std::size_t i, double now, const BodyStep& in, const Shape& shape, const GroundFn& ground, bool onGround) {
    BodyMemory& m = memory_[i];
    const bool goesOn = m.seen && jumped_[i] == 0;
    const auto end = [&](double at) {
        if (m.resting) {
            log_.end(m.restingRecord, at);
            m.resting = false;
        }
    };
    bool down = false;
    for (const Flight::Landing& l : in.flight->landings()) {
        const double began = in.letGo + l.at;
        const double left = in.letGo + l.left;
        if (began > now) {
            break;
        }
        down = left > now;
        // Seen for the first time while it lies there, it has not landed: it is there.
        if ((goesOn ? began > last_ : down) && !m.resting) {
            const Ground on = ground(l.point + glm::vec3(0.0f, 0.03f, 0.0f), l.water ? 100.0f : 0.06f);
            Record r;
            r.begin = goesOn ? began : now;
            r.entity = log_.intern(bodies_[i].name);
            r.part = log_.intern("base");
            r.other = log_.intern(on.found ? on.node : std::string_view("ground"));
            // The bottom of a pool answers as water too, to feet that wade: this is on it, and made its splash on the way.
            r.surface = l.water ? log_.intern("water") : on.found && !on.water ? log_.intern(on.surface) : log_.intern("ground");
            r.instance = on.instance;
            r.point = l.point;
            r.normal = l.normal;
            r.direction = shape.facing;
            r.size = 2.0f * shape.radius;
            r.kind = goesOn ? Kind::Landing : Kind::Object;
            r.with = l.water ? With::Water : With::Ground;
            r.speed = goesOn ? l.speed : 0.0f;
            r.intensity = impactIntensity(r.speed, shape.height);
            m.restingRecord = log_.begin(r);
            m.resting = true;
        }
        if (!down && left > last_) {
            end(left);
        }
    }
    if (!down && !onGround) {
        end(now); // thrown up from where it lay
    }
}

void Recorder::present(std::vector<Present>& out) const {
    out.clear();
    for (std::size_t i = 0; i < bodies_.size(); ++i) {
        const BodyMemory& m = memory_[i];
        if (!m.seen || !m.sampled) {
            continue;
        }
        const Shape s = shapeOf(i, m.world);
        const glm::vec3 since = s.base - m.lastSample;
        Present p;
        p.base = s.base;
        // Setting off grows over the first quarter of a metre, and stopping changes nothing, so no plant snaps over.
        const float gone = glm::length(xz(since));
        p.along = m.went ? 1.0f : glm::smoothstep(0.0f, kSampleEvery, gone);
        p.direction = gone > 0.1f * kSampleEvery || !m.went ? (gone > 1e-4f ? level(since) : s.facing) : m.way;
        p.radius = s.radius;
        p.above = m.above + since.y;
        out.push_back(p);
    }
}

void Recorder::samplePath(std::size_t i, double now, const Shape& shape, const GroundFn& ground) {
    BodyMemory& m = memory_[i];
    if (m.sampled && glm::length(shape.base - m.lastSample) < kSampleEvery) {
        return;
    }
    PathSample s;
    s.at = now;
    s.entity = log_.intern(bodies_[i].name);
    s.position = shape.base;
    s.went = m.sampled && glm::length(xz(shape.base - m.lastSample)) > 0.25f * kSampleEvery;
    s.direction = s.went ? level(shape.base - m.lastSample) : shape.facing;
    s.radius = shape.radius;
    s.height = shape.height;
    constexpr float kFar = 1.0e6f;
    const float knee = 0.3f * shape.height;
    const Ground g = ground(shape.base + glm::vec3(0.0f, knee, 0.0f), knee + 1.0f);
    if (bodies_[i].skeleton == nullptr) {
        s.above = std::min(m.gap, kFar);
    } else {
        s.above = g.found ? shape.base.y - g.point.y : kFar;
    }
    if (g.found) {
        s.normal = g.normal;
        s.surface = g.water ? kNoName : log_.intern(g.surface);
        s.on = log_.intern(g.node);
    }
    m.above = s.above;
    m.went = s.went;
    m.way = s.direction;
    log_.path(s);
    m.lastSample = shape.base;
    m.sampled = true;
}

} // namespace avgen::contact
