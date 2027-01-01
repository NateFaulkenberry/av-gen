// BOLT (Effect Library Wave 3): the seeded fractal path generator and the four types drawn from it.
//
// The generator's contract: the same key is the same path bit for bit (however often, in whatever
// order, cached or not); a lower depth is a prefix of a higher one; the main channel's ends are hit
// exactly; the vertex cap and the branch bounds hold for every parameter; and the four types report
// their budgets -- ribbon vertices and strips, LIGHTMOD's 16 lights, FXL's exclusive vein block --
// as Dropped or Partial with a reason. The play = scrub proof on a whole engine is at the end.

#include "app/engine.hpp"
#include "core/time.hpp"
#include "world/effects/bolt_path.hpp"
#include "world/effects/effect_instance.hpp"
#include "world/effects/effect_registry.hpp"
#include "world/effects/effect_stack.hpp"
#include "world/effects/effect_trigger.hpp"
#include "world/effects/entity_fx.hpp"
#include "world/effects/history_bank.hpp"
#include "world/effects/ribbon_frame.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace avgen;

namespace {

bool sameBytes(const world::BoltPath& a, const world::BoltPath& b) {
    return a.vertices.size() == b.vertices.size() && a.paths.size() == b.paths.size() &&
           std::memcmp(a.vertices.data(), b.vertices.data(), a.vertices.size() * sizeof(world::BoltVertex)) == 0 &&
           std::memcmp(a.paths.data(), b.paths.data(), a.paths.size() * sizeof(world::BoltBranch)) == 0;
}

world::BoltParams busy() {
    world::BoltParams p;
    p.depth = 8;
    p.jaggedness = 0.3f;
    p.branchProbability = 1.0f;
    p.branchDecay = 0.7f;
    p.generations = 3;
    return p;
}

} // namespace

TEST_CASE("a bolt is a pure function of its key: the same key is the same path, bit for bit", "[bolt]") {
    const world::BoltParams p = busy();
    world::BoltPath a;
    world::BoltPath b;
    world::generateBolt(p, 1234, 7, a);
    // Ask for others in between, and ask again: nothing carries over from one call to the next.
    world::BoltPath other;
    world::generateBolt(p, 99, 3, other);
    world::generateBolt(p, 1234, 8, other);
    world::generateBolt(p, 1234, 7, b);
    REQUIRE(a.vertices.size() > 100);
    CHECK(sameBytes(a, b));

    // Through the cache: a miss, a hit and a miss after eviction all give the same bytes.
    world::BoltCache cache;
    const world::BoltPath& first = cache.get(p, 1234, 7);
    CHECK(sameBytes(first, a));
    CHECK(cache.misses() == 1);
    CHECK(sameBytes(cache.get(p, 1234, 7), a));
    CHECK(cache.hits() == 1);
    for (std::uint32_t i = 0; i < world::BoltCache::kCapacity + 5; ++i) {
        static_cast<void>(cache.get(p, 1234, 1000 + i)); // evicts the first entry
    }
    CHECK(sameBytes(cache.get(p, 1234, 7), a));

    // A different seed, index or parameter is a different bolt.
    world::BoltPath c;
    world::generateBolt(p, 1235, 7, c);
    CHECK_FALSE(sameBytes(a, c));
    world::generateBolt(p, 1234, 6, c);
    CHECK_FALSE(sameBytes(a, c));
    world::BoltParams q = p;
    q.jaggedness = 0.31f;
    world::generateBolt(q, 1234, 7, c);
    CHECK_FALSE(sameBytes(a, c));
    // ...and the cache keeps two parameter sets apart even for the same (seed, index).
    CHECK(sameBytes(cache.get(q, 1234, 7), c));
    CHECK(sameBytes(cache.get(p, 1234, 7), a));
}

TEST_CASE("a bolt's main channel starts and ends exactly on its endpoints", "[bolt]") {
    for (std::uint32_t index = 0; index < 20; ++index) {
        world::BoltPath path;
        world::generateBolt(busy(), 42, index, path);
        const std::span<const world::BoltVertex> main = path.path(0);
        CHECK(main.front().position == glm::vec3(0.0f, 0.0f, 0.0f));
        CHECK(main.back().position == glm::vec3(0.0f, 0.0f, 1.0f));
        // Placed, bit for bit on the world endpoints, whatever the chord's direction.
        world::BoltPlacement placement;
        placement.start = glm::vec3(3.25f, 90.5f, -7.0f);
        placement.end = glm::vec3(-11.0f + static_cast<float>(index), 0.125f, 40.0f);
        placement.bow = glm::vec3(0.0f, -4.0f, 0.0f);
        CHECK(placement.place(main.front().position) == placement.start);
        CHECK(placement.place(main.back().position) == placement.end);
        // Every branch starts ON the channel it leaves.
        for (std::size_t i = 1; i < path.paths.size(); ++i) {
            const world::BoltBranch& br = path.paths[i];
            CHECK(path.vertices[br.first].position == path.vertices[br.root].position);
        }
    }
}

