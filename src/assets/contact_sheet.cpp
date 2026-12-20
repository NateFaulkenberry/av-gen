#include "assets/contact_sheet.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::assets {

namespace {

struct Rgba {
    float r = 0, g = 0, b = 0, a = 1;
};

float toByteSpace(float v) { return std::clamp(v, 0.0f, 1.0f); }

Rgba pixel(const scene::TextureData& t, std::uint32_t x, std::uint32_t y) {
    x = std::min(x, t.width - 1);
    y = std::min(y, t.height - 1);
    const std::size_t i = (static_cast<std::size_t>(y) * t.width + x) * t.bytesPerPixel();
    if (t.isHdr()) {
        const float* f = reinterpret_cast<const float*>(t.data.data() + i);
        return {toByteSpace(f[0]), toByteSpace(f[1]), toByteSpace(f[2]), 1.0f};
    }
    return {t.data[i] / 255.0f, t.data[i + 1] / 255.0f, t.data[i + 2] / 255.0f, 1.0f};
}

// Box-ish sample: the average of the source pixels one destination pixel covers (at most 4 x 4 taps).
Rgba sample(const scene::TextureData& t, float u0, float v0, float u1, float v1) {
    const int nx = std::clamp(static_cast<int>(std::ceil((u1 - u0) * static_cast<float>(t.width))), 1, 4);
    const int ny = std::clamp(static_cast<int>(std::ceil((v1 - v0) * static_cast<float>(t.height))), 1, 4);
    Rgba sum;
    sum.a = 1.0f;
    for (int j = 0; j < ny; ++j) {
        for (int i = 0; i < nx; ++i) {
            const float u = u0 + (u1 - u0) * (static_cast<float>(i) + 0.5f) / static_cast<float>(nx);
            const float v = v0 + (v1 - v0) * (static_cast<float>(j) + 0.5f) / static_cast<float>(ny);
            const Rgba p = pixel(t, static_cast<std::uint32_t>(u * static_cast<float>(t.width)),
                                 static_cast<std::uint32_t>(v * static_cast<float>(t.height)));
            sum.r += p.r;
            sum.g += p.g;
            sum.b += p.b;
        }
    }
    const float n = static_cast<float>(nx * ny);
    return {sum.r / n, sum.g / n, sum.b / n, 1.0f};
}

void put(scene::TextureData& out, std::uint32_t x, std::uint32_t y, const Rgba& c) {
    const std::size_t i = (static_cast<std::size_t>(y) * out.width + x) * 4;
    out.data[i] = static_cast<std::uint8_t>(std::lround(toByteSpace(c.r) * 255.0f));
    out.data[i + 1] = static_cast<std::uint8_t>(std::lround(toByteSpace(c.g) * 255.0f));
    out.data[i + 2] = static_cast<std::uint8_t>(std::lround(toByteSpace(c.b) * 255.0f));
    out.data[i + 3] = 255;
}

scene::TextureData blank(std::uint32_t w, std::uint32_t h, const Rgba& c) {
    scene::TextureData out;
    out.width = w;
    out.height = h;
    out.format = scene::TextureFormat::Rgba8Unorm;
    out.data.assign(static_cast<std::size_t>(w) * h * 4, 0);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            put(out, x, y, c);
        }
    }
    return out;
}

} // namespace

scene::TextureData contactSheet(const std::vector<const scene::TextureData*>& tiles, std::uint32_t cell,
                                std::uint32_t columns, std::uint32_t gap) {
    if (tiles.empty() || cell == 0 || columns == 0) {
        return {};
    }
    columns = std::min<std::uint32_t>(columns, static_cast<std::uint32_t>(tiles.size()));
    const std::uint32_t rows = (static_cast<std::uint32_t>(tiles.size()) + columns - 1) / columns;
    scene::TextureData out =
        blank(gap + columns * (cell + gap), gap + rows * (cell + gap), Rgba{0.07f, 0.07f, 0.08f, 1.0f});
    for (std::size_t k = 0; k < tiles.size(); ++k) {
        const scene::TextureData* t = tiles[k];
        if (t == nullptr || t->width == 0 || t->height == 0) {
            continue;
        }
        const std::uint32_t ox = gap + static_cast<std::uint32_t>(k % columns) * (cell + gap);
        const std::uint32_t oy = gap + static_cast<std::uint32_t>(k / columns) * (cell + gap);
        const float scale = std::min(static_cast<float>(cell) / static_cast<float>(t->width),
                                     static_cast<float>(cell) / static_cast<float>(t->height));
        const std::uint32_t w = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(t->width * scale)));
        const std::uint32_t h = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(t->height * scale)));
        const std::uint32_t px = ox + (cell - std::min(w, cell)) / 2;
        const std::uint32_t py = oy + (cell - std::min(h, cell)) / 2;
        for (std::uint32_t y = 0; y < std::min(h, cell); ++y) {
            for (std::uint32_t x = 0; x < std::min(w, cell); ++x) {
                const float u0 = static_cast<float>(x) / static_cast<float>(w);
                const float u1 = static_cast<float>(x + 1) / static_cast<float>(w);
                const float v0 = static_cast<float>(y) / static_cast<float>(h);
                const float v1 = static_cast<float>(y + 1) / static_cast<float>(h);
                put(out, px + x, py + y, sample(*t, u0, v0, u1, v1));
            }
        }
    }
    return out;
}

scene::TextureData litPlane(const scene::TextureData& baseColor, const scene::TextureData* normal, std::uint32_t cell) {
    scene::TextureData out = blank(cell, cell, Rgba{0.07f, 0.07f, 0.08f, 1.0f});
    if (baseColor.width == 0 || baseColor.height == 0 || cell == 0) {
        return out;
    }
    // The light comes from the upper left, 45 degrees above the surface.
    const float lx = -0.5f, ly = 0.5f, lz = 0.7071f;
    for (std::uint32_t y = 0; y < cell; ++y) {
        for (std::uint32_t x = 0; x < cell; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(cell);
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(cell);
            const Rgba c = sample(baseColor, u, v, u, v);
            float nx = 0, ny = 0, nz = 1;
            if (normal != nullptr && normal->width > 0 && normal->height > 0) {
                const Rgba n = sample(*normal, u, v, u, v);
                nx = n.r * 2.0f - 1.0f;
                ny = n.g * 2.0f - 1.0f; // OpenGL: green up
                nz = n.b * 2.0f - 1.0f;
                const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 1e-4f) {
                    nx /= len;
                    ny /= len;
                    nz /= len;
                } else {
                    nx = ny = 0;
                    nz = 1;
                }
            }
            const float lit = 0.22f + 0.95f * std::max(0.0f, nx * lx + ny * ly + nz * lz);
            put(out, x, y, Rgba{c.r * lit, c.g * lit, c.b * lit, 1.0f});
        }
    }
    return out;
}

} // namespace avgen::assets
