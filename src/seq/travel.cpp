#include "seq/travel.hpp"

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <cmath>
#include <utility>

namespace avgen::seq {

std::vector<ActorKey> travelKeys(std::span<const TravelPoint> points, const TravelPlace& place, float tolerance) {
    if (points.size() < 2 || !(place.speed > 0.0f)) {
        return {};
    }
    const float scale = std::max(place.scale, 1e-6f);
    // What the straight line from a to b misses at i, in metres on the stage.
    const auto miss = [&](std::size_t a, std::size_t b, std::size_t i) {
        const double span = points[b].time - points[a].time;
        const float w = span > 0.0 ? static_cast<float>((points[i].time - points[a].time) / span) : 0.0f;
        const float off = glm::length(glm::mix(points[a].at, points[b].at, w) - points[i].at);
        const float turn = std::abs(std::lerp(points[a].yawDegrees, points[b].yawDegrees, w) - points[i].yawDegrees);
        return scale * (off + (glm::radians(turn) * kTravelReach));
    };
    std::vector<bool> keep(points.size(), false);
    keep.front() = keep.back() = true;
    std::vector<std::pair<std::size_t, std::size_t>> spans{{0, points.size() - 1}};
    while (!spans.empty()) {
        const auto [a, b] = spans.back();
        spans.pop_back();
        float worst = tolerance;
        std::size_t at = a;
        for (std::size_t i = a + 1; i < b; ++i) {
            if (const float m = miss(a, b, i); m > worst) {
                worst = m;
                at = i;
            }
        }
        if (at != a) {
            keep[at] = true;
            spans.emplace_back(a, at);
            spans.emplace_back(at, b);
        }
    }
    // A heading is kept continuous, and as a whole near zero: the node's rotation holds a turn either way and no more.
    float low = place.headingDegrees + points.front().yawDegrees;
    float high = low;
    for (const TravelPoint& p : points) {
        low = std::min(low, place.headingDegrees + p.yawDegrees);
        high = std::max(high, place.headingDegrees + p.yawDegrees);
    }
    const float turns = 360.0f * std::round((low + high) * 0.5f / 360.0f);
    const float c = std::cos(glm::radians(place.headingDegrees));
    const float s = std::sin(glm::radians(place.headingDegrees));
    std::vector<ActorKey> keys;
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (!keep[i]) {
            continue;
        }
        const glm::vec2 p = points[i].at * scale;
        ActorKey key;
        key.timeSeconds = place.startSeconds + (points[i].time / static_cast<double>(place.speed));
        key.position = place.position + glm::vec3((c * p.x) + (s * p.y), 0.0f, (c * p.y) - (s * p.x));
        key.rotationDegrees = glm::vec3(0.0f, place.headingDegrees + points[i].yawDegrees - turns, 0.0f);
        key.interp = params::KeyInterp::Linear;
        keys.push_back(key);
    }
    return keys;
}

} // namespace avgen::seq
