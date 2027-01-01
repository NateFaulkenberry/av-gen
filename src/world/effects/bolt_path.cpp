#include "world/effects/bolt_path.hpp"

#include "core/noise.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace avgen::world {

namespace {

// The finest grid a path is refined on: 2^kBoltMaxDepth segments. Every depth indexes the SAME grid
// (a coarser depth visits every 2^(max-depth)-th point), which is what makes a lower depth a prefix of
// a higher one.
constexpr int kGrid = 1 << kBoltMaxDepth;

std::uint32_t mix32(std::uint32_t a, std::uint32_t b) {
    const noise::U3 h = noise::pcg3d({a, b, 0x9e3779b9u});
    return h.x ^ h.z;
}

// Two unit vectors across `t` (unit). Chosen from the axis least aligned with it, which is a fixed
// function of `t` in canonical space.
void across(const glm::vec3& t, glm::vec3& e1, glm::vec3& e2) {
    const glm::vec3 ref = std::abs(t.x) < 0.9f ? glm::vec3(1.0f, 0.0f, 0.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
    e1 = glm::normalize(glm::cross(t, ref));
    e2 = glm::cross(t, e1);
}

// How steeply any segment may lean off its path's chord: 37 degrees, so two consecutive segments turn
// by at most 74, which is what separates a lightning channel (sharp kinks, always going somewhere)
// from a random walk (hairpins, loops, doubling back).
constexpr float kMaxLean = 0.75355405f; // tan(37 deg)
// Each level of refinement may use only this much of that limit: 0.5 of it at the top, closing on all
// of it. So a stretch that a coarse level leans as far as it may ALWAYS leaves the next level room to
// kink (ADR-3462). With one limit for every level the coarse kinks took the whole allowance, and a
// stretch at the limit can only be refined into a straight line: the more jagged, the straighter.
constexpr float kLeanAtTop = 0.5f;
constexpr float kLeanCarry = 0.72f; // how much of the unspent limit is still held back, per level

// A smooth value in [0, 1) along a path: hashed at `cells` places, eased between them. `u` is a
// fraction of the path, so it is the same at every depth.
float along(std::uint64_t seed, std::uint32_t index, std::uint32_t pathId, std::uint32_t channel, float u, float cells) {
    const float x = std::clamp(u, 0.0f, 1.0f) * cells;
    const auto i = static_cast<std::uint32_t>(x);
    const float f = x - static_cast<float>(i);
    const float a = boltHash(seed, index, pathId, 0xa110u + i, channel);
    const float b = boltHash(seed, index, pathId, 0xa111u + i, channel);
    return a + (b - a) * f * f * (3.0f - 2.0f * f);
}

// One path from `p0` to `p1` on the fixed grid, refined `depth` times. Writes the grid points the depth
// visits into `grid` (the rest are left alone).
//
// A refinement splits every stretch at a hashed place near its middle and pushes the split sideways,
// ACROSS the chord, so the path advances strictly from start to end (no backtracking, no loops) by
// construction. The push is measured against the stretch's OWN length, so the channel turns by about
// as much at every scale -- what measured channels do (a mean of 16-17 degrees per joint, whether the
// joints are 5 m or 100 m apart) -- and its size is uneven: mostly slight, now and then a hard elbow.
// `bend` is a first push given rather than drawn (a branch that leaves wide and then turns to follow).
void refine(const glm::vec3& p0, const glm::vec3& p1, int depth, float jag, const glm::vec2& bend, std::uint64_t seed,
            std::uint32_t index, std::uint32_t pathId, std::vector<glm::vec3>& grid) {
    const glm::vec3 chord = p1 - p0;
    const float length = glm::length(chord);
    grid[0] = p0;
    grid[kGrid] = p1;
    if (!(length > 1e-9f)) {
        for (int i = 1; i < kGrid; ++i) {
            grid[static_cast<std::size_t>(i)] = p0;
        }
        return;
    }
    const glm::vec3 dir = chord / length;
    glm::vec3 e1;
    glm::vec3 e2;
    across(dir, e1, e2);
    // xy = the offset across the chord, z = the place along it; all as fractions of the chord.
    static thread_local std::vector<glm::vec3> at(static_cast<std::size_t>(kGrid) + 1u);
    at[0] = glm::vec3(0.0f);
    at[kGrid] = glm::vec3(0.0f, 0.0f, 1.0f);
    float held = 1.0f - kLeanAtTop;
    for (int level = 0; level < depth; ++level, held *= kLeanCarry) {
        const int half = kGrid >> (level + 1);
        const float limit = kMaxLean * (1.0f - held);
        for (int i = half; i < kGrid; i += 2 * half) {
            const glm::vec3 a = at[static_cast<std::size_t>(i - half)];
            const glm::vec3 b = at[static_cast<std::size_t>(i + half)];
            const auto key = static_cast<std::uint32_t>((level << 16) | i);
            const float dz = b.z - a.z;
            const glm::vec2 lean = glm::vec2(b - a) / dz;
            const float split = 0.5f + 0.36f * (boltHash(seed, index, pathId, key, 2u) - 0.5f);
            glm::vec2 kick(0.0f);
            if (jag > 0.0f) {
                glm::vec2 way(boltHash(seed, index, pathId, key, 0u) * 2.0f - 1.0f,
                              boltHash(seed, index, pathId, key, 1u) * 2.0f - 1.0f);
                const float w = glm::length(way);
                way = w > 0.05f ? way / w : glm::vec2(1.0f, 0.0f);
                const float h = boltHash(seed, index, pathId, key, 3u);
                // Level by level a little more: a fine kink is seen through the channel's own glow, which
                // rounds it, so equal angles at every scale would read as smooth between the elbows.
                kick = way * (jag * (0.3f + 1.9f * h * h * h) * (0.85f + 0.09f * static_cast<float>(level)));
            }
            if (level == 0) {
                kick += bend;
            }
            // The two halves lean by `lean + 2(1 - split) kick` and `lean - 2 split kick`: both within
            // the level's limit. Where the kick does not fit, first the part of it along the lean goes
            // (a stretch already leaning hard can still swing round), then its size, by bisection.
            const auto fits = [&](const glm::vec2& k) {
                return glm::length(lean + k * (2.0f * (1.0f - split))) <= limit && glm::length(lean - k * (2.0f * split)) <= limit;
            };
            if (!fits(kick)) {
                const float l2 = glm::dot(lean, lean);
                const float size = glm::length(kick);
                glm::vec2 side = l2 > 1e-8f ? kick - lean * (glm::dot(kick, lean) / l2) : kick;
                const float s = glm::length(side);
                side = s > 1e-4f * size ? side * (size / s) : glm::vec2(-lean.y, lean.x) * (size / std::max(std::sqrt(l2), 1e-9f));
                float lo = 0.0f; // fits: no kick always does
                float hi = 1.0f;
                for (int step = 0; step < 16; ++step) {
                    const float mid = 0.5f * (lo + hi);
                    (fits(side * mid) ? lo : hi) = mid;
                }
                kick = side * lo;
            }
            at[static_cast<std::size_t>(i)] =
                glm::vec3(glm::vec2(a) + (lean + kick * (2.0f * (1.0f - split))) * (split * dz), a.z + split * dz);
        }
    }
    const int stride = kGrid >> depth;
    for (int i = stride; i < kGrid; i += stride) {
        const glm::vec3 q = at[static_cast<std::size_t>(i)];
        grid[static_cast<std::size_t>(i)] = p0 + (dir * q.z + e1 * q.x + e2 * q.y) * length;
    }
}

// Appends the path `grid` holds at `depth` to `out` as vertices, with arc length from `s0`. The main
// channel keeps its strength but not evenly: it swells and thins along its length. A branch falls from
// `intensity0` and `width0` to nothing at its tip.
void emitPath(const std::vector<glm::vec3>& grid, int depth, float s0, float intensity0, float width0, bool branch,
              std::uint64_t seed, std::uint32_t index, std::uint32_t pathId, BoltPath& out) {
    const int stride = kGrid >> depth;
    const int n = (1 << depth) + 1;
    float s = s0;
    glm::vec3 prev = grid[0];
    for (int k = 0; k < n; ++k) {
        const glm::vec3 p = grid[static_cast<std::size_t>(k * stride)];
        s += glm::length(p - prev);
        prev = p;
        const float u = static_cast<float>(k) / static_cast<float>(n - 1);
        const float cells = branch ? 7.0f : 29.0f;
        const float swell = along(seed, index, pathId, 20u, u, cells);
        const float heat = along(seed, index, pathId, 21u, u, cells);
        BoltVertex v;
        v.position = p;
        v.s = s;
        v.intensity = intensity0 * (0.7f + 0.6f * heat) * (branch ? 1.0f - 0.9f * u : 1.0f);
        v.width = width0 * (0.75f + 0.5f * swell) * (branch ? 1.0f - 0.85f * u : 1.0f);
        out.vertices.push_back(v);
        out.maxS = std::max(out.maxS, s);
    }
}

BoltParams sanitised(const BoltParams& in) {
    BoltParams p = in;
    p.depth = std::clamp(p.depth, 1, kBoltMaxDepth);
    p.jaggedness = std::isfinite(p.jaggedness) ? std::clamp(p.jaggedness, 0.0f, 1.0f) : 0.0f;
    p.branchProbability = std::isfinite(p.branchProbability) ? std::clamp(p.branchProbability, 0.0f, 1.0f) : 0.0f;
    p.branchDecay = std::isfinite(p.branchDecay) ? std::clamp(p.branchDecay, 0.05f, 0.95f) : 0.5f;
    p.generations = std::clamp(p.generations, 0, kBoltMaxGenerations);
    p.maxVertices = std::clamp<std::uint32_t>(p.maxVertices, (1u << p.depth) + 1u, kBoltMaxVertices);
    return p;
}

} // namespace

float boltHash(std::uint64_t seed, std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t channel) {
    const auto lo = static_cast<std::uint32_t>(seed);
    const auto hi = static_cast<std::uint32_t>(seed >> 32);
    const noise::U3 first = noise::pcg3d({a ^ lo, b + 0x632be5abu * (channel + 1u), c ^ hi});
    const noise::U3 second = noise::pcg3d({first.x ^ channel, first.y + lo, first.z ^ (hi * 0x85ebca6bu)});
    // 24 bits, so the result is exactly representable and strictly below 1.
    return static_cast<float>(second.x >> 8) * (1.0f / 16777216.0f);
}

std::uint32_t boltEventIndex(double t0) {
    if (!std::isfinite(t0)) {
        return 0;
    }
    return static_cast<std::uint32_t>(static_cast<std::int64_t>(std::llround(t0 * 960.0)));
}

void generateBolt(const BoltParams& raw, std::uint64_t seed, std::uint32_t index, BoltPath& out) {
    const BoltParams p = sanitised(raw);
    out.vertices.clear();
    out.paths.clear();
    out.maxS = 0.0f;
    if (out.vertices.capacity() < kBoltMaxVertices) {
        out.vertices.reserve(kBoltMaxVertices);
    }
    if (out.paths.capacity() < kBoltMaxBranches + 1) {
        out.paths.reserve(kBoltMaxBranches + 1);
    }

    static thread_local std::vector<glm::vec3> grid(static_cast<std::size_t>(kGrid) + 1u);
    // Per path: its depth and its id (for hashing its own midpoints and its own branches).
    std::array<int, kBoltMaxBranches + 1> depthOf{};
    std::array<std::uint32_t, kBoltMaxBranches + 1> idOf{};

    // ---- the main channel ----
    constexpr std::uint32_t kMainId = 0x5eed0001u;
    refine(glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f), p.depth, p.jaggedness, glm::vec2(0.0f), seed, index, kMainId, grid);
    BoltBranch main;
    main.first = 0;
    main.count = static_cast<std::uint32_t>((1 << p.depth) + 1);
    main.generation = 0;
    main.parent = 0;
    main.root = 0;
    emitPath(grid, p.depth, 0.0f, 1.0f, 1.0f, false, seed, index, kMainId, out);
    out.paths.push_back(main);
    depthOf[0] = p.depth;
    idOf[0] = kMainId;