TEST_CASE("a bolt never exceeds its vertex cap, and its branches stay inside their bounds", "[bolt]") {
    std::size_t most = 0;
    std::size_t mostBranches = 0;
    for (int depth = 1; depth <= world::kBoltMaxDepth; ++depth) {
        for (int gens = 0; gens <= 3; ++gens) {
            for (const float prob : {0.0f, 0.3f, 1.0f}) {
                for (const std::uint32_t cap : {world::kBoltMaxVertices, 300u, 40u}) {
                    world::BoltParams p;
                    p.depth = depth;
                    p.generations = gens;
                    p.branchProbability = prob;
                    p.branchDecay = 0.9f;
                    p.jaggedness = 0.4f;
                    p.maxVertices = cap;
                    for (std::uint64_t seed = 1; seed <= 6; ++seed) {
                        world::BoltPath path;
                        world::generateBolt(p, seed, 3, path);
                        INFO("depth " << depth << " generations " << gens << " p " << prob << " cap " << cap);
                        const std::uint32_t mainCount = (1u << depth) + 1u;
                        REQUIRE(path.paths.size() >= 1);
                        CHECK(path.paths[0].count == mainCount); // the channel always fits
                        CHECK(path.vertices.size() <= std::max<std::size_t>(cap, mainCount));
                        CHECK(path.vertices.size() <= world::kBoltMaxVertices);
                        CHECK(path.paths.size() - 1 <= world::kBoltMaxBranches);
                        if (prob == 0.0f || gens == 0) {
                            CHECK(path.paths.size() == 1);
                        }
                        std::size_t total = 0;
                        for (const world::BoltBranch& br : path.paths) {
                            CHECK(static_cast<int>(br.generation) <= gens);
                            total += br.count;
                        }
                        CHECK(total == path.vertices.size());
                        most = std::max(most, path.vertices.size());
                        mostBranches = std::max(mostBranches, path.paths.size() - 1);
                    }
                }
            }
        }
    }
    // The control: the bounds are reached, so the checks above are about real limits.
    CHECK(most > world::kBoltMaxVertices * 3 / 4);
    CHECK(mostBranches >= 8);
}

namespace {

// The shape rules a bolt must obey to read as lightning rather than a random-walk scribble. Every
// path (the channel and every branch) advances along its own start -> end chord at every vertex, and
// no two consecutive segments turn by more than `maxTurnDegrees`. Returns the first violation.
// A shape between two others may lean 42 degrees rather than 37, to keep its size (ADR-3462).
constexpr float kMaxTurnDegrees = 75.0f;
constexpr float kMaxBlendTurnDegrees = 84.5f;

std::string shapeViolation(const world::BoltPath& path, float maxTurnDegrees = kMaxTurnDegrees) {
    const float cosCap = std::cos(glm::radians(maxTurnDegrees));
    for (std::size_t i = 0; i < path.paths.size(); ++i) {
        const std::span<const world::BoltVertex> vs = path.path(i);
        const glm::vec3 chord = vs.back().position - vs.front().position;
        const float len2 = glm::dot(chord, chord);
        if (len2 <= 0.0f) {
            return "path " + std::to_string(i) + " has no chord";
        }
        float last = -1.0f;
        for (std::size_t k = 0; k < vs.size(); ++k) {
            const float u = glm::dot(vs[k].position - vs.front().position, chord) / len2;
            if (k > 0 && !(u > last)) {
                return "path " + std::to_string(i) + " vertex " + std::to_string(k) + " goes back along its chord (" +
                       std::to_string(last) + " -> " + std::to_string(u) + ")";
            }
            last = u;
        }
        for (std::size_t k = 1; k + 1 < vs.size(); ++k) {
            const glm::vec3 a = glm::normalize(vs[k].position - vs[k - 1].position);
            const glm::vec3 b = glm::normalize(vs[k + 1].position - vs[k].position);
            if (glm::dot(a, b) < cosCap) {
                return "path " + std::to_string(i) + " turns " +
                       std::to_string(glm::degrees(std::acos(std::clamp(glm::dot(a, b), -1.0f, 1.0f)))) +
                       " degrees at vertex " + std::to_string(k);
            }
        }
    }
    return {};
}

} // namespace

TEST_CASE("a bolt always advances towards its end and never turns sharply (no backtracking or loops)",
          "[bolt]") {
    std::size_t checked = 0;
    for (int depth = 2; depth <= 8; ++depth) {
        for (const float jag : {0.1f, 0.26f, 0.5f, 1.0f}) {
            world::BoltParams p;
            p.depth = depth;
            p.jaggedness = jag;
            p.branchProbability = 0.8f;
            p.branchDecay = 0.6f;
            p.generations = 2;
            for (std::uint64_t seed = 1; seed <= 40; ++seed) {
                world::BoltPath path;
                world::generateBolt(p, seed, static_cast<std::uint32_t>(seed * 7), path);
                const std::string bad = shapeViolation(path);
                INFO("depth " << depth << " jaggedness " << jag << " seed " << seed << ": " << bad);
                CHECK(bad.empty());
                checked += path.paths.size();
            }
        }
    }
    // An Arc's cross-fade between two shapes obeys the same rules, with its own limit, at every instant of the blend.
    world::BoltParams arc;
    arc.depth = 6;
    arc.jaggedness = 0.3f;
    arc.branchProbability = 0.3f;
    arc.generations = 1;
    for (std::uint32_t k = 0; k < 20; ++k) {
        world::BoltPath a;
        world::BoltPath b;
        world::BoltPath out;
        world::generateBolt(arc, 11, k, a);
        world::generateBolt(arc, 11, k + 1, b);
        for (const float f : {0.25f, 0.5f, 0.75f}) {
            world::blendBolts(a, b, f, out);
            const std::string bad = shapeViolation(out, kMaxBlendTurnDegrees);
            INFO("arc step " << k << " blend " << f << ": " << bad);
            CHECK(bad.empty());
        }
    }
    CHECK(checked > 1000); // the control: many paths, branches included
}

