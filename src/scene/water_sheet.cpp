#include "scene/water_sheet.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace avgen::scene {

namespace {

// Twice the signed area of the triangle a, b, c in the xz plane; positive when it runs counter-clockwise seen from +Y.
float cross2(const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
    return (b.z - a.z) * (c.x - a.x) - (b.x - a.x) * (c.z - a.z);
}

bool sameXz(const glm::vec3& a, const glm::vec3& b) { return a.x == b.x && a.z == b.z; }

// Whether p lies inside or on the counter-clockwise triangle a, b, c.
bool inTriangle(const glm::vec3& p, const glm::vec3& a, const glm::vec3& b, const glm::vec3& c) {
    return cross2(a, b, p) >= 0.0f && cross2(b, c, p) >= 0.0f && cross2(c, a, p) >= 0.0f;
}

// Whether the open segments p1-p2 and p3-p4 cross (a touch at an end does not count).
bool segmentsCross(const glm::vec3& p1, const glm::vec3& p2, const glm::vec3& p3, const glm::vec3& p4) {
    const float d1 = cross2(p3, p4, p1);
    const float d2 = cross2(p3, p4, p2);
    const float d3 = cross2(p1, p2, p3);
    const float d4 = cross2(p1, p2, p4);
    return ((d1 > 0.0f && d2 < 0.0f) || (d1 < 0.0f && d2 > 0.0f)) && ((d3 > 0.0f && d4 < 0.0f) || (d3 < 0.0f && d4 > 0.0f));
}

glm::vec3 catmullRom(const glm::vec3& p0, const glm::vec3& p1, const glm::vec3& p2, const glm::vec3& p3, float t) {
    const float t2 = t * t;
    const float t3 = t2 * t;
    return 0.5f * ((2.0f * p1) + (-p0 + p2) * t + (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2 +
                   (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t3);
}

} // namespace

float waterRingArea2(std::span<const glm::vec3> ring) {
    double sum = 0.0;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const glm::vec3& a = ring[i];
        const glm::vec3& b = ring[(i + 1) % ring.size()];
        sum += static_cast<double>(a.z) * b.x - static_cast<double>(b.z) * a.x;
    }
    return static_cast<float>(sum);
}

Result<std::vector<glm::vec3>> waterEllipseRing(glm::vec2 center, glm::vec2 size, float level, std::uint32_t segments) {
    if (!(size.x > 0.0f) || !(size.y > 0.0f) || !std::isfinite(size.x) || !std::isfinite(size.y)) {
        return fail("an ellipse needs a size above 0 in both x and z (metres, full width)");
    }
    segments = std::clamp<std::uint32_t>(segments, 8, 256);
    std::vector<glm::vec3> ring;
    ring.reserve(segments);
    for (std::uint32_t i = 0; i < segments; ++i) {
        // Seen from above with x right and z toward the viewer, increasing angle runs clockwise; negate z so the ring
        // is counter-clockwise about +Y.
        const float a = 2.0f * std::numbers::pi_v<float> * static_cast<float>(i) / static_cast<float>(segments);
        ring.emplace_back(center.x + 0.5f * size.x * std::cos(a), level, center.y - 0.5f * size.y * std::sin(a));
    }
    if (auto ok = checkWaterRing(ring, "the ellipse"); !ok) {
        return std::unexpected(ok.error());
    }
    return ring;
}

Result<std::vector<glm::vec3>> waterChannelRing(std::span<const glm::vec3> line, float width) {
    if (line.size() < 2) {
        return fail("a channel needs at least two centreline points");
    }
    if (!(width > 0.0f) || !std::isfinite(width)) {
        return fail("a channel needs a width above 0 (metres)");
    }
    for (std::size_t i = 1; i < line.size(); ++i) {
        if (sameXz(line[i], line[i - 1])) {
            return fail("centreline points {} and {} are at the same place", i - 1, i);
        }
    }
    // Smooth through the points: a few waypoints become a bending line. Fewer steps per segment when the line is long,
    // so the ring stays inside kMaxWaterRingPoints (two sides).
    const std::size_t segments = line.size() - 1;
    const std::size_t perSide = kMaxWaterRingPoints / 2;
    const std::size_t steps = std::clamp<std::size_t>((perSide - 1) / segments, 1, 8);
    std::vector<glm::vec3> samples;
    for (std::size_t i = 0; i < segments; ++i) {
        const glm::vec3& p0 = line[i == 0 ? 0 : i - 1];
        const glm::vec3& p1 = line[i];
        const glm::vec3& p2 = line[i + 1];
        const glm::vec3& p3 = line[i + 2 < line.size() ? i + 2 : i + 1];
        for (std::size_t s = 0; s < steps; ++s) {
            glm::vec3 p = catmullRom(p0, p1, p2, p3, static_cast<float>(s) / static_cast<float>(steps));
            samples.push_back(p);
        }
    }
    samples.push_back(line.back());
    if (samples.size() > perSide) {
        return fail("the centreline has too many points ({}); a channel takes at most {}", line.size(), perSide / 2);
    }
    std::vector<glm::vec3> left;
    std::vector<glm::vec3> right;
    const float half = 0.5f * width;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const glm::vec3& before = samples[i == 0 ? 0 : i - 1];
        const glm::vec3& after = samples[i + 1 < samples.size() ? i + 1 : i];
        glm::vec2 dir(after.x - before.x, after.z - before.z);
        const float len = glm::length(dir);
        if (len < 1e-6f) {
            return fail("the centreline doubles back on itself at point {}", i);
        }
        dir /= len;
        // The left bank, facing downstream, is the side the counter-clockwise ring will traverse first when it runs
        // down the left; `waterRingArea2` fixes the order afterwards.
        const glm::vec3 n(-dir.y, 0.0f, dir.x);
        left.push_back(samples[i] + n * half);
        right.push_back(samples[i] - n * half);
    }
    std::vector<glm::vec3> ring = left;
    ring.insert(ring.end(), right.rbegin(), right.rend());
    if (auto ok = checkWaterRing(ring, "the channel"); !ok) {
        return fail("{}; the line bends tighter than the channel is wide, so spread its points out or make it narrower",
                    ok.error().message);
    }
    return ring;
}