    // ---- branches, breadth first: every branch of the channel, then theirs ----
    for (std::size_t at = 0; at < out.paths.size(); ++at) {
        const BoltBranch parent = out.paths[at];
        if (static_cast<int>(parent.generation) >= p.generations) {
            continue;
        }
        const int n = static_cast<int>(parent.count);
        const float chordLength = glm::length(out.vertices[parent.first + parent.count - 1].position -
                                              out.vertices[parent.first].position);
        // Three ranks of place a path may fork at, the longest branches first: its sixteenths (a
        // branch's eighths) throw the real branches, and the finer places between them throw twigs, a
        // rank shorter each time. Keyed by the FRACTION, so a coarser depth offers the same places and
        // the same branches there, and only lacks the twigs of the ranks it is too coarse for.
        const int coarse = parent.generation == 0 ? 16 : 8;
        for (int rank = 0; rank < 3; ++rank) {
            const int slots = coarse << rank;
            if (slots > n - 1) {
                break;
            }
            const int step = (n - 1) / slots;
            for (int j = 1; j < slots; j += rank == 0 ? 1 : 2) {
                if (out.paths.size() >= kBoltMaxBranches + 1) {
                    return;
                }
                const auto key = static_cast<std::uint32_t>(j * (64 / slots));
                const float q = static_cast<float>(j) / static_cast<float>(slots);
                const float probability = p.branchProbability * (1.3f - 0.4f * q) * (rank == 0 ? 1.0f : 0.5f) *
                                          (parent.generation == 0 ? 1.0f : 0.25f + p.branchDecay);
                if (boltHash(seed, index, idOf[at], key, 10u) >= probability) {
                    continue;
                }
                const std::uint32_t rootVertex = parent.first + static_cast<std::uint32_t>(j * step);
                const BoltVertex root = out.vertices[rootVertex];
                // Where the parent is going here, over the neighbouring places of this rank: the same
                // at every depth that has them.
                const glm::vec3 ahead = out.vertices[parent.first + static_cast<std::uint32_t>((j + 1) * step)].position;
                const glm::vec3 behind = out.vertices[parent.first + static_cast<std::uint32_t>((j - 1) * step)].position;
                const glm::vec3 down(0.0f, 0.0f, 1.0f); // where the whole bolt is going
                glm::vec3 t = ahead - behind;
                t = glm::length(t) > 1e-9f ? glm::normalize(t) : down;
                glm::vec3 e1;
                glm::vec3 e2;
                across(t, e1, e2);
                // Which way it leaves: the outside of the parent's elbow as often as not, otherwise
                // any way round. How wide: 25 to 60 degrees.
                glm::vec2 turn(boltHash(seed, index, idOf[at], key, 11u) * 2.0f - 1.0f,
                               boltHash(seed, index, idOf[at], key, 12u) * 2.0f - 1.0f);
                const float turnLength = glm::length(turn);
                turn = turnLength > 0.05f ? turn / turnLength : glm::vec2(1.0f, 0.0f);
                const glm::vec3 elbow = root.position - (ahead + behind) * 0.5f;
                const float elbowSize = glm::length(elbow);
                glm::vec3 out1 = e1 * turn.x + e2 * turn.y;
                if (elbowSize > 1e-6f) {
                    out1 += elbow * (1.1f / elbowSize);
                    out1 -= t * glm::dot(out1, t);
                    const float l = glm::length(out1);
                    out1 = l > 0.05f ? out1 / l : e1;
                }
                const float spread = boltHash(seed, index, idOf[at], key, 13u);
                const glm::vec3 leaves = glm::normalize(t + out1 * (0.5f + 1.7f * spread));
                // Its chord is that, turned part of the way back to where the bolt is going: it leaves
                // wide and then follows, which the first push of its refinement (`bend`) draws.
                const glm::vec3 dir = glm::normalize(leaves + down * 0.55f);
                const float h = boltHash(seed, index, idOf[at], key, 14u);
                float length = chordLength * p.branchDecay * (1.0f - 0.4f * q);
                length *= rank == 0 ? 0.2f + 0.8f * h * h : (0.05f + 0.17f * h * h) * (rank == 1 ? 1.0f : 0.6f);
                if (dir.z > 1e-3f) {
                    length = std::min(length, (0.97f - root.position.z) / dir.z); // never past the far end
                }
                if (!(length > 1e-4f)) {
                    continue;
                }
                // Segments about as long as the channel's own (up to twice).
                int depth = p.depth;
                for (float l = length; l <= 1.0f && depth > 1; l *= 2.0f) {
                    --depth;
                }
                const std::uint32_t need = (1u << depth) + 1u;
                if (out.vertices.size() + need > p.maxVertices) {
                    continue; // no room for this one; a smaller one later may still fit
                }
                glm::vec3 b1;
                glm::vec3 b2;
                across(dir, b1, b2);
                const float forward = std::max(glm::dot(leaves, dir), 0.3f);
                const glm::vec2 bend = glm::vec2(glm::dot(leaves, b1), glm::dot(leaves, b2)) * (0.9f / forward);
                const std::uint32_t id = mix32(idOf[at], key + 0x100u * (parent.generation + 1u));
                refine(root.position, root.position + dir * length, depth, std::min(p.jaggedness * 1.25f, 1.0f), bend, seed,
                       index, id, grid);
                BoltBranch branch;
                branch.first = static_cast<std::uint32_t>(out.vertices.size());
                branch.count = need;
                branch.generation = parent.generation + 1;
                branch.parent = static_cast<std::uint32_t>(at);
                branch.root = rootVertex;
                // A long branch carries more than a twig, and none as much as what it leaves.
                const float share = std::sqrt(std::min(length / std::max(chordLength * p.branchDecay, 1e-6f), 1.0f));
                emitPath(grid, depth, root.s, std::min(root.intensity, 1.0f) * p.branchDecay * (0.45f + 0.55f * share),
                         std::min(root.width, 1.0f) * (0.16f + 0.3f * share), true, seed, index, id, out);
                depthOf[out.paths.size()] = depth;
                idOf[out.paths.size()] = id;
                out.paths.push_back(branch);
            }
        }
    }
}