namespace {

double turnDegrees(const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
    const float cosine = glm::dot(glm::normalize(b - a), glm::normalize(c - b));
    return static_cast<double>(glm::degrees(std::acos(std::clamp(cosine, -1.0f, 1.0f))));
}

// How crooked the main channels of 60 bolts are, looked at every `stride`-th vertex.
struct Crookedness {
    double meanTurn = 0.0;    // degrees per joint
    double straight = 0.0;    // the share of joints that turn less than 3 degrees
    std::size_t longestRun = 0; // the most segments in a row with no joint over 3 degrees
};
Crookedness crookedness(float jaggedness, std::size_t stride) {
    Crookedness c;
    std::size_t joints = 0;
    for (std::uint32_t seed = 1; seed <= 60; ++seed) {
        world::BoltParams p;
        p.depth = 7;
        p.jaggedness = jaggedness;
        world::BoltPath path;
        world::generateBolt(p, seed, seed * 13u, path);
        const std::span<const world::BoltVertex> m = path.path(0);
        std::size_t run = 1;
        for (std::size_t k = stride; k + stride < m.size(); k += stride) {
            const double t = turnDegrees(m[k - stride].position, m[k].position, m[k + stride].position);
            c.meanTurn += t;
            ++joints;
            c.straight += t < 3.0 ? 1.0 : 0.0;
            run = t < 3.0 ? run + 1 : 1;
            c.longestRun = std::max(c.longestRun, run);
        }
    }
    c.meanTurn /= static_cast<double>(joints);
    c.straight /= static_cast<double>(joints);
    return c;
}

} // namespace

// ADR-3462. What made a strike look drawn with a ruler: a coarse refinement leaned a stretch as far as the
// limit allowed, and a stretch at the limit can only be refined into a straight line. At the Storm Strike's
// own jaggedness 81 joints in 100 did not turn at all, and a more jagged bolt was a straighter one.
TEST_CASE("a bolt is crooked at every scale, and a more jagged one is never straighter", "[bolt][adr3462]") {
    for (const float jag : {0.1f, 0.26f, 0.38f, 0.6f}) {
        for (const std::size_t stride : {1u, 2u, 4u, 8u, 16u}) {
            const Crookedness c = crookedness(jag, stride);
            INFO("jaggedness " << jag << ", every " << stride << ": mean turn " << c.meanTurn << " degrees, straight "
                               << c.straight << ", longest straight run " << c.longestRun);
            CHECK(c.straight < 0.08);
            CHECK(c.longestRun <= 6);
            CHECK(c.meanTurn > (jag < 0.2f ? 7.0 : 16.0));
            CHECK(c.meanTurn < 40.0);
        }
    }
    CHECK(crookedness(0.26f, 1).meanTurn > crookedness(0.1f, 1).meanTurn);
    CHECK(crookedness(0.5f, 1).meanTurn > 0.95 * crookedness(0.26f, 1).meanTurn);
}

TEST_CASE("one channel dominates a bolt: branches are thin, dim and end in nothing", "[bolt][adr3462]") {
    world::BoltParams p;
    p.depth = 7;
    p.jaggedness = 0.26f;
    p.branchProbability = 0.6f;
    p.generations = 3;
    std::size_t branches = 0;
    std::size_t twigs = 0;
    for (std::uint32_t seed = 1; seed <= 30; ++seed) {
        world::BoltPath path;
        world::generateBolt(p, seed, seed, path);
        float narrow = 1e9f;
        float wide = 0.0f;
        for (const world::BoltVertex& v : path.path(0)) {
            narrow = std::min(narrow, v.width);
            wide = std::max(wide, v.width);
        }
        CHECK(wide > narrow * 1.25f); // the channel swells and thins
        CHECK(narrow > 0.5f);
        for (std::size_t i = 1; i < path.paths.size(); ++i) {
            const std::span<const world::BoltVertex> b = path.path(i);
            ++branches;
            twigs += glm::length(b.back().position - b.front().position) < 0.1f ? 1u : 0u;
            CHECK(b.front().width < 0.65f);
            CHECK(b.front().intensity < 0.75f);
            CHECK(b.back().width < 0.1f);
            CHECK(b.back().intensity < 0.08f);
            CHECK(b.back().position.z < 1.0f); // and none goes on past the ground
        }
    }
    CHECK(branches > 30u * 15u);
    CHECK(twigs * 2u > branches); // most of them fine twigs...
    CHECK(twigs < branches);      // ...and not all
}

TEST_CASE("a strike close to the camera is refined past its authored detail, a distant one less", "[bolt][adr3462]") {
    CHECK(world::boltLodDepth(7, 90.0f, 15.0f) == 10);
    CHECK(world::boltLodDepth(7, 90.0f, 130.0f) == 7);
    CHECK(world::boltLodDepth(7, 90.0f, 1500.0f) < 5);
    CHECK(world::boltLodDepth(4, 90.0f, 1.0f) == 4 + world::kBoltCloseLevels);
    CHECK(world::boltLodDepth(7, 90.0f, 1e9f) == 2);
}

TEST_CASE("a lower depth is a prefix of a higher one: level of detail keeps the shape", "[bolt]") {
    // Below the vertex cap (which, when it binds, decides how many branches fit at each depth).
    world::BoltParams fine = busy();
    fine.depth = 7;
    fine.branchProbability = 0.45f;
    fine.generations = 1;
    world::BoltParams coarse = fine;
    coarse.depth = 4;
    world::BoltPath a;
    world::BoltPath b;
    world::generateBolt(fine, 77, 5, a);
    world::generateBolt(coarse, 77, 5, b);
    const std::span<const world::BoltVertex> ma = a.path(0);
    const std::span<const world::BoltVertex> mb = b.path(0);
    REQUIRE(mb.size() == 17);
    for (std::size_t k = 0; k < mb.size(); ++k) {
        INFO("coarse vertex " << k);
        CHECK(mb[k].position == ma[k * 8].position);
    }
    // The finer bolt has every branch of the coarser one, from the same place, and adds twigs.
    std::vector<glm::vec3> rootsA;
    std::vector<glm::vec3> rootsB;
    for (std::size_t i = 1; i < a.paths.size(); ++i) {
        rootsA.push_back(a.vertices[a.paths[i].root].position);
    }
    for (std::size_t i = 1; i < b.paths.size(); ++i) {
        rootsB.push_back(b.vertices[b.paths[i].root].position);
    }
    REQUIRE_FALSE(rootsB.empty());
    CHECK(rootsA.size() > rootsB.size());
    for (const glm::vec3& root : rootsB) {
        CHECK(std::find(rootsA.begin(), rootsA.end(), root) != rootsA.end());
    }
}

