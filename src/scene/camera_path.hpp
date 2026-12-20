#pragma once

// A camera path authored from a list of control points (camera.set_path).
//
// The agent gives where the camera goes; this works out when and how it gets there and writes the answer in the
// engine's own vocabulary: keys on camera/position and camera/target, so every existing tool, render and
// sequencer panel sees an ordinary keyed camera. Nothing here knows about the engine -- it is points in, keys out --
// so the same points always give the same keys.
//
//   * The spatial path is a centripetal Catmull-Rom spline through the points: it passes through every point, never
//     loops or overshoots between uneven neighbours, and has a continuous tangent, so the camera does not kink.
//   * Timing is per *stretch*: the run between two stops. The path's two ends are stops, and so is every point with a
//     hold. A stretch is flown at constant speed unless an ease is asked for, in which case the speed ramps up and
//     down at the stretch ends (a trapezoid profile: the speed is continuous everywhere, with no jump to the cruise).
//   * The camera looks where it travels: the aim is the path `lookAheadMetres` further on (past the end, along the last
//     tangent), so the view turns with the road. A point may name a `lookAt` instead; between points the aim blends
//     smoothly from one to the other.

#include <glm/glm.hpp>

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace avgen::scene::camerapath {

enum class Ease { None, In, Out, InOut };

struct PathPoint {
    glm::vec3 position{0.0f};
    // The instant the camera arrives here. Unset: worked out from the speed (or the distance between pinned points).
    std::optional<double> time;
    // Look here (world metres) while passing; unset: look along the travel.
    std::optional<glm::vec3> lookAt;
    // Stand still here this many seconds. Makes the point a stop.
    double hold = 0.0;
};

struct PathSettings {
    double startTime = 0.0;       // when the first point is reached, unless that point has a `time`
    double speed = 5.0;           // cruise speed, metres per second, for every stretch whose end is not pinned
    bool constantSpeed = true;    // false: each control span takes the same time, whatever its length
    Ease ease = Ease::None;       // speed ramps at the path's ends (and at holds, for any ease but None)
    double easeSeconds = 2.0;     // the ramp's length; shortened when the stretch is too short for it
    double lookAheadMetres = 8.0; // how far down the path the camera looks, when it looks along the travel
    double keyIntervalSeconds = 0.2; // the spacing of the keys written along the path
};

struct PathKey {
    double time = 0.0;
    glm::vec3 position{0.0f};
    glm::vec3 target{0.0f};
};

struct PathStop {
    double arrive = 0.0; // when the camera reaches the point
    double depart = 0.0; // when it leaves (arrive + hold)
    double arc = 0.0;    // metres along the path
};

struct Path {
    std::vector<PathKey> keys;   // sorted by time, linear between
    std::vector<PathStop> stops; // one per control point
    double lengthMetres = 0.0;
    double startTime = 0.0;
    double endTime = 0.0;
};

struct PathResult {
    std::optional<Path> path;
    std::string error; // set when `path` is empty
    std::string field; // which input the error is about, when one
};

[[nodiscard]] PathResult buildPath(std::span<const PathPoint> points, const PathSettings& settings);

// The keys read back the way a timeline plays them (linear between, held outside).
[[nodiscard]] PathKey sampleKeys(const Path& path, double time);

[[nodiscard]] const char* easeName(Ease ease);
[[nodiscard]] std::optional<Ease> easeFromName(const std::string& name);

} // namespace avgen::scene::camerapath
