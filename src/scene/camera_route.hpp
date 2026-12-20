#pragma once

// Is the camera's route clear? (camera.check_route)
//
// The route is whatever the camera does over a stretch of time, handed in as a function from time to eye. It is
// tested against two kinds of thing:
//
//   * Obstacles: oriented boxes. A model is one box per part; a scatter is one per instance, which is how a forest of
//     tens of thousands of trunks stays checkable. A box is the instance's own bounding box turned by its rotation and
//     stretched by its scale, which is exact for a trunk or a rock and generous for a crown -- the check errs towards
//     reporting a branch, never towards missing a trunk. Name the parts that are only foliage in `ignore` to fly
//     through them.
//   * A surface: the ground (and water) height under the eye.
//
// A uniform grid over the boxes' extents answers "what is within r of this point" by looking at the few cells around
// it, so the cost of a sample does not grow with the forest. Samples are dense in space as well as time (never more
// than a few centimetres apart), so a thin trunk cannot fall between two samples of a fast move.
//
// Pure and deterministic: the same boxes and the same route give the same report, in the same order.

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace avgen::scene::route {

struct Obstacle {
    glm::vec3 centre{0.0f};
    glm::vec3 half{0.0f}; // half-extents along the box's own axes
    glm::mat3 axes{1.0f}; // columns are the box's axes in world space
    std::uint32_t group = 0;    // which named layer or model it belongs to
    std::uint32_t instance = 0; // its index within that layer (0 for a model part)
};

struct ObstacleSet {
    std::vector<std::string> groups;
    std::vector<Obstacle> items;
    // What was left out and why, so the report can say the check was not looking at it.
    std::vector<std::string> skipped;
};

// Signed distance from `p` to the box surface: positive outside, negative inside (minus the depth to the nearest face).
[[nodiscard]] float distanceToBox(const Obstacle& box, const glm::vec3& p);

class ObstacleGrid {
public:
    explicit ObstacleGrid(const std::vector<Obstacle>& items);
    // The nearest obstacle to `p` within `reach` metres by signed distance; index into `items`, or npos.
    struct Nearest {
        std::size_t index = static_cast<std::size_t>(-1);
        float distance = 0.0f;
        [[nodiscard]] bool found() const { return index != static_cast<std::size_t>(-1); }
    };
    [[nodiscard]] Nearest nearest(const glm::vec3& p, float reach) const;
    // Every obstacle whose distance to `p` is below `radius`, in index order.
    void within(const glm::vec3& p, float radius, std::vector<std::size_t>& out) const;
    [[nodiscard]] float cellSize() const { return cell_; }

private:
    const std::vector<Obstacle>* items_;
    float cell_ = 4.0f;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells_;
    std::vector<std::uint32_t> large_; // boxes spanning too many cells to bin: tested on every query
    [[nodiscard]] std::uint64_t key(int x, int y, int z) const;
    template <class Fn> void visit(const glm::vec3& p, float reach, Fn&& fn) const;
};

struct RouteOptions {
    double from = 0.0;
    double to = 0.0;
    double stepSeconds = 0.05;      // time between samples (also refined by distance)
    float maxStepMetres = 0.2f;     // never leave more than this between two tested points
    float radius = 0.3f;            // how close to a surface counts as a problem
    float searchMetres = 5.0f;      // how far out the minimum clearance looks
    std::size_t maxProblems = 10;   // problems returned (all are counted)
    std::size_t maxSamples = 400000; // refuse a route that would need more tests than this
};

enum class ProblemKind { Obstacle, Ground };

struct Problem {
    ProblemKind kind = ProblemKind::Obstacle;
    double time = 0.0;     // first sample in contact
    double until = 0.0;    // last sample in contact
    std::uint32_t group = 0;
    std::uint32_t instance = 0;
    float distance = 0.0f; // the closest it came (negative: inside)
    double worstTime = 0.0;
    glm::vec3 at{0.0f};    // the eye at the closest point
};

struct Clearance {
    bool found = false;     // false: nothing within the search distance on the whole route
    float metres = 0.0f;
    double time = 0.0;
    ProblemKind kind = ProblemKind::Obstacle;
    std::uint32_t group = 0;
    std::uint32_t instance = 0;
    glm::vec3 at{0.0f};
};

struct Report {
    std::vector<Problem> problems; // the first `maxProblems`, by time
    std::size_t problemCount = 0;  // all of them
    Clearance minimum;
    std::size_t samples = 0;
    bool tooLong = false;          // the route needed more samples than allowed; nothing was checked
};

using EyeFn = std::function<glm::vec3(double)>;
// The surface height under (x, z), or an empty function for no ground check.
using SurfaceFn = std::function<float(float, float)>;

[[nodiscard]] Report checkRoute(const ObstacleSet& set, const SurfaceFn& surface, const EyeFn& eye,
                                const RouteOptions& options);

} // namespace avgen::scene::route
