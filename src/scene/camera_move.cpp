#include "scene/camera_move.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace avgen::scene {
namespace {

using nlohmann::json;

constexpr float kMaxDistance = 1.0e6f;

// A float as the number a person typed (4.2, not 4.199999809265137): the shortest text that reads back as the same
// float, so the normalised move is both readable and exact.
double shortest(float f) { return std::strtod(fmt::format("{}", f).c_str(), nullptr); }

json vec3Json(const glm::vec3& v) { return json::array({shortest(v.x), shortest(v.y), shortest(v.z)}); }

Result<glm::vec3> vec3From(const json& j, const char* field) {
    if (!j.is_array() || j.size() != 3) {
        return fail("camera move: {} must be an array of three numbers [x, y, z]", field);
    }
    glm::vec3 out{0.0f};
    for (int i = 0; i < 3; ++i) {
        if (!j[static_cast<std::size_t>(i)].is_number()) {
            return fail("camera move: {} must be an array of three numbers [x, y, z]", field);
        }
        out[i] = j[static_cast<std::size_t>(i)].get<float>();
        if (!std::isfinite(out[i])) {
            return fail("camera move: {} must be finite", field);
        }
    }
    return out;
}

Result<float> numberIn(const json& obj, const char* field, float fallback, float lo, float hi) {
    const auto it = obj.find(field);
    if (it == obj.end() || it->is_null()) {
        return fallback;
    }
    if (!it->is_number()) {
        return fail("camera move: {} must be a number", field);
    }
    const float v = it->get<float>();
    if (!std::isfinite(v) || v < lo || v > hi) {
        return fail("camera move: {} must be between {:g} and {:g}, got {:g}", field, lo, hi, v);
    }
    return v;
}

// Uniform Catmull-Rom through p1..p2 (p0 and p3 the neighbours; the ends repeat themselves).
glm::vec3 catmull(const glm::vec3& p0, const glm::vec3& p1, const glm::vec3& p2, const glm::vec3& p3, float t) {
    const float t2 = t * t;
    const float t3 = t2 * t;
    return 0.5f * ((2.0f * p1) + (-p0 + p2) * t + (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2 +
                   (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t3);
}

CameraPose orbitPose(const CameraMove& m, double seconds, double duration) {
    const double fraction = duration > 0.0 ? std::clamp(seconds / duration, 0.0, 1.0) : 0.0;
    const double angle = glm::radians(static_cast<double>(m.startAngleDegrees) + static_cast<double>(m.sweepDegrees) * fraction);
    CameraPose pose;
    pose.position = m.pivot + glm::vec3(static_cast<float>(std::sin(angle)) * m.distance, m.height,
                                        static_cast<float>(std::cos(angle)) * m.distance);
    pose.target = m.pivot;
    pose.fovDegrees = m.fovDegrees; // 0: the film's (Composition::applyViewportView)
    pose.focalLength = 0.0f;
    return pose;
}

CameraPose pathPose(const CameraMove& m, double seconds) {
    CameraPose pose;
    pose.focalLength = 0.0f;
    const auto& keys = m.keys;
    if (keys.empty()) {
        return pose;
    }
    const auto at = [&](std::size_t i) -> const CameraMove::Key& { return keys[std::min(i, keys.size() - 1)]; };
    const auto assign = [&](const glm::vec3& eye, const glm::vec3& aim, float fov) {
        pose.position = eye;
        pose.target = aim;
        pose.fovDegrees = fov;
    };
    if (seconds <= keys.front().timeSeconds || keys.size() == 1) {
        assign(keys.front().eye, keys.front().aim, keys.front().fovDegrees);
        return pose;
    }
    if (seconds >= keys.back().timeSeconds) {
        assign(keys.back().eye, keys.back().aim, keys.back().fovDegrees);
        return pose;
    }
    std::size_t i = 0;
    while (i + 2 < keys.size() && seconds >= keys[i + 1].timeSeconds) {
        ++i;
    }
    const CameraMove::Key& a = keys[i];
    const CameraMove::Key& b = keys[i + 1];
    const double span = b.timeSeconds - a.timeSeconds;
    const float t = span > 0.0 ? static_cast<float>((seconds - a.timeSeconds) / span) : 1.0f;
    const float fov = a.fovDegrees + (b.fovDegrees - a.fovDegrees) * t;
    if (m.interp == CameraMove::Interp::Linear) {
        assign(glm::mix(a.eye, b.eye, t), glm::mix(a.aim, b.aim, t), fov);
    } else {
        const std::size_t before = i == 0 ? 0 : i - 1;
        assign(catmull(at(before).eye, a.eye, b.eye, at(i + 2).eye, t),
               catmull(at(before).aim, a.aim, b.aim, at(i + 2).aim, t), fov);
    }
    return pose;
}

} // namespace

CameraPose evaluateCameraMove(const CameraMove& move, double secondsIntoRender, double durationSeconds) {
    CameraPose pose = move.kind == CameraMove::Kind::Orbit ? orbitPose(move, secondsIntoRender, durationSeconds)
                                                           : pathPose(move, secondsIntoRender);
    ensureDistinctAim(pose);
    return pose;
}

json cameraMoveToJson(const CameraMove& m) {
    if (m.kind == CameraMove::Kind::Orbit) {
        return json{{"type", "orbit"},
                    {"pivot", vec3Json(m.pivot)},
                    {"distance", shortest(m.distance)},
                    {"height", shortest(m.height)},
                    {"startAngleDegrees", shortest(m.startAngleDegrees)},
                    {"degrees", shortest(std::fabs(m.sweepDegrees))},
                    {"direction", m.sweepDegrees < 0.0f ? "clockwise" : "counterclockwise"},
                    {"fovDegrees", shortest(m.fovDegrees)}};
    }
    json keys = json::array();
    for (const CameraMove::Key& k : m.keys) {
        json key{{"time", k.timeSeconds}, {"eye", vec3Json(k.eye)}, {"aim", vec3Json(k.aim)}};
        if (k.fovDegrees > 0.0f) {
            key["fovDegrees"] = shortest(k.fovDegrees);
        }
        keys.push_back(std::move(key));
    }
    return json{{"type", "path"}, {"interpolation", m.interp == CameraMove::Interp::Linear ? "linear" : "smooth"},
                {"keys", std::move(keys)}};
}

Result<CameraMove> cameraMoveFromJson(const json& j) {
    if (!j.is_object()) {
        return fail("camera move: move must be an object with a type (orbit or path)");
    }
    const std::string type = j.value("type", std::string{});
    CameraMove m;
    if (type == "orbit") {
        m.kind = CameraMove::Kind::Orbit;
        const auto pivot = j.find("pivot");
        if (pivot == j.end()) {
            return fail("camera move: an orbit needs a pivot [x, y, z], the point the camera circles and looks at");
        }
        auto p = vec3From(*pivot, "pivot");
        if (!p) {
            return std::unexpected(p.error());
        }
        m.pivot = *p;
        if (!j.contains("distance")) {
            return fail("camera move: an orbit needs a distance, the horizontal radius of the circle in metres");
        }
        auto distance = numberIn(j, "distance", 10.0f, 0.001f, kMaxDistance);
        auto height = numberIn(j, "height", 0.0f, -kMaxDistance, kMaxDistance);
        auto start = numberIn(j, "startAngleDegrees", 0.0f, -3600.0f, 3600.0f);
        auto fov = numberIn(j, "fovDegrees", 0.0f, 0.0f, 179.0f);
        if (!distance) return std::unexpected(distance.error());
        if (!height) return std::unexpected(height.error());
        if (!start) return std::unexpected(start.error());
        if (!fov) return std::unexpected(fov.error());
        if (j.contains("degrees") && j.contains("laps")) {
            return fail("camera move: give degrees or laps, not both");
        }
        float sweep = 360.0f;
        if (j.contains("laps")) {
            auto laps = numberIn(j, "laps", 1.0f, 0.0f, 100.0f);
            if (!laps) return std::unexpected(laps.error());
            sweep = *laps * 360.0f;
        } else if (j.contains("degrees")) {
            auto degrees = numberIn(j, "degrees", 360.0f, -36000.0f, 36000.0f);
            if (!degrees) return std::unexpected(degrees.error());
            sweep = *degrees;
        }
        const std::string direction = j.value("direction", std::string("counterclockwise"));
        if (direction == "clockwise" || direction == "cw") {
            sweep = -std::fabs(sweep);
        } else if (direction == "counterclockwise" || direction == "ccw" || direction == "anticlockwise") {
            sweep = std::fabs(sweep);
        } else {
            return fail("camera move: direction must be clockwise or counterclockwise, got '{}'", direction);
        }
        m.distance = *distance;
        m.height = *height;
        m.startAngleDegrees = *start;
        m.sweepDegrees = sweep;
        m.fovDegrees = *fov;
        return m;
    }
    if (type == "path") {
        m.kind = CameraMove::Kind::Path;
        const std::string interp = j.value("interpolation", std::string("smooth"));
        if (interp == "linear") {
            m.interp = CameraMove::Interp::Linear;
        } else if (interp == "smooth") {
            m.interp = CameraMove::Interp::Smooth;
        } else {
            return fail("camera move: interpolation must be linear or smooth, got '{}'", interp);
        }
        const auto keys = j.find("keys");
        if (keys == j.end() || !keys->is_array() || keys->size() < 2) {
            return fail("camera move: a path needs keys, an array of at least two {{time, eye, aim, fovDegrees?}}");
        }
        double previous = -1.0;
        std::size_t index = 0;
        for (const json& k : *keys) {
            if (!k.is_object() || !k.contains("time") || !k["time"].is_number() || !k.contains("eye") ||
                !k.contains("aim")) {
                return fail("camera move: keys[{}] needs time (seconds from the render's first frame), eye and aim",
                            index);
            }
            CameraMove::Key key;
            key.timeSeconds = k["time"].get<double>();
            if (!std::isfinite(key.timeSeconds) || key.timeSeconds < 0.0) {
                return fail("camera move: keys[{}].time must be 0 or more", index);
            }
            if (key.timeSeconds <= previous) {
                return fail("camera move: key times must increase; keys[{}] is at {:g} s after {:g} s", index,
                            key.timeSeconds, previous);
            }
            previous = key.timeSeconds;
            auto eye = vec3From(k["eye"], "keys[].eye");
            auto aim = vec3From(k["aim"], "keys[].aim");
            if (!eye) return std::unexpected(eye.error());
            if (!aim) return std::unexpected(aim.error());
            key.eye = *eye;
            key.aim = *aim;
            auto fov = numberIn(k, "fovDegrees", 0.0f, 0.0f, 179.0f);
            if (!fov) return std::unexpected(fov.error());
            key.fovDegrees = *fov;
            m.keys.push_back(key);
            ++index;
        }
        return m;
    }
    return fail("camera move: type must be orbit or path, got '{}'", type);
}

std::string describeCameraMove(const CameraMove& m) {
    if (m.kind == CameraMove::Kind::Orbit) {
        return fmt::format("orbit around ({:g}, {:g}, {:g}) at {:g} m, {:g} degrees {}", m.pivot.x, m.pivot.y, m.pivot.z,
                           m.distance, std::fabs(m.sweepDegrees), m.sweepDegrees < 0.0f ? "clockwise" : "counter-clockwise");
    }
    return fmt::format("{} path through {} keys", m.interp == CameraMove::Interp::Linear ? "linear" : "smooth", m.keys.size());
}

} // namespace avgen::scene
