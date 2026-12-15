#pragma once

// A camera move that belongs to one render: an orbit around a point, or a keyed path of eye/aim/fov. It is an INPUT of
// a render request (ADR-2770), like the tier or the range: it overrides the camera for that render's frames and is
// never written to a project, a scene or a parameter. The poses are `scene::CameraPose`, the same value the viewport's
// editor camera and an authored rig evaluate to, so a move is pinned through the composition's existing viewport view
// rather than through a second camera system.
//
// Pure: a move and a time give a pose, nothing is accumulated, so a scrub, a resumed render and a re-render from the
// provenance all land on the same frame.

#include "core/error.hpp"
#include "scene/camera_rig.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json_fwd.hpp>

#include <string>
#include <vector>

namespace avgen::scene {

struct CameraMove {
    enum class Kind : std::uint8_t { Orbit, Path };
    enum class Interp : std::uint8_t { Linear, Smooth };

    Kind kind = Kind::Orbit;

    // ---- Orbit: the eye circles `pivot` at `distance` (horizontal) and `height` above it, always looking at it.
    // Angle 0 is on the +Z side of the pivot (the default camera's side); positive turns counter-clockwise seen from
    // above. The whole sweep happens over the render's own duration, so a 360 degree orbit of a 20 s render is one lap
    // in 20 s and a seamless loop (the render's end is exclusive).
    glm::vec3 pivot{0.0f};
    float distance = 10.0f;
    float height = 0.0f;
    float startAngleDegrees = 0.0f;
    float sweepDegrees = 360.0f; // signed: negative turns clockwise
    float fovDegrees = 0.0f;     // 0 keeps the film's field of view

    // ---- Path: eye/aim/fov keys at seconds from the render's first frame; held before the first and after the last.
    struct Key {
        double timeSeconds = 0.0;
        glm::vec3 eye{0.0f};
        glm::vec3 aim{0.0f};
        float fovDegrees = 0.0f; // 0: the film's
        friend bool operator==(const Key&, const Key&) = default;
    };
    std::vector<Key> keys;
    Interp interp = Interp::Smooth;

    friend bool operator==(const CameraMove&, const CameraMove&) = default;
};

// The pose at `secondsIntoRender` of a render `durationSeconds` long (both clamp: before the start is the first frame,
// after the end the last).
[[nodiscard]] CameraPose evaluateCameraMove(const CameraMove& move, double secondsIntoRender, double durationSeconds);

// The request's own spelling, normalised: {type: "orbit", pivot, distance, height, startAngleDegrees, degrees,
// direction, fovDegrees} or {type: "path", interpolation, keys: [{time, eye, aim, fovDegrees?}]}. `fromJson` accepts
// that and the shorthand `laps` (instead of `degrees`) and refuses, with the field named, what it cannot honour.
[[nodiscard]] nlohmann::json cameraMoveToJson(const CameraMove& move);
[[nodiscard]] Result<CameraMove> cameraMoveFromJson(const nlohmann::json& json);

// "orbit around (0, 4.2, 0) at 12 m, 360 degrees counter-clockwise" -- for logs.
[[nodiscard]] std::string describeCameraMove(const CameraMove& move);

} // namespace avgen::scene