Result<void> checkWaterRing(std::span<const glm::vec3> ring, const std::string& what) {
    if (ring.size() < 3) {
        return fail("{} needs at least 3 points", what);
    }
    if (ring.size() > kMaxWaterRingPoints) {
        return fail("{} has {} points; at most {} are taken", what, ring.size(), kMaxWaterRingPoints);
    }
    glm::vec3 lo = ring[0];
    glm::vec3 hi = ring[0];
    for (const glm::vec3& p : ring) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
            return fail("{} has a point that is not a finite number", what);
        }
        lo = glm::min(lo, p);
        hi = glm::max(hi, p);
    }
    if (std::max(hi.x - lo.x, hi.z - lo.z) > kMaxWaterExtent) {
        return fail("{} is more than {} m across", what, static_cast<int>(kMaxWaterExtent));
    }
    const std::size_t n = ring.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (sameXz(ring[i], ring[(i + 1) % n])) {
            return fail("{}: points {} and {} are at the same place", what, i, (i + 1) % n);
        }
        for (std::size_t j = i + 2; j < n; ++j) {
            if (i == 0 && j == n - 1) {
                continue; // the closing edge touches the first
            }
            if (segmentsCross(ring[i], ring[(i + 1) % n], ring[j], ring[(j + 1) % n])) {
                return fail("{} crosses itself between points {} and {}", what, i, j);
            }
        }
    }
    if (std::abs(waterRingArea2(ring)) < 1e-3f) {
        return fail("{} encloses no area", what);
    }
    return {};
}

Result<std::vector<std::uint32_t>> triangulateWaterRing(std::span<const glm::vec3> ring) {
    if (auto ok = checkWaterRing(ring, "the water outline"); !ok) {
        return std::unexpected(ok.error());
    }
    const std::size_t n = ring.size();
    std::vector<std::uint32_t> order(n);
    for (std::size_t i = 0; i < n; ++i) {
        order[i] = static_cast<std::uint32_t>(i);
    }
    if (waterRingArea2(ring) < 0.0f) {
        std::reverse(order.begin(), order.end()); // work counter-clockwise
    }
    std::vector<std::uint32_t> out;
    out.reserve((n - 2) * 3);
    std::size_t guard = n * n + 8;
    while (order.size() > 3 && guard-- > 0) {
        bool clipped = false;
        const std::size_t m = order.size();
        for (std::size_t i = 0; i < m && !clipped; ++i) {
            const std::uint32_t ia = order[(i + m - 1) % m];
            const std::uint32_t ib = order[i];
            const std::uint32_t ic = order[(i + 1) % m];
            const glm::vec3 &a = ring[ia], &b = ring[ib], &c = ring[ic];
            if (cross2(a, b, c) <= 0.0f) {
                continue; // reflex or flat: not an ear
            }
            bool empty = true;
            for (std::size_t k = 0; k < m && empty; ++k) {
                const std::uint32_t ip = order[k];
                if (ip == ia || ip == ib || ip == ic) {
                    continue;
                }
                const glm::vec3& p = ring[ip];
                if (sameXz(p, a) || sameXz(p, b) || sameXz(p, c)) {
                    continue;
                }
                empty = !inTriangle(p, a, b, c);
            }
            if (!empty) {
                continue;
            }
            out.insert(out.end(), {ia, ib, ic});
            order.erase(order.begin() + static_cast<std::ptrdiff_t>(i));
            clipped = true;
        }
        if (!clipped) {
            // Only flat or reflex corners are left: drop a flat one (three points on a line) and go on.
            bool dropped = false;
            for (std::size_t i = 0; i < order.size() && !dropped; ++i) {
                const std::size_t m2 = order.size();
                if (std::abs(cross2(ring[order[(i + m2 - 1) % m2]], ring[order[i]], ring[order[(i + 1) % m2]])) <= 1e-6f) {
                    order.erase(order.begin() + static_cast<std::ptrdiff_t>(i));
                    dropped = true;
                }
            }
            if (!dropped) {
                return fail("the water outline could not be filled; it may be too thin or have points on top of each other");
            }
        }
    }
    if (order.size() == 3 && cross2(ring[order[0]], ring[order[1]], ring[order[2]]) > 0.0f) {
        out.insert(out.end(), {order[0], order[1], order[2]});
    }
    if (out.empty()) {
        return fail("the water outline could not be filled");
    }
    return out;
}

