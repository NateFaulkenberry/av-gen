#include "api/picture_change.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <numeric>

namespace avgen::api {

using nlohmann::json;

namespace {

constexpr std::size_t kSmallWidth = 320; // the reduced copy
constexpr std::size_t kBlocksAcross = 32;
constexpr std::size_t kSurroundings = 45;  // places across, what a place's own light is measured against
constexpr double kSamplesPerSecond = 5.0;
constexpr double kPassageSeconds = 10.0;
constexpr double kMostPassages = 40.0;

double tenth(double v) {
    return std::round(v * 10.0) / 10.0;
}

double thousandth(double v) {
    return std::round(v * 1000.0) / 1000.0;
}

std::size_t rows(std::size_t across, std::size_t width, std::size_t height) {
    const double r = static_cast<double>(across) * static_cast<double>(height) / static_cast<double>(width);
    return std::clamp<std::size_t>(static_cast<std::size_t>(std::llround(r)), 1, height);
}

} // namespace

PictureChangeMeter::PictureChangeMeter(double fps) {
    result_.sampleFrames = fps > 0.0 ? std::max<std::size_t>(1, static_cast<std::size_t>(std::llround(fps / kSamplesPerSecond))) : 1;
}

void PictureChangeMeter::add(std::span<const std::uint8_t> rgba, std::size_t width, std::size_t height) {
    if (width == 0 || height == 0 || rgba.size() < width * height * 4) {
        return;
    }
    if (width != width_ || height != height_) {
        const std::size_t sampleFrames = result_.sampleFrames;
        *this = PictureChangeMeter();
        result_.sampleFrames = sampleFrames;
        width_ = width;
        height_ = height;
    }
    const std::size_t w = std::min(kSmallWidth, width);
    const std::size_t h = rows(w, width, height);

    // Every pixel counts. The rows under one row of the copy are added up first, a loop the compiler turns into vector
    // instructions, and only that sum is walked pixel by pixel. (A 16-bit sum holds 257 rows of 255.)
    small_.resize(w * h * 3);
    const std::size_t rowBytes = width * 4;
    for (std::size_t y = 0; y < h; ++y) {
        const std::size_t y0 = y * height / h;
        const std::size_t y1 = std::min((y + 1) * height / h, y0 + 257);
        rowSum_.assign(rowBytes, 0);
        for (std::size_t sy = y0; sy < y1; ++sy) {
            const std::uint8_t* row = rgba.data() + sy * rowBytes;
            std::uint16_t* sum = rowSum_.data();
            for (std::size_t i = 0; i < rowBytes; ++i) {
                sum[i] = static_cast<std::uint16_t>(sum[i] + row[i]);
            }
        }
        for (std::size_t x = 0; x < w; ++x) {
            const std::size_t x0 = x * width / w;
            const std::size_t x1 = (x + 1) * width / w;
            std::uint32_t r = 0;
            std::uint32_t g = 0;
            std::uint32_t b = 0;
            for (const std::uint16_t *p = rowSum_.data() + x0 * 4, *end = rowSum_.data() + x1 * 4; p != end; p += 4) {
                r += p[0];
                g += p[1];
                b += p[2];
            }
            const float scale = 1.0f / static_cast<float>((x1 - x0) * (y1 - y0));
            float* out = small_.data() + (y * w + x) * 3;
            out[0] = static_cast<float>(r) * scale;
            out[1] = static_cast<float>(g) * scale;
            out[2] = static_cast<float>(b) * scale;
        }
    }

    // The brightness of 16 blocks across, kept for every frame.
    LightGrid& grid = result_.grid;
    grid.across = std::min(kLightBlocksAcross, w);
    grid.down = std::min(rows(grid.across, width, height), h);
    for (std::size_t by = 0; by < grid.down; ++by) {
        for (std::size_t bx = 0; bx < grid.across; ++bx) {
            float sum = 0.0f;
            float n = 0.0f;
            for (std::size_t y = by * h / grid.down; y < (by + 1) * h / grid.down; ++y) {
                for (std::size_t x = bx * w / grid.across; x < (bx + 1) * w / grid.across; ++x) {
                    const float* p = small_.data() + (y * w + x) * 3;
                    sum += 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2];
                    n += 1.0f;
                }
            }
            grid.light.push_back(sum / std::max(n, 1.0f));
        }
    }

