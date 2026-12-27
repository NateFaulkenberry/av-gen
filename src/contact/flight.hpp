#pragma once

// What becomes of a thing that a hand lets go (ADR-3255): one thing against what stays where it is, worked out once and ahead
// of time, from the release to rest. Kept as pieces of a path, so that where it is at any second is a formula and never a step
// from the last frame. Things do not meet each other here, nothing is stacked or jointed, and nothing runs along with a piece.
// `outlineOf`, `fly` and what a Flight answers are all that the rest knows of it: another way to work it out goes in here.
//
// The same questions give the same pieces from every build: fixed steps, one thread, and no sine or exponential of the
// library's, which a compiler may work out for itself with another last digit.

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace avgen::contact {

// The part of a thing that can touch, in its own space, its size included.
struct Outline {
    std::vector<glm::vec3> points;
    glm::vec3 middle{0.0f}; // what it turns about
    glm::vec3 inertia{0.0f}; // about its own axes, for a mass of one
    float reach = 0.0f;     // from the middle to the furthest point
    bool slender = false;   // much longer than it is wide
    [[nodiscard]] bool valid() const { return points.size() >= 3 && reach > 1e-4f; }
};
[[nodiscard]] Outline outlineOf(std::span<const glm::vec3> vertices);

struct Struck {
    glm::vec3 point{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f}; // towards where the segment came from
};
// The first surface between two points, of what stays where it is. Water is none.
using StrikeFn = std::function<std::optional<Struck>(const glm::vec3& from, const glm::vec3& to)>;
// How far under water a point is; 0 or less: it is not.
using DepthFn = std::function<float(const glm::vec3& at)>;
// Whether there is nothing to strike within `radius` of a point: it saves the asking, and may say no when there is nothing.
using ClearFn = std::function<bool(const glm::vec3& at, float radius)>;
struct Surroundings {
    StrikeFn strike;
    DepthFn depth; // none: no water
    ClearFn clear; // none: always asked
};

struct Release {
    glm::vec3 position{0.0f}; // of the thing's own origin
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 velocity{0.0f}; // of its middle, metres a second
    glm::vec3 spin{0.0f};     // radians a second, in the scene
    float gravity = 9.81f;
    float bounce = 0.25f;     // of the speed it meets a surface with
    float friction = 0.6f;
};

class Flight {
public:
    enum class Ends : std::uint8_t { Rests, StillMoving, Lost };
    struct Pose {
        glm::vec3 position{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    };
    struct Piece {
        double at = 0.0; // seconds since the release
        glm::vec3 middle{0.0f};
        glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        glm::vec3 velocity{0.0f};
        glm::vec3 spin{0.0f};
        glm::vec3 pull{0.0f}; // metres a second, a second
        [[nodiscard]] bool operator==(const Piece&) const = default;
    };
    // Each time it comes down on something, and its going into water. Bounces are often shorter than the time between two frames.
    struct Landing {
        double at = 0.0;   // seconds since the release
        double left = 0.0; // when it is off it again; infinite: it stays
        glm::vec3 point{0.0f};
        glm::vec3 normal{0.0f, 1.0f, 0.0f};
        float speed = 0.0f; // towards the surface, metres a second
        bool water = false; // it goes into it here
        [[nodiscard]] bool operator==(const Landing&) const = default;
    };
    [[nodiscard]] Pose at(double seconds) const;
    [[nodiscard]] double seconds() const { return pieces_.empty() ? 0.0 : pieces_.back().at; } // until it is still
    [[nodiscard]] Ends ends() const { return ends_; }
    [[nodiscard]] const std::vector<Piece>& pieces() const { return pieces_; }
    [[nodiscard]] const std::vector<Landing>& landings() const { return landings_; }
    [[nodiscard]] double struck() const { return struck_; } // when it first met anything; under 0: never
    [[nodiscard]] glm::vec3 struckAt() const { return struckAt_; }
    [[nodiscard]] bool held() const { return held_; } // a slope would have taken it further: it was brought to rest
    [[nodiscard]] bool sank() const { return sank_; } // it went into water
    [[nodiscard]] bool operator==(const Flight&) const = default;

private:
    friend Flight fly(const Outline&, const Release&, const Surroundings&, bool);
    std::vector<Piece> pieces_;
    std::vector<Landing> landings_;
    glm::vec3 middle_{0.0f}; // of the outline
    Ends ends_ = Ends::Rests;
    double struck_ = -1.0;
    glm::vec3 struckAt_{0.0f};
    bool held_ = false;
    bool sank_ = false;
};
// With `untilStruck` it ends where it first meets anything, water too: what a throw is aimed with.
[[nodiscard]] Flight fly(const Outline& outline, const Release& release, const Surroundings& around, bool untilStruck = false);

} // namespace avgen::contact