Result<std::vector<std::uint8_t>> buildWaterSheetGlb(std::span<const glm::vec3> ring, glm::vec3 origin) {
    auto tris = triangulateWaterRing(ring);
    if (!tris) {
        return std::unexpected(tris.error());
    }
    std::vector<float> positions;
    std::vector<float> normals;
    glm::vec3 lo(1e30f), hi(-1e30f);
    for (const glm::vec3& p : ring) {
        const glm::vec3 q = p - origin;
        positions.insert(positions.end(), {q.x, q.y, q.z});
        normals.insert(normals.end(), {0.0f, 1.0f, 0.0f});
        lo = glm::min(lo, q);
        hi = glm::max(hi, q);
    }
    std::vector<std::uint8_t> bin;
    const auto append = [&bin](const void* data, std::size_t bytes) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        bin.insert(bin.end(), p, p + bytes);
        while (bin.size() % 4 != 0) {
            bin.push_back(0);
        }
    };
    append(positions.data(), positions.size() * sizeof(float));
    append(normals.data(), normals.size() * sizeof(float));
    append(tris->data(), tris->size() * sizeof(std::uint32_t));
    using nlohmann::json;
    const std::size_t pBytes = positions.size() * sizeof(float);
    const std::size_t iBytes = tris->size() * sizeof(std::uint32_t);
    json doc{{"asset", {{"version", "2.0"}}},
             {"scene", 0},
             {"scenes", json::array({json{{"nodes", json::array({0})}}})},
             {"nodes", json::array({json{{"name", "water"}, {"mesh", 0}}})},
             {"meshes", json::array({json{{"primitives",
                                           json::array({json{{"attributes", {{"POSITION", 0}, {"NORMAL", 1}}},
                                                             {"indices", 2},
                                                             {"material", 0}}})}}})},
             {"materials", json::array({json{{"name", kWaterSheetMaterial},
                                             {"pbrMetallicRoughness",
                                              {{"baseColorFactor", {0.04, 0.12, 0.14, 1.0}},
                                               {"metallicFactor", 0.0},
                                               {"roughnessFactor", 0.1}}},
                                             {"doubleSided", true}}})},
             {"buffers", json::array({json{{"byteLength", bin.size()}}})},
             {"bufferViews", json::array({json{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", pBytes}},
                                          json{{"buffer", 0}, {"byteOffset", pBytes}, {"byteLength", pBytes}},
                                          json{{"buffer", 0}, {"byteOffset", 2 * pBytes}, {"byteLength", iBytes}}})},
             {"accessors",
              json::array({json{{"bufferView", 0}, {"componentType", 5126}, {"count", ring.size()}, {"type", "VEC3"},
                                {"min", {lo.x, lo.y, lo.z}}, {"max", {hi.x, hi.y, hi.z}}},
                           json{{"bufferView", 1}, {"componentType", 5126}, {"count", ring.size()}, {"type", "VEC3"}},
                           json{{"bufferView", 2}, {"componentType", 5125}, {"count", tris->size()}, {"type", "SCALAR"}}})}};
    std::string text = doc.dump();
    while (text.size() % 4 != 0) {
        text.push_back(' ');
    }
    std::vector<std::uint8_t> glb;
    const auto u32 = [&glb](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            glb.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
        }
    };
    u32(0x46546C67u); // "glTF"
    u32(2);
    u32(static_cast<std::uint32_t>(12 + 8 + text.size() + 8 + bin.size()));
    u32(static_cast<std::uint32_t>(text.size()));
    u32(0x4E4F534Au); // JSON
    glb.insert(glb.end(), text.begin(), text.end());
    u32(static_cast<std::uint32_t>(bin.size()));
    u32(0x004E4942u); // BIN
    glb.insert(glb.end(), bin.begin(), bin.end());
    return glb;
}

} // namespace avgen::scene