    // One frame against the last: the means of 32 blocks across.
    const std::size_t bw = std::min(kBlocksAcross, w);
    const std::size_t bh = std::min(rows(bw, width, height), h);
    blocks_.assign(bw * bh * 3, 0.0f);
    for (std::size_t by = 0; by < bh; ++by) {
        for (std::size_t bx = 0; bx < bw; ++bx) {
            float* out = blocks_.data() + (by * bw + bx) * 3;
            float n = 0.0f;
            for (std::size_t y = by * h / bh; y < (by + 1) * h / bh; ++y) {
                for (std::size_t x = bx * w / bw; x < (bx + 1) * w / bw; ++x) {
                    const float* p = small_.data() + (y * w + x) * 3;
                    out[0] += p[0];
                    out[1] += p[1];
                    out[2] += p[2];
                    n += 1.0f;
                }
            }
            for (int c = 0; c < 3; ++c) {
                out[c] /= std::max(n, 1.0f);
            }
        }
    }
    if (frames_ > 0) {
        std::size_t changed = 0;
        for (std::size_t i = 0; i < blocks_.size(); i += 3) {
            const float d = std::max({std::abs(blocks_[i] - lastBlocks_[i]), std::abs(blocks_[i + 1] - lastBlocks_[i + 1]),
                                      std::abs(blocks_[i + 2] - lastBlocks_[i + 2])});
            changed += d > kBlockStep ? 1 : 0;
        }
        result_.oneFrame.push_back(100.0f * static_cast<float>(changed) / static_cast<float>(bw * bh));
    }
    std::swap(blocks_, lastBlocks_);

    // Movement, a few times a second: what changed at a place beyond what changed around it.
    if (frames_ % result_.sampleFrames == 0) {
        difference_.resize(w * h);
        const bool first = frames_ == 0;
        lastLuma_.resize(w * h, 0.0f);
        for (std::size_t i = 0; i < w * h; ++i) {
            const float luma = 0.2126f * small_[i * 3] + 0.7152f * small_[i * 3 + 1] + 0.0722f * small_[i * 3 + 2];
            difference_[i] = luma - lastLuma_[i];
            lastLuma_[i] = luma;
        }
        if (!first) {
            integral_.assign((w + 1) * (h + 1), 0.0);
            for (std::size_t y = 0; y < h; ++y) {
                double sum = 0.0;
                for (std::size_t x = 0; x < w; ++x) {
                    sum += static_cast<double>(difference_[y * w + x]);
                    integral_[(y + 1) * (w + 1) + x + 1] = integral_[y * (w + 1) + x + 1] + sum;
                }
            }
            const std::size_t half = std::max<std::size_t>(1, kSurroundings * w / kSmallWidth / 2);
            std::size_t moved = 0;
            for (std::size_t y = 0; y < h; ++y) {
                const std::size_t y0 = y > half ? y - half : 0;
                const std::size_t y1 = std::min(h, y + half + 1);
                for (std::size_t x = 0; x < w; ++x) {
                    const std::size_t x0 = x > half ? x - half : 0;
                    const std::size_t x1 = std::min(w, x + half + 1);
                    const double around = (integral_[y1 * (w + 1) + x1] - integral_[y0 * (w + 1) + x1] -
                                           integral_[y1 * (w + 1) + x0] + integral_[y0 * (w + 1) + x0]) /
                                          static_cast<double>((y1 - y0) * (x1 - x0));
                    moved += std::abs(static_cast<double>(difference_[y * w + x]) - around) > kMovingStep ? 1 : 0;
                }
            }
            result_.moving.push_back(100.0f * static_cast<float>(moved) / static_cast<float>(w * h));
        }
    }
    ++frames_;
}

