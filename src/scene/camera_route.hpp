#pragma once

// Is the camera's route clear? (camera.check_route)
//
// The route is whatever the camera does over a stretch of time, handed in as a function from time to eye. It is
// tested against three kinds of thing:
//
//   * Obstacles: a model part is tested by its own triangles (camera_route_mesh.hpp), so a tree's trunk, limbs and
//     crown are separate and the space under a limb is free; a scatter is one obstacle per instance, which is how a
//     forest of tens of thousands of trunks stays checkable. An instance whose source is a model is tested by that
//     model's triangles once the eye is near its box; any other shape is its oriented bounding box.
//   * The ground: the terrain's surface height under the eye, and any model part that is ground (a wide, mostly flat
//     mesh the path runs over). A ground mesh is never an obstacle for being under the eye; only its steep faces are.
//   * What is overhead: the first thing straight above the eye (a limb over the path), as headroom.
//
// A part that moves (a swaying tree) is tested where it rests, grown by how far it can travel at that height. A
// skinned model is tested by its triangles in the pose it has at the moment of the check, each triangle named by the
// limb (the joint) that moves it, and grown by the travel measured from its clips or its limbs' bend limit.
//
// A uniform grid over the obstacles' extents answers "what is within r of this point" by looking at the few cells
// around it, so the cost of a sample does not grow with the forest. Samples are dense in space as well as time (never
// more than a few centimetres apart), so a thin trunk cannot fall between two samples of a fast move.
//
// Pure and deterministic: the same obstacles and the same route give the same report, in the same order.

#include "scene/camera_route_mesh.hpp"

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace avgen::scene::route {

constexpr std::uint32_t kNoPart = 0xFFFFFFFFu;
constexpr std::uint32_t kTerrainGroup = 0xFFFFFFFFu; // a ground problem's group when the ground is the terrain

// How far a skinned model's surface can travel from where the check found it, by height: `bins` are even slices of world
// height from `y0`, each `dy` tall, holding the most any vertex in that slice can move (metres).
struct SwayProfile {
    float y0 = 0.0f;
    float dy = 1.0f;
    std::vector<float> bins;
};

struct Obstacle {
    glm::vec3 centre{0.0f};
    glm::vec3 half{0.0f}; // half-extents along the box's own axes
    glm::mat3 axes{1.0f}; // columns are the box's axes in world space
    std::uint32_t group = 0;    // which named layer or model it belongs to
    std::uint32_t instance = 0; // its index within that layer (0 for a model part)
    std::uint32_t part = kNoPart; // the part's name in ObstacleSet::parts (a model part), or none
    // The shape inside the box. -1: the box is the shape. Otherwise an index into ObstacleSet::meshes, placed by
    // world = origin + axes * (scale * local).
    std::int32_t mesh = -1;
    glm::vec3 origin{0.0f};
    glm::vec3 scale{1.0f};
    bool ground = false; // a mesh the eye runs over: its flat faces are the ground, its steep faces are walls
    // A part that sways: how far its tip can travel, and the frame that grows with height (0 = still).
    float swayReach = 0.0f;
    float swayRootY = 0.0f;
    float swayHeight = 1.0f;
    float swayCurve = 1.0f;
    // A skinned model: the measured travel by height, used in place of the curve above (the larger of the two applies).
    std::shared_ptr<const SwayProfile> swayProfile;
};

struct ObstacleSet {
    std::vector<std::string> groups;
    std::vector<std::string> parts;
    std::vector<std::shared_ptr<const TriBvh>> meshes;
    std::vector<Obstacle> items;
    // What was left out and why, so the report can say the check was not looking at it.
    std::vector<std::string> skipped;
    // What a moving model's allowance was measured from ("its limbs bend up to 2.5 degrees a joint"), so the report can
    // say how the margin was found.
    std::vector<std::string> notes;
};

// How far a swaying part can have moved from its rest at height y (0 for one that stands still).
[[nodiscard]] float swayMargin(const Obstacle& o, float y);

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
    // Every obstacle whose box lies within `reach` of `p`, in index order (the broad phase: the shape inside is the
    // caller's to test).
    void near(const glm::vec3& p, float reach, std::vector<std::size_t>& out) const;
    // Every obstacle whose box overlaps the vertical line through (x, z) between y0 and y1, in index order.
    void column(float x, float z, float y0, float y1, std::vector<std::size_t>& out) const;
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
    float groundClearance = -1.0f;  // eye height above the ground that counts as a problem (< 0: the radius)
    float headroomClearance = 0.5f; // room under something overhead that counts as a problem
    float groundReachMetres = 60.0f; // how far down (and up) the ground is looked for under the eye
    float headroomReachMetres = 30.0f; // how far up something overhead is looked for
    float searchMetres = 5.0f;      // how far out the minimum clearance looks
    std::size_t maxProblems = 10;   // problems returned (all are counted)
    std::size_t maxSamples = 400000; // refuse a route that would need more tests than this
};

enum class ProblemKind { Obstacle, Ground, Overhead };

struct Problem {
    ProblemKind kind = ProblemKind::Obstacle;
    double time = 0.0;     // first sample in contact
    double until = 0.0;    // last sample in contact
    std::uint32_t group = 0;
    std::uint32_t instance = 0;
    std::uint32_t part = kNoPart;
    float distance = 0.0f; // the closest it came (negative: inside); for ground and overhead, metres of room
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
    std::uint32_t part = kNoPart;
    glm::vec3 at{0.0f};
};

struct Report {
    std::vector<Problem> problems; // the first `maxProblems`, by time
    std::size_t problemCount = 0;  // all of them
    Clearance minimum;
    Clearance ground;   // the least eye height above the ground on the whole route (found: some ground was under it)
    Clearance headroom; // the least room under something overhead (found: something was above the eye)
    std::size_t samples = 0;
    bool tooLong = false;          // the route needed more samples than allowed; nothing was checked
};

using EyeFn = std::function<glm::vec3(double)>;
// The surface height under (x, z), or an empty function for no ground check.
using SurfaceFn = std::function<float(float, float)>;

[[nodiscard]] Report checkRoute(const ObstacleSet& set, const SurfaceFn& surface, const EyeFn& eye,
                                const RouteOptions& options);

} // namespace avgen::scene::route
