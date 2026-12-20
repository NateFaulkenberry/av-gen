#include "core/image_mips.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace avgen::image {

namespace {

float srgbToLinearExact(std::uint8_t v) {
    const float c = static_cast<float>(v) / 255.0f;
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

// ---- the mip chain's `std::pow` bill (the interactive-performance pass, §4/§29) ------------------
//
// Opening `examples/world/glowmere-valley-2-multicam.json` spends **2.1 seconds uploading 58
// textures** -- 37 ms each -- out of a 3.2 second project load. That is the single largest
// component of the load waterfall and it is not the GPU: `uploadTexture` builds the whole mip
// chain on the CPU, one level at a time, and a box filter over an sRGB image decodes every source
// texel and re-encodes every destination texel. On a 512x512 image that is about 1.3 million
// `std::pow` calls per texture.
//
// The decode side of that is free, and exactly free. Its input is a `std::uint8_t`, so there are
// **256 possible answers**, and a table of them is not an approximation of `srgbToLinearExact` --
// it is its complete output. Three quarters of the calls disappear and not one bit of any mip
// level changes. `tests/rendering/test_texture_upload.cpp` asserts the equality for all 256 inputs, which is the
// only thing that could go wrong here and is checkable exhaustively.
//
// The encode side keeps its `std::pow`. Its input is a float with no small domain to tabulate, and
// an interpolated table there *would* be an approximation -- a different mip chain for a saving a
// quarter the size. §50: an optimisation that changes the image has to be argued for, and this one
// does not need to be.
const std::array<float, 256>& srgbToLinearTable() {
    static const std::array<float, 256> table = [] {
        std::array<float, 256> t{};
        for (std::size_t i = 0; i < t.size(); ++i) {
            t[i] = srgbToLinearExact(static_cast<std::uint8_t>(i));
        }
        return t;
    }();
    return table;
}

} // namespace

float srgbToLinear8(std::uint8_t value) { return srgbToLinearTable()[value]; }

std::uint8_t linearToSrgb8(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(std::lround(s * 255.0f));
}

std::vector<std::uint8_t> downsampleRgba8(const std::vector<std::uint8_t>& src, std::uint32_t w, std::uint32_t h,
                                          std::uint32_t dw, std::uint32_t dh, bool srgb) {
    std::vector<std::uint8_t> dst(static_cast<std::size_t>(dw) * dh * 4);
    for (std::uint32_t y = 0; y < dh; ++y) {
        for (std::uint32_t x = 0; x < dw; ++x) {
            float acc[4] = {0, 0, 0, 0};
            int n = 0;
            for (std::uint32_t sy = y * 2; sy < std::min(y * 2 + 2, h); ++sy) {
                for (std::uint32_t sx = x * 2; sx < std::min(x * 2 + 2, w); ++sx) {
                    const std::uint8_t* p = src.data() + (static_cast<std::size_t>(sy) * w + sx) * 4;
                    for (int c = 0; c < 3; ++c) {
                        acc[c] += srgb ? srgbToLinear8(p[c]) : static_cast<float>(p[c]) / 255.0f;
                    }
                    acc[3] += static_cast<float>(p[3]) / 255.0f;
                    ++n;
                }
            }
            std::uint8_t* q = dst.data() + (static_cast<std::size_t>(y) * dw + x) * 4;
            const float inv = 1.0f / static_cast<float>(std::max(n, 1));
            for (int c = 0; c < 3; ++c) {
                q[c] = srgb ? linearToSrgb8(acc[c] * inv)
                            : static_cast<std::uint8_t>(std::lround(std::clamp(acc[c] * inv, 0.0f, 1.0f) * 255.0f));
            }
            q[3] = static_cast<std::uint8_t>(std::lround(std::clamp(acc[3] * inv, 0.0f, 1.0f) * 255.0f));
        }
    }
    return dst;
}

std::vector<std::vector<std::uint8_t>> mipChainRgba8(const std::vector<std::uint8_t>& level0, std::uint32_t width,
                                                     std::uint32_t height, bool srgb) {
    std::vector<std::vector<std::uint8_t>> out;
    const std::vector<std::uint8_t>* prev = &level0;
    std::uint32_t w = width;
    std::uint32_t h = height;
    while (w > 1 || h > 1) {
        const std::uint32_t dw = std::max(1u, w / 2);
        const std::uint32_t dh = std::max(1u, h / 2);
        out.push_back(downsampleRgba8(*prev, w, h, dw, dh, srgb));
        prev = &out.back();
        w = dw;
        h = dh;
    }
    return out;
}

} // namespace avgen::image