void blendBolts(const BoltPath& a, const BoltPath& b, float f, BoltPath& out) {
    f = std::clamp(f, 0.0f, 1.0f);
    out.vertices.clear();
    out.paths.clear();
    out.maxS = 0.0f;
    if (a.paths.empty() || b.paths.empty() || a.paths[0].count != b.paths[0].count) {
        const BoltPath& src = f < 0.5f ? a : b;
        out.vertices.assign(src.vertices.begin(), src.vertices.end());
        out.paths.assign(src.paths.begin(), src.paths.end());
        out.maxS = src.maxS;
        return;
    }
    const std::uint32_t n = a.paths[0].count;
    // Displacements from the chord, blended so their size holds: independent displacements lerped
    // shrink by sqrt((1-f)^2 + f^2), which is 0.71 half-way -- a visibly straighter arc mid-writhe.
    // Both sources lean at most 37 degrees per segment, so their plain blend does too; the size-holding
    // scale is then capped so the result leans at most 42 (it is a uniform scale of the lateral offsets,
    // which keeps the endpoints and the strictly increasing progress along the chord).
    float norm = 1.0f / std::sqrt((1.0f - f) * (1.0f - f) + f * f);
    float steepest = 0.0f;
    for (std::uint32_t k = 0; k + 1 < n; ++k) {
        const glm::vec3 l0 = a.vertices[k].position * (1.0f - f) + b.vertices[k].position * f;
        const glm::vec3 l1 = a.vertices[k + 1].position * (1.0f - f) + b.vertices[k + 1].position * f;
        steepest = std::max(steepest, glm::length(glm::vec2(l1.x - l0.x, l1.y - l0.y)) / std::max(l1.z - l0.z, 1e-9f));
    }
    constexpr float kMaxBlendLean = 0.9f;
    if (steepest * norm > kMaxBlendLean) {
        norm = std::max(kMaxBlendLean / std::max(steepest, 1e-9f), 0.0f);
    }
    float s = 0.0f;
    glm::vec3 prev(0.0f);
    for (std::uint32_t k = 0; k < n; ++k) {
        const BoltVertex& va = a.vertices[k];
        const BoltVertex& vb = b.vertices[k];
        BoltVertex v;
        v.position = va.position * (1.0f - f) + vb.position * f; // along the chord: strictly increasing, as both are
        v.position.x *= norm;
        v.position.y *= norm;
        v.intensity = va.intensity * (1.0f - f) + vb.intensity * f;
        v.width = va.width * (1.0f - f) + vb.width * f;
        s += glm::length(v.position - prev);
        prev = v.position;
        v.s = s;
        out.vertices.push_back(v);
        out.maxS = std::max(out.maxS, s);
    }
    BoltBranch main = a.paths[0];
    out.paths.push_back(main);

    // Each source's branches, moved with the channel they hang from and faded by their weight. A
    // branch of a branch moves with its parent.
    std::array<glm::vec3, kBoltMaxBranches + 1> shift{};
    const auto carry = [&](const BoltPath& src, float weight) {
        if (weight <= 1e-4f) {
            return;
        }
        const auto base = static_cast<std::uint32_t>(out.paths.size()) - 1u; // src path i -> out base + i
        for (std::size_t i = 1; i < src.paths.size() && i < shift.size(); ++i) {
            const BoltBranch& br = src.paths[i];
            glm::vec3 d(0.0f);
            if (br.parent == 0) {
                d = out.vertices[br.root].position - src.vertices[br.root].position;
            } else if (br.parent < shift.size()) {
                d = shift[br.parent];
            }
            shift[i] = d;
            BoltBranch copy = br;
            copy.first = static_cast<std::uint32_t>(out.vertices.size());
            copy.parent = br.parent == 0 ? 0u : base + br.parent;
            const float rootS = out.vertices[br.root].s;
            const float srcRootS = src.vertices[br.root].s;
            copy.root = br.parent == 0 ? br.root : base + br.root; // only meaningful for the channel
            for (std::uint32_t k = 0; k < br.count; ++k) {
                BoltVertex v = src.vertices[br.first + k];
                v.position += d;
                v.intensity *= weight;
                v.s = v.s - srcRootS + rootS;
                out.vertices.push_back(v);
                out.maxS = std::max(out.maxS, v.s);
            }
            out.paths.push_back(copy);
        }
    };
    carry(a, 1.0f - f);
    carry(b, f);
}

