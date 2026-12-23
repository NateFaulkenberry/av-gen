#pragma once

// ADR-3191: which placed volumes get their shadow march. Kept out of volume_renderer.hpp so it tests without a GPU.

#include <glm/glm.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace avgen::rendering {

// `wants[i]` is whether volume i asks to shade itself; `maxShaded` is the tier's cap (0 = every one). Over the cap, the
// nearest to `eye` among those that want it are kept and the rest are returned false -- ties go to the lower slot, so the
// choice is the same every frame.
[[nodiscard]] inline std::vector<bool> chooseShadowedVolumes(const std::vector<glm::vec3>& centres, const std::vector<bool>& wants,
                                        const glm::vec3& eye, std::uint32_t maxShaded) {
    std::vector<bool> out(wants.size(), false);
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < wants.size(); ++i) {
        if (wants[i]) {
            order.push_back(i);
        }
    }
    if (maxShaded != 0 && order.size() > maxShaded) {
        const auto d = [&](std::size_t i) { return glm::dot(centres[i] - eye, centres[i] - eye); };
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return d(a) < d(b); });
        order.resize(maxShaded);
    }
    for (const std::size_t i : order) {
        out[i] = true;
    }
    return out;
}

} // namespace avgen::rendering