TEST_CASE("an arc's cross-fade holds the displacement's size and ends on each shape", "[bolt]") {
    world::BoltParams p;
    p.depth = 6;
    p.jaggedness = 0.25f;
    p.branchProbability = 0.0f;
    world::BoltPath a;
    world::BoltPath b;
    world::generateBolt(p, 5, 1, a);
    world::generateBolt(p, 5, 2, b);
    world::BoltPath out;
    world::blendBolts(a, b, 0.0f, out);
    for (std::size_t k = 0; k < a.vertices.size(); ++k) {
        CHECK(glm::length(out.vertices[k].position - a.vertices[k].position) < 1e-6f);
    }
    world::blendBolts(a, b, 1.0f, out);
    for (std::size_t k = 0; k < b.vertices.size(); ++k) {
        CHECK(glm::length(out.vertices[k].position - b.vertices[k].position) < 1e-6f);
    }
    // How far from the chord, over many pairs: two shapes that happen to mirror each other do cancel
    // half-way, whatever the blend.
    const auto sideways = [](const world::BoltPath& path) {
        double sum = 0.0;
        for (const world::BoltVertex& v : path.path(0)) {
            sum += static_cast<double>(v.position.x * v.position.x + v.position.y * v.position.y);
        }
        return std::sqrt(sum / static_cast<double>(path.paths[0].count));
    };
    for (const float jaggedness : {0.15f, 0.25f, 0.4f}) {
        p.jaggedness = jaggedness;
        double held = 0.0;
        for (std::uint32_t pair = 0; pair < 200; ++pair) {
            world::generateBolt(p, 5, 2 * pair + 1, a);
            world::generateBolt(p, 5, 2 * pair + 2, b);
            world::blendBolts(a, b, 0.5f, out);
            held += sideways(out) / (0.5 * (sideways(a) + sideways(b))) / 200.0;
        }
        INFO("jaggedness " << jaggedness << ": half-way a pair keeps " << held << " of its size");
        CHECK(held > 0.9); // a plain lerp keeps about 0.71
        CHECK(held < 1.1);
    }
}

// ---- the types ------------------------------------------------------------------------------------

namespace {

// An EffectSceneQuery with one node, `craft`, at a fixed place with a 2 m box and one entity.
class OneNode final : public world::EffectSceneQuery {
public:
    glm::vec3 at{0.0f, 5.0f, 0.0f};
    [[nodiscard]] bool nodePosition(std::string_view name, glm::vec3& out) const override {
        if (name != "craft") {
            return false;
        }
        out = at;
        return true;
    }
    [[nodiscard]] bool nodeView(std::string_view name, world::NodeView& out) const override {
        if (name != "craft") {
            return false;
        }
        out = world::NodeView{};
        out.world[3] = glm::vec4(at, 1.0f);
        out.boundsMin = at - glm::vec3(1.0f);
        out.boundsMax = at + glm::vec3(1.0f);
        out.hasBounds = true;
        out.entityCount = 1;
        return true;
    }
};

world::EffectInstance boltEffect(world::EffectKind kind, std::string id, world::EffectOwner owner) {
    world::EffectInstance e = world::makeEffect(kind, id);
    e.id = std::move(id);
    e.owner = std::move(owner);
    // A ready-made instance is made for the World, whose Owner source becomes the focus hero
    // (`adaptEffectToOwner`); re-attached to an entity, it strikes its owner again.
    e.wave.source.kind = world::SourceKind::Owner;
    e.activation = world::Activation::Always;
    e.timing = world::Timing{};
    e.timing.fadeIn = 0.0;
    e.timing.fadeOut = 0.0;
    return e;
}

struct Frame {
    std::vector<world::EffectStatus> status;
    std::vector<std::string> reasons;
    world::EntityFxFrame fx;
    world::RibbonFrame ribbons;
};

// The two builders the bolt types reach, in the engine's order: FXL (lanes and the light pool), then
// RIBBON. Reasons start empty, as the engine clears them every frame.
Frame build(const std::vector<world::EffectInstance>& effects, const world::EffectContext& ctx) {
    Frame f;
    f.status.assign(effects.size(), world::EffectStatus::Dormant);
    f.reasons.assign(effects.size(), std::string());
    world::HistoryBank history;
    world::buildEntityFxFrame(effects, ctx, f.fx, {}, f.status, f.reasons);
    world::buildRibbonFrame(effects, ctx, history, f.ribbons, {}, f.status, f.reasons);
    return f;
}

} // namespace