// ---- the cache ------------------------------------------------------------------------------------

std::uint32_t boltParamsKey(const BoltParams& params) {
    std::uint32_t h = mix32(static_cast<std::uint32_t>(params.depth), std::bit_cast<std::uint32_t>(params.jaggedness));
    h = mix32(h, std::bit_cast<std::uint32_t>(params.branchProbability));
    h = mix32(h, std::bit_cast<std::uint32_t>(params.branchDecay));
    h = mix32(h, static_cast<std::uint32_t>(params.generations));
    return mix32(h, params.maxVertices);
}

namespace {
bool sameParams(const BoltParams& a, const BoltParams& b) {
    return a.depth == b.depth && std::bit_cast<std::uint32_t>(a.jaggedness) == std::bit_cast<std::uint32_t>(b.jaggedness) &&
           std::bit_cast<std::uint32_t>(a.branchProbability) == std::bit_cast<std::uint32_t>(b.branchProbability) &&
           std::bit_cast<std::uint32_t>(a.branchDecay) == std::bit_cast<std::uint32_t>(b.branchDecay) &&
           a.generations == b.generations && a.maxVertices == b.maxVertices;
}
} // namespace

const BoltPath& BoltCache::get(const BoltParams& params, std::uint64_t seed, std::uint32_t index) {
    const std::uint32_t key = boltParamsKey(params);
    ++clock_;
    Slot* oldest = &slots_[0];
    for (Slot& slot : slots_) {
        // The key is a hash; the parameters it stands for are compared in full, so two parameter sets
        // that collide are two entries, never one path returned for the other.
        if (slot.used && slot.seed == seed && slot.index == index && slot.paramsKey == key &&
            sameParams(slot.params, params)) {
            slot.lastUse = clock_;
            ++hits_;
            return slot.path;
        }
        if (!slot.used || (oldest->used && slot.lastUse < oldest->lastUse)) {
            oldest = &slot;
        }
    }
    ++misses_;
    Slot& slot = *oldest;
    slot.seed = seed;
    slot.index = index;
    slot.paramsKey = key;
    slot.lastUse = clock_;
    slot.used = true;
    slot.params = params;
    generateBolt(params, seed, index, slot.path);
    return slot.path;
}

