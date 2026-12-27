#include "entity/script_walk.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>

namespace avgen::entity {

namespace {
constexpr float kStanding = 0.05f; // m/s: what a script's walk is told from its stands by
}

std::vector<ScriptSegment> scriptSegments(const nlohmann::json& settings, bool& loop) {
    std::vector<ScriptSegment> out;
    if (settings.contains("segments") && settings["segments"].is_array()) {
        for (const auto& seg : settings["segments"]) {
            const auto number = [&](const char* key, float fallback) {
                return seg.is_object() && seg.contains(key) && seg[key].is_number() ? seg[key].get<float>() : fallback;
            };
            out.push_back({.seconds = std::max(number("seconds", 1.0f), 0.0f),
                           .speed = number("speed", 0.0f),
                           .turn = number("turn", 0.0f),
                           .strafe = number("strafe", 0.0f) * 0.0174532925f});
        }
    }
    loop = settings.contains("loop") && settings["loop"].is_boolean() && settings["loop"].get<bool>();
    return out;
}

double ScriptLeg::distance(double t) const {
    t = std::clamp(t, 0.0, seconds);
    if (accel <= 0.0f) {
        return cruise * t;
    }
    const double a = accel;
    const double ramp = cruise / a;
    return t < ramp ? 0.5 * a * t * t : cruise * (t - 0.5 * ramp);
}

float ScriptLeg::speed(double t) const {
    return accel <= 0.0f ? cruise : std::min(cruise, static_cast<float>(accel * std::max(t, 0.0)));
}

std::vector<ScriptLeg> scriptLegs(const std::vector<ScriptSegment>& segments, bool loop, const GaitSettings& gait) {
    std::vector<ScriptLeg> out;
    out.reserve(segments.size());
    double at = 0.0;
    double late = 0.0;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const ScriptSegment& s = segments[i];
        ScriptLeg leg{.start = at, .seconds = s.seconds, .cruise = s.speed};
        const bool first = i == 0 && !loop;
        const float before = first ? 0.0f : segments[i == 0 ? segments.size() - 1 : i - 1].speed;
        if (s.speed > kStanding && std::abs(before) <= kStanding && gait.accel > 0.0f && s.seconds > 0.0f) {
            const double a = gait.accel;
            const double v = s.speed;
            const double metres = v * s.seconds;
            // The fastest its feet still match the ground at, without breaking into a run the script did not ask for.
            const bool runs = v > gait.runEnter;
            double most = gait.matchRate ? gait.rateMax * (runs ? gait.runSpeed : gait.walkSpeed) : v;
            if (!runs) {
                most = std::min(most, static_cast<double>(gait.runEnter));
            }
            most = std::max(most, v);
            const double root = static_cast<double>(s.seconds) * s.seconds - 2.0 * metres / a;
            const double cruise = root >= 0.0 ? a * (s.seconds - std::sqrt(root)) : 2.0 * most;
            leg.accel = gait.accel;
            if (cruise <= most) {
                leg.cruise = static_cast<float>(cruise);
            } else if (metres < 0.5 * most * most / a) { // over before it is up to speed
                leg.seconds = std::sqrt(2.0 * metres / a);
                leg.cruise = static_cast<float>(a * leg.seconds);
            } else {
                leg.cruise = static_cast<float>(most);
                leg.seconds = metres / most + 0.5 * most / a;
            }
            late += leg.seconds - s.seconds;
        } else if (std::abs(s.speed) <= kStanding && s.turn == 0.0f && late > 0.0) {
            leg.seconds = std::max(s.seconds - late, 0.0);
            late -= s.seconds - leg.seconds;
        }
        leg.late = late;
        at += leg.seconds;
        out.push_back(leg);
    }
    return out;
}

} // namespace avgen::entity
