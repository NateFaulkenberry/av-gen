#pragma once

// ADR-3147: a material's height map as the ObjectUniforms lane the lit shader reads, and the texture-mask bit that gates
// it. Pure, so a CPU test can pin the packing and every reason a height map is drawn flat.

#include "rendering/render_quality.hpp"
#include "scene/scene_types.hpp"

#include <glm/glm.hpp>

#include <algorithm>
#include <cstdint>

namespace avgen::rendering {

// The texture-mask bit (ObjectUniforms::flags.w) for "this draw marches its height map". After 1, 2, 4, 8, 16: base
// colour, metal-rough, normal, emissive, occlusion.
inline constexpr std::uint32_t kHeightTextureBit = 32u;

// The most steps either march may take, whatever a tier or an arm asks: the shader's loops are bounded by these.
inline constexpr std::uint32_t kMaxParallaxSteps = 64u;
inline constexpr std::uint32_t kMaxParallaxShadowSteps = 32u;

// Whether a material's height map is marched on this draw. Off (the surface is drawn flat, with its normal map) when:
// there is no map or no depth; the material is not opaque (a cut-out's edges are decided by the depth prepass, which does
// not march, and a blended surface is not in the prepass at all); it is unlit (nothing to shade); or the tier's step
// count is 0 (Preview). `textureReady` is whether the map is on the GPU.
[[nodiscard]] inline bool heightMarched(const scene::Material& m, const QualitySettings& q, bool textureReady) {
    return textureReady && m.heightTexture.valid() && m.heightDepth > 0.0f && m.alphaMode == scene::AlphaMode::Opaque &&
           !m.unlit && q.parallaxSteps > 0;
}

// x = depth in metres from the map's white to its black (0 = off), y = the view march's most steps, z = the shadow
// march's steps (0 = no self-shadowing), w = 0. A material that is not marched packs to exactly zero.
[[nodiscard]] inline glm::vec4 packHeight(const scene::Material& m, const QualitySettings& q, bool textureReady) {
    if (!heightMarched(m, q, textureReady)) {
        return glm::vec4(0.0f);
    }
    return glm::vec4(std::min(m.heightDepth, scene::kMaxHeightDepth),
                     static_cast<float>(std::clamp<std::uint32_t>(q.parallaxSteps, 4u, kMaxParallaxSteps)),
                     static_cast<float>(std::min(q.parallaxShadowSteps, kMaxParallaxShadowSteps)), 0.0f);
}

} // namespace avgen::rendering
