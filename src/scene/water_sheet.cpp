#include "scene/water_sheet.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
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

// A centripetal Catmull-Rom (Barry-Goldman, alpha 0.5) in the xz plane: unlike the uniform curve it never loops or
// overshoots where neighbouring points are unevenly spaced, which a falls (two points half a metre apart between two
// ten metres apart) always is. The ends are mirrored past the first and last point.
glm::vec3 centripetal(glm::vec3 p0, const glm::vec3& p1, const glm::vec3& p2, glm::vec3 p3, float u) {
    if (sameXz(p0, p1)) {
        p0 = 2.0f * p1 - p2;
    }
    if (sameXz(p3, p2)) {
        p3 = 2.0f * p2 - p1;
    }
    const auto knot = [](const glm::vec3& a, const glm::vec3& b) {
        return std::max(std::sqrt(glm::length(glm::vec2(b.x - a.x, b.z - a.z))), 1e-4f);
    };
    const float t0 = 0.0f;
    const float t1 = t0 + knot(p0, p1);
    const float t2 = t1 + knot(p1, p2);
    const float t3 = t2 + knot(p2, p3);
    const float t = t1 + u * (t2 - t1);
    const glm::vec3 a1 = (t1 - t) / (t1 - t0) * p0 + (t - t0) / (t1 - t0) * p1;
    const glm::vec3 a2 = (t2 - t) / (t2 - t1) * p1 + (t - t1) / (t2 - t1) * p2;
    const glm::vec3 a3 = (t3 - t) / (t3 - t2) * p2 + (t - t2) / (t3 - t2) * p3;
    const glm::vec3 b1 = (t2 - t) / (t2 - t0) * a1 + (t - t0) / (t2 - t0) * a2;
    const glm::vec3 b2 = (t3 - t) / (t3 - t1) * a2 + (t - t1) / (t3 - t1) * a3;
    return (t2 - t) / (t2 - t1) * b1 + (t - t1) / (t2 - t1) * b2;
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
    if (!(width > 0.0f) || !std::isfinite(width)) {
        return fail("a channel needs a width above 0 (metres)");
    }
    std::vector<WaterChannelPoint> points;
    points.reserve(line.size());
    for (const glm::vec3& p : line) {
        points.push_back(WaterChannelPoint{p, width});
    }
    auto mesh = buildWaterChannel(points);
    if (!mesh) {
        return std::unexpected(mesh.error());
    }
    return std::move(mesh->ring);
}

float waterChannelShear(float r) {
    // A parabola, as the terrain's river has (WaterBody::shearProfile with its default bank shear): a linear ramp puts
    // the whole of midstream at one speed and reads as a belt.
    return 1.0f - 0.7f * std::clamp(r * r, 0.0f, 1.0f);
}

