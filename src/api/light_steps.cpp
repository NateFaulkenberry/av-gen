#include "api/light_steps.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace avgen::api {

using nlohmann::json;

namespace {

double rounded(double v) {
    return std::round(v * 1000.0) / 1000.0;
}

// Linear between the two nearest ranks; `sorted` ascending and not empty.
double quantile(const std::vector<double>& sorted, double q) {
    const double at = q * static_cast<double>(sorted.size() - 1);
    const auto lo = static_cast<std::size_t>(at);
    const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
    return sorted[lo] + (sorted[hi] - sorted[lo]) * (at - static_cast<double>(lo));
}

} // namespace

double meanBrightness(std::span<const std::uint8_t> rgba) {
    const std::size_t pixels = rgba.size() / 4;
    if (pixels == 0) {
        return 0.0;
    }
    // Sums in 32 bits, a block at a time (65,536 pixels of 255 stay under 2^32): integers, so the compiler may use the
    // machine's vector instructions and the answer is exact.
    constexpr std::size_t kBlock = 65536;
    std::uint64_t r = 0;
    std::uint64_t g = 0;
    std::uint64_t b = 0;
    for (std::size_t from = 0; from < pixels; from += kBlock) {
        const std::size_t n = std::min(kBlock, pixels - from);
        const std::uint8_t* p = rgba.data() + from * 4;
        std::uint32_t br = 0;
        std::uint32_t bg = 0;
        std::uint32_t bb = 0;
        for (std::size_t i = 0; i < n; ++i) {
            br += p[i * 4];
            bg += p[i * 4 + 1];
            bb += p[i * 4 + 2];
        }
        r += br;
        g += bg;
        b += bb;
    }
    return (0.2126 * static_cast<double>(r) + 0.7152 * static_cast<double>(g) + 0.0722 * static_cast<double>(b)) /
           static_cast<double>(pixels);
}

json lightStepsJson(std::span<const double> brightness, double startSeconds, double fps) {
    if (brightness.size() < 2 || !(fps > 0.0)) {
        return nullptr;
    }
    struct Step {
        std::size_t frame = 0;
        double size = 0.0;
    };
    std::vector<Step> steps;
    std::vector<double> sizes;
    for (std::size_t i = 1; i < brightness.size(); ++i) {
        steps.push_back({i, std::abs(brightness[i] - brightness[i - 1])});
        sizes.push_back(steps.back().size);
    }
    std::sort(sizes.begin(), sizes.end());
    const std::size_t top = std::min(kLargestLightSteps, steps.size());
    std::partial_sort(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(top), steps.end(),
                      [](const Step& a, const Step& b) { return a.size != b.size ? a.size > b.size : a.frame < b.frame; });
    json largest = json::array();
    for (std::size_t i = 0; i < top && steps[i].size > 0.0; ++i) {
        largest.push_back(json{{"time", rounded(startSeconds + static_cast<double>(steps[i].frame) / fps)},
                               {"step", rounded(steps[i].size)}});
    }
    return json{{"median", rounded(quantile(sizes, 0.5))},
                {"p99", rounded(quantile(sizes, 0.99))},
                {"max", rounded(sizes.back())},
                {"over4", std::count_if(sizes.begin(), sizes.end(), [](double s) { return s > kLargeLightStep; })},
                {"largest", std::move(largest)}};
}

std::string lightStepsLine(const json& lightSteps) {
    if (!lightSteps.is_object()) {
        return {};
    }
    const json& largest = lightSteps.at("largest");
    return fmt::format("light steps (of 255): p99 {:.2f}, max {:.2f}{}, {} over 4", lightSteps.at("p99").get<double>(),
                       lightSteps.at("max").get<double>(),
                       largest.empty() ? std::string{} : fmt::format(" at {:.2f} s", largest[0].at("time").get<double>()),
                       lightSteps.at("over4").get<std::int64_t>());
}

} // namespace avgen::api
