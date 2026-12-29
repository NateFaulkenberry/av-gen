#include "contact/plant_lean.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::contact {

float plantGive(float height) { return 0.95f / (1.0f + std::pow(std::max(height, 0.0f) / 1.4f, 2.2f)); }

float plantParts(float halfWidth) { return glm::smoothstep(0.5f, 1.0f, halfWidth); }

glm::vec3 leanOf(const glm::vec2& push, float up, float height, float givesWay) {
    const float hard = glm::length(push);
    if (hard <= 0.0f) {
        return glm::vec3(0.0f);
    }
    constexpr float kOver = 1.35f; // radians
    const float h = glm::clamp(up / std::max(height, 1e-4f), 0.0f, 1.0f);
    const float angle = kOver * std::min(hard, 1.0f) * givesWay * plantGive(height) * std::pow(h, 0.4f);
    const glm::vec2 out = push / hard * (std::sin(angle) * h * height);
    return {out.x, (std::cos(angle) - 1.0f) * h * height, out.y};
}

float pushFor(float far, float up, float height, float givesWay) {
    const auto aside = [&](float push) { return leanOf({push, 0.0f}, up, height, givesWay).x; };
    float lo = 0.0f;
    float hi = 1.0f;
    if (aside(hi) <= far) {
        return hi;
    }
    for (int i = 0; i < 20; ++i) {
        const float mid = 0.5f * (lo + hi);
        (aside(mid) < far ? lo : hi) = mid;
    }
    return hi;
}

} // namespace avgen::contact