namespace {

// Fritsch-Carlson: the tangent at a point between two secants, zero where they disagree in sign (a peak or a trough
// stays at the point) and their harmonic mean otherwise, which keeps every segment monotone.
float monotoneTangent(float before, float after) {
    if (before * after <= 0.0f) {
        return 0.0f;
    }
    return 2.0f * before * after / (before + after);
}

float hermite(float y0, float y1, float m0, float m1, float t) {
    const float t2 = t * t;
    const float t3 = t2 * t;
    return (2.0f * t3 - 3.0f * t2 + 1.0f) * y0 + (t3 - 2.0f * t2 + t) * m0 + (-2.0f * t3 + 3.0f * t2) * y1 +
           (t3 - t2) * m1;
}

float median(std::vector<float> v) {
    if (v.empty()) {
        return 0.0f;
    }
    const auto mid = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
    std::nth_element(v.begin(), mid, v.end());
    return *mid;
}

constexpr float kSlopeFloor = 0.003f;  // a flat channel still has the drop that makes it run
constexpr float kSlowest = 0.3f;       // a pool keeps some current
constexpr float kChurnCarry = 2.5f;    // the most of a falls' speed the water below it carries on
constexpr float kChurnWidths = 3.0f;   // ...decaying over this many channel widths
constexpr float kFallsStraight = 0.9f; // a falls whose line stays within 25 degrees of straight falls one way
constexpr float kFootFlat = 0.17633f;  // a face lands where the water gets flatter than 10 degrees...
constexpr float kFootTurn = 30.0f;     // ...and has a foot to round if the arc meets it steeper than this, all falls to the shader
constexpr float kFootDrop = 0.15f;     // metres of fall below which a step is left as it is
constexpr float kFootRadius = 0.3f;    // metres, the foot's radius...
constexpr float kLipRadius = 0.25f;    // ...and the lip's...
constexpr float kFallsRound = 0.75f;   // ...or this share of a lower fall
constexpr float kFootRow = 3.0f;       // degrees each row of a rounded lip or foot turns
constexpr float kLipPast = 3.0f;       // degrees past the steepest of the face the lip turns, to come back to it...
constexpr float kLipMost = 88.5f;      // ...but short of upright

// The row `at` metres along, between two rows either side of it.
WaterChannelSample between(const WaterChannelSample& a, const WaterChannelSample& b, float at) {
    const float t = std::clamp((at - a.along) / std::max(b.along - a.along, 1e-6f), 0.0f, 1.0f);
    WaterChannelSample row;
    row.position = glm::mix(a.position, b.position, t);
    row.direction = glm::normalize(glm::mix(a.direction, b.direction, t));
    row.width = glm::mix(a.width, b.width, t);
    row.speed = glm::mix(a.speed, b.speed, t);
    row.along = at;
    return row;
}

// Puts `rows` in place of the rows between `first` and `last` (both kept), their patterns all carried `way`. Returns the
// index of the last one.
std::size_t replaceRows(std::vector<WaterChannelSample>& samples, std::vector<glm::vec2>& carried, std::size_t first,
                        std::size_t last, const std::vector<WaterChannelSample>& rows, glm::vec2 way) {
    const auto from = static_cast<std::ptrdiff_t>(first) + 1;
    const auto to = static_cast<std::ptrdiff_t>(last);
    samples.erase(samples.begin() + from, samples.begin() + to);
    samples.insert(samples.begin() + from, rows.begin(), rows.end());
    carried.erase(carried.begin() + from, carried.begin() + to);
    carried.insert(carried.begin() + from, rows.size(), way);
    for (std::size_t i = first + 1; i <= first + rows.size(); ++i) {
        const WaterChannelSample& a = samples[i - 1];
        const WaterChannelSample& b = samples[std::min(i + 1, samples.size() - 1)];
        samples[i].slope = std::max(0.0f, (a.position.y - b.position.y) / std::max(b.along - a.along, 1e-4f));
    }
    return first + rows.size();
}

// Rounds the lip of every falls (ADR-3199): the water goes on past the edge and bends over it on an arc, and meets the old
// face further down. Like the foot it only ever lifts the water.
void roundFallsLips(std::vector<WaterChannelSample>& samples, std::vector<glm::vec2>& carried, std::size_t mostRows) {
    const auto slopeAfter = [&](std::size_t k) {
        return (samples[k].position.y - samples[k + 1].position.y) / std::max(samples[k + 1].along - samples[k].along, 1e-6f);
    };
    for (std::size_t k = 1; k + 1 < samples.size(); ++k) {
        if (slopeAfter(k - 1) >= kFootFlat || slopeAfter(k) <= kFootFlat) {
            continue;
        }
        std::size_t foot = k + 1;
        float steepest = slopeAfter(k);
        while (foot + 1 < samples.size() && slopeAfter(foot) > kFootFlat) {
            steepest = std::max(steepest, slopeAfter(foot));
            ++foot;
        }
        const float lipAt = samples[k].along;
        const float lipY = samples[k].position.y;
        const float drop = lipY - samples[foot].position.y;
        if (drop < kFootDrop || steepest < 1.0f) {
            continue;
        }
        const float radius = std::min(kLipRadius, kFallsRound * drop);
        const float level = std::max(slopeAfter(k - 1), 0.0f);
        const float turn = std::min(glm::degrees(std::atan(steepest)) + kLipPast, kLipMost);
        const float end = glm::radians(turn);
        const float bend = radius * std::sin(end);
        const auto over = [&](float at) { // the arc, then straight on down
            const float out = at - lipAt;
            const float fall = out < bend ? radius - std::sqrt(std::max(radius * radius - out * out, 0.0f))
                                          : radius * (1.0f - std::cos(end)) + (out - bend) * std::tan(end);
            return lipY - level * out - fall;
        };
        const auto face = [&](float at) {
            std::size_t j = k;
            while (j + 1 < foot && samples[j + 1].along < at) {
                ++j;
            }
            const float t = (at - samples[j].along) / std::max(samples[j + 1].along - samples[j].along, 1e-6f);
            return glm::mix(samples[j].position.y, samples[j + 1].position.y, std::clamp(t, 0.0f, 1.0f));
        };
        float meets = lipAt; // where the new line comes back to the old face
        const float limit = samples[foot].along;
        for (int i = 1; i <= 400; ++i) {
            const float at = glm::mix(lipAt, limit, static_cast<float>(i) / 400.0f);
            if (over(at) <= face(at)) {
                break;
            }
            meets = at;
        }
        if (meets <= lipAt || meets >= limit) {
            continue; // the face bends away more gently than the arc, or there is no room for one
        }
        std::vector<float> rows;
        const int steps = static_cast<int>(std::ceil(turn / kFootRow));
        for (int i = 1; i <= steps; ++i) {
            const float at = lipAt + radius * std::sin(end * static_cast<float>(i) / static_cast<float>(steps));
            if (at < meets) {
                rows.push_back(at);
            }
        }
        rows.push_back(meets);
        for (std::size_t j = k + 1; j < foot && samples[j].along < meets; ++j) {
            std::erase_if(rows, [&](float at) { return std::abs(at - samples[j].along) < 0.002f; });
            rows.push_back(samples[j].along);
        }
        std::sort(rows.begin(), rows.end());
        std::size_t last = k + 1; // the first old row past them
        while (samples[last].along <= rows.back()) {
            ++last;
        }
        if (samples.size() - (last - k - 1) + rows.size() > mostRows) {
            continue;
        }
        std::vector<WaterChannelSample> arc;
        std::size_t j = k;
        for (const float at : rows) {
            while (samples[j + 1].along < at) {
                ++j;
            }
            WaterChannelSample row = between(samples[j], samples[j + 1], at);
            row.position.y = std::max(row.position.y, over(at));
            arc.push_back(row);
        }
        const glm::vec2 way = carried[k + 1];
        k = replaceRows(samples, carried, k, last, arc, way);
    }
}

// Rounds the foot of every falls (ADR-3199). The shader takes a face from river to falls between 20 and 30 degrees, and a
// curve through a few waypoints passed through those within millimetres: one mesh row was all falls and the next all pool,
// a hard line across the water. Each foot becomes an arc that rests against the face and lies down into the pool. It only
// ever lifts the water, so no bed comes through, and the plan is not touched. A channel with no such foot is not changed.
void roundFallsFeet(std::vector<WaterChannelSample>& samples, std::vector<glm::vec2>& carried, std::size_t mostRows) {
    const auto slopeAfter = [&](std::size_t k) {
        return (samples[k].position.y - samples[k + 1].position.y) / std::max(samples[k + 1].along - samples[k].along, 1e-6f);
    };
    for (std::size_t k = 1; k + 1 < samples.size(); ++k) {
        if (slopeAfter(k - 1) <= kFootFlat || slopeAfter(k) >= kFootFlat) {
            continue;
        }
        std::size_t top = k - 1;
        while (top > 0 && slopeAfter(top - 1) > kFootFlat) {
            --top;
        }
        const float footAt = samples[k].along;
        const float footY = samples[k].position.y;
        const float drop = samples[top].position.y - footY;
        if (drop < kFootDrop) {
            continue;
        }
        const float radius = std::min(kFootRadius, kFallsRound * drop);
        const float poolSlope = slopeAfter(k);
        const auto pool = [&](float at) { return footY - poolSlope * (at - footAt); };
        // Where the arc lies down: as near the face as a circle of this radius fits in the corner.
        float restsAt = footAt;
        float touches = footAt;
        for (std::size_t j = top; j < k; ++j) {
            for (int i = 0; i <= 32; ++i) {
                const float t = static_cast<float>(i) / 32.0f;
                const float at = glm::mix(samples[j].along, samples[j + 1].along, t);
                const float height = glm::mix(samples[j].position.y, samples[j + 1].position.y, t) - pool(at);
                if (height < 0.0f || height > radius) {
                    continue;
                }
                const float reach = at + std::sqrt(std::max(radius * radius - (radius - height) * (radius - height), 0.0f));
                if (reach > restsAt) {
                    restsAt = reach;
                    touches = at;
                }
            }
        }
        if (restsAt <= footAt || restsAt >= samples.back().along) {
            continue;
        }
        const float turn = std::asin(std::min((restsAt - touches) / radius, 1.0f));
        if (glm::degrees(turn) < kFootTurn) {
            continue; // it eases into the pool already
        }
        // The old rows from where the arc touches to where it lies down, and new ones every few degrees between them.
        std::vector<float> rows;
        const int steps = std::max(1, static_cast<int>(std::ceil(glm::degrees(turn) / kFootRow)));
        for (int i = steps; i >= 0; --i) {
            rows.push_back(restsAt - radius * std::sin(turn * static_cast<float>(i) / static_cast<float>(steps)));
        }
        std::size_t first = k; // the last old row before the arc
        while (first > 0 && samples[first].along >= touches) {
            --first;
        }
        std::size_t last = k; // the first old row past it
        while (samples[last].along <= restsAt) {
            ++last;
        }
        for (std::size_t j = first + 1; j < last; ++j) { // an old row takes the place of a new one it nearly meets
            std::erase_if(rows, [&](float at) { return std::abs(at - samples[j].along) < 0.002f; });
            rows.push_back(samples[j].along);
        }
        std::sort(rows.begin(), rows.end());
        if (samples.size() - (last - first - 1) + rows.size() > mostRows) {
            continue;
        }
        std::vector<WaterChannelSample> arc;
        std::size_t j = first;
        for (const float at : rows) {
            while (samples[j + 1].along < at) {
                ++j;
            }
            WaterChannelSample row = between(samples[j], samples[j + 1], at);
            const float gap = std::max(restsAt - at, 0.0f);
            const float lift = gap < radius ? radius - std::sqrt(radius * radius - gap * gap) : radius;
            row.position.y = std::max(row.position.y, (at < footAt ? pool(at) : row.position.y) + lift);
            arc.push_back(row);
        }
        // The face's patterns go on falling its way round the foot.
        const glm::vec2 way = carried[k - 1];
        k = replaceRows(samples, carried, first, last, arc, way);
    }
}

} // namespace