TEST_CASE("the four bolt types draw through RIBBON, and a lightning strike flashes through LIGHTMOD", "[bolt]") {
    OneNode scene;
    world::EffectContext ctx;
    ctx.seconds = 0.12; // the return stroke of a strike released at 0
    ctx.scene = &scene;
    ctx.cameraPosition = glm::vec3(0.0f, 20.0f, 80.0f);
    const world::EffectOwner craft = world::EffectOwner::entity("craft");
    std::vector<world::EffectInstance> effects{
        boltEffect(world::EffectKind::Lightning, "strike", craft),
        boltEffect(world::EffectKind::Arc, "arc", craft),
        boltEffect(world::EffectKind::ElectricField, "field", craft),
        boltEffect(world::EffectKind::Discharge, "burst", craft),
    };
    const Frame f = build(effects, ctx);
    for (std::size_t i = 0; i < effects.size(); ++i) {
        INFO(effects[i].id << ": " << world::effectStatusName(f.status[i]) << " " << f.reasons[i]);
        CHECK(f.status[i] == world::EffectStatus::Drawn);
    }
    // Two strips per bolt (glow and core) at least, and the field's crackle is one FXL record.
    CHECK(f.ribbons.strips.size() >= 8);
    CHECK(f.fx.records.size() >= 2);
    CHECK((static_cast<std::uint32_t>(f.fx.records[1].lanes[world::kFxLaneA].z) & world::kFxVeins) != 0);
    // The strike's and the discharge's flashes are in the pool.
    CHECK(f.fx.lights.count == 2);
    // The strike lands on the craft's box, not at its centre: the bolt's lowest point is its top.
    float lowest = 1e9f;
    for (const world::RibbonVertex& v : f.ribbons.vertices) {
        lowest = std::min(lowest, v.positionSide.y);
    }
    CHECK(lowest < 6.5f); // reaches down to the craft (top of the box at y = 6)...
}

TEST_CASE("a bolt type out of ribbon room is Dropped, and one whose flash lost is Partial, each with a reason",
          "[bolt]") {
    world::EffectContext ctx;
    ctx.seconds = 0.12;
    ctx.cameraPosition = glm::vec3(0.0f, 20.0f, 4000.0f); // far, so coarse: strips run out before vertices do
    // 140 World-owned strikes: two strips each, so the 129th finds the 256 strips taken.
    std::vector<world::EffectInstance> effects;
    for (int i = 0; i < 140; ++i) {
        world::EffectInstance e = boltEffect(world::EffectKind::Lightning, "s" + std::to_string(i), world::EffectOwner::world());
        world::EffectEndpoint src;
        src.kind = world::SourceKind::World;
        src.position = glm::vec3(static_cast<float>(i) * 3.0f, 0.0f, 0.0f);
        e.wave.source = src;
        e.values.setFloat("lightning/depth", 5.0f);
        e.values.setFloat("lightning/branchProbability", 0.0f);
        effects.push_back(e);
    }
    const Frame f = build(effects, ctx);
    std::size_t drawn = 0;
    std::size_t partial = 0;
    std::size_t dropped = 0;
    for (std::size_t i = 0; i < effects.size(); ++i) {
        switch (f.status[i]) {
        case world::EffectStatus::Drawn: ++drawn; break;
        case world::EffectStatus::Partial:
            ++partial;
            CHECK(f.reasons[i].find("light budget") != std::string::npos);
            break;
        case world::EffectStatus::Dropped:
            ++dropped;
            CHECK(f.reasons[i].find("ribbon budget") != std::string::npos);
            break;
        default: FAIL("status " << world::effectStatusName(f.status[i]) << " for " << effects[i].id);
        }
    }
    INFO(drawn << " drawn, " << partial << " partial, " << dropped << " dropped");
    CHECK(f.fx.lights.count == world::kEffectLightBudget);
    CHECK(drawn == world::kEffectLightBudget); // the 16 whose flash won, and whose strips fitted
    CHECK(dropped == 140 - world::kMaxRibbonStrips / 2);
    CHECK(partial == 140 - dropped - drawn);
    CHECK(f.ribbons.strips.size() == world::kMaxRibbonStrips);
}

TEST_CASE("an Electric Field on an owner whose vein block is taken keeps its arcs and says why it is Partial",
          "[bolt]") {
    OneNode scene;
    world::EffectContext ctx;
    ctx.seconds = 0.03;
    ctx.scene = &scene;
    const world::EffectOwner craft = world::EffectOwner::entity("craft");
    std::vector<world::EffectInstance> effects{
        boltEffect(world::EffectKind::PulsingVeins, "veins", craft),
        boltEffect(world::EffectKind::ElectricField, "field", craft),
    };
    effects[0].order = 0;
    effects[1].order = 1;
    const Frame f = build(effects, ctx);
    CHECK(f.status[0] == world::EffectStatus::Drawn);
    INFO(f.reasons[1]);
    CHECK(f.status[1] == world::EffectStatus::Partial);
    CHECK(f.reasons[1].find("veins") != std::string::npos);
}

TEST_CASE("a triggered bolt type waiting for its first event is Dormant with the reason", "[bolt]") {
    OneNode scene;
    world::EffectContext ctx;
    ctx.seconds = 3.0;
    ctx.scene = &scene;
    world::TriggerClock clock; // no beats: nothing has fired
    clock.setFrame(3.0);
    ctx.triggers = &clock;
    world::EffectInstance e = world::makeEffect(world::EffectKind::Discharge, "burst");
    e.id = "burst";
    e.owner = world::EffectOwner::entity("craft");
    const Frame f = build({e}, ctx);
    CHECK(f.status[0] == world::EffectStatus::Dormant);
    CHECK_FALSE(f.reasons[0].empty());
    CHECK(f.ribbons.strips.empty());
    CHECK(f.fx.lights.count == 0);
}

// ---- play = scrub ------------------------------------------------------------------------------------

