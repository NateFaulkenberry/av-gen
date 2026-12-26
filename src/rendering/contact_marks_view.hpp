#pragma once
// ADR-3247: where the mark maps lie and how marks are packed for them. No GPU in here (rendering/contact_marks.hpp has that).

#include "scene/contact_answers.hpp"

#include <glm/glm.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace avgen::rendering {

// Three squares round one middle, each four times as wide as the one before; common.wgsl `contactMark` has the 4.
inline constexpr std::uint32_t kMarkLevels = 3;
inline constexpr std::uint32_t kMarkMapSize = 1024;
inline constexpr float kMarkMetres = 192.0f; // the widest
[[nodiscard]] inline constexpr float markLevelMetres(std::uint32_t level) { // 0 is the finest
    return kMarkMetres / static_cast<float>(1u << (2u * (kMarkLevels - 1u - level)));
}
[[nodiscard]] inline constexpr float markTexel(std::uint32_t level) { return markLevelMetres(level) / static_cast<float>(kMarkMapSize); }

// Their middle: ahead of the camera, further the longer its lens, on a whole texel of the widest and so of each. What is
// drawn at a place is then the same wherever the camera goes.
[[nodiscard]] inline glm::vec2 markCentre(const glm::vec3& camera, const glm::vec3& target, float fovDegrees) {
    const glm::vec3 look = target - camera;
    const float far = glm::length(look);
    const glm::vec2 way = far > 1e-5f ? glm::vec2(look.x, look.z) / far : glm::vec2(0.0f);
    const float lens = 0.41421356f / std::tan(glm::radians(glm::clamp(fovDegrees, 4.0f, 150.0f)) * 0.5f);
    const glm::vec2 at = glm::vec2(camera.x, camera.z) + way * glm::clamp(4.5f * lens, 1.0f, 40.0f);
    constexpr float kStep = markTexel(kMarkLevels - 1);
    return {std::round(at.x / kStep) * kStep, std::round(at.y / kStep) * kStep};
}

struct GpuMark { // shaders/contact_marks.wgsl Mark
    glm::vec4 at, along, amount, stain, slope;
};
static_assert(sizeof(GpuMark) == 80);

struct PackedMarks {
    std::vector<GpuMark> marks;                          // the lower storey's, then the upper's
    std::array<std::uint32_t, 2> counts{};               // of each
    glm::vec2 lo{1.0e9f}, hi{-1.0e9f};                   // world xz outside which there are none
};
inline void packMarks(std::span<const scene::ContactMark> marks, const glm::vec2& centre, float cameraY, PackedMarks& out) {
    out = {std::move(out.marks), {}, glm::vec2(1.0e9f), glm::vec2(-1.0e9f)};
    out.marks.clear();
    const float half = 0.5f * kMarkMetres;
    for (std::uint32_t storey = 0; storey < 2; ++storey) {
        const std::size_t first = out.marks.size();
        for (const scene::ContactMark& m : marks) {
            const glm::vec2 at = glm::vec2(m.at.x, m.at.z) - centre;
            const float reach = 0.8f * (m.length + m.width) + 1.0f;
            if (m.storey != storey || std::max(std::abs(at.x), std::abs(at.y)) > half + reach) {
                continue;
            }
            const float up = std::max(m.normal.y, 0.35f);
            // A number of its own, for its edge: the same whichever frame it is drawn in.
            const float own = 97.0f * glm::fract(m.at.x * 7.31f + m.at.z * 3.77f);
            out.marks.push_back({glm::vec4(at.x, m.at.y - cameraY, at.y, static_cast<float>(m.shape)),
                                 glm::vec4(m.along, 0.5f * m.length, 0.5f * m.width), glm::vec4(m.depth, m.rim, m.wet, own),
                                 glm::vec4(m.color, m.stain), glm::vec4(-m.normal.x / up, -m.normal.z / up, m.trodden, m.tread)});
            out.lo = glm::min(out.lo, at + centre - reach);
            out.hi = glm::max(out.hi, at + centre + reach);
        }
        out.counts[storey] = static_cast<std::uint32_t>(out.marks.size() - first);
    }
}

} // namespace avgen::rendering
