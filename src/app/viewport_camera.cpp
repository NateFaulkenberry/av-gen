#include "app/viewport_camera.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::app {
namespace {

// Rotates `v` about `axis` by `angle`. Rodrigues rather than a quaternion because there is one of
// them and it is two lines.
glm::vec3 rotateAbout(glm::vec3 v, glm::vec3 axis, float angle) {
    const float c = std::cos(angle);
    const float s = std::sin(angle);
    return v * c + glm::cross(axis, v) * s + axis * glm::dot(axis, v) * (1.0f - c);
}

// The angle between `dir` and `up`, clamped away from both poles. Returns the elevation change that
// may actually be applied.
float clampPitch(glm::vec3 dir, glm::vec3 up, float requested, float margin) {
    const float current = std::acos(std::clamp(glm::dot(glm::normalize(dir), up), -1.0f, 1.0f));
    const float lo = margin;
    const float hi = 3.14159265f - margin;
    return std::clamp(current + requested, lo, hi) - current;
}

glm::vec3 safeNormalize(glm::vec3 v, glm::vec3 fallback) {
    const float length = glm::length(v);
    return length > 1e-6f ? v / length : fallback;
}

// The camera's right and the up it should pan along. Derived from the view direction rather than
// stored, so a pose that arrived from anywhere -- a saved project, an automated parameter, a
// cinematic shot -- is controllable without the controller having watched it get there.
void basis(glm::vec3 forward, glm::vec3 up, glm::vec3& right, glm::vec3& viewUp) {
    right = safeNormalize(glm::cross(forward, up), glm::vec3(1.0f, 0.0f, 0.0f));
    viewUp = safeNormalize(glm::cross(right, forward), up);
}
} // namespace

CameraPose applyDrag(const CameraPose& pose, ViewportGesture gesture, glm::vec2 deltaPixels,
                     const ViewportControlSettings& settings, glm::vec3 up) {
    CameraPose out = pose;
    if (gesture == ViewportGesture::None) {
        return out;
    }
    up = safeNormalize(up, glm::vec3(0.0f, 1.0f, 0.0f));

    switch (gesture) {
    case ViewportGesture::Orbit: {
        glm::vec3 offset = pose.eye - pose.target;
        const float distance = glm::length(offset);
        if (distance < 1e-5f) {
            return out;
        }
        // Yaw about world up, so a horizontal drag always feels horizontal however the camera is
        // tilted. Pitch about the camera's own right, clamped off the poles.
        offset = rotateAbout(offset, up, -deltaPixels.x * settings.orbitRadiansPerPixel);
        glm::vec3 right;
        glm::vec3 viewUp;
        basis(-offset, up, right, viewUp);
        const float pitch =
            clampPitch(offset, up, deltaPixels.y * settings.orbitRadiansPerPixel, settings.poleMargin);
        offset = rotateAbout(offset, right, pitch);
        out.eye = pose.target + offset;
        break;
    }
    case ViewportGesture::Look: {
        glm::vec3 forward = pose.target - pose.eye;
        const float distance = glm::length(forward);
        if (distance < 1e-5f) {
            return out;
        }
        forward = rotateAbout(forward, up, -deltaPixels.x * settings.lookRadiansPerPixel);
        glm::vec3 right;
        glm::vec3 viewUp;
        basis(forward, up, right, viewUp);
        // Negated against orbit: dragging down while looking swings the view down, whereas dragging
        // down while orbiting brings the camera *under* the subject. They are opposite gestures on
        // purpose and the sign is what makes each feel like the thing it is named after.
        const float pitch = clampPitch(-forward, up, -deltaPixels.y * settings.lookRadiansPerPixel,
                                       settings.poleMargin);
        forward = rotateAbout(forward, right, -pitch);
        // The target keeps its distance: looking around does not also dolly.
        out.target = pose.eye + safeNormalize(forward, glm::vec3(0.0f, 0.0f, -1.0f)) * distance;
        break;
    }
    case ViewportGesture::Pan: {
        const glm::vec3 forward = pose.target - pose.eye;
        const float distance = std::max(glm::length(forward), settings.minDistance);
        glm::vec3 right;
        glm::vec3 viewUp;
        basis(safeNormalize(forward, glm::vec3(0.0f, 0.0f, -1.0f)), up, right, viewUp);
        const float rate = settings.panPerPixelPerMetre * distance;
        const glm::vec3 move = right * (-deltaPixels.x * rate) + viewUp * (deltaPixels.y * rate);
        out.eye = pose.eye + move;
        out.target = pose.target + move;
        break;
    }
    case ViewportGesture::None:
        break;
    }
    return out;
}

