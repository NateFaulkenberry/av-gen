#pragma once

// A triangle tree for camera.check_route: the nearest triangle to a point, and the first triangle a vertical ray meets.
//
// The route check used to hold one box per model part. A box encloses a ground mesh the whole path runs over, and a
// tree's crown, so both had to be left out of the check. The tree here lets a model be tested by its own surface: the
// space under a limb is free, and a mesh the eye stands over is ground.
//
// Built once per mesh in the mesh's own space and shared by every placement of it. Pure and deterministic: the same
// triangles give the same tree, and the same query the same answer, ties going to the lower triangle.

#include <glm/glm.hpp>

#include <cstdint>
#include <vector>

namespace avgen::scene::route {

// Which triangles a query looks at. A triangle is "flat" when its face is within about 45 degrees of horizontal, up
// or down: that is a floor or a ceiling, which the route check reads as ground, never as a wall to avoid.
enum class TriFilter : std::uint8_t { All, SkipFlat, OnlyFlat };

class TriBvh {
public:
    // What a triangle carries when it was given no label.
    static constexpr std::uint32_t kNoLabel = 0xFFFFFFFFu;

    // `indices` are triples into `positions`; a triple with an index out of range or no area is dropped. `labels`, when
    // given, has one entry per triple (a number the caller understands: the limb a triangle belongs to), and a query's
    // answer carries the label of the triangle it found.
    TriBvh(const std::vector<glm::vec3>& positions, const std::vector<std::uint32_t>& indices,
           const std::vector<std::uint32_t>& labels = {});

    [[nodiscard]] std::size_t triangles() const { return tris_.size(); }
    [[nodiscard]] glm::vec3 boundsMin() const { return lo_; }
    [[nodiscard]] glm::vec3 boundsMax() const { return hi_; }
    // The share of the surface area that is flat (floors and ceilings), 0..1.
    [[nodiscard]] float flatAreaFraction() const { return flatFraction_; }

    // The distance from `p` to the nearest accepted triangle, when it is below `bound`; otherwise `bound` is returned
    // unchanged and `found` is false. `closest` receives the point on that triangle.
    struct Nearest {
        bool found = false;
        float distance = 0.0f;
        glm::vec3 closest{0.0f};
        std::uint32_t triangle = 0;
        std::uint32_t label = kNoLabel;
    };
    [[nodiscard]] Nearest nearest(const glm::vec3& p, float bound, TriFilter filter) const;

    // The first accepted triangle the ray `origin + t * dir` meets for t in [0, tMax]; `dir` need not be unit
    // (t is then in its units). Both faces count.
    struct Hit {
        bool found = false;
        float t = 0.0f;
        std::uint32_t triangle = 0;
        std::uint32_t label = kNoLabel;
    };
    [[nodiscard]] Hit ray(const glm::vec3& origin, const glm::vec3& dir, float tMax, TriFilter filter) const;

    // The unit normal of a triangle a query answered with, as its corners wind.
    [[nodiscard]] glm::vec3 normal(std::uint32_t triangle) const {
        const Tri& t = tris_[triangle];
        return glm::normalize(glm::cross(t.b - t.a, t.c - t.a));
    }

private:
    struct Tri {
        glm::vec3 a, b, c;
        bool flat = false;
        std::uint32_t label = kNoLabel;
    };
    struct Node {
        glm::vec3 lo, hi;
        std::uint32_t left = 0;  // interior: the left child (the right is left + 1); leaf: first triangle
        std::uint32_t count = 0; // 0 for an interior node
    };
    std::vector<Tri> tris_;
    std::vector<Node> nodes_;
    glm::vec3 lo_{0.0f}, hi_{0.0f};
    float flatFraction_ = 0.0f;
    void build(std::vector<std::uint32_t>& order, const std::vector<Tri>& src, std::size_t node, std::size_t first,
               std::size_t count);
    [[nodiscard]] static bool accepts(TriFilter f, bool flat) {
        return f == TriFilter::All || (f == TriFilter::SkipFlat ? !flat : flat);
    }
};

// The point on triangle abc nearest to p.
[[nodiscard]] glm::vec3 closestPointOnTriangle(const glm::vec3& p, const glm::vec3& a, const glm::vec3& b,
                                               const glm::vec3& c);

} // namespace avgen::scene::route