namespace {

void frameAt(app::Engine& engine, long long frame) {
    engine.update(FrameTime{static_cast<double>(frame) / 60.0, frame == 0 ? 0.0 : 1.0 / 60.0,
                            static_cast<std::uint64_t>(frame)});
}

// A craft flown by a keyed position track (motion the Engine's seek replays exactly), struck by a
// Lightning on a Repeat trigger and carrying a Discharge on another.
void installStruckCraft(app::Engine& engine) {
    REQUIRE(engine.setCompositionJson(nlohmann::json::parse(R"({ "format": "avgen-scene", "version": 1,
        "name": "struck",
        "camera": { "mode": 1, "position": [0.0, 12.0, 60.0], "target": [0.0, 6.0, 0.0], "fov": 50.0, "orbitSpeed": 0.0 },
        "nodes": [ { "kind": "orb", "name": "craft", "position": [0, 5, 0] } ] })"))
                .has_value());
    const world::EffectOwner craft = world::EffectOwner::entity("craft");
    std::vector<world::EffectInstance> list;
    world::EffectInstance strike = world::makeEffect(world::EffectKind::Lightning, "Lightning");
    strike.id.clear();
    strike.owner = craft;
    strike.wave.source.kind = world::SourceKind::Owner;
    REQUIRE(world::applyEffectStyle(strike, world::EffectKind::Lightning, "Storm Strike"));
    strike.timing.trigger.source = world::TriggerSource::Repeat;
    strike.timing.trigger.period = 1.3;
    strike.timing.trigger.phase = 0.2;
    world::EffectInstance burst = world::makeEffect(world::EffectKind::Discharge, "Discharge");
    burst.id.clear();
    burst.owner = craft;
    burst.wave.source.kind = world::SourceKind::Owner;
    REQUIRE(world::applyEffectStyle(burst, world::EffectKind::Discharge, "Overload"));
    burst.timing.trigger.source = world::TriggerSource::Repeat;
    burst.timing.trigger.period = 0.9;
    burst.timing.trigger.phase = 0.1;
    REQUIRE(world::insertEffect(list, std::move(strike)).has_value());
    REQUIRE(world::insertEffect(list, std::move(burst)).has_value());
    REQUIRE(engine.setEffects(list).has_value());
    params::Track fly;
    fly.target = "nodes/craft/position";
    fly.keys.push_back(params::Key{.time = 0.0, .value = {0.0f, 5.0f, 0.0f, 0.0f}});
    fly.keys.push_back(params::Key{.time = 4.0, .value = {30.0f, 9.0f, -10.0f, 0.0f}});
    fly.keys.push_back(params::Key{.time = 8.0, .value = {-20.0f, 6.0f, 25.0f, 0.0f}});
    engine.timeline().addTrack(fly);
    REQUIRE(engine.timeline().bind(engine.params()).has_value());
}

template <typename T>
bool sameVector(const std::vector<T>& a, const std::vector<T>& b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0);
}

} // namespace

// The Wave 3 exactness proof: a triggered strike (and a discharge's bolts and ballistic sparks, released
// where the moving craft WAS) is the same ribbon, byte for byte, and the same flash, at a second
// reached by playing and by scrubbing.
TEST_CASE("a triggered Lightning and Discharge on a moving owner are the same played and scrubbed",
          "[bolt][seek][determinism]") {
    for (const long long target : {331LL, 337LL, 407LL}) { // strokes, a restrike, sparks mid-flight
        INFO("frame " << target);
        app::Engine played(app::EngineMode::Offline);
        installStruckCraft(played);
        for (long long f = 0; f <= target; ++f) {
            frameAt(played, f);
        }
        app::Engine scrubbed(app::EngineMode::Offline);
        installStruckCraft(scrubbed);
        frameAt(scrubbed, 0);
        scrubbed.seekSeconds(static_cast<double>(target - 1) / 60.0);
        frameAt(scrubbed, target);

        const scene::Scene& a = played.scene();
        const scene::Scene& b = scrubbed.scene();
        // The camera is an input (a bolt's level of detail and its glow's end-on fade read it), and
        // this fixture's is fixed, so both arrive at the same one.
        REQUIRE(a.camera.position == b.camera.position);
        REQUIRE_FALSE(a.ribbons.strips.empty()); // the strike or the burst is live: not a trivial equality
        for (const world::EffectInstance& e : played.effects()) {
            INFO(e.id << " " << world::effectStatusName(played.effectStatus(e.id)));
            CHECK(played.effectStatus(e.id) == scrubbed.effectStatus(e.id));
        }
        CHECK(sameVector(a.ribbons.strips, b.ribbons.strips));
        CHECK(sameVector(a.ribbons.vertices, b.ribbons.vertices));
        CHECK(a.entityFx.lights.count == b.entityFx.lights.count);
        CHECK(std::memcmp(a.entityFx.lights.lights.data(), b.entityFx.lights.lights.data(),
                          sizeof(world::EffectLight) * a.entityFx.lights.count) == 0);
    }
}

// ---- a strip's bytes are its value (ADR-940) ---------------------------------------------------------

