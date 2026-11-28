#include "pathtrace/hybrid_frame.hpp"

#include "pathtrace/denoise.hpp"
#include "scene/scene_types.hpp"

namespace avgen::pathtrace {

rendering::TracedFrame tracedFrameFrom(const Framebuffer& fb) {
    rendering::TracedFrame out = rendering::TracedFrame::empty(fb.width, fb.height);
    const std::size_t n = out.pixels();
    const float samples = static_cast<float>(fb.sampleCount);
    if (samples <= 0.0f || fb.coverage.size() != n || fb.depth.size() != n || fb.normal.size() != n ||
        fb.emission.size() != n || fb.objectId.size() != n || fb.roughness.size() != n) {
        return out; // not a holdout trace with features: every pixel a miss
    }
    for (std::size_t i = 0; i < n; ++i) {
        const float hits = fb.coverage[i];
        const float depth = fb.depth[i];
        if (hits < 0.5f * samples || !(depth > 0.0f)) continue;
        const float inv = 1.0f / hits;
        out.radianceDepth[i] = glm::vec4(fb.radiance[i] * inv, depth);
        const float nl = glm::length(fb.normal[i]);
        out.normalRoughness[i] =
            glm::vec4(nl > 1e-6f ? fb.normal[i] / nl : glm::vec3(0.0f, 1.0f, 0.0f), fb.roughness[i] * inv);
        out.emission[i] = glm::vec4(fb.emission[i] * inv, 0.0f);
        // The raster's identifier target: the tagged pick id, and the material id its renderers give the object
        // (index + 1, scene_renderer.cpp and procedural_renderer.cpp).
        const auto pick = static_cast<std::uint32_t>(fb.objectId[i] < 0.0f ? 0.0f : fb.objectId[i]);
        const float material = static_cast<float>((pick & ((1u << scene::kPickIndexBits) - 1u)) + 1u);
        out.ids[i] = rendering::packTracedIds(static_cast<float>(pick), material);
    }
    return out;
}

Result<void> denoiseHoldout(Framebuffer& fb) {
    const std::size_t n = static_cast<std::size_t>(fb.width) * fb.height;
    const float samples = static_cast<float>(fb.sampleCount);
    if (samples <= 0.0f || fb.coverage.size() != n || fb.albedo.size() != n || fb.normal.size() != n) {
        return fail("hybrid: denoising needs a holdout trace with its feature buffers (captureFeatures, holdout)");
    }
    std::vector<glm::vec3> colour(n, glm::vec3(0.0f));
    std::vector<glm::vec3> albedo(n, glm::vec3(0.0f));
    std::vector<glm::vec3> normal(n, glm::vec3(0.0f));
    for (std::size_t i = 0; i < n; ++i) {
        const float hits = fb.coverage[i];
        if (hits < 0.5f * samples) continue; // the raster draws this pixel; the filter sees nothing there
        colour[i] = fb.radiance[i] / hits;
        albedo[i] = fb.albedo[i] / hits;
        const float nl = glm::length(fb.normal[i]);
        normal[i] = nl > 1e-6f ? fb.normal[i] / nl : glm::vec3(0.0f);
    }
    DenoiseInput in;
    in.width = fb.width;
    in.height = fb.height;
    in.color = &colour;
    in.albedo = &albedo;
    in.normal = &normal;
    std::vector<glm::vec3> out;
    if (auto ok = denoise(in, out); !ok) return ok;
    for (std::size_t i = 0; i < n; ++i) {
        const float hits = fb.coverage[i];
        if (hits < 0.5f * samples) continue;
        fb.radiance[i] = glm::max(out[i], glm::vec3(0.0f)) * hits;
    }
    return {};
}

} // namespace avgen::pathtrace
