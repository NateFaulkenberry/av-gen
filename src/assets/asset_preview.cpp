#include "assets/asset_preview.hpp"

#include "assets/image.hpp"
#include "core/hash.hpp"

#include <fmt/format.h>
#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <vector>

namespace avgen::assets {

namespace fs = std::filesystem;

namespace {

bool isCancelled(const InspectControl& c) { return c.cancelled && c.cancelled(); }

struct Fit {
    std::uint32_t w;
    std::uint32_t h;
};

Fit fitWithin(std::uint32_t sw, std::uint32_t sh, std::uint32_t bw, std::uint32_t bh) {
    if (sw == 0 || sh == 0) return {1, 1};
    const double s = std::min({static_cast<double>(bw) / sw, static_cast<double>(bh) / sh, 1.0});
    return {std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(sw * s))),
            std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(sh * s)))};
}

std::uint8_t toByte(float v) { return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); }
float linearToSrgb(float v) {
    v = std::clamp(v, 0.0f, 1.0f);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

// Box-filter downscale of an RGBA8 or RGBA32F texture into `fit`; float values are tone-mapped (Reinhard on a
// scene-linear mean, then sRGB). Rows are checked against the cancel flag.
bool downscale(const scene::TextureData& tex, Fit fit, std::vector<std::uint8_t>& out, const InspectControl& control) {
    out.assign(static_cast<std::size_t>(fit.w) * fit.h * 4, 255);
    const bool hdr = tex.isHdr();
    for (std::uint32_t y = 0; y < fit.h; ++y) {
        if (isCancelled(control)) return false;
        const std::uint32_t y0 = static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) * tex.height / fit.h);
        const std::uint32_t y1 = std::max(y0 + 1, static_cast<std::uint32_t>(static_cast<std::uint64_t>(y + 1) * tex.height / fit.h));
        for (std::uint32_t x = 0; x < fit.w; ++x) {
            const std::uint32_t x0 = static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) * tex.width / fit.w);
            const std::uint32_t x1 = std::max(x0 + 1, static_cast<std::uint32_t>(static_cast<std::uint64_t>(x + 1) * tex.width / fit.w));
            double sum[4] = {0, 0, 0, 0};
            std::uint32_t n = 0;
            for (std::uint32_t sy = y0; sy < std::min(y1, tex.height); ++sy) {
                for (std::uint32_t sx = x0; sx < std::min(x1, tex.width); ++sx) {
                    const std::size_t i = (static_cast<std::size_t>(sy) * tex.width + sx) * 4;
                    for (int c = 0; c < 4; ++c) {
                        if (hdr) {
                            float f;
                            std::memcpy(&f, tex.data.data() + (i + static_cast<std::size_t>(c)) * sizeof(float), sizeof f);
                            sum[c] += std::isfinite(f) ? static_cast<double>(f) : 0.0;
                        } else {
                            sum[c] += tex.data[i + static_cast<std::size_t>(c)] / 255.0;
                        }
                    }
                    ++n;
                }
            }
            if (n == 0) continue;
            std::uint8_t* px = out.data() + (static_cast<std::size_t>(y) * fit.w + x) * 4;
            for (int c = 0; c < 3; ++c) {
                float v = static_cast<float>(sum[c] / n);
                if (hdr) {
                    v = linearToSrgb(v / (1.0f + std::max(v, 0.0f)) * 1.6f);
                }
                px[c] = toByte(v);
            }
            px[3] = hdr ? 255 : toByte(static_cast<float>(sum[3] / n));
        }
    }
    return true;
}