namespace {

// Leaves `value` in every byte of the stack the next call from the caller's frame will use: whatever
// that callee does not write, it finds `value` in.
[[gnu::noinline]] void paintStack(std::uint8_t value) {
    volatile std::uint8_t below[16 * 1024];
    for (std::size_t i = 0; i < sizeof(below); ++i) {
        below[i] = value;
    }
}

// One strip, built into storage that last held `value` in every byte (a reused heap block), by a sink
// whose stack last held `value` too. Those are the two places the play = scrub proof's differing bytes
// came from: CI's compiler stores a strip's fields straight into the vector and leaves the rest of the
// heap block as it was; the local one copies the whole strip out of a stack slot it only partly wrote.
// Everything else is the same both times, and every capacity is reserved, so nothing reallocates.
world::RibbonFrame stripBuiltOver(std::uint8_t value) {
    world::RibbonFrame frame;
    frame.vertices.reserve(256);
    frame.strips.resize(world::kMaxRibbonStrips);
    std::memset(static_cast<void*>(frame.strips.data()), value, frame.strips.size() * sizeof(world::RibbonStrip));
    frame.strips.clear(); // the capacity, and the bytes in it, stay
    std::vector<world::RibbonPoint> filtered;
    std::vector<world::RibbonPoint> dense;
    filtered.reserve(16);
    dense.reserve(64);
    std::vector<world::RibbonPoint> points(4);
    for (std::size_t i = 0; i < points.size(); ++i) {
        points[i].position = glm::vec3(static_cast<float>(i), 1.0f + 0.5f * static_cast<float>(i % 2), 0.0f);
        points[i].width = 0.2f;
        points[i].color = glm::vec3(1.0f, 0.8f, 0.4f);
        points[i].opacity = 1.0f;
    }
    world::RibbonSink sink(frame, filtered, dense);
    const world::RibbonStyle style;
    paintStack(value);
    const world::RibbonFit fit = sink.appendStrip(points, 2, style); // nothing runs between the paint and this
    REQUIRE(fit == world::RibbonFit::Written);
    return frame;
}

std::string hexBytes(const void* data, std::size_t n) {
    std::string out;
    for (std::size_t i = 0; i < n; ++i) {
        out += fmt::format("{:02x}", static_cast<const std::uint8_t*>(data)[i]);
    }
    return out;
}

} // namespace

// ADR-940. The proof above compares two frames' strips byte for byte, so a strip's bytes must be a
// function of its value. They were not: `RibbonStrip` had three bytes of padding after `blend` that the
// builder never wrote, so they held whatever the memory held before. On CI the proof failed in 2 of 3
// runs, each time after a case that left data in the heap block one of its two engines' strips then got.
// This builds the same strip over clean and over dirty memory: that order dependence, on demand.
TEST_CASE("a ribbon strip's bytes are its value, whatever the memory it was built in last held",
          "[bolt][ribbon][determinism]") {
    const world::RibbonFrame clean = stripBuiltOver(0x00);
    const world::RibbonFrame dirty = stripBuiltOver(0xF0);
    REQUIRE(clean.strips.size() == 1);
    REQUIRE(dirty.strips.size() == 1);
    // The same strip: every field agrees, and so do the vertices it points at...
    CHECK(clean.strips[0].firstVertex == dirty.strips[0].firstVertex);
    CHECK(clean.strips[0].vertexCount == dirty.strips[0].vertexCount);
    CHECK(clean.strips[0].blend == dirty.strips[0].blend);
    CHECK(sameVector(clean.vertices, dirty.vertices));
    // ...so its bytes must agree too, which is the comparison the play = scrub proof makes.
    INFO("clean strip " << hexBytes(clean.strips.data(), sizeof(world::RibbonStrip)) << ", dirty strip "
                        << hexBytes(dirty.strips.data(), sizeof(world::RibbonStrip)));
    CHECK(sameVector(clean.strips, dirty.strips));
}

namespace {

// One Lightning on a World point, struck by a Repeat trigger, as a scene plays it.
world::EffectInstance storm(const char* style) {
    world::EffectInstance e = world::makeEffect(world::EffectKind::Lightning, "storm");
    e.id = "storm";
    e.owner = world::EffectOwner::world();
    if (style != nullptr) {
        REQUIRE(world::applyEffectStyle(e, world::EffectKind::Lightning, style));
        if (e.timing.trigger.source != world::TriggerSource::Repeat) { // a music trigger needs music: time it instead
            e.timing.trigger = world::Trigger{};
            e.timing.trigger.source = world::TriggerSource::Repeat;
            e.timing.trigger.period = 2.0;
        }
    }
    e.wave.source.kind = world::SourceKind::World;
    e.wave.source.position = glm::vec3(0.0f);
    return e;
}

Frame stormAt(const world::EffectInstance& e, double seconds) {
    world::TriggerClock clock;
    clock.setFrame(seconds);
    world::EffectContext ctx;
    ctx.seconds = seconds;
    ctx.triggers = &clock;
    ctx.cameraPosition = glm::vec3(0.0f, 30.0f, 160.0f);
    return build({e}, ctx);
}

float flashOf(const Frame& f) { return f.fx.lights.count > 0 ? f.fx.lights.lights[0].intensity : 0.0f; }

} // namespace

// Flash safety, and a film's: as they come, the looks give at most three pulses in any second, and a frame
// of every strike's first stroke is at full strength whatever moment of it the film's frames fall on.
TEST_CASE("a strike pulses at most three times in a second, and a film never misses its peak", "[bolt][adr3462]") {
    for (const char* style : {static_cast<const char*>(nullptr), "Storm Strike", "Beat Lightning", "Divine Smite", "Red Sprite"}) {
        const world::EffectInstance e = storm(style);
        std::vector<double> pulses;
        float before = 0.0f;
        bool rising = false;
        float trough = 0.0f;
        float peak = 0.0f;
        for (int i = 0; i < 480 * 8; ++i) {
            const double t = static_cast<double>(i) / 480.0;
            const float now = flashOf(stormAt(e, t));
            peak = std::max(peak, now);
            if (now > before && !rising) {
                trough = before;
                rising = true;
            } else if (now < before && rising) {
                rising = false;
                if (before - trough > 0.1f * peak) {
                    pulses.push_back(t);
                }
            }
            before = now;
        }
        REQUIRE(peak > 0.0f);
        INFO((style != nullptr ? style : "as made") << ": " << pulses.size() << " pulses in 8 s");
        CHECK(pulses.size() >= 2);
        for (std::size_t i = 3; i < pulses.size(); ++i) {
            CHECK(pulses[i] - pulses[i - 3] > 1.0);
        }
        for (const double fps : {24.0, 30.0, 60.0}) {
            for (int phase = 0; phase < 8; ++phase) {
                float best = 0.0f;
                for (int i = 0; i < static_cast<int>(fps * 2.4); ++i) {
                    best = std::max(best, flashOf(stormAt(e, (static_cast<double>(i) + phase / 8.0) / fps)));
                }
                INFO(fps << " frames a second, phase " << phase);
                CHECK(best > 0.99f * peak);
            }
        }
    }
}