json pictureChangeJson(const PictureChange& change, double startSeconds, double fps) {
    if (change.oneFrame.empty() || !(fps > 0.0)) {
        return nullptr;
    }
    std::vector<float> sorted = change.oneFrame;
    std::sort(sorted.begin(), sorted.end());
    const double at = 0.99 * static_cast<double>(sorted.size() - 1);
    const auto lo = static_cast<std::size_t>(at);
    const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
    const double p99 = static_cast<double>(sorted[lo]) +
                       static_cast<double>(sorted[hi] - sorted[lo]) * (at - static_cast<double>(lo));

    std::vector<std::size_t> order(change.oneFrame.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return change.oneFrame[a] > change.oneFrame[b]; });
    json largest = json::array();
    for (std::size_t i = 0; i < std::min(kLargestPictureSteps, order.size()) && change.oneFrame[order[i]] > 0.0f; ++i) {
        largest.push_back(json{{"time", thousandth(startSeconds + static_cast<double>(order[i] + 1) / fps)},
                               {"share", tenth(static_cast<double>(change.oneFrame[order[i]]))}});
    }

    // Passages over the whole range, each the mean of the samples that end in it.
    const double length = static_cast<double>(change.oneFrame.size() + 1) / fps;
    const double passage = std::max(kPassageSeconds, std::ceil(length / kMostPassages));
    const std::size_t count = std::max<std::size_t>(1, static_cast<std::size_t>(std::floor(length / passage + 0.5 + 1e-9)));
    std::vector<double> sum(count, 0.0);
    std::vector<std::size_t> samples(count, 0);
    for (std::size_t i = 0; i < change.moving.size(); ++i) {
        const double t = static_cast<double>((i + 1) * change.sampleFrames) / fps;
        const std::size_t k = std::min(count - 1, static_cast<std::size_t>(t / passage + 1e-9));
        sum[k] += static_cast<double>(change.moving[i]);
        ++samples[k];
    }
    std::vector<std::size_t> ranked;
    for (std::size_t k = 0; k < count; ++k) {
        if (samples[k] > 0) {
            sum[k] /= static_cast<double>(samples[k]);
            ranked.push_back(k);
        }
    }
    std::stable_sort(ranked.begin(), ranked.end(), [&](std::size_t a, std::size_t b) { return sum[a] > sum[b]; });
    json passages = json::array();
    for (const std::size_t k : ranked) {
        const double end = k + 1 == count ? length : static_cast<double>(k + 1) * passage;
        passages.push_back(json{{"start", thousandth(startSeconds + static_cast<double>(k) * passage)},
                                {"end", thousandth(startSeconds + end)},
                                {"moving", tenth(sum[k])}});
    }
    return json{{"oneFrame", {{"p99", tenth(p99)}, {"max", tenth(static_cast<double>(sorted.back()))}, {"largest", std::move(largest)}}},
                {"passageSeconds", passage},
                {"passages", std::move(passages)}};
}

std::string pictureChangeLine(const json& pictureChange) {
    if (!pictureChange.is_object()) {
        return {};
    }
    const json& one = pictureChange.at("oneFrame");
    std::string line = fmt::format("one frame changes at most {:.1f}% of the picture", one.at("max").get<double>());
    if (!one.at("largest").empty()) {
        line += fmt::format(" (at {:.2f} s)", one.at("largest")[0].at("time").get<double>());
    }
    if (const json& p = pictureChange.at("passages"); p.size() > 1) {
        line += fmt::format("; most moves at {:.0f}-{:.0f} s ({:.1f}%), then {:.0f}-{:.0f} s ({:.1f}%)", p[0].at("start").get<double>(),
                            p[0].at("end").get<double>(), p[0].at("moving").get<double>(), p[1].at("start").get<double>(),
                            p[1].at("end").get<double>(), p[1].at("moving").get<double>());
    }
    return line;
}

} // namespace avgen::api