void BoltCache::clear() {
    for (Slot& slot : slots_) {
        slot.used = false;
    }
    hits_ = 0;
    misses_ = 0;
}

BoltCache& boltCache() {
    thread_local BoltCache cache;
    return cache;
}

// ---- placing ---------------------------------------------------------------------------------------

glm::mat3 BoltPlacement::rotation() const {
    const glm::vec3 chord = end - start;
    const float len = glm::length(chord);
    if (!(len > 1e-9f)) {
        return glm::mat3(1.0f);
    }
    const glm::vec3 d = chord / len;
    const float c = d.z;
    if (c < -0.99999f) {
        // Straight down -Z: half a turn about X (the one place the minimal rotation is undefined).
        return glm::mat3(glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.0f, -1.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f));
    }
    // Rodrigues for the rotation of +Z onto d: I + [v]x + [v]x^2 / (1 + c), v = z x d.
    const glm::vec3 v(-d.y, d.x, 0.0f);
    const float k = 1.0f / (1.0f + c);
    // Column-major: m[col][row].
    glm::mat3 m(1.0f);
    m[0][0] = 1.0f - k * (v.y * v.y + v.z * v.z);
    m[0][1] = v.z + k * v.x * v.y;
    m[0][2] = -v.y + k * v.x * v.z;
    m[1][0] = -v.z + k * v.x * v.y;
    m[1][1] = 1.0f - k * (v.x * v.x + v.z * v.z);
    m[1][2] = v.x + k * v.y * v.z;
    m[2][0] = v.y + k * v.x * v.z;
    m[2][1] = -v.x + k * v.y * v.z;
    m[2][2] = 1.0f - k * (v.x * v.x + v.y * v.y);
    return m;
}