Result<WaterChannelMesh> buildWaterChannel(std::span<const WaterChannelPoint> line) {
    if (line.size() < 2) {
        return fail("a channel needs at least two centreline points");
    }
    for (std::size_t i = 0; i < line.size(); ++i) {
        const float w = line[i].width;
        if (!(w > 0.0f) || !std::isfinite(w)) {
            return fail("a channel needs a width above 0 (metres); point {} has {}", i, w);
        }
        if (i > 0 && sameXz(line[i].position, line[i - 1].position)) {
            return fail("centreline points {} and {} are at the same place", i - 1, i);
        }
    }
    // Smooth through the points (centripetal Catmull-Rom): a few waypoints become a bending line. Fewer steps per segment when the line is long,
    // so the ring stays inside kMaxWaterRingPoints (two sides).
    const std::size_t segments = line.size() - 1;
    const std::size_t perSide = kMaxWaterRingPoints / 2;
    const std::size_t steps = std::clamp<std::size_t>((perSide - 1) / segments, 1, 8);
    // Heights by a monotone curve, not the Catmull-Rom the plan view uses: that one overshoots at a step, and water
    // that rises just before it falls is the one thing a stream never does.
    std::vector<float> tangent(line.size(), 0.0f);
    for (std::size_t i = 0; i < line.size(); ++i) {
        const float before = i > 0 ? line[i].position.y - line[i - 1].position.y : 0.0f;
        const float after = i + 1 < line.size() ? line[i + 1].position.y - line[i].position.y : 0.0f;
        tangent[i] = i == 0 ? after : (i + 1 == line.size() ? before : monotoneTangent(before, after));
    }
    WaterChannelMesh mesh;
    std::vector<WaterChannelSample>& samples = mesh.samples;
    for (std::size_t i = 0; i < segments; ++i) {
        const glm::vec3& p0 = line[i == 0 ? 0 : i - 1].position;
        const glm::vec3& p1 = line[i].position;
        const glm::vec3& p2 = line[i + 1].position;
        const glm::vec3& p3 = line[i + 2 < line.size() ? i + 2 : i + 1].position;
        // The plan-view curve's parameter does not run at an even pace along it (it slows toward a point with a short
        // neighbour), so heights and widths go by the share of the segment's length a sample has covered: an even
        // descent stays an even slope however the points are spaced.
        std::array<glm::vec3, 9> plan{};
        std::array<float, 9> covered{};
        for (std::size_t s = 0; s <= steps; ++s) {
            plan[s] = centripetal(p0, p1, p2, p3, static_cast<float>(s) / static_cast<float>(steps));
            covered[s] = s == 0 ? 0.0f : covered[s - 1] + glm::length(glm::vec2(plan[s].x - plan[s - 1].x, plan[s].z - plan[s - 1].z));
        }
        for (std::size_t s = 0; s < steps; ++s) {
            const float u = covered[steps] > 0.0f ? covered[s] / covered[steps] : static_cast<float>(s) / static_cast<float>(steps);
            WaterChannelSample sample;
            sample.position = plan[s];
            sample.position.y = hermite(p1.y, p2.y, tangent[i], tangent[i + 1], u);
            sample.width = glm::mix(line[i].width, line[i + 1].width, u);
            samples.push_back(sample);
        }
    }
    samples.push_back(WaterChannelSample{line.back().position, {1.0f, 0.0f}, line.back().width});
    if (samples.size() > perSide) {
        return fail("the centreline has too many points ({}); a channel takes at most {}", line.size(), perSide / 2);
    }
    std::size_t n = samples.size();
    for (std::size_t k = 0; k < n; ++k) {
        const glm::vec3& before = samples[k == 0 ? 0 : k - 1].position;
        const glm::vec3& after = samples[k + 1 < n ? k + 1 : k].position;
        glm::vec2 dir(after.x - before.x, after.z - before.z);
        const float len = glm::length(dir);
        if (len < 1e-6f) {
            return fail("the centreline doubles back on itself at point {}", k);
        }
        samples[k].direction = dir / len;
        if (k > 0) {
            const glm::vec3& prev = samples[k - 1].position;
            samples[k].along = samples[k - 1].along + glm::length(glm::vec2(samples[k].position.x - prev.x, samples[k].position.z - prev.z));
        }
    }
    for (std::size_t k = 0; k < n; ++k) {
        const WaterChannelSample& a = samples[k == 0 ? 0 : k - 1];
        const WaterChannelSample& b = samples[k + 1 < n ? k + 1 : k];
        const float run = std::max(b.along - a.along, 1e-4f);
        samples[k].slope = std::max(0.0f, (a.position.y - b.position.y) / run);
    }
    mesh.runsUphill = line.back().position.y > line.front().position.y + 1e-4f;

    // Which way the surface's patterns are carried: along the channel, but one way down the whole of a falls (ADR-3199).
    // The curve is still turning a little between the lip and the foot, and a face a metre tall is a few samples long:
    // carried each its own way, strands that should hang straight bent into arrows.
    std::vector<glm::vec2> carried(n);
    for (std::size_t k = 0; k < n; ++k) {
        carried[k] = samples[k].direction;
    }
    const auto steep = [&](std::size_t k) { // the step from sample k to the next is past 45 degrees
        return samples[k].position.y - samples[k + 1].position.y > samples[k + 1].along - samples[k].along;
    };
    for (std::size_t k = 0; k + 1 < n; ++k) {
        if (!steep(k)) {
            continue;
        }
        std::size_t end = k + 1;
        while (end + 1 < n && steep(end)) {
            ++end;
        }
        const glm::vec2 chord = glm::vec2(samples[end].position.x - samples[k].position.x, samples[end].position.z - samples[k].position.z);
        const glm::vec2 way = chord / std::max(glm::length(chord), 1e-6f);
        // A long chute that winds keeps its bends: one way would carry the water into its banks.
        const bool straight = std::all_of(samples.begin() + static_cast<std::ptrdiff_t>(k), samples.begin() + static_cast<std::ptrdiff_t>(end) + 1,
                                          [&](const WaterChannelSample& s) { return glm::dot(s.direction, way) > kFallsStraight; });
        if (straight) {
            std::fill(carried.begin() + static_cast<std::ptrdiff_t>(k), carried.begin() + static_cast<std::ptrdiff_t>(end) + 1, way);
        }
        k = end;
    }

    // Speed: the root of the slope (Manning, at a fixed depth and roughness) and the inverse of the width (the same
    // water through a narrower gap), each against the channel's own typical value, so an even stream runs at 1
    // everywhere and only its steps, riffles and narrows depart from it.
    std::vector<float> slopes, widths;
    for (const WaterChannelSample& s : samples) {
        slopes.push_back(s.slope);
        widths.push_back(s.width);
    }
    const float typicalSlope = median(slopes);
    const float typicalWidth = median(widths);
    std::vector<float> raw(n);
    for (std::size_t k = 0; k < n; ++k) {
        const float bySlope = std::sqrt((samples[k].slope + kSlopeFloor) / (typicalSlope + kSlopeFloor));
        const float byWidth = typicalWidth / samples[k].width;
        raw[k] = std::clamp(bySlope * byWidth, kSlowest, kWaterLaneHeadroom);
    }
    // Below a steep step the water stays fast and churned for a few widths before the pool calms it.
    for (std::size_t k = 1; k < n; ++k) {
        const float run = samples[k].along - samples[k - 1].along;
        const float carried = std::min(raw[k - 1], kChurnCarry) * std::exp(-run / (kChurnWidths * samples[k].width));
        raw[k] = std::max(raw[k], carried);
    }
    // One light pass along the run, so neighbouring lanes never jump.
    mesh.fastest = 0.0f;
    for (std::size_t k = 0; k < n; ++k) {
        const float prev = raw[k == 0 ? 0 : k - 1];
        const float next = raw[k + 1 < n ? k + 1 : k];
        samples[k].speed = std::clamp(0.25f * prev + 0.5f * raw[k] + 0.25f * next, kSlowest, kWaterLaneHeadroom);
        mesh.fastest = std::max(mesh.fastest, samples[k].speed);
    }

    roundFallsLips(samples, carried, perSide);
    roundFallsFeet(samples, carried, perSide);
    n = samples.size();

    // The strip: kWaterChannelLanes vertices across each sample.
    std::vector<glm::vec3> left, right;
    for (std::size_t k = 0; k < n; ++k) {
        const WaterChannelSample& s = samples[k];
        const glm::vec2 side(-s.direction.y, s.direction.x);
        for (std::size_t j = 0; j < kWaterChannelLanes; ++j) {
            const float r = -1.0f + 2.0f * static_cast<float>(j) / static_cast<float>(kWaterChannelLanes - 1);
            const float offset = 0.5f * s.width * r;
            const glm::vec3 p(s.position.x + side.x * offset, s.position.y, s.position.z + side.y * offset);
            mesh.positions.push_back(p);
            mesh.normals.emplace_back(carried[k].x, s.speed * waterChannelShear(r), carried[k].y);
            // uv.x is the bed depth the shader uses only where it has no depth of the scene; uv.y is the across
            // coordinate the river's glow and streaks read (1 at the centreline, 0 at the bank).
            mesh.uvs.emplace_back(0.4f * (1.0f - r * r), 1.0f - std::abs(r));
            if (j == kWaterChannelLanes - 1) {
                left.push_back(p);
            } else if (j == 0) {
                right.push_back(p);
            }
        }
    }
    mesh.ring = left;
    mesh.ring.insert(mesh.ring.end(), right.rbegin(), right.rend());
    if (auto ok = checkWaterRing(mesh.ring, "the channel"); !ok) {
        return fail("{}; the line bends tighter than the channel is wide, so spread its points out or make it narrower",
                    ok.error().message);
    }
    const auto at = [](std::size_t k, std::size_t j) { return static_cast<std::uint32_t>(k * kWaterChannelLanes + j); };
    for (std::size_t k = 0; k + 1 < n; ++k) {
        for (std::size_t j = 0; j + 1 < kWaterChannelLanes; ++j) {
            mesh.indices.insert(mesh.indices.end(), {at(k, j), at(k + 1, j), at(k + 1, j + 1)});
            mesh.indices.insert(mesh.indices.end(), {at(k, j), at(k + 1, j + 1), at(k, j + 1)});
        }
    }
    // Wound to face +Y: the strip is one consistent layout, so one triangle's turn says it for all.
    double turn = 0.0;
    for (std::size_t t = 0; t < mesh.indices.size(); t += 3) {
        turn += cross2(mesh.positions[mesh.indices[t]], mesh.positions[mesh.indices[t + 1]], mesh.positions[mesh.indices[t + 2]]);
    }
    if (turn < 0.0) {
        for (std::size_t t = 0; t < mesh.indices.size(); t += 3) {
            std::swap(mesh.indices[t + 1], mesh.indices[t + 2]);
        }
    }
    return mesh;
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
    // A still sheet: every normal +Y (no direction, so the shader's still-water drift) and no uv.
    const std::vector<glm::vec3> normals(ring.size(), glm::vec3(0.0f, 1.0f, 0.0f));
    const std::vector<glm::vec2> uvs;
    return buildWaterMeshGlb(ring, normals, uvs, *tris, origin);
}

