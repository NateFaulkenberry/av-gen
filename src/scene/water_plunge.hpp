#pragma once

// Where falling water lands (ADR-3199). A falls is a part of a water sheet that stands steeply; its foot is where that
// part ends. The surface that lies there churns, and spray rises from it. Found once from the sheet's own triangles, so
// a stepped stream, a tool-made sheet and an imported curtain of water all get one without anybody marking it.

#include "scene/scene.hpp"
#include "scene/scene_types.hpp"

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace avgen::scene {

// A falls' foot, in world space.
struct WaterPlunge {
    glm::vec3 center{0.0f};       // the middle of the foot, at the height the water lands
    glm::vec2 outward{0.0f, 1.0f}; // unit, xz: the way the water runs away from the face
    float halfWidth = 0.5f;       // metres, across the falls
    float drop = 1.0f;            // metres the water has fallen
    float run = 0.0f;             // metres the lip stands back from the foot, against `outward`
    float amount = 1.0f;          // the falling sheet's `splash`
    glm::vec3 color{1.0f};        // the falling sheet's foam colour
};

// The most the renderer draws in one frame; past it the tallest falls win.
inline constexpr std::size_t kMaxWaterPlunges = 16;
// A step lower than this wets the stones and no more.
inline constexpr float kMinPlungeDrop = 0.15f;

// The feet of the falls in one water sheet: every connected steep part (over 45 degrees) at least `kMinPlungeDrop`
// tall. `mesh`'s normals are flow lanes (water.wgsl), so `outward` is the way the water runs, not the way a face looks.
// `amount` and `color` are left at their defaults. Tallest first.
[[nodiscard]] std::vector<WaterPlunge> findWaterPlunges(const MeshData& mesh, const glm::mat4& toWorld);

// A flat piece of water another falls may land in.
struct WaterPool {
    glm::vec2 lo{0.0f}; // xz bounds
    glm::vec2 hi{0.0f};
    float level = 0.0f;
};

// Moves each foot up to the pool it lands in: a curtain modelled to run on below the pond's surface would otherwise
// splash under it. Only a pool within the lower half of the drop counts.
void landPlunges(std::span<WaterPlunge> plunges, std::span<const WaterPool> pools);

// The falls of a whole scene, kept between frames: the search runs again only when a splashing sheet, or a sheet it may
// land in, changes or moves. Empty while no water asks for a splash.
class WaterPlungeFinder {
public:
    [[nodiscard]] std::span<const WaterPlunge> update(const Scene& scene);

private:
    struct Key {
        std::uint32_t mesh = 0;
        std::size_t surface = 0;
        glm::mat4 place{1.0f};
        float amount = 0.0f;
        glm::vec3 color{0.0f};
        bool operator==(const Key&) const = default;
    };
    std::vector<Key> keys_;
    std::uint64_t identity_ = 0;
    std::uint64_t meshVersion_ = 0;
    std::vector<WaterPlunge> plunges_;
};

} // namespace avgen::scene