glm::vec3 BoltPlacement::place(const glm::vec3& canonical, const glm::mat3& r) const {
    // The two ends of the main channel land EXACTLY on the endpoints: a bolt that must touch a hull
    // or a marked spot does, to the bit.
    if (canonical.x == 0.0f && canonical.y == 0.0f) {
        if (canonical.z == 0.0f) {
            return start;
        }
        if (canonical.z == 1.0f) {
            return end;
        }
    }
    const float len = glm::length(end - start);
    const float u = std::clamp(canonical.z, 0.0f, 1.0f);
    return start + (r * canonical) * len + bow * (4.0f * u * (1.0f - u));
}

int boltLodDepth(int authored, float length, float distance) {
    const int asked = std::clamp(authored, 1, kBoltMaxDepth);
    // About 1,100 pixels per radian: a 1080-line frame at the engine's usual ~55 degree lens.
    constexpr float kPixelsPerRadian = 1100.0f;
    constexpr float kFinestPixels = 3.5f;
    if (!(length > 0.0f) || !std::isfinite(distance)) {
        return asked;
    }
    // From as fine as the strike can use up close, down until its segments are a few pixels long.
    int depth = std::min(asked + kBoltCloseLevels, kBoltMaxDepth);
    const float pixels = length / std::max(distance, 1e-3f) * kPixelsPerRadian;
    while (depth > std::min(asked, 2) && pixels / static_cast<float>(1 << depth) < kFinestPixels) {
        --depth;
    }
    return depth;
}

// ---- drawing ---------------------------------------------------------------------------------------