CameraPose applyDolly(const CameraPose& pose, float notches, const ViewportControlSettings& settings) {
    CameraPose out = pose;
    const glm::vec3 offset = pose.eye - pose.target;
    const float distance = glm::length(offset);
    if (distance < 1e-6f) {
        return out;
    }
    // Geometric, not linear. A fixed step per notch crawls when you are far away and slams into the
    // subject when you are close; a fixed *fraction* takes the same number of notches to halve the
    // distance wherever you start, which is what makes a wheel feel like a zoom.
    const float scale = std::pow(1.0f - std::clamp(settings.dollyPerNotch, 0.0f, 0.95f), notches);
    const float wanted = std::clamp(distance * scale, settings.minDistance, settings.maxDistance);
    out.eye = pose.target + offset * (wanted / distance);
    return out;
}

CameraPose frameSphere(const CameraPose& pose, glm::vec3 center, float radius,
                       float verticalFovRadians) {
    CameraPose out;
    const glm::vec3 direction =
        safeNormalize(pose.eye - pose.target, glm::vec3(0.0f, 0.35f, 1.0f));
    const float fov = std::clamp(verticalFovRadians, 0.05f, 3.0f);
    // The distance at which a sphere of this radius exactly fills the vertical field, with a little
    // air so the subject is not jammed against the frame edge.
    const float distance = std::max(radius / std::tan(fov * 0.5f), 1e-3f) * 1.25f;
    out.target = center;
    out.eye = center + direction * distance;
    return out;
}

std::optional<float> raySphereEntry(glm::vec3 origin, glm::vec3 dir, glm::vec3 centre, float radius) {
    const glm::vec3 oc = origin - centre;
    const float bq = glm::dot(oc, dir);
    const float disc = bq * bq - (glm::dot(oc, oc) - radius * radius);
    if (disc < 0.0f) {
        return std::nullopt;
    }
    const float root = std::sqrt(disc);
    if (-bq + root < 0.0f) {
        return std::nullopt; // both crossings are behind the origin
    }
    return std::max(-bq - root, 0.0f);
}

CameraPose frameObject(const CameraPose& pose, glm::vec3 center, float radius, float verticalFovRadians,
                       float baseHeight, const glm::vec3* front, glm::vec3 up) {
    up = safeNormalize(up, glm::vec3(0.0f, 1.0f, 0.0f));
    const auto flat = [&up](glm::vec3 v) { return v - up * glm::dot(v, up); };
    glm::vec3 heading = front != nullptr ? flat(*front) : glm::vec3(0.0f);
    if (glm::dot(heading, heading) < 1e-4f) {
        heading = flat(pose.eye - pose.target); // the camera's own side of it
    }
    heading = safeNormalize(heading, glm::vec3(0.0f, 0.0f, 1.0f));
    constexpr float kElevation = 0.2618f; // 15 degrees down onto it
    const float fov = std::clamp(verticalFovRadians, 0.05f, 3.0f);
    const float distance = std::max(radius / std::tan(fov * 0.5f), 1e-3f) * 1.25f;
    CameraPose out;
    out.target = center;
    out.eye = center + (heading * std::cos(kElevation) + up * std::sin(kElevation)) * distance;
    // Above the surface the object stands on: its base, and a little.
    const float floor = baseHeight + std::max(0.5f, radius * 0.25f);
    const float height = glm::dot(out.eye, up);
    if (height < floor) {
        out.eye += up * (floor - height);
    }
    return out;
}