// A software raster of the loaded model: orthographic three-quarter view, z-buffer, flat Lambert, base colour.
bool rasterModel(const SceneAsset& asset, Fit fit, std::vector<std::uint8_t>& out, const InspectControl& control) {
    struct Tri {
        glm::vec3 a, b, c;
        glm::vec3 color;
    };
    std::vector<Tri> tris;
    glm::vec3 lo(std::numeric_limits<float>::max());
    glm::vec3 hi(std::numeric_limits<float>::lowest());
    for (const scene::Entity& e : asset.scene.entities) {
        if (isCancelled(control)) return false;
        if (e.mesh == scene::kInvalidMesh || e.mesh >= asset.scene.meshes.size() || !e.visible) continue;
        const scene::MeshData& mesh = asset.scene.meshes[e.mesh];
        const glm::mat4 m = e.transform.matrix();
        const glm::vec3 color = e.material.baseColor;
        for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
            const auto v = [&](std::size_t k) {
                const std::uint32_t idx = mesh.indices[i + k];
                return idx < mesh.vertices.size() ? glm::vec3(m * glm::vec4(mesh.vertices[idx].position, 1.0f)) : glm::vec3(0.0f);
            };
            Tri t{v(0), v(1), v(2), color};
            for (const glm::vec3& p : {t.a, t.b, t.c}) {
                lo = glm::min(lo, p);
                hi = glm::max(hi, p);
            }
            tris.push_back(t);
        }
    }
    out.assign(static_cast<std::size_t>(fit.w) * fit.h * 4, 255);
    // Background: a quiet vertical gradient, opaque.
    for (std::uint32_t y = 0; y < fit.h; ++y) {
        const std::uint8_t g = static_cast<std::uint8_t>(34 + 22 * y / std::max<std::uint32_t>(fit.h, 1));
        for (std::uint32_t x = 0; x < fit.w; ++x) {
            std::uint8_t* px = out.data() + (static_cast<std::size_t>(y) * fit.w + x) * 4;
            px[0] = px[1] = px[2] = g;
        }
    }
    if (tris.empty()) return true;
    const glm::vec3 centre = (lo + hi) * 0.5f;
    const float radius = std::max(glm::length(hi - lo) * 0.5f, 1e-4f);
    const glm::vec3 forward = glm::normalize(glm::vec3(-1.0f, -0.7f, -1.0f)); // looking down at the model
    const glm::vec3 right = glm::normalize(glm::cross(forward, glm::vec3(0, 1, 0)));
    const glm::vec3 up = glm::cross(right, forward);
    const float half = static_cast<float>(std::min(fit.w, fit.h)) * 0.5f * 0.92f;
    const float scale = half / radius;
    const auto project = [&](const glm::vec3& p) {
        const glm::vec3 d = p - centre;
        return glm::vec3(fit.w * 0.5f + glm::dot(d, right) * scale, fit.h * 0.5f - glm::dot(d, up) * scale,
                         glm::dot(d, forward)); // z: larger = farther
    };
    std::vector<float> depth(static_cast<std::size_t>(fit.w) * fit.h, std::numeric_limits<float>::max());
    const glm::vec3 lightDir = glm::normalize(glm::vec3(0.5f, 1.0f, 0.35f));
    std::size_t count = 0;
    for (const Tri& t : tris) {
        if ((++count & 0x3FFFu) == 0 && isCancelled(control)) return false;
        glm::vec3 n = glm::cross(t.b - t.a, t.c - t.a);
        const float len = glm::length(n);
        if (len < 1e-12f) continue;
        n /= len;
        if (glm::dot(n, forward) > 0.0f) n = -n; // two-sided: face the camera
        const float lambert = 0.25f + 0.75f * std::max(glm::dot(n, lightDir), 0.0f);
        const glm::vec3 shade = glm::vec3(linearToSrgb(t.color.r * lambert), linearToSrgb(t.color.g * lambert),
                                          linearToSrgb(t.color.b * lambert));
        const glm::vec3 pa = project(t.a);
        const glm::vec3 pb = project(t.b);
        const glm::vec3 pc = project(t.c);
        const int minX = std::max(0, static_cast<int>(std::floor(std::min({pa.x, pb.x, pc.x}))));
        const int maxX = std::min(static_cast<int>(fit.w) - 1, static_cast<int>(std::ceil(std::max({pa.x, pb.x, pc.x}))));
        const int minY = std::max(0, static_cast<int>(std::floor(std::min({pa.y, pb.y, pc.y}))));
        const int maxY = std::min(static_cast<int>(fit.h) - 1, static_cast<int>(std::ceil(std::max({pa.y, pb.y, pc.y}))));
        const float area = (pb.x - pa.x) * (pc.y - pa.y) - (pb.y - pa.y) * (pc.x - pa.x);
        if (std::fabs(area) < 1e-9f) continue;
        for (int y = minY; y <= maxY; ++y) {
            for (int x = minX; x <= maxX; ++x) {
                const float px = static_cast<float>(x) + 0.5f;
                const float py = static_cast<float>(y) + 0.5f;
                const float w0 = ((pb.x - px) * (pc.y - py) - (pb.y - py) * (pc.x - px)) / area;
                const float w1 = ((pc.x - px) * (pa.y - py) - (pc.y - py) * (pa.x - px)) / area;
                const float w2 = 1.0f - w0 - w1;
                if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                const float z = w0 * pa.z + w1 * pb.z + w2 * pc.z;
                float& d = depth[static_cast<std::size_t>(y) * fit.w + static_cast<std::size_t>(x)];
                if (z >= d) continue;
                d = z;
                std::uint8_t* o = out.data() + (static_cast<std::size_t>(y) * fit.w + static_cast<std::size_t>(x)) * 4;
                o[0] = toByte(shade.r);
                o[1] = toByte(shade.g);
                o[2] = toByte(shade.b);
            }
        }
    }
    return true;
}

} // namespace