TEST_CASE("a strike's strips are the same bytes however its moment is reached", "[bolt][adr3462]") {
    const world::EffectInstance e = storm("Storm Strike");
    for (const double t : {0.44, 0.5, 0.66, 0.9}) { // the leader, the stroke, a restrike, the afterglow
        const Frame first = stormAt(e, t);
        static_cast<void>(stormAt(e, t + 2.7));
        static_cast<void>(stormAt(e, t - 0.05));
        world::boltCache().clear();
        const Frame again = stormAt(e, t);
        INFO("at " << t);
        REQUIRE(first.ribbons.vertices.size() > 100);
        REQUIRE(first.ribbons.vertices.size() == again.ribbons.vertices.size());
        CHECK(std::memcmp(first.ribbons.vertices.data(), again.ribbons.vertices.data(),
                          first.ribbons.vertices.size() * sizeof(world::RibbonVertex)) == 0);
    }
}

// The channel comes out of the cloud and the cloud is lit there; a strike between two things has neither.
TEST_CASE("a strike from the sky fades in at the top and lights both its ends", "[bolt][adr3462]") {
    world::EffectInstance e = storm("Storm Strike");
    const auto strongest = [](const Frame& f, std::size_t strip, float from, float to) {
        float best = 0.0f;
        const world::RibbonStrip& s = f.ribbons.strips.at(strip);
        for (std::uint32_t i = s.firstVertex; i < s.firstVertex + s.vertexCount; ++i) {
            const world::RibbonVertex& v = f.ribbons.vertices[i];
            if (v.positionSide.y >= from && v.positionSide.y <= to) {
                best = std::max(best, v.color.b);
            }
        }
        return best;
    };
    const Frame sky = stormAt(e, 0.5);
    REQUIRE(sky.ribbons.strips.size() == 2);
    CHECK(strongest(sky, 0, 139.5f, 141.0f) < 0.15f * strongest(sky, 0, 40.0f, 100.0f));
    e.wave.hasTarget = true;
    e.wave.source.position = glm::vec3(0.0f, 140.0f, 0.0f);
    e.wave.target.kind = world::SourceKind::World;
    e.wave.target.position = glm::vec3(0.0f);
    e.values.setFloat("lightning/scatter", 0.0f);
    const Frame between = stormAt(e, 0.5);
    REQUIRE(between.ribbons.strips.size() == 2);
    CHECK(strongest(between, 0, 139.5f, 141.0f) > 0.4f * strongest(between, 0, 40.0f, 100.0f));
}

// ADR-3461: the renderer makes flash shadow views and brightens the sky from these two frame values alone, so a scene
// without lightning gets neither.
TEST_CASE("only lightning asks for flash shadows and a sky flash", "[bolt][adr3461]") {
    OneNode scene;
    world::EffectContext ctx;
    ctx.seconds = 0.12; // the return stroke of a strike released at 0
    ctx.scene = &scene;
    ctx.cameraPosition = glm::vec3(0.0f, 20.0f, 80.0f);
    const world::EffectOwner craft = world::EffectOwner::entity("craft");

    const Frame none = build({boltEffect(world::EffectKind::Arc, "arc", craft),
                              boltEffect(world::EffectKind::Discharge, "burst", craft)},
                             ctx);
    CHECK_FALSE(none.fx.lights.flashShadows);
    CHECK(none.fx.lights.skyFlash == glm::vec3(0.0f));
    for (std::uint32_t i = 0; i < none.fx.lights.count; ++i) {
        CHECK_FALSE(none.fx.lights.lights[i].castsShadow);
    }

    world::EffectInstance strike = boltEffect(world::EffectKind::Lightning, "strike", craft);
    const Frame on = build({strike}, ctx); // both are on by default
    CHECK(on.fx.lights.flashShadows);
    REQUIRE(on.fx.lights.count == 1);
    CHECK(on.fx.lights.lights[0].castsShadow);
    CHECK(on.fx.lights.skyFlash.b > 0.0f);

    strike.values.setBool("lightning/castsShadows", false);
    strike.values.setFloat("lightning/skyFlash", 0.0f);
    const Frame off = build({strike}, ctx);
    CHECK_FALSE(off.fx.lights.flashShadows);
    CHECK(off.fx.lights.skyFlash == glm::vec3(0.0f));
    REQUIRE(off.fx.lights.count == 1);
    CHECK_FALSE(off.fx.lights.lights[0].castsShadow);
}

// The recipe the assistants are given for adding Lightning must be one the project reader takes.
TEST_CASE("the scene-authoring skill's lightning recipe reads as an effect", "[bolt][adr3461]") {
    std::ifstream in(std::filesystem::path(AVGEN_SOURCE_DIR) /
                     "resources/studio-plugin/skills/scene-authoring/SKILL.md");
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::size_t section = text.find("## Lightning");
    REQUIRE(section != std::string::npos);
    const std::size_t open = text.find("```json", section);
    REQUIRE(open != std::string::npos);
    const std::size_t close = text.find("```", open + 7);
    REQUIRE(close != std::string::npos);
    const auto op = nlohmann::json::parse(text.substr(open + 7, close - open - 7));
    const auto effect = world::EffectInstance::fromJson(op.at("value"));
    INFO((effect ? std::string() : effect.error().message));
    REQUIRE(effect.has_value());
    CHECK(effect->kind == world::EffectKind::Lightning);
    CHECK(effect->timing.trigger.source == world::TriggerSource::Repeat);
}
