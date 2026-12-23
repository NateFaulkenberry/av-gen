#pragma once

// Mouse control of the viewport camera (ADR-068).
//
// Until now every mouse event went to ImGui and nothing else, so the only way to move the camera
// was to type numbers into the inspector. That is a fine way to set a shot and an impossible way to
// find one.
//
// This is deliberately *only maths*. It takes a camera's eye and target and a mouse gesture, and
// returns a new eye and target. It does not touch parameters, the engine, SDL or ImGui, which is
// what lets orbiting be tested without a window and what keeps "where the camera is" in exactly one
// place: the `camera/position` and `camera/target` parameters, which already save, load, automate
// and route. A viewport camera that kept its own eye and target beside those would be a second
// source of truth for the same two vectors, and the two would disagree the first time anything else
// moved the camera.
//
// One consequence worth stating: `camera/position` and `camera/target` are read only in free mode
// (`camera/mode` 1). Driving them in orbit mode moves nothing and looks exactly like a dead input,
// so a caller that wants these gestures to have an effect must put the camera in free mode first.

#include <glm/glm.hpp>

#include <cstdint>
#include <optional>

namespace avgen::app {

// How far (points) a left press travels before it is a drag: a click that moves less than this is still a click.
inline constexpr float kViewportDragThreshold = 4.0f;

// Where the camera is and what it is looking at. The pair the parameters already hold.
struct CameraPose {
    glm::vec3 eye{0.0f, 2.0f, 6.0f};
    glm::vec3 target{0.0f};
};

// What the mouse is asking for. Named by intent rather than by button so the binding lives in one
// place (the application) and the maths does not care which button the user prefers.
enum class ViewportGesture : std::uint8_t {
    None,
    Orbit,   // swing around the target, which stays put
    Pan,     // slide both eye and target across the view plane
    Look,    // swing the target around the eye, which stays put
};

struct ViewportControlSettings {
    float orbitRadiansPerPixel = 0.006f;
    float lookRadiansPerPixel = 0.004f;
    // Pan is in world units per pixel *per metre of distance*, so dragging moves the same amount of
    // picture whether the camera is two metres from its target or two hundred. A fixed world-space
    // rate feels weightless up close and immovable far away.
    float panPerPixelPerMetre = 0.0016f;
    float dollyPerNotch = 0.12f;        // fraction of the current distance per wheel notch
    float minDistance = 0.05f;          // never let the eye reach the target
    float maxDistance = 100000.0f;
    // How close the view direction may come to straight up or straight down, in radians. Reaching
    // the pole makes the azimuth undefined and the camera spins on the spot; every orbit camera
    // that has ever done that was missing this clamp.
    float poleMargin = 0.02f;
};

// Applies a drag of `deltaPixels` to `pose`. `up` is the world up axis.
[[nodiscard]] CameraPose applyDrag(const CameraPose& pose, ViewportGesture gesture,
                                   glm::vec2 deltaPixels, const ViewportControlSettings& settings,
                                   glm::vec3 up = glm::vec3(0.0f, 1.0f, 0.0f));

// Applies `notches` of wheel: positive moves the eye toward the target. The target does not move,
// so dollying is a change of framing rather than of subject.
[[nodiscard]] CameraPose applyDolly(const CameraPose& pose, float notches,
                                    const ViewportControlSettings& settings);

// Frames `center` with a `radius`-metre bounding sphere, keeping the current view direction. Used
// by "focus on selection": the direction is the user's, the distance is arithmetic.
[[nodiscard]] CameraPose frameSphere(const CameraPose& pose, glm::vec3 center, float radius,
                                     float verticalFovRadians);

// ADR-2894: where the ray `origin + t * dir` (dir unit length) first enters the sphere, t >= 0; nullopt when it misses or
// the sphere lies wholly behind the origin (a ray is half a line: a sphere behind the camera on its line is not hit).
// A camera inside the sphere enters at t = 0.
[[nodiscard]] std::optional<float> raySphereEntry(glm::vec3 origin, glm::vec3 dir, glm::vec3 centre, float radius);

// ADR-2894: frames one object cleanly for a click on its row (or its note): centred, filling the frame at `fov`, seen
// from a gentle angle above it (about 15 degrees down) and never from below its `baseHeight`. The heading is the
// object's front (`front`, horizontal part) when it has one, else the camera's current heading, so a camera that was
// under a deck looking up does not stay there.
[[nodiscard]] CameraPose frameObject(const CameraPose& pose, glm::vec3 center, float radius, float verticalFovRadians,
                                     float baseHeight, const glm::vec3* front, glm::vec3 up = glm::vec3(0.0f, 1.0f, 0.0f));

// ---- flying from the keyboard, and gliding to a framed view (ADR-2750) ----------------------------------------------
//
// Still only maths. Held keys and a time step go in, a pose comes out; the application owns which keys are held and
// when (it ignores them while a text field has the keyboard) and what the speed is.

// The held fly keys, as a bit set: W/S forward and back, A/D left and right, E/Q up and down.
enum FlyKey : std::uint8_t {
    kFlyForward = 1u << 0,
    kFlyBack = 1u << 1,
    kFlyLeft = 1u << 2,
    kFlyRight = 1u << 3,
    kFlyUp = 1u << 4,
    kFlyDown = 1u << 5,
};

struct FlySettings {
    float minSpeed = 0.25f;     // metres per second
    float maxSpeed = 2000.0f;
    float boost = 4.0f;         // Shift
    float slow = 0.25f;         // Alt
};

// Moves eye and target together for `dt` seconds at `speed` metres per second. Forward follows the look direction
// (including its pitch, as a fly-through does), left and right slide across it, up and down follow the world's up.
// Opposite keys cancel; diagonals are not faster than straight lines.
[[nodiscard]] CameraPose applyFly(const CameraPose& pose, std::uint8_t keys, float speed, float dt, bool boost,
                                  bool slow, const FlySettings& settings, glm::vec3 up = glm::vec3(0.0f, 1.0f, 0.0f));

// A starting speed that suits a scene whose contents span `sceneRadius` metres: a tenth of the radius per second, kept
// to 1..60 so a toy scene is not glacial and a continent is not instant (the wheel adjusts it either way).
[[nodiscard]] float defaultFlySpeed(float sceneRadius);

// A move from one pose to another that eases in and out. `advance` returns the pose `dt` seconds on and goes inactive
// when it arrives.
struct CameraGlide {
    bool active = false;
    CameraPose from;
    CameraPose to;
    float duration = 0.45f;
    float elapsed = 0.0f;

    void start(const CameraPose& a, const CameraPose& b, float seconds = 0.45f);
    void cancel() { active = false; }
    [[nodiscard]] CameraPose advance(float dt);
};

// 0..1 in, 0..1 out: slow, fast, slow.
[[nodiscard]] float easeInOut(float t);

// Where a camera at `pose` sees `centre` in the frame: the centre's place across the picture in units of half the picture's height (x right, y up), and the sphere's share of the picture's height (0..1+). `behind` when it is not in front of the camera.
struct FramedView {
    glm::vec2 ndc{0.0f};
    float heightShare = 0.0f;
    bool behind = false;
};
[[nodiscard]] FramedView viewOfSphere(const CameraPose& pose, glm::vec3 centre, float radius, float verticalFovRadians);

} // namespace avgen::app