namespace {

// A zero-width, zero-opacity point just past `p` along `dir`: where a bridge to the next path
// starts or ends. Far enough from `p` (4 mm) that the ribbon's coincident-point filter keeps it.
RibbonPoint bridgePoint(const glm::vec3& p, const glm::vec3& dir) {
    RibbonPoint r;
    const float len = glm::length(dir);
    r.position = p + (len > 1e-9f ? dir / len : glm::vec3(0.0f, 1.0f, 0.0f)) * 0.004f;
    r.width = 0.0f;
    r.color = glm::vec3(0.0f);
    r.opacity = 0.0f;
    return r;
}

// How bright a cooling channel is at arc length `s`: 1 when it is not beading.
float beadAt(const BoltLook& look, std::uint32_t path, float s) {
    if (look.beads <= 0.0f) {
        return 1.0f;
    }
    const float h = along(look.beadSeed, path, 0xbeadu, 30u, s * 0.5f, 90.0f);
    const float x = std::clamp((h - 0.35f) / 0.4f, 0.0f, 1.0f);
    return 1.0f + std::min(look.beads, 1.0f) * (1.6f * x * x * (3.0f - 2.0f * x) - 0.95f);
}

// One lobe of light round every path of the bolt: `radius` metres at full width, `gain` its strength,
// revealed up to `look.reveal`. Each path is walked at the coarsest stride whose steps are still
// shorter than the lobe is wide, because light that wide cannot show the kinks between them.
struct Lobe {
    glm::vec3 color{0.0f};
    float radius = 1.0f;
    float viewLimit = 1.0f;       // no wider than this fraction of the distance to the eye
    std::uint32_t generations = 99; // paths deeper than this have none
};

void lobe(const BoltPath& path, const BoltPlacement& placement, const glm::mat3& r, const BoltLook& look,
          const Lobe& l, std::vector<RibbonLight>& out) {
    if (!(l.radius > 0.0f) || !(std::max({l.color.r, l.color.g, l.color.b}) > 0.0f)) {
        return;
    }
    const float opacity = std::clamp(look.opacity, 0.0f, 1.0f);
    struct Point {
        glm::vec3 position;
        glm::vec3 color;
        float radius;
    };
    for (std::size_t i = 0; i < path.paths.size(); ++i) {
        const BoltBranch& br = path.paths[i];
        const float gain = br.generation == 0 ? 1.0f : std::max(look.branchGain, 0.0f);
        const std::span<const BoltVertex> vs = path.path(i);
        if (br.count < 2 || gain <= 1e-3f || br.generation > l.generations || vs.front().s > look.reveal) {
            continue; // nothing to light, or the leader has not reached this branch yet
        }
        const auto point = [&](const BoltVertex& v) {
            Point p;
            p.position = placement.place(v.position, r);
            p.radius = l.radius * v.width;
            if (look.hasEye) {
                p.radius = std::min(p.radius, l.viewLimit * glm::length(look.eye - p.position));
            }
            float g = v.intensity * gain * beadAt(look, static_cast<std::uint32_t>(i), v.s);
            if (look.fadeIn > 0.0f) {
                const float x = std::clamp(v.position.z / look.fadeIn, 0.0f, 1.0f);
                g *= x * x * (3.0f - 2.0f * x);
                p.radius *= 0.35f + 0.65f * x;
            }
            if (look.fadeOut > 0.0f) {
                const float x = std::clamp((1.0f - v.position.z) / look.fadeOut, 0.0f, 1.0f);
                g *= 0.1f + 0.9f * x;
                p.radius *= 0.12f + 0.88f * x;
            }
            if (look.tip > 0.0f) {
                const float x = std::clamp(1.0f - (look.reveal - v.s) / 0.05f, 0.0f, 1.0f);
                g *= 1.0f + look.tip * x * x;
            }
            p.color = l.color * g;
            return p;
        };
        const float step = (vs.back().s - vs.front().s) * placement.length() / static_cast<float>(br.count - 1u);
        const float wide = l.radius * 0.5f * (vs.front().width + vs.back().width);
        std::size_t stride = 1;
        while (stride * 2 < vs.size() && step * static_cast<float>(stride) < 0.55f * wide) {
            stride *= 2;
        }
        Point from = point(vs.front());
        for (std::size_t k = 0; k + 1 < vs.size();) {
            const std::size_t next = std::min(k + stride, vs.size() - 1);
            BoltVertex to = vs[next];
            bool cut = false;
            if (to.s > look.reveal) {
                // The leader's tip: interpolated to exactly the reveal, so it grows smoothly.
                const BoltVertex& a = vs[k];
                const float u = std::clamp((look.reveal - a.s) / std::max(to.s - a.s, 1e-9f), 0.0f, 1.0f);
                to.position = glm::mix(a.position, to.position, u);
                to.intensity = a.intensity + (to.intensity - a.intensity) * u;
                to.width = a.width + (to.width - a.width) * u;
                to.s = look.reveal;
                cut = true;
            }
            const Point end = point(to);
            RibbonLight piece;
            piece.a = from.position;
            piece.b = end.position;
            piece.radius = 0.5f * (from.radius + end.radius);
            piece.colorA = from.color;
            piece.colorB = end.color;
            piece.opacity = opacity;
            if (glm::length(piece.b - piece.a) > 1e-6f) {
                out.push_back(piece);
            }
            if (cut) {
                break;
            }
            from = end;
            k = next;
        }
    }
}

} // namespace