CameraPose applyFly(const CameraPose& pose, std::uint8_t keys, float speed, float dt, bool boost, bool slow,
                    const FlySettings& settings, glm::vec3 up) {
    CameraPose out = pose;
    up = safeNormalize(up, glm::vec3(0.0f, 1.0f, 0.0f));
    const float forwardAxis = ((keys & kFlyForward) != 0 ? 1.0f : 0.0f) - ((keys & kFlyBack) != 0 ? 1.0f : 0.0f);
    const float rightAxis = ((keys & kFlyRight) != 0 ? 1.0f : 0.0f) - ((keys & kFlyLeft) != 0 ? 1.0f : 0.0f);
    const float upAxis = ((keys & kFlyUp) != 0 ? 1.0f : 0.0f) - ((keys & kFlyDown) != 0 ? 1.0f : 0.0f);
    if (forwardAxis == 0.0f && rightAxis == 0.0f && upAxis == 0.0f) {
        return out;
    }
    const glm::vec3 forward = safeNormalize(pose.target - pose.eye, glm::vec3(0.0f, 0.0f, -1.0f));
    glm::vec3 right;
    glm::vec3 viewUp;
    basis(forward, up, right, viewUp);
    glm::vec3 move = forward * forwardAxis + right * rightAxis + up * upAxis;
    const float length = glm::length(move);
    if (length < 1e-6f) {
        return out;
    }
    float rate = std::clamp(speed, settings.minSpeed, settings.maxSpeed);
    if (boost) {
        rate *= settings.boost;
    }
    if (slow) {
        rate *= settings.slow;
    }
    move *= rate * std::max(dt, 0.0f) / length;
    out.eye += move;
    out.target += move;
    return out;
}

float defaultFlySpeed(float sceneRadius) {
    return std::clamp(sceneRadius * 0.1f, 1.0f, 60.0f);
}

float easeInOut(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

void CameraGlide::start(const CameraPose& a, const CameraPose& b, float seconds) {
    from = a;
    to = b;
    duration = std::max(seconds, 1e-3f);
    elapsed = 0.0f;
    active = true;
}

CameraPose CameraGlide::advance(float dt) {
    if (!active) {
        return to;
    }
    elapsed += std::max(dt, 0.0f);
    const float t = std::min(elapsed / duration, 1.0f);
    if (t >= 1.0f) {
        active = false;
        return to;
    }
    const float k = easeInOut(t);
    CameraPose out;
    out.eye = glm::mix(from.eye, to.eye, k);
    out.target = glm::mix(from.target, to.target, k);
    return out;
}

FramedView viewOfSphere(const CameraPose& pose, glm::vec3 centre, float radius, float verticalFovRadians) {
    FramedView out;
    const glm::vec3 forward = safeNormalize(pose.target - pose.eye, glm::vec3(0.0f, 0.0f, -1.0f));
    glm::vec3 right;
    glm::vec3 viewUp;
    basis(forward, glm::vec3(0.0f, 1.0f, 0.0f), right, viewUp);
    const glm::vec3 rel = centre - pose.eye;
    const float depth = glm::dot(rel, forward);
    if (depth <= 1e-4f) {
        out.behind = true;
        return out;
    }
    const float halfHeight = depth * std::tan(std::clamp(verticalFovRadians, 0.05f, 3.0f) * 0.5f);
    out.ndc = glm::vec2(glm::dot(rel, right) / halfHeight, glm::dot(rel, viewUp) / halfHeight);
    out.heightShare = radius / halfHeight;
    return out;
}

} // namespace avgen::app