Result<std::vector<std::uint8_t>> buildWaterMeshGlb(std::span<const glm::vec3> points, std::span<const glm::vec3> lanes,
                                                    std::span<const glm::vec2> uvList, std::span<const std::uint32_t> tris,
                                                    glm::vec3 origin) {
    if (points.empty() || lanes.size() != points.size() || (!uvList.empty() && uvList.size() != points.size()) ||
        tris.empty() || tris.size() % 3 != 0) {
        return fail("a water mesh needs as many normals (and uvs, if any) as points, and whole triangles");
    }
    for (const std::uint32_t i : tris) {
        if (i >= points.size()) {
            return fail("a water mesh's triangle names a point it does not have");
        }
    }
    std::vector<float> positions;
    std::vector<float> normals;
    std::vector<float> uvs;
    glm::vec3 lo(1e30f), hi(-1e30f);
    for (std::size_t i = 0; i < points.size(); ++i) {
        const glm::vec3 q = points[i] - origin;
        positions.insert(positions.end(), {q.x, q.y, q.z});
        normals.insert(normals.end(), {lanes[i].x, lanes[i].y, lanes[i].z});
        if (!uvList.empty()) {
            uvs.insert(uvs.end(), {uvList[i].x, uvList[i].y});
        }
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
    append(uvs.data(), uvs.size() * sizeof(float));
    append(tris.data(), tris.size() * sizeof(std::uint32_t));
    using nlohmann::json;
    const std::size_t pBytes = positions.size() * sizeof(float);
    const std::size_t uBytes = uvs.size() * sizeof(float);
    const std::size_t iBytes = tris.size() * sizeof(std::uint32_t);
    const std::size_t count = points.size();
    json attributes{{"POSITION", 0}, {"NORMAL", 1}};
    json views = json::array({json{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", pBytes}},
                              json{{"buffer", 0}, {"byteOffset", pBytes}, {"byteLength", pBytes}}});
    json accessors =
        json::array({json{{"bufferView", 0}, {"componentType", 5126}, {"count", count}, {"type", "VEC3"},
                          {"min", {lo.x, lo.y, lo.z}}, {"max", {hi.x, hi.y, hi.z}}},
                     json{{"bufferView", 1}, {"componentType", 5126}, {"count", count}, {"type", "VEC3"}}});
    if (uBytes > 0) {
        attributes["TEXCOORD_0"] = 2;
        views.push_back(json{{"buffer", 0}, {"byteOffset", 2 * pBytes}, {"byteLength", uBytes}});
        accessors.push_back(json{{"bufferView", 2}, {"componentType", 5126}, {"count", count}, {"type", "VEC2"}});
    }
    const std::size_t indexView = views.size();
    views.push_back(json{{"buffer", 0}, {"byteOffset", 2 * pBytes + uBytes}, {"byteLength", iBytes}});
    accessors.push_back(json{{"bufferView", indexView}, {"componentType", 5125}, {"count", tris.size()}, {"type", "SCALAR"}});
    const std::size_t indexAccessor = accessors.size() - 1;
    json doc{{"asset", {{"version", "2.0"}}},
             {"scene", 0},
             {"scenes", json::array({json{{"nodes", json::array({0})}}})},
             {"nodes", json::array({json{{"name", "water"}, {"mesh", 0}}})},
             {"meshes", json::array({json{{"primitives",
                                           json::array({json{{"attributes", attributes},
                                                             {"indices", indexAccessor},
                                                             {"material", 0}}})}}})},
             {"materials", json::array({json{{"name", kWaterSheetMaterial},
                                             {"pbrMetallicRoughness",
                                              {{"baseColorFactor", {0.04, 0.12, 0.14, 1.0}},
                                               {"metallicFactor", 0.0},
                                               {"roughnessFactor", 0.1}}},
                                             {"doubleSided", true}}})},
             {"buffers", json::array({json{{"byteLength", bin.size()}}})},
             {"bufferViews", views},
             {"accessors", accessors}};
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

bool laneModelledSheet(MeshData& mesh) {
    bool sloping = false;
    for (const Vertex& v : mesh.vertices) {
        if (!(std::abs(glm::length(v.normal) - 1.0f) < 1e-3f)) {
            return false; // lanes, or nothing to go by
        }
        sloping = sloping || std::abs(v.normal.y) < 0.99f;
    }
    if (!sloping) {
        return false;
    }
    for (Vertex& v : mesh.vertices) {
        const glm::vec2 lean(v.normal.x, v.normal.z);
        const float length = glm::length(lean);
        // Turned to face up first, so that a sheet modelled inside out still runs down.
        const glm::vec2 way = length > 1e-3f ? lean * ((v.normal.y < -1e-3f ? -1.0f : 1.0f) / length) : glm::vec2(0.0f);
        v.normal = glm::vec3(way.x, 1.0f, way.y);
    }
    return true;
}

} // namespace avgen::scene