BoltFit appendBoltStrips(RibbonSink& sink, const BoltPath& path, const BoltPlacement& placement,
                         const BoltLook& look, std::vector<RibbonLight>& scratch, std::uint32_t room) {
    if (path.paths.empty() || !(placement.length() > 1e-4f) || !(look.opacity > 1e-4f) || look.reveal <= 0.0f) {
        return BoltFit::Nothing;
    }
    const glm::mat3 r = placement.rotation();
    scratch.clear();
    // The core: the white-hot channel, falling to nothing just past its width.
    lobe(path, placement, r, look, Lobe{look.core, look.coreWidth * 0.62f, 0.0042f, 99u}, scratch);
    const std::size_t corePieces = scratch.size();
    if (corePieces == 0) {
        return BoltFit::Nothing;
    }
    // The glow, as light scattered off air is shaped: a strong part close in and a faint part far out,
    // both following the channel's own swelling, so no stretch of it is an even tube.
    lobe(path, placement, r, look, Lobe{look.glow * 1.2f, look.glowWidth * 0.11f, 0.01f, 99u}, scratch);
    lobe(path, placement, r, look, Lobe{look.glow * 0.17f, look.glowWidth * 0.36f, 0.035f, 2u}, scratch);
    lobe(path, placement, r, look, Lobe{look.glow * 0.022f, look.glowWidth * 1.3f, 0.1f, 1u}, scratch);
    for (const BoltLamp& lamp : look.lamps) {
        // Brought towards the eye by its own size, so the surface it sits on does not cut it in half.
        glm::vec3 near(0.0f);
        if (look.hasEye) {
            const glm::vec3 v = look.eye - lamp.at;
            const float d = glm::length(v);
            near = d > 1e-4f ? v * (std::min(lamp.radius, 0.5f * d) / d) : near;
        }
        // Two pieces, bright where they meet and gone at the far ends: a lens, not a bar.
        for (const glm::vec3& end : {lamp.a, lamp.b}) {
            RibbonLight piece;
            piece.a = lamp.at + near;
            piece.b = end + near;
            piece.radius = lamp.radius;
            piece.colorA = lamp.color;
            piece.opacity = std::clamp(look.opacity, 0.0f, 1.0f);
            scratch.push_back(piece);
        }
    }
    // Both strips are measured before either is written, so a bolt is never half drawn for want of
    // vertices.
    const std::span<const RibbonLight> all(scratch);
    const std::span<const RibbonLight> core = all.first(corePieces);
    const std::span<const RibbonLight> glow = all.subspan(corePieces);
    if (RibbonSink::lightVerticesFor(core.size()) + RibbonSink::lightVerticesFor(glow.size()) > std::min(room, sink.remaining())) {
        return BoltFit::NoRoom;
    }
    if (sink.appendLight(core) != RibbonFit::Written) {
        return BoltFit::NoRoom;
    }
    return sink.appendLight(glow) == RibbonFit::NoFit ? BoltFit::CoreOnly : BoltFit::Written;
}

BoltFit appendStreaks(RibbonSink& sink, std::span<const BoltStreak> streaks, std::vector<RibbonPoint>& scratch) {
    scratch.clear();
    for (const BoltStreak& s : streaks) {
        if (!(s.opacity > 1e-4f) || glm::length(s.head - s.tail) < 2e-3f) {
            continue;
        }
        RibbonPoint tail;
        tail.position = s.tail;
        tail.width = s.width * 0.4f;
        tail.color = s.color * 0.35f;
        tail.opacity = std::clamp(s.opacity, 0.0f, 1.0f);
        RibbonPoint head = tail;
        head.position = s.head;
        head.width = s.width;
        head.color = s.color;
        if (!scratch.empty()) {
            const RibbonPoint prevEnd = scratch.back();
            const RibbonPoint prevBefore = scratch[scratch.size() - 2];
            scratch.push_back(bridgePoint(prevEnd.position, prevEnd.position - prevBefore.position));
            scratch.push_back(bridgePoint(tail.position, tail.position - head.position));
        }
        scratch.push_back(tail);
        scratch.push_back(head);
    }
    if (scratch.size() < 2) {
        return BoltFit::Nothing;
    }
    if (RibbonSink::verticesFor(scratch.size(), 0) > sink.remaining()) {
        return BoltFit::NoRoom;
    }
    RibbonStyle style;
    style.blend = RibbonBlend::Additive;
    style.coreFraction = 0.3f;
    style.glow = 0.6f;
    style.coreBoost = 1.0f;
    style.softEdge = true;
    switch (sink.appendStrip(scratch, 0, style)) {
    case RibbonFit::Written:
    case RibbonFit::Reduced: return BoltFit::Written;
    case RibbonFit::NoFit: return BoltFit::NoRoom;
    case RibbonFit::Nothing: return BoltFit::Nothing;
    }
    return BoltFit::Nothing;
}

} // namespace avgen::world