fs::path previewCachePath(const fs::path& cacheDir, const std::string& sha, std::uint32_t w, std::uint32_t h) {
    return cacheDir / fmt::format("{}-thumb-{}x{}-v{}.png", sha, w, h, kPreviewVersion);
}

fs::path findCachedPreview(const fs::path& cacheDir, const std::string& sha, std::uint32_t w, std::uint32_t h) {
    if (sha.empty() || cacheDir.empty()) return {};
    const fs::path p = previewCachePath(cacheDir, sha, w, h);
    std::error_code ec;
    return fs::is_regular_file(p, ec) ? p : fs::path{};
}

PreviewOutcome makePreview(const PreviewRequest& request, const InspectControl& control) {
    PreviewOutcome out;
    if (request.type != "model" && request.type != "environment" && request.type != "texture") {
        out.error = fmt::format("asset.preview draws models, textures and environments, not '{}'", request.type);
        return out;
    }
    const std::uint32_t bw = std::clamp<std::uint32_t>(request.width, 16, 1024);
    const std::uint32_t bh = std::clamp<std::uint32_t>(request.height, 16, 1024);
    out.sourceSha256 = request.sha256;
    if (out.sourceSha256.empty()) {
        if (control.progress) control.progress(0.05, "hashing the file");
        auto sha = sha256File(request.file);
        if (!sha) {
            out.error = sha.error().message;
            return out;
        }
        out.sourceSha256 = *sha;
    }
    if (isCancelled(control)) {
        out.cancelled = true;
        return out;
    }
    out.path = previewCachePath(request.cacheDir, out.sourceSha256, bw, bh);
    std::error_code ec;
    if (fs::is_regular_file(out.path, ec)) {
        out.cached = true;
        out.bytes = fs::file_size(out.path, ec);
        if (auto sha = sha256File(out.path)) out.sha256 = *sha;
        // The dimensions are in the PNG header (IHDR at bytes 16..24).
        std::ifstream in(out.path, std::ios::binary);
        unsigned char h[24] = {};
        in.read(reinterpret_cast<char*>(h), sizeof h);
        out.width = (h[16] << 24) | (h[17] << 16) | (h[18] << 8) | h[19];
        out.height = (h[20] << 24) | (h[21] << 16) | (h[22] << 8) | h[23];
        out.method = "cache";
        if (control.progress) control.progress(1.0, "cached");
        return out;
    }

    std::vector<std::uint8_t> rgba;
    Fit fit{bw, bh};
    if (request.type == "model") {
        if (control.progress) control.progress(0.2, "loading the model");
        AssetRegistry registry(request.anchor);
        auto loaded = registry.loadScene(request.file);
        if (!loaded) {
            out.error = loaded.error().message;
            return out;
        }
        if (isCancelled(control)) {
            out.cancelled = true;
            return out;
        }
        if (control.progress) control.progress(0.6, "drawing");
        // A square box: the model is drawn into the whole of it, framed on its bounds.
        fit = {std::min(bw, bh), std::min(bw, bh)};
        if (!rasterModel(**loaded, fit, rgba, control)) {
            out.cancelled = true;
            return out;
        }
        out.method = "software raster";
    } else {
        if (control.progress) control.progress(0.2, "decoding the image");
        auto tex = loadImage(request.file, true);
        if (!tex) {
            out.error = tex.error().message;
            return out;
        }
        fit = fitWithin(tex->width, tex->height, bw, bh);
        if (control.progress) control.progress(0.6, "downscaling");
        if (!downscale(*tex, fit, rgba, control)) {
            out.cancelled = true;
            return out;
        }
        out.method = tex->isHdr() ? "tonemapped downscale" : "downscale";
    }
    fs::create_directories(request.cacheDir, ec);
    if (auto w = writePng(out.path, fit.w, fit.h, rgba); !w) {
        out.error = w.error().message;
        return out;
    }
    out.width = fit.w;
    out.height = fit.h;
    out.bytes = fs::file_size(out.path, ec);
    if (auto sha = sha256File(out.path)) out.sha256 = *sha;
    if (control.progress) control.progress(1.0, "done");
    return out;
}

} // namespace avgen::assets
