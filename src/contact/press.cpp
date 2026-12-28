#include "contact/press.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::contact {

namespace {

// Legs and leaves meet a little outside the body itself.
constexpr float kWider = 1.7f;
constexpr float kLeast = 0.5f; // metres: anything narrower falls between the texels of the map it is drawn into

// A body off the ground passes over what grows there.
float reachDown(float above) { return 1.0f - glm::smoothstep(0.1f, 0.8f, above); }

Press pressOf(const glm::vec3& base, const glm::vec3& direction, float radius, float above, float along) {
    Press p;
    p.at = glm::vec2(base.x, base.z);
    p.along = glm::vec2(direction.x, direction.z) * along;
    p.radius = std::max(radius * kWider, kLeast);
    p.amount = reachDown(above);
    return p;
}

} // namespace

Press pressFrom(const PathSample& s) { return pressOf(s.position, s.direction, s.radius, s.above, s.went ? 1.0f : 0.0f); }

float springBack(float age) {
    if (age <= 0.0f) {
        return 1.0f;
    }
    if (age >= kSpringBackSeconds) {
        return 0.0f;
    }
    // Down for a moment, up over three and a half seconds, then once past upright. Each part starts and ends without a jump.
    constexpr float kPast = 3.9f;
    const float rise = 1.0f - glm::smoothstep(0.6f, 4.2f, age);
    const float swing = std::sin(3.14159265f * glm::clamp((age - kPast) / (kSpringBackSeconds - kPast), 0.0f, 1.0f));
    return rise - 0.12f * swing * swing;
}

void pressesAt(const ContactLog& log, std::span<const Present> present, double now, std::vector<Press>& out) {
    out.clear();
    for (const Present& b : present) {
        const Press p = pressOf(b.base, b.direction, b.radius, b.above, b.along);
        if (p.amount > 0.0f) {
            out.push_back(p);
        }
    }
    const auto& path = log.path();
    for (std::size_t i = path.size(); i-- > 0;) {
        const PathSample& s = path[i];
        const auto age = static_cast<float>(now - s.at);
        if (age >= kSpringBackSeconds) {
            break; // the log is in the order things happened
        }
        if (age < 0.0f) {
            continue;
        }
        Press p = pressFrom(s);
        p.amount *= springBack(age);
        if (std::abs(p.amount) > 1e-3f) {
            out.push_back(p);
        }
    }
}

void trailOf(const Present& body, float speed, float length, std::vector<Press>& out) {
    out.push_back(pressOf(body.base, body.direction, body.radius, body.above, body.along));
    constexpr float kEvery = 0.35f;
    for (float back = kEvery; back <= length && speed > 0.0f; back += kEvery) {
        Press p = pressOf(body.base - body.direction * back, body.direction, body.radius, body.above, 1.0f);
        p.amount *= springBack(back / speed);
        out.push_back(p);
    }
}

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

glm::vec2 pushAt(std::span<const Press> presses, const glm::vec2& at) {
    glm::vec4 most(0.0f); // towards +x, -x, +z, -z
    for (const Press& p : presses) {
        const glm::vec2 from = at - p.at;
        const float d = glm::length(from) / p.radius;
        if (d >= 1.0f) {
            continue;
        }
        const float fall = 1.0f - glm::smoothstep(0.55f, 1.0f, d); // flat under the body, and nothing at the rim
        // Outwards, and with the body: under its very middle there is no outwards.
        const glm::vec2 way = from / std::max(glm::length(from), 0.15f * p.radius) + p.along;
        const glm::vec2 push = way / std::max(1.0f, glm::length(way)) * (fall * p.amount);
        most = glm::max(most, glm::vec4(push.x, -push.x, push.y, -push.y));
    }
    return {most.x - most.y, most.z - most.w};
}

} // namespace avgen::contact
