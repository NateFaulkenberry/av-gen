#pragma once

// A path-traced frame handed to the rasteriser for a hybrid job: traced-opaque mode (ADR-2254).
//
// The tracer owns the opaque surfaces: their radiance (direct and indirect light, soft shadows, reflections), their
// depth, normal, emission and identifier. The raster draws everything else around it, in its own order and with its
// own passes -- the sky where the trace missed, water and blended glass over it, particles, ribbons, shells, clouds,
// the volume composite, distortion and the whole post chain -- because each of those already composites against the
// scene's depth and HDR targets, and `traced_inject.wgsl` fills exactly those targets.
//
// Plain CPU data, one value per pixel of the raster's HDR target, row-major from the top-left. It is built by the
// hybrid job from a `pathtrace::Framebuffer` (app/hybrid_job.cpp) and is not a second scene representation: it holds
// no geometry, only the traced image and the surface facts the raster's later passes read.

#include <glm/glm.hpp>

#include <cstdint>
#include <vector>

namespace avgen::rendering {

struct TracedFrame {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // rgb: scene-linear radiance leaving the surface toward the camera, before fog (the inject applies the raster's
    // own `applyFog`). a: view depth in metres along the camera's forward axis; 0 or less = the trace missed, and the
    // raster draws its sky there.
    std::vector<glm::vec4> radianceDepth;
    // xyz: world-space shading normal, unit length; w: roughness.
    std::vector<glm::vec4> normalRoughness;
    // rgb: the first hit's emitted radiance (the emission target that selective bloom reads); a unused.
    std::vector<glm::vec4> emission;
    // The identifier target's packed (object id, material id), as `packIds` in shaders/common.wgsl writes it.
    std::vector<std::uint32_t> ids;

    [[nodiscard]] std::size_t pixels() const { return static_cast<std::size_t>(width) * height; }
    [[nodiscard]] bool valid() const {
        const std::size_t n = pixels();
        return n > 0 && radianceDepth.size() == n && normalRoughness.size() == n && emission.size() == n &&
               ids.size() == n;
    }
    // Every pixel a miss: the raster draws only its sky and what composites over it.
    [[nodiscard]] static TracedFrame empty(std::uint32_t w, std::uint32_t h) {
        TracedFrame f;
        f.width = w;
        f.height = h;
        const std::size_t n = f.pixels();
        f.radianceDepth.assign(n, glm::vec4(0.0f, 0.0f, 0.0f, -1.0f));
        f.normalRoughness.assign(n, glm::vec4(0.0f, 1.0f, 0.0f, 1.0f));
        f.emission.assign(n, glm::vec4(0.0f));
        f.ids.assign(n, 0u);
        return f;
    }
};

// CPU twin of `packIds` (shaders/common.wgsl).
[[nodiscard]] inline std::uint32_t packTracedIds(float objectId, float materialId) {
    const auto clampU16 = [](float v) {
        return static_cast<std::uint32_t>(v < 0.0f ? 0.0f : (v > 65535.0f ? 65535.0f : v)) & 0xFFFFu;
    };
    return clampU16(objectId) | (clampU16(materialId) << 16u);
}

} // namespace avgen::rendering
