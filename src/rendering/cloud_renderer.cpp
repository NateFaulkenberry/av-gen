#include "rendering/cloud_renderer.hpp"
#include "gpu/frame_input_hash.hpp"

#include "core/log.hpp"
#include <fmt/format.h>
#include "gpu/context.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/work_slicer.hpp"
#include "gpu/resource_stats.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/render_quality.hpp"
#include "scene/scene.hpp"

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace avgen::rendering {

namespace {

// Mirrors `CloudUniforms` in shaders/clouds.wgsl and shaders/clouds_resolve.wgsl.
struct CloudUniformGpu {
    glm::vec4 light;         // xyz toward the key, w = intensity
    glm::vec4 lightColor;    // rgb, w = anisotropy
    glm::vec4 ambientTop;    // rgb, w = extinction per metre (density folded in)
    glm::vec4 ambientBottom; // rgb, w = powder
    glm::vec4 warm;          // xyz toward the warm glow, w = warm height (m)
    glm::vec4 warmColor;     // rgb, w = noise amount
    glm::vec4 haze;          // rgb, w = haze distance (m)
    glm::vec4 march;         // x = steps, y = light steps, z = light distance (m), w = noise scale
    glm::vec4 march2;        // x = min step (m), y = step growth, z = max distance (m), w = detail scale
    glm::vec4 sea;           // x = base, y = top (swell applied), z = coverage, w = coverage scale
    glm::vec4 sea2;          // x = sea density, y = 1 when the sea is on, z = detail amount, w = swell
    glm::vec4 sea3;          // ADR-2101: x = relief (m), y = 1 / reliefScale, z = billow (m), w = the mean top
    glm::vec4 sea4;          // break 0: centre x, z, radius, elongation
    glm::vec4 sea5;          // break 1
    glm::vec4 sea6;          // x = yaw 0, y = yaw 1, z = break count, w = far fade start (m; 0 = none)
    glm::vec4 boxMin;        // xyz = the lobes' bounds, w = lobe count
    glm::vec4 boxMax;        // xyz, w = glow count
    glm::vec4 grid;          // x, y = origin (xz), z = cell size, w = cells along x
    glm::vec4 grid2;         // x = cells along z, y = seed, z = glow gain, w = glow occlusion
    glm::vec4 drift;         // xyz = the noise's offset (m), w = seconds
    glm::vec4 frameInfo;     // x = jitter (0..1), y = history weight (0 = none), zw = march target size
    glm::mat4 prevViewProj;  // the view-projection the history was drawn with
    std::array<glm::vec4, 2 * scene::kMaxCloudGlows> glows; // per glow: (position, radius), (colour * intensity, 0)
    // ADR-2102: per beam arm (origin, length), (direction, tan of the half angle), (colour * intensity, lamp radius)
    std::array<glm::vec4, 3 * scene::kMaxCloudBeamArms> beams;
    glm::vec4 beamInfo;      // x = arm count, y = air gain, z = cloud gain, w = 1 when the halo is on
    glm::vec4 halo;          // xyz toward the body, w = the inner glow's e-folding angle (radians)
    glm::vec4 haloColor;     // rgb * intensity
    // ADR-2104: x = glow breakup, y = glow shadow, z = breakup scale (cycles per metre), w = shadow tap distance (m)
    glm::vec4 glowShape;
    // ADR-2104: the far lobe set's grid: (origin x, origin z, cell size, cells along x), (cells along z, its lowest
    // lobe bottom, its highest top, 1 when there is a far set), and the hero grid's own height range (x, y)
    glm::vec4 farGrid;
    glm::vec4 farGrid2;
    glm::vec4 heroSpan;
    // ADR-2106: (strength, coarse wavelength m, fine detail, curl m), (octaves, light spacing, multiple scattering,
    // base flattening)
    glm::vec4 erosion;
    glm::vec4 erosion2;
    glm::vec4 erosion3; // ADR-2115: x = the eroded edge's width factor, y = the detail share's floor
    // ADR-2112: each formation's offset at this second (xyz, metres)
    std::array<glm::vec4, scene::kMaxCloudBobs> bobs;
    // ADR-2113: the wisps: (on, base, top, density), (scale, coverage, tatter, stretch), (drift offset xyz m, wake
    // count), (wake radius, strength, swirl, height), (zone count, 0, 0, 0)
    glm::vec4 wisp0;
    glm::vec4 wisp1;
    glm::vec4 wisp2;
    glm::vec4 wisp3;
    glm::vec4 wisp4;
    std::array<glm::vec4, scene::kMaxCloudWakes> wakes;      // position, 0
    std::array<glm::vec4, scene::kMaxCloudWakes> wakeVel;    // velocity m/s, 0
    // per zone: (centre x, floor, centre z at this second, bounding radius), (radius a, radius b, yaw, density),
    // (below, above, 0, 0)
    std::array<glm::vec4, 3 * scene::kMaxCloudWispZones> zones;
    // ADR-2119: the churn: (amount, clock period s, boil m/s, the curl field's writhe offset m), the two clocks'
    // (phase a, phase b, cycle a, cycle b), (edge air, mist sheet count, 0, 0)
    glm::vec4 churn0;
    glm::vec4 churn1;
    glm::vec4 churn2;
    // ADR-2119: per mist sheet: (centre x, z, radius (0 = unbounded), density), (base, top, scale m, coverage),
    // (drift offset xyz m, stretch)
    std::array<glm::vec4, 3 * scene::kMaxCloudWispLayers> layers;
    // ADR-2120: the vortex: (centre x, z, radius, on), (eye, elongation, yaw, depth with the pulse), (spin rad/s,
    // twist rad/m, shelves, pitch), (arms, arm depth, glow height m, eye with the pulse), (glow colour * intensity,
    // the arms' turning phase rad)
    glm::vec4 vx0;
    glm::vec4 vx1;
    glm::vec4 vx2;
    glm::vec4 vx3;
    glm::vec4 vx4;
    glm::vec4 vx5; // the column: height above the mean top (m), density, band phase per metre (rad); the wind (rad)
};
static_assert(sizeof(CloudUniformGpu) == (21 + 4 + 2 * scene::kMaxCloudGlows + 3 * scene::kMaxCloudBeamArms + 10 +
                                          scene::kMaxCloudBobs + 5 + 2 * scene::kMaxCloudWakes +
                                          3 * scene::kMaxCloudWispZones + 3 + 3 * scene::kMaxCloudWispLayers + 6) *
                                             16);

struct LobeGpu {
    glm::vec4 centreRadius;
    glm::vec4 scaleDensity;
    glm::vec4 soft;
};

std::uint64_t mixKey(std::uint64_t h, float v) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, 4);
    return (h ^ (bits + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2))) * 1099511628211ull;
}

// ---- the noise volume ----------------------------------------------------------------------------------------------

std::uint32_t pcg(std::uint32_t v) {
    std::uint32_t state = v * 747796405u + 2891336453u;
    std::uint32_t word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

std::uint32_t hash3(int x, int y, int z, std::uint32_t seed) {
    return pcg(static_cast<std::uint32_t>(x) * 73856093u ^ pcg(static_cast<std::uint32_t>(y) * 19349663u ^
                                                               pcg(static_cast<std::uint32_t>(z) * 83492791u ^ seed)));
}

float unit(std::uint32_t h) { return static_cast<float>(h & 0xFFFFFFu) / 16777216.0f; }

int wrap(int v, int period) { return ((v % period) + period) % period; }

// Gradient noise, tiling with `period` cells over [0, 1)^3. Returns about -1..1.
float perlin(glm::vec3 p, int period, std::uint32_t seed) {
    const glm::vec3 q = p * static_cast<float>(period);
    const glm::ivec3 i = glm::ivec3(glm::floor(q));
    const glm::vec3 f = q - glm::floor(q);
    const glm::vec3 u = f * f * f * (f * (f * 6.0f - 15.0f) + 10.0f);
    float corner[8];
    for (int c = 0; c < 8; ++c) {
        const glm::ivec3 o(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        const glm::ivec3 g = i + o;
        const std::uint32_t h = hash3(wrap(g.x, period), wrap(g.y, period), wrap(g.z, period), seed);
        // one of twelve edge directions
        static constexpr float dirs[12][3] = {{1, 1, 0},  {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0}, {1, 0, 1},  {-1, 0, 1},
                                              {1, 0, -1}, {-1, 0, -1}, {0, 1, 1}, {0, -1, 1},  {0, 1, -1}, {0, -1, -1}};
        const float* d = dirs[h % 12u];
        const glm::vec3 r = f - glm::vec3(o);
        corner[c] = d[0] * r.x + d[1] * r.y + d[2] * r.z;
    }
    const float x00 = corner[0] + u.x * (corner[1] - corner[0]);
    const float x10 = corner[2] + u.x * (corner[3] - corner[2]);
    const float x01 = corner[4] + u.x * (corner[5] - corner[4]);
    const float x11 = corner[6] + u.x * (corner[7] - corner[6]);
    const float y0 = x00 + u.y * (x10 - x00);
    const float y1 = x01 + u.y * (x11 - x01);
    return y0 + u.z * (y1 - y0);
}

// Inverted cellular noise, tiling with `period` cells: 1 at a feature point, 0 a cell away.
float worley(glm::vec3 p, int period, std::uint32_t seed) {
    const glm::vec3 q = p * static_cast<float>(period);
    const glm::ivec3 i = glm::ivec3(glm::floor(q));
    const glm::vec3 f = q - glm::floor(q);
    float best = 1e9f;
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                const glm::ivec3 c = i + glm::ivec3(dx, dy, dz);
                const std::uint32_t h = hash3(wrap(c.x, period), wrap(c.y, period), wrap(c.z, period), seed);
                const glm::vec3 feature(unit(h), unit(pcg(h)), unit(pcg(h + 1u)));
                const glm::vec3 d = glm::vec3(dx, dy, dz) + feature - f;
                best = std::min(best, glm::dot(d, d));
            }
        }
    }
    return 1.0f - std::clamp(std::sqrt(best), 0.0f, 1.0f);
}

std::vector<std::uint8_t> buildNoise() {
    constexpr int N = static_cast<int>(kCloudNoiseSize);
    std::vector<std::uint8_t> out(static_cast<std::size_t>(N) * N * N * 4);
    const auto byte = [](float v) { return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    for (int z = 0; z < N; ++z) {
        for (int y = 0; y < N; ++y) {
            for (int x = 0; x < N; ++x) {
                const glm::vec3 p = (glm::vec3(x, y, z) + 0.5f) / static_cast<float>(N);
                const float pf = 0.5f + 0.5f * (0.57f * perlin(p, 4, 11u) + 0.29f * perlin(p, 8, 12u) +
                                                0.14f * perlin(p, 16, 13u));
                const float w1 = 0.625f * worley(p, 4, 21u) + 0.25f * worley(p, 8, 22u) + 0.125f * worley(p, 16, 23u);
                const float w2 = 0.625f * worley(p, 8, 31u) + 0.25f * worley(p, 16, 32u) + 0.125f * worley(p, 32, 33u);
                // Perlin-Worley: the gradient noise dilated by the cells, so it billows rather than streaks
                const float lo = w1 - 1.0f;
                const float pw = std::clamp((pf - lo) / (1.0f - lo), 0.0f, 1.0f);
                const float pf2 = 0.5f + 0.5f * (0.6f * perlin(p, 4, 41u) + 0.4f * perlin(p, 8, 42u));
                std::uint8_t* t = out.data() + ((static_cast<std::size_t>(z) * N + y) * N + x) * 4;
                t[0] = byte(pw);
                t[1] = byte(w1 / 0.875f);
                t[2] = byte(w2 / 0.875f);
                t[3] = byte(pf2);
            }
        }
    }
    return out;
}

wgpu::BindGroupLayoutEntry uniformEntry(std::uint32_t binding) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = binding;
    e.visibility = wgpu::ShaderStage::Fragment | wgpu::ShaderStage::Vertex;
    e.buffer.type = wgpu::BufferBindingType::Uniform;
    return e;
}

wgpu::BindGroupLayoutEntry textureEntry(std::uint32_t binding, wgpu::TextureSampleType type,
                                        wgpu::TextureViewDimension dim = wgpu::TextureViewDimension::e2D) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = binding;
    e.visibility = wgpu::ShaderStage::Fragment;
    e.texture.sampleType = type;
    e.texture.viewDimension = dim;
    return e;
}

wgpu::BindGroupLayoutEntry samplerEntry(std::uint32_t binding) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = binding;
    e.visibility = wgpu::ShaderStage::Fragment;
    e.sampler.type = wgpu::SamplerBindingType::Filtering;
    return e;
}

wgpu::BindGroupLayoutEntry storageEntry(std::uint32_t binding) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = binding;
    e.visibility = wgpu::ShaderStage::Fragment;
    e.buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
    return e;
}

wgpu::BindGroupLayout makeLayout(const wgpu::Device& device, const char* label,
                                 const std::vector<wgpu::BindGroupLayoutEntry>& entries) {
    wgpu::BindGroupLayoutDescriptor d{};
    d.label = label;
    d.entryCount = entries.size();
    d.entries = entries.data();
    return device.CreateBindGroupLayout(&d);
}

} // namespace

const std::vector<std::uint8_t>& cloudNoiseVolume() {
    static const std::vector<std::uint8_t> volume = buildNoise();
    return volume;
}

glm::vec2 cloudFrameJitter(std::uint32_t frameNonce) {
    // ADR-2111: the nonce counts 1/240 s ticks, so it steps by 8 a frame at 30 fps, 4 at 60, 10 at 24. A golden-ratio
    // step per TICK (ADR-2100) became fract(8 x 0.618) = -0.056 a frame at 30 fps -- a slow ramp, not a spread -- and
    // the light taps' 2x of it a ramp that wrapped every 8.97 frames: every cloud's self-shadow crept and snapped back
    // three times a second (the Neon Dreams "pops", owner msg 73). The steps per tick here are chosen so the step
    // per FRAME is a good low-discrepancy step at the common rates: x = (phi^-1 + 2) / 8 per tick gives 0.618 a frame
    // at 30 fps, 0.309 at 60, 0.273 at 24; y = (0.5698 + 3) / 8 (R2's second constant) gives 0.570, 0.785, 0.462.
    const double n = static_cast<double>(frameNonce);
    return {static_cast<float>(std::fmod(n * (2.6180339887 / 8.0), 1.0)),
            static_cast<float>(std::fmod(n * (3.5698402910 / 8.0) + 0.37, 1.0))};
}

namespace {

CloudLobeBins binCloudLobesOnce(const std::vector<scene::CloudLobe>& lobes, const std::vector<glm::vec3>& bobReach,
                                std::uint32_t maxCellsPerSide, float grow) {
    CloudLobeBins bins;
    if (lobes.empty()) {
        return bins;
    }
    // ADR-2112: a lobe that rides a formation is binned over everywhere the formation can take it
    const auto reachOf = [&](const scene::CloudLobe& l) {
        return l.bobIndex >= 0 && static_cast<std::size_t>(l.bobIndex) < bobReach.size()
                   ? bobReach[static_cast<std::size_t>(l.bobIndex)]
                   : glm::vec3(0.0f);
    };
    // ADR-2123: the mist's halo reaches `grow` of the radius; bounds and columns are the halo's
    const auto yBottom = [&](const scene::CloudLobe& l) { return l.centre.y - grow * l.radius * l.scale.y - reachOf(l).y; };
    const auto yTop = [&](const scene::CloudLobe& l) { return l.centre.y + grow * l.radius * l.scale.y + reachOf(l).y; };
    glm::vec2 lo(1e30f), hi(-1e30f);
    bins.yLo = 1e30f;
    bins.yHi = -1e30f;
    for (const scene::CloudLobe& l : lobes) {
        bins.yLo = std::min(bins.yLo, yBottom(l));
        bins.yHi = std::max(bins.yHi, yTop(l));
    }
    std::vector<float> extents;
    std::vector<float> outer; // ADR-2123: the halo's extent (== extents without mist)
    extents.reserve(lobes.size());
    outer.reserve(lobes.size());
    for (const scene::CloudLobe& l : lobes) {
        const glm::vec3 r = reachOf(l);
        const float e = l.radius * std::max(l.scale.x, l.scale.z) + std::max(r.x, r.z);
        extents.push_back(e);
        outer.push_back(e + (grow - 1.0f) * l.radius * std::max(l.scale.x, l.scale.z));
        lo = glm::min(lo, glm::vec2(l.centre.x, l.centre.z) - outer.back());
        hi = glm::max(hi, glm::vec2(l.centre.x, l.centre.z) + outer.back());
    }
    std::vector<float> sorted = extents;
    std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 2), sorted.end());
    const float span = std::max(hi.x - lo.x, hi.y - lo.y);
    // a cell about half a typical lobe's radius (few lobes per cell), and at most kMaxBinCellsPerSide along the longer
    // side (ADR-2105: 128, was 64: a 3.4 km hero set had 52 m cells that held every level of a bank at once)
    bins.cellSize = std::max({0.5f * sorted[sorted.size() / 2], span / static_cast<float>(maxCellsPerSide), 1.0f});
    bins.origin = lo;
    bins.nx = std::max(1u, static_cast<std::uint32_t>(std::ceil((hi.x - lo.x) / bins.cellSize)));
    bins.nz = std::max(1u, static_cast<std::uint32_t>(std::ceil((hi.y - lo.y) / bins.cellSize)));
    std::vector<std::vector<std::uint32_t>> cells(static_cast<std::size_t>(bins.nx) * bins.nz);
    // ADR-2123: cells only a lobe's mist halo reaches, apart: they take the room the bodies leave
    std::vector<std::vector<std::uint32_t>> halos(grow > 1.0f ? cells.size() : 0);
    for (std::size_t i = 0; i < lobes.size(); ++i) {
        const glm::vec2 c(lobes[i].centre.x, lobes[i].centre.z);
        const glm::ivec2 a = glm::ivec2(glm::floor((c - outer[i] - bins.origin) / bins.cellSize));
        const glm::ivec2 b = glm::ivec2(glm::floor((c + outer[i] - bins.origin) / bins.cellSize));
        const glm::ivec2 ca = glm::ivec2(glm::floor((c - extents[i] - bins.origin) / bins.cellSize));
        const glm::ivec2 cb = glm::ivec2(glm::floor((c + extents[i] - bins.origin) / bins.cellSize));
        for (int z = std::max(a.y, 0); z <= std::min(b.y, static_cast<int>(bins.nz) - 1); ++z) {
            for (int x = std::max(a.x, 0); x <= std::min(b.x, static_cast<int>(bins.nx) - 1); ++x) {
                const bool core = x >= ca.x && x <= cb.x && z >= ca.y && z <= cb.y;
                (core ? cells : halos)[static_cast<std::size_t>(z) * bins.nx + x].push_back(static_cast<std::uint32_t>(i));
            }
        }
    }
    bins.words.assign(cells.size() * 2, 0u);
    for (std::size_t k = 0; k < cells.size(); ++k) {
        std::vector<std::uint32_t>& list = cells[k];
        if (list.size() > kMaxLobesPerCell) {
            // keep the biggest: they are the shape; the small ones are the detail
            std::partial_sort(list.begin(), list.begin() + kMaxLobesPerCell, list.end(),
                              [&](std::uint32_t p, std::uint32_t q) { return extents[p] > extents[q]; });
            list.resize(kMaxLobesPerCell);
            ++bins.truncated;
        }
        if (!halos.empty() && !halos[k].empty()) {
            std::vector<std::uint32_t>& h = halos[k];
            const std::size_t room = kMaxLobesPerCell - list.size();
            if (h.size() > room) {
                std::partial_sort(h.begin(), h.begin() + static_cast<std::ptrdiff_t>(room), h.end(),
                                  [&](std::uint32_t p, std::uint32_t q) { return outer[p] > outer[q]; });
                bins.halosDropped += static_cast<std::uint32_t>(h.size() - room);
                h.resize(room);
            }
            list.insert(list.end(), h.begin(), h.end());
        }
        bins.words[2 * k] = static_cast<std::uint32_t>(bins.words.size());
        // ADR-2101: the column's vertical extent, so the march can skip the air above and below its lobes
        float y0 = 1e30f, y1 = -1e30f;
        for (const std::uint32_t i : list) {
            y0 = std::min(y0, yBottom(lobes[i]));
            y1 = std::max(y1, yTop(lobes[i]));
        }
        const float span = std::max(bins.yHi - bins.yLo, 1.0f);
        const auto q = [&](float y, bool up) {
            const float u = std::clamp((y - bins.yLo) / span, 0.0f, 1.0f) * 4095.0f;
            return static_cast<std::uint32_t>(std::clamp(up ? std::ceil(u) : std::floor(u), 0.0f, 4095.0f));
        };
        const std::uint32_t packed = list.empty() ? 0u : (q(y0, false) << 8) | (q(y1, true) << 20);
        bins.words[2 * k + 1] = static_cast<std::uint32_t>(list.size()) | packed;
        bins.words.insert(bins.words.end(), list.begin(), list.end());
    }
    return bins;
}

} // namespace

CloudLobeBins binCloudLobes(const std::vector<scene::CloudLobe>& lobes, const std::vector<glm::vec3>& bobReach,
                            float grow) {
    // ADR-2114: a cell over kMaxLobesPerCell is split, not trimmed: the grid is rebuilt with cells half the size
    // (up to kMaxBinCellsPerSideSplit along the longer side) until every cell fits. Only past that are the smallest
    // lobes dropped. A finer grid also costs the march less per sample, so the split is never a slowdown.
    CloudLobeBins bins = binCloudLobesOnce(lobes, bobReach, kMaxBinCellsPerSide, grow);
    for (std::uint32_t side = 2 * kMaxBinCellsPerSide; bins.truncated > 0 && side <= kMaxBinCellsPerSideSplit;
         side *= 2) {
        bins = binCloudLobesOnce(lobes, bobReach, side, grow);
    }
    return bins;
}

bool CloudRenderer::wants(const scene::Scene& scene) const {
    return scene.clouds.active();
}

Result<void> CloudRenderer::init(gpu::Context& context, gpu::ShaderLibrary& shaders, wgpu::TextureFormat hdrFormat) {
    context_ = &context;
    hdrFormat_ = hdrFormat;
    const wgpu::Device& device = context.device();
    using ST = wgpu::TextureSampleType;
    marchLayout_ = makeLayout(device, "clouds-march",
                              {uniformEntry(0), uniformEntry(1), textureEntry(2, ST::UnfilterableFloat),
                               textureEntry(3, ST::Float, wgpu::TextureViewDimension::e3D), samplerEntry(4),
                               storageEntry(5), storageEntry(6)});
    resolveLayout_ = makeLayout(device, "clouds-resolve",
                                {uniformEntry(0), uniformEntry(1), textureEntry(2, ST::Float),
                                 textureEntry(3, ST::UnfilterableFloat), textureEntry(4, ST::Float),
                                 samplerEntry(5)});
    compositeLayout_ = makeLayout(device, "clouds-composite",
                                  {uniformEntry(0), uniformEntry(1), textureEntry(2, ST::Float),
                                   textureEntry(3, ST::UnfilterableFloat), textureEntry(4, ST::UnfilterableFloat)});
    compositeSeeLayout_ = makeLayout(device, "clouds-composite-see",
                                     {uniformEntry(0), uniformEntry(1), textureEntry(2, ST::Float),
                                      textureEntry(3, ST::UnfilterableFloat), textureEntry(4, ST::UnfilterableFloat),
                                      textureEntry(6, ST::Float), textureEntry(7, ST::UnfilterableFloat)});
    seeOverLayout_ = makeLayout(device, "clouds-see-over", {textureEntry(6, ST::Float)});
    wgpu::BufferDescriptor bd{};
    bd.label = "clouds-uniforms";
    bd.size = sizeof(CloudUniformGpu);
    bd.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst;
    uniforms_ = device.CreateBuffer(&bd);

    wgpu::SamplerDescriptor sd{};
    sd.label = "clouds-repeat";
    sd.addressModeU = sd.addressModeV = sd.addressModeW = wgpu::AddressMode::Repeat;
    sd.magFilter = sd.minFilter = wgpu::FilterMode::Linear;
    repeatSampler_ = device.CreateSampler(&sd);
    sd.label = "clouds-clamp";
    sd.addressModeU = sd.addressModeV = sd.addressModeW = wgpu::AddressMode::ClampToEdge;
    clampSampler_ = device.CreateSampler(&sd);
    return createPipelines(shaders);
}

Result<void> CloudRenderer::reload(gpu::ShaderLibrary& shaders) {
    if (context_ == nullptr) {
        return {};
    }
    return createPipelines(shaders);
}

Result<void> CloudRenderer::createPipelines(gpu::ShaderLibrary& shaders) {
    auto marchModule = shaders.load("clouds.wgsl");
    if (!marchModule) {
        return std::unexpected(marchModule.error());
    }
    auto resolveModule = shaders.load("clouds_resolve.wgsl");
    if (!resolveModule) {
        return std::unexpected(resolveModule.error());
    }
    const wgpu::Device& device = context_->device();
    const auto build = [&](const char* label, const wgpu::ShaderModule& module, const char* vs, const char* fs,
                           const wgpu::BindGroupLayout& layout, const std::vector<wgpu::ColorTargetState>& targets,
                           wgpu::RenderPipeline& into) -> Result<void> {
        wgpu::PipelineLayoutDescriptor pl{};
        pl.label = label;
        pl.bindGroupLayoutCount = 1;
        pl.bindGroupLayouts = &layout;
        wgpu::FragmentState fragment{};
        fragment.module = module;
        fragment.entryPoint = fs;
        fragment.targetCount = targets.size();
        fragment.targets = targets.data();
        wgpu::RenderPipelineDescriptor rd{};
        rd.label = label;
        rd.layout = device.CreatePipelineLayout(&pl);
        rd.vertex.module = module;
        rd.vertex.entryPoint = vs;
        rd.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
        rd.multisample.count = 1;
        rd.multisample.mask = 0xFFFFFFFFu;
        rd.fragment = &fragment;
        device.PushErrorScope(wgpu::ErrorFilter::Validation);
        wgpu::RenderPipeline pipeline = gpu::createRenderPipeline(device, &rd);
        std::string error;
        auto future = device.PopErrorScope(wgpu::CallbackMode::WaitAnyOnly,
                                           [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView msg) {
                                               if (type != wgpu::ErrorType::NoError) {
                                                   error = std::string(msg.data, msg.length);
                                               }
                                           });
        context_->instance().WaitAny(future, UINT64_MAX);
        if (!error.empty() || !pipeline) {
            return fail("{} pipeline: {}", label, error);
        }
        into = pipeline;
        return {};
    };
    wgpu::ColorTargetState colour{};
    colour.format = wgpu::TextureFormat::RGBA16Float;
    wgpu::ColorTargetState depth{};
    depth.format = wgpu::TextureFormat::RG32Float;
    wgpu::RenderPipeline march, standIn, resolve, composite, compositeSee, seeOver;
    if (auto r = build("clouds-march", *marchModule, "vs_clouds", "fs_clouds", marchLayout_, {colour, depth}, march);
        !r) {
        return r;
    }
    // ADR-2202: the Draft stand-in, from the same module and layout, so a switch to it compiles nothing
    if (auto r = build("clouds-standin", *marchModule, "vs_clouds", "fs_clouds_standin", marchLayout_, {colour, depth},
                       standIn);
        !r) {
        return r;
    }
    if (auto r = build("clouds-resolve", *resolveModule, "vs_cloud_fullscreen", "fs_cloud_resolve", resolveLayout_,
                       {colour}, resolve);
        !r) {
        return r;
    }
    // Premultiplied over the lit frame: what is behind the cloud survives by its transmittance.
    wgpu::BlendState blend{};
    blend.color.operation = wgpu::BlendOperation::Add;
    blend.color.srcFactor = wgpu::BlendFactor::One;
    blend.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
    blend.alpha.operation = wgpu::BlendOperation::Add;
    blend.alpha.srcFactor = wgpu::BlendFactor::Zero;
    blend.alpha.dstFactor = wgpu::BlendFactor::One;
    wgpu::ColorTargetState hdr{};
    hdr.format = hdrFormat_;
    hdr.blend = &blend;
    if (auto r = build("clouds-composite", *resolveModule, "vs_cloud_fullscreen", "fs_cloud_composite",
                       compositeLayout_, {hdr}, composite);
        !r) {
        return r;
    }
    if (auto r = build("clouds-composite-see", *resolveModule, "vs_cloud_fullscreen", "fs_cloud_composite_see",
                       compositeSeeLayout_, {hdr}, compositeSee);
        !r) {
        return r;
    }
    if (auto r = build("clouds-see-over", *resolveModule, "vs_cloud_fullscreen", "fs_cloud_see_over", seeOverLayout_,
                       {hdr}, seeOver);
        !r) {
        return r;
    }
    compositeSee_ = compositeSee;
    seeOver_ = seeOver;
    march_ = march;
    standIn_ = standIn;
    resolve_ = resolve;
    composite_ = composite;
    return {};
}

std::uint32_t cloudMarchBands(std::uint32_t marchWidth, std::uint32_t marchHeight, int steps, int lightSteps,
                              std::uint64_t unitsPerSubmit) {
    const std::uint64_t units = static_cast<std::uint64_t>(marchWidth) * marchHeight *
                                static_cast<std::uint64_t>(std::max(steps, 1)) *
                                static_cast<std::uint64_t>(1 + std::max(lightSteps, 0));
    const std::uint64_t budget = std::max<std::uint64_t>(unitsPerSubmit, 1);
    const std::uint64_t bands = (units + budget - 1) / budget;
    return static_cast<std::uint32_t>(std::clamp<std::uint64_t>(bands, 1, std::max(marchHeight, 1u)));
}

void CloudRenderer::ensureTargets(std::uint32_t w, std::uint32_t h) {
    if (w == marchW_ && h == marchH_ && marchColor_) {
        return;
    }
    const wgpu::Device& device = context_->device();
    const auto make = [&](const char* label, wgpu::TextureFormat format, wgpu::Texture& tex, wgpu::TextureView& view) {
        wgpu::TextureDescriptor td{};
        td.label = label;
        td.size = {w, h, 1};
        td.format = format;
        td.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
        tex = device.CreateTexture(&td);
        view = tex.CreateView();
    };
    make("clouds-march-colour", wgpu::TextureFormat::RGBA16Float, marchColor_, marchColorView_);
    make("clouds-march-depth", wgpu::TextureFormat::RG32Float, marchDepth_, marchDepthView_);
    make("clouds-history-0", wgpu::TextureFormat::RGBA16Float, history_[0], historyView_[0]);
    make("clouds-history-1", wgpu::TextureFormat::RGBA16Float, history_[1], historyView_[1]);
    marchW_ = w;
    marchH_ = h;
    historyValid_ = false;
}

// ADR-3446: the see-through meshes are not in the frame when their layer is handed over, so a frame that stops before the
// composite (a sliced render paused or failed part way) still gets them.
void CloudRenderer::encode(const EnvironmentFrame& f) {
    encodeClouds(f);
    if (f.seeThrough && !drawn_) {
        layOverSeeThrough(f);
    }
}

void CloudRenderer::layOverSeeThrough(const EnvironmentFrame& f) {
    wgpu::BindGroupEntry entry{};
    entry.binding = 6;
    entry.textureView = f.seeThrough;
    wgpu::BindGroupDescriptor gd{};
    gd.label = "clouds-see-over";
    gd.layout = seeOverLayout_;
    gd.entryCount = 1;
    gd.entries = &entry;
    const wgpu::BindGroup group = context_->device().CreateBindGroup(&gd);
    wgpu::RenderPassColorAttachment colour{};
    colour.view = f.hdr;
    colour.loadOp = wgpu::LoadOp::Load;
    colour.storeOp = wgpu::StoreOp::Store;
    wgpu::RenderPassDescriptor rp{};
    rp.label = "clouds-see-over";
    rp.colorAttachmentCount = 1;
    rp.colorAttachments = &colour;
    wgpu::RenderPassEncoder enc = f.encoder->BeginRenderPass(&rp);
    enc.SetPipeline(seeOver_);
    enc.SetBindGroup(0, group);
    enc.Draw(3);
    enc.End();
}

void CloudRenderer::encodeClouds(const EnvironmentFrame& f) {
    if (f.encoder == nullptr || f.scene == nullptr || f.frameUniforms == nullptr || !ready() || !wants(*f.scene) ||
        f.width == 0 || f.height == 0) {
        return;
    }
    // ADR-2202: Hidden draws nothing; a change of treatment drops the history once (march and stand-in never blend)
    if (draftTreatment_ == DraftTreatment::Hidden) {
        lastTreatment_ = draftTreatment_;
        return;
    }
    if (draftTreatment_ != lastTreatment_) {
        historyValid_ = false;
        lastTreatment_ = draftTreatment_;
    }
    const bool standIn = draftTreatment_ == DraftTreatment::StandIn && static_cast<bool>(standIn_);
    const scene::Clouds& c = f.scene->clouds;
    const wgpu::Device& device = context_->device();

    // The noise volume, once.
    if (!noise_) {
        wgpu::TextureDescriptor td{};
        td.label = "clouds-noise";
        td.size = {kCloudNoiseSize, kCloudNoiseSize, kCloudNoiseSize};
        td.dimension = wgpu::TextureDimension::e3D;
        td.format = wgpu::TextureFormat::RGBA8Unorm;
        td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        noise_ = device.CreateTexture(&td);
        const std::vector<std::uint8_t>& texels = cloudNoiseVolume();
        wgpu::TexelCopyTextureInfo dst{};
        dst.texture = noise_;
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow = kCloudNoiseSize * 4;
        layout.rowsPerImage = kCloudNoiseSize;
        wgpu::Extent3D extent{kCloudNoiseSize, kCloudNoiseSize, kCloudNoiseSize};
        context_->queue().WriteTexture(&dst, texels.data(), texels.size(), &layout, &extent);
        wgpu::TextureViewDescriptor vd{};
        vd.dimension = wgpu::TextureViewDimension::e3D;
        noiseView_ = noise_.CreateView(&vd);
    }

    // The lobes and their bins, uploaded when they change.
    std::uint64_t key = 1469598103934665603ull;
    for (const auto* set : {&c.lobes, &c.farLobes}) { // ADR-2104: the far set too
        key = mixKey(key, static_cast<float>(set->size()));
        for (const scene::CloudLobe& l : *set) {
            for (float v : {l.centre.x, l.centre.y, l.centre.z, l.radius, l.scale.x, l.scale.y, l.scale.z, l.density,
                            l.soft, l.erode, static_cast<float>(l.bobIndex)}) {
                key = mixKey(key, v);
            }
        }
    }
    // ADR-2123: the lobes' mist reaches past their surface, so they are binned (and boxed) that much bigger; the row
    // keeps the true radius and carries the inflation in soft.w
    const float mistGrow = c.lobeMist > 0.0f ? 1.0f + c.lobeMistReach : 1.0f;
    key = mixKey(key, mistGrow);
    // ADR-2112: the formations' reach (the bins' margin), not their motion: the bins hold still while they bob
    std::vector<glm::vec3> bobReach;
    for (const scene::CloudBob& b : c.bobs) {
        bobReach.push_back(scene::cloudBobReach(b));
        for (float v : {bobReach.back().x, bobReach.back().y, bobReach.back().z}) key = mixKey(key, v);
    }
    if (key != lobesKey_ || !lobes_) {
        std::vector<LobeGpu> rows;
        rows.reserve(c.lobes.size());
        glm::vec3 lo(1e30f), hi(-1e30f);
        for (const auto* set : {&c.lobes, &c.farLobes}) { // ADR-2104: the far set after the hero set
            for (const scene::CloudLobe& l : *set) {
                // ADR-2107: y = erode; ADR-2112: z = the formation's index + 1 (0 = none)
                rows.push_back({glm::vec4(l.centre, l.radius), glm::vec4(l.scale, l.density),
                                glm::vec4(l.soft, l.erode, static_cast<float>(l.bobIndex + 1), mistGrow)});
                const glm::vec3 ext =
                    l.radius * mistGrow * l.scale + (l.bobIndex >= 0 ? bobReach[static_cast<std::size_t>(l.bobIndex)] : glm::vec3(0.0f));
                lo = glm::min(lo, l.centre - ext);
                hi = glm::max(hi, l.centre + ext);
            }
        }
        if (rows.empty()) {
            rows.push_back({glm::vec4(0.0f), glm::vec4(0.0f), glm::vec4(0.0f)});
            lo = hi = glm::vec3(0.0f);
        }
        wgpu::BufferDescriptor bd{};
        bd.label = "clouds-lobes";
        bd.size = rows.size() * sizeof(LobeGpu);
        bd.usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst;
        lobes_ = device.CreateBuffer(&bd);
        gpu::writeBuffer(context_->queue(), lobes_, 0, rows.data(), rows.size() * sizeof(LobeGpu));
        // ADR-2123: the bodies are binned first, as without mist; the halos fill the room left in each cell
        bins_cpu_ = binCloudLobes(c.lobes, bobReach, mistGrow);
        if (bins_cpu_.truncated > 0) {
            log::warn("clouds: {} of {} lobe bins held more than {} lobes; the smallest were dropped there",
                      bins_cpu_.truncated, bins_cpu_.nx * bins_cpu_.nz, kMaxLobesPerCell);
        }
        std::vector<std::uint32_t> words = bins_cpu_.words;
        // ADR-2104: the far set's grid after the hero grid's words; its offsets and lobe indices shifted to match
        farBins_ = binCloudLobes(c.farLobes, bobReach, mistGrow);
        if (bins_cpu_.halosDropped + farBins_.halosDropped > 0) {
            log::info("clouds: {} lobe mist halo bin entries had no room (full cells keep their lobes' bodies)",
                      bins_cpu_.halosDropped + farBins_.halosDropped);
        }
        farWordBase_ = static_cast<std::uint32_t>(words.size());
        if (!c.farLobes.empty()) {
            if (farBins_.truncated > 0) {
                log::warn("clouds: {} of {} far lobe bins held more than {} lobes; the smallest were dropped there",
                          farBins_.truncated, farBins_.nx * farBins_.nz, kMaxLobesPerCell);
            }
            const std::size_t cellsWords = static_cast<std::size_t>(farBins_.nx) * farBins_.nz * 2;
            const auto heroCount = static_cast<std::uint32_t>(c.lobes.size());
            for (std::size_t w = 0; w < farBins_.words.size(); ++w) {
                std::uint32_t v = farBins_.words[w];
                if (w < cellsWords) {
                    if (w % 2 == 0) v += farWordBase_; // a cell's offset into the shared buffer
                } else {
                    v += heroCount;                    // a lobe index into the shared lobe buffer
                }
                words.push_back(v);
            }
        }
        if (words.empty()) {
            words.assign(4, 0u);
        }
        bd.label = "clouds-bins";
        bd.size = words.size() * sizeof(std::uint32_t);
        bins_ = device.CreateBuffer(&bd);
        gpu::writeBuffer(context_->queue(), bins_, 0, words.data(), words.size() * sizeof(std::uint32_t));
        lobesKey_ = key;
        lobeCount_ = static_cast<std::uint32_t>(c.lobes.size() + c.farLobes.size());
        heroYLo_ = bins_cpu_.yLo;
        heroYHi_ = bins_cpu_.yHi;
        farOn_ = !c.farLobes.empty();
        boxMin_ = lo;
        boxMax_ = hi;
    }

    // The targets at the march's resolution, and whether last frame's result can be reused.
    // ADR-2134: the knobs below as the live ladder leaves them (the authored values exactly when it has not moved).
    const CloudMarchQuality mq = cloudMarchQuality(c, f.quality);
    // ADR-2380: amortised (Draft's clouds Reduced, the live ladder's Low/Emergency): a quarter of the pixels
    const bool amortize = !standIn && f.quality != nullptr && f.quality->cloudAmortize;
    const float scale = amortize ? std::max(mq.resolution * 0.5f, 0.0625f) : mq.resolution;
    const auto mw = std::max(1u, static_cast<std::uint32_t>(std::lround(static_cast<float>(f.width) * scale)));
    const auto mh = std::max(1u, static_cast<std::uint32_t>(std::lround(static_cast<float>(f.height) * scale)));
    ensureTargets(mw, mh);
    const double now = f.time.renderTime;
    const bool temporal = c.temporal > 0.0f;
    const bool historyUsable = temporal && historyValid_ && f.historyValid && f.haveCamera && now >= lastTime_ &&
                               now - lastTime_ < 0.5;

    // ADR-3441: with no history to blend, this one frame marches and resolves several times over. A window converges
    // only a scene it has not drawn (a start), never during a show: a seek, a cut or a resize there is left to the
    // frames that follow, so no frame of a running picture is made longer.
    const bool firstOfScene = f.scene->identity != seenScene_;
    seenScene_ = f.scene->identity;
    const bool converge = temporal && !standIn && !historyUsable && f.haveCamera && f.convergeHistory &&
                          (!f.live || (!f.show && firstOfScene));
    int rounds = 1;
    if (converge) {
        // AVGEN_CLOUD_CONVERGE_ROUNDS=n: a measurement arm (1 = the one raw march there was before)
        const char* v = std::getenv("AVGEN_CLOUD_CONVERGE_ROUNDS");
        rounds = std::clamp(v != nullptr ? std::atoi(v) : kCloudConvergeRounds, 1, 256);
    }
    lastRounds_ = rounds;
    // ADR-3441: a window's frames held at one instant (a frozen clock) used to blend one jittered march into the
    // history until only it was left; their jitter goes on moving instead. A render never draws an instant twice.
    parkedSteps_ = f.live && historyUsable && now == lastTime_ ? parkedSteps_ + 1 : 0;
    const std::uint32_t nonce = f.time.frameNonce() + 8u * static_cast<std::uint32_t>(parkedSteps_);

    CloudUniformGpu u{};
    const float ext = c.extinction * c.density;
    u.light = glm::vec4(glm::normalize(c.lightDirection), c.lightIntensity);
    u.lightColor = glm::vec4(c.lightColor, c.anisotropy);
    u.ambientTop = glm::vec4(c.ambientTop, ext);
    u.ambientBottom = glm::vec4(c.ambientBottom, c.powder);
    u.warm = glm::vec4(glm::normalize(c.warmDirection), c.warmHeight);
    u.warmColor = glm::vec4(c.warmColor, c.noiseAmount);
    u.haze = glm::vec4(c.hazeColor, c.hazeDistance);
    u.march = glm::vec4(static_cast<float>(mq.steps), static_cast<float>(mq.lightSteps), c.lightDistance, c.noiseScale);
    // ADR-2109: a negative growth asks the shader for ADR-1289's even steps
    u.march2 = glm::vec4(c.minStep, c.evenSteps ? -1.0f : mq.stepGrowth, c.maxDistance, c.detailScale);
    const float seaTop = c.sea.top + c.swell * 0.5f * (c.sea.top - c.sea.base);
    u.sea = glm::vec4(c.sea.base, seaTop, std::clamp(c.sea.coverage + 0.15f * c.swell, 0.0f, 1.0f),
                      c.sea.coverageScale);
    u.sea2 = glm::vec4(c.sea.density, c.sea.enabled ? 1.0f : 0.0f, c.detailAmount, c.swell);
    if (c.sea.relief > 0.0f) { // ADR-2101: the band becomes [base, the highest the surface can reach]
        const float meanTop = seaTop;
        u.sea.y = meanTop + c.sea.relief * 1.15f + c.sea.billow;
        u.sea3 = glm::vec4(c.sea.relief, 1.0f / c.sea.reliefScale, c.sea.billow, meanTop);
    }
    for (std::size_t b = 0; b < std::min<std::size_t>(c.sea.breaks.size(), 2); ++b) {
        const scene::CloudSea::Break& br = c.sea.breaks[b];
        (b == 0 ? u.sea4 : u.sea5) = glm::vec4(br.centre, br.radius, br.elongation);
        (b == 0 ? u.sea6.x : u.sea6.y) = br.yaw;
    }
    u.sea6.z = static_cast<float>(std::min<std::size_t>(c.sea.breaks.size(), 2));
    u.sea6.w = c.sea.farFade > 0.0f ? c.maxDistance * (1.0f - c.sea.farFade) : 0.0f;
    u.boxMin = glm::vec4(boxMin_, static_cast<float>(lobeCount_));
    const std::size_t glowCount = std::min(c.glows.size(), scene::kMaxCloudGlows);
    u.boxMax = glm::vec4(boxMax_, static_cast<float>(glowCount));
    u.grid = glm::vec4(bins_cpu_.origin, bins_cpu_.cellSize, static_cast<float>(bins_cpu_.nx));
    u.grid2 = glm::vec4(static_cast<float>(bins_cpu_.nz), static_cast<float>(c.seed % 1024u), c.glowGain,
                        c.glowOcclusion);
    // The drift is a velocity: the offset is a pure function of the timeline second, so a seek lands where play would.
    const glm::vec3 offset = c.drift * static_cast<float>(std::fmod(now, 100000.0));
    u.drift = glm::vec4(offset, static_cast<float>(now));
    // ADR-2111: two per-frame jitters (the march's step offset, the light taps' offset) from the frame nonce
    const glm::vec2 jitter = cloudFrameJitter(nonce);
    u.frameInfo = glm::vec4(jitter.x, historyUsable ? std::clamp(c.temporal, 0.0f, 0.97f) : 0.0f,
                            static_cast<float>(mw), static_cast<float>(mh));
    u.prevViewProj = historyUsable ? lastViewProj_ : f.viewProj;
    // ADR-2112: every formation's offset at this second
    std::array<glm::vec3, scene::kMaxCloudBobs> bobOff{};
    for (std::size_t b = 0; b < std::min(c.bobs.size(), scene::kMaxCloudBobs); ++b) {
        bobOff[b] = scene::cloudBobOffset(c.bobs[b], now);
        u.bobs[b] = glm::vec4(bobOff[b], 0.0f);
    }
    u.wisp4.y = static_cast<float>(std::min(c.bobs.size(), scene::kMaxCloudBobs)); // ADR-2112: formations exist
    const auto bobAt = [&](int index) {
        return index >= 0 && static_cast<std::size_t>(index) < scene::kMaxCloudBobs ? bobOff[static_cast<std::size_t>(index)]
                                                                                       : glm::vec3(0.0f);
    };
    // ADR-2113: the wisps
    if (c.wisps.enabled) {
        const scene::CloudWisps& w = c.wisps;
        const std::size_t wakes = std::min({w.wakePoints.size(), w.wakeVelocities.size(), scene::kMaxCloudWakes});
        const std::size_t zones = std::min(w.zones.size(), scene::kMaxCloudWispZones);
        u.wisp0 = glm::vec4(1.0f, w.base, w.top, w.density);
        u.wisp1 = glm::vec4(w.scale, w.coverage, w.tatter, w.stretch);
        u.wisp2 = glm::vec4(w.drift * static_cast<float>(std::fmod(now, 100000.0)), static_cast<float>(wakes));
        u.wisp3 = glm::vec4(w.wakeRadius, w.wakeStrength, w.wakeSwirl, w.wakeHeight);
        u.wisp4.z = w.wakeTrail;
        u.wisp4.w = w.top > w.base ? 1.0f : 0.0f; // the band is on
        u.wisp4.x = static_cast<float>(zones);
        for (std::size_t k = 0; k < wakes; ++k) {
            u.wakes[k] = w.wakePoints[k];
            u.wakeVel[k] = w.wakeVelocities[k];
        }
        for (std::size_t k = 0; k < zones; ++k) {
            const scene::CloudWispZone& z = w.zones[k];
            const glm::vec3 c = glm::vec3(z.centre.x, z.floor, z.centre.y) + bobAt(z.bobIndex);
            const float bound = std::sqrt(std::max(z.radii.x, z.radii.y) * std::max(z.radii.x, z.radii.y) +
                                          std::max(z.below, z.above + 1.0f) * std::max(z.below, z.above + 1.0f));
            u.zones[3 * k] = glm::vec4(c, bound);
            u.zones[3 * k + 1] = glm::vec4(z.radii, z.yaw, z.density);
            u.zones[3 * k + 2] = glm::vec4(z.below, z.above, 0.0f, 0.0f);
        }
    }
    for (std::size_t i = 0; i < glowCount; ++i) {
        const scene::CloudGlow& g = c.glows[i];
        u.glows[2 * i] = glm::vec4(g.position + bobAt(g.bobIndex), g.radius); // ADR-2112
        u.glows[2 * i + 1] = glm::vec4(g.color * g.intensity, g.shadow); // ADR-2107: w = shadow share
    }
    // ADR-2102: the beams' arms at this timeline second
    std::size_t arms = 0;
    for (const scene::CloudBeam& b : c.beams) {
        for (int a = 0; a < b.count && arms < scene::kMaxCloudBeamArms; ++a, ++arms) {
            u.beams[3 * arms] = glm::vec4(b.origin + bobAt(b.bobIndex), b.length); // ADR-2112
            u.beams[3 * arms + 1] = glm::vec4(scene::cloudBeamDirection(b, a, now),
                                              std::tan(glm::radians(b.halfAngle)));
            u.beams[3 * arms + 2] = glm::vec4(b.color * b.intensity, std::max(b.radius, 0.05f));
        }
    }
    u.beamInfo = glm::vec4(static_cast<float>(arms), c.beamAir, c.beamCloud, c.halo.enabled ? 1.0f : 0.0f);
    u.halo = glm::vec4(glm::normalize(c.halo.direction), glm::radians(c.halo.radius));
    u.haloColor = glm::vec4(c.halo.color * c.halo.intensity, 0.0f);
    u.glowShape = glm::vec4(c.glowBreakup, c.glowShadow, c.glowBreakupScale, c.glowShadowDistance); // ADR-2104
    u.farGrid = glm::vec4(farBins_.origin, farBins_.cellSize, static_cast<float>(farBins_.nx));
    u.farGrid2 = glm::vec4(static_cast<float>(farBins_.nz), farBins_.yLo, farBins_.yHi, farOn_ ? 1.0f : 0.0f);
    u.heroSpan = glm::vec4(heroYLo_, heroYHi_, static_cast<float>(farWordBase_), jitter.y); // ADR-2111: w = light jitter
    u.erosion = glm::vec4(c.erosion, c.erosionScale, c.erosionDetail, c.erosionCurl); // ADR-2106
    u.erosion2 = glm::vec4(static_cast<float>(mq.erosionOctaves), static_cast<float>(c.lightSpacing), c.multiScatter,
                           c.erosionFlatten);
    u.erosion3 = glm::vec4(c.erosionEdge, c.erosionDetailFloor, c.lobeBlend, c.lobeMist); // ADR-2123: z, w
    // ADR-2119: the churn's two clocks, half a period apart (each restarts, on a fresh region of the volume, when its
    // weight is zero); all of it a pure function of the timeline second. The vortex (ADR-2120) swirls on them too.
    {
        const double period = std::max(static_cast<double>(c.churn.period), 0.5);
        const double ca = now / period;
        const double cb = ca + 0.5;
        const bool churning = c.churn.amount > 0.0f;
        u.churn0 = glm::vec4(c.churn.amount, static_cast<float>(period), c.churn.boil,
                             churning ? static_cast<float>(std::fmod(static_cast<double>(c.churn.writhe) * now, 40000.0))
                                      : 0.0f);
        u.churn1 = glm::vec4(static_cast<float>(ca - std::floor(ca)), static_cast<float>(cb - std::floor(cb)),
                             static_cast<float>(std::fmod(std::floor(ca), 4096.0)),
                             static_cast<float>(std::fmod(std::floor(cb), 4096.0)));
        const std::size_t layers = c.wisps.enabled ? std::min(c.wisps.layers.size(), scene::kMaxCloudWispLayers) : 0;
        u.churn2 = glm::vec4(c.edgeAir, static_cast<float>(layers), 0.0f, 0.0f);
        for (std::size_t k = 0; k < layers; ++k) {
            const scene::CloudWisps::Layer& l = c.wisps.layers[k];
            u.layers[3 * k] = glm::vec4(l.centre, l.radius, l.density);
            u.layers[3 * k + 1] = glm::vec4(l.base, l.top, l.scale, l.coverage);
            u.layers[3 * k + 2] = glm::vec4(l.drift * static_cast<float>(std::fmod(now, 100000.0)), l.stretch);
        }
        if (c.vortex.enabled && c.sea.enabled) {
            const scene::CloudVortex& v = c.vortex;
            const float pulse = std::clamp(v.pulse, -1.0f, 1.0f);
            u.vx0 = glm::vec4(v.centre, v.radius, 1.0f);
            u.vx1 = glm::vec4(v.eye, v.elongation, v.yaw, v.depth * (1.0f + 0.35f * pulse));
            u.vx2 = glm::vec4(v.spin, v.twist / 100.0f, static_cast<float>(v.shelves), v.pitch);
            u.vx3 = glm::vec4(static_cast<float>(v.arms), v.armDepth, v.glowHeight,
                              std::min(v.eye * (1.0f + 0.15f * pulse), 0.95f * v.radius));
            // the arms turn rigidly at 0.4 of the eye's spin (a pattern speed: no winding up)
            const double armPhase = std::fmod(0.4 * static_cast<double>(v.spin) * now, 6.283185307179586);
            u.vx4 = glm::vec4(v.glowColor * v.glow, static_cast<float>(armPhase));
            u.vx5 = glm::vec4(v.column, v.columnDensity, 6.283185307f / std::max(v.columnPitch, 1.0f), v.wind);
        }
    }
    // ADR-2380: what this march depends on -- the uniforms (less the per-frame jitter and history weight, and last
    // frame's camera; the drift's clock is in them, so a playing frame always marches), this frame's camera and the
    // march's size. When it matches the last march and that march has converged (kAmortizeSettle frames of the
    // temporal resolve), the march and the resolve are skipped and the cached result is composited: a parked, frozen
    // frame costs the composite alone. The scene depth the march was cut against is not in the key (an edit that moves
    // a building does not touch the clouds' inputs), so a parked frame still re-marches one frame in kAmortizeRefresh:
    // an edit's stale cut lasts at most that many frames.
    constexpr int kAmortizeSettle = 8;
    constexpr int kAmortizeRefresh = 8;
    bool reuse = false;
    if (amortize && !converge) {
        CloudUniformGpu keyed = u;
        keyed.frameInfo = glm::vec4(0.0f, 0.0f, keyed.frameInfo.z, keyed.frameInfo.w);
        keyed.prevViewProj = glm::mat4(0.0f);
        keyed.heroSpan.w = 0.0f; // ADR-3441: the light jitter, per frame like the step's
        std::uint64_t marchKey = 1469598103934665603ull;
        const auto mix = [&marchKey](const void* p, std::size_t n) {
            const auto* b = static_cast<const unsigned char*>(p);
            for (std::size_t i = 0; i < n; ++i) {
                marchKey = (marchKey ^ b[i]) * 1099511628211ull;
            }
        };
        mix(&keyed, sizeof(keyed));
        mix(&f.viewProj, sizeof(f.viewProj));
        mix(&mw, sizeof(mw));
        mix(&mh, sizeof(mh));
        if (marchKey == amortizeKey_ && f.historyValid && amortizeCached_) {
            if (amortizeFrames_ < kAmortizeSettle) {
                ++amortizeFrames_;
            } else if (amortizeSkipped_ < kAmortizeRefresh - 1) {
                reuse = true;
                ++amortizeSkipped_;
            } else {
                amortizeSkipped_ = 0; // the refresh march
            }
        } else {
            amortizeKey_ = marchKey;
            amortizeFrames_ = 0;
            amortizeSkipped_ = 0;
        }
    } else {
        amortizeFrames_ = 0;
        amortizeSkipped_ = 0;
        amortizeCached_ = false;
    }

    const auto bufferEntry = [](std::uint32_t binding, const wgpu::Buffer& b) {
        wgpu::BindGroupEntry e{};
        e.binding = binding;
        e.buffer = b;
        e.size = b.GetSize();
        return e;
    };
    const auto viewEntry = [](std::uint32_t binding, const wgpu::TextureView& v) {
        wgpu::BindGroupEntry e{};
        e.binding = binding;
        e.textureView = v;
        return e;
    };
    const auto samplerEntryOf = [](std::uint32_t binding, const wgpu::Sampler& s) {
        wgpu::BindGroupEntry e{};
        e.binding = binding;
        e.sampler = s;
        return e;
    };
    const auto group = [&](const char* label, const wgpu::BindGroupLayout& layout,
                           const std::vector<wgpu::BindGroupEntry>& entries) {
        wgpu::BindGroupDescriptor bg{};
        bg.label = label;
        bg.layout = layout;
        bg.entryCount = entries.size();
        bg.entries = entries.data();
        return device.CreateBindGroup(&bg);
    };
    bool marked = true; // ADR-3441: the rounds before the last are not timestamped (the query set is finite)
    const auto pass = [&](const char* label, const std::vector<wgpu::TextureView>& targets, bool load,
                          const wgpu::RenderPipeline& pipeline, const wgpu::BindGroup& bindGroup,
                          std::uint32_t rowBegin = 0, std::uint32_t rowEnd = 0) {
        std::vector<wgpu::RenderPassColorAttachment> colours(targets.size());
        for (std::size_t k = 0; k < targets.size(); ++k) {
            colours[k].view = targets[k];
            colours[k].loadOp = load ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear;
            colours[k].clearValue = {0.0, 0.0, 0.0, 0.0};
            colours[k].storeOp = wgpu::StoreOp::Store;
            colours[k].depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
        }
        wgpu::RenderPassDescriptor rp{};
        rp.label = label;
        rp.timestampWrites = f.timeline != nullptr && marked
                                 ? f.timeline->mark(label, gpu::FrameTimeline::PassKind::Render)
                                 : nullptr;
        rp.colorAttachmentCount = colours.size();
        rp.colorAttachments = colours.data();
        if (rowEnd <= rowBegin && std::string_view(label) != "clouds") { // ADR-3274: the resolve and the composite
            gpu::encodePass(f.timeline, *f.encoder, rp, load ? f.width : mw, load ? f.height : mh,
                            [&](wgpu::RenderPassEncoder& enc, bool) {
                                enc.SetPipeline(pipeline);
                                enc.SetBindGroup(0, bindGroup);
                                enc.Draw(3);
                            });
            return;
        }
        wgpu::RenderPassEncoder enc = f.encoder->BeginRenderPass(&rp);
        enc.SetPipeline(pipeline);
        enc.SetBindGroup(0, bindGroup);
        if (rowEnd > rowBegin) {
            enc.SetScissorRect(0, rowBegin, mw, rowEnd - rowBegin); // ADR-2131: one band of the march's rows
        }
        enc.Draw(3);
        enc.End();
    };

    // the upsample over the frame; ADR-3446: with see-through surfaces in it, the one that keeps them in front
    const auto composite = [&](const wgpu::TextureView& colour) {
        std::vector<wgpu::BindGroupEntry> entries{bufferEntry(0, *f.frameUniforms), bufferEntry(1, uniforms_),
                                                  viewEntry(2, colour), viewEntry(3, marchDepthView_),
                                                  viewEntry(4, f.linearDepth)};
        const bool see = f.seeThrough && f.seeThroughDepth;
        if (see) {
            entries.push_back(viewEntry(6, f.seeThrough));
            entries.push_back(viewEntry(7, f.seeThroughDepth));
        }
        pass("clouds.composite", {f.hdr}, true, see ? compositeSee_ : composite_,
             group("clouds-composite", see ? compositeSeeLayout_ : compositeLayout_, entries));
    };

    // ADR-2380: nothing the march depends on has changed and it has converged: composite the cached result
    lastMarchSkipped_ = reuse;
    if (reuse) {
        gpu::writeBuffer(context_->queue(), uniforms_, 0, &u, sizeof(u));
        const wgpu::TextureView cached = temporal && historyValid_ ? historyView_[historyIndex_] : marchColorView_;
        lastViewProj_ = f.viewProj;
        lastTime_ = now;
        airColourView_ = cached; // ADR-2581
        drawn_ = true;
        composite(cached);
        return;
    }
    amortizeCached_ = amortize;

    // AVGEN_SEGMENT_TIMING=1: submit and drain after each cloud pass and say how long it took (diagnostic; the
    // image is unchanged, a pass does not depend on which buffer it is in)
    static const bool timing = std::getenv("AVGEN_SEGMENT_TIMING") != nullptr;
    const auto cut = [&](const char* label) {
        if (!timing) {
            return;
        }
        const auto mark = std::chrono::steady_clock::now();
        wgpu::CommandBuffer done = context_->finishStamped(*f.encoder, label);
        context_->submit(done);
        context_->waitForQueue();
        std::fprintf(stderr, "[segment]   %s %.1f ms\n", label,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mark).count());
        *f.encoder = device.CreateCommandEncoder();
    };
    // 1. the march -- ADR-2131: in bands of rows when one pass would run long, each band but the first submitted after
    // the work before it has finished, so no command buffer holds more than a band of march. The first band clears
    // both targets; the rest load them. A pixel's result does not depend on the band it is drawn in.
    const wgpu::Buffer& frameBuf = *f.frameUniforms;
    const wgpu::BindGroup marchGroup =
        group("clouds-march", marchLayout_,
              {bufferEntry(0, frameBuf), bufferEntry(1, uniforms_), viewEntry(2, f.linearDepth),
               viewEntry(3, noiseView_), samplerEntryOf(4, repeatSampler_), bufferEntry(5, lobes_),
               bufferEntry(6, bins_)});
    // ADR-2202: the stand-in is one fragment per pixel, so it is never banded
    // AVGEN_CLOUD_BAND_UNITS=n: the band budget, in march units, in place of the tier's (a measurement arm)
    static const std::uint64_t diagUnits = [] {
        const char* v = std::getenv("AVGEN_CLOUD_BAND_UNITS");
        return v != nullptr ? static_cast<std::uint64_t>(std::strtoull(v, nullptr, 10)) : 0ull;
    }();
    const std::uint64_t budget = diagUnits != 0 ? diagUnits : unitsPerSubmit_;
    std::uint32_t bands = standIn ? 1u : cloudMarchBands(mw, mh, mq.steps, mq.lightSteps, budget);
    const std::uint64_t marchUnits = static_cast<std::uint64_t>(mw) * mh * static_cast<std::uint64_t>(std::max(mq.steps, 1)) *
                                     static_cast<std::uint64_t>(1 + std::max(mq.lightSteps, 0));
    // ADR-3441: one round, or several on this one instant: the same march and resolve, the jitter of the frames that
    // would have come before it (the last round is this frame's own), averaged evenly. Each round is submitted and
    // finished before the next writes its uniforms, so a submission holds no more than a frame's march does.
    wgpu::TextureView result = marchColorView_;
    const std::uint32_t leastBands = bands;
    for (int round = 0; round < rounds; ++round) {
        const bool last = round + 1 == rounds;
        if (rounds > 1) {
            const glm::vec2 j = cloudFrameJitter(nonce - 8u * static_cast<std::uint32_t>(rounds - 1 - round));
            u.frameInfo.x = j.x;
            u.heroSpan.w = j.y;
            u.frameInfo.y = static_cast<float>(round) / static_cast<float>(round + 1);
            u.prevViewProj = f.viewProj;
        }
        gpu::writeBuffer(context_->queue(), uniforms_, 0, &u, sizeof(u));
        marked = last;
        bands = leastBands;
        // ADR-2710: a band is also cut to a time, not only to a budget of work. The rows through the clouds' far reach cost
        // many times the average, so a band of average work can run for 100 ms or more, and the OS kills a command buffer
        // that holds the GPU that long while anything else (the display, another process) is waiting for it. The edges are
        // placed so each band's predicted time is the target: the cost of every row is learned from the bands of the
        // frames before (the camera moves a little in a frame, so the last frame's cost by row predicts this one's).
        // ADR-3064: live, a march the work budget keeps to one band is one pass in the frame's buffer, never waited on: a waited
        // submission costs ~11 ms however little it holds (Neon Dreams at Emergency: a one-row band "took" 11.5 ms), so a
        // live frame timed like a render's spent 200 ms where it had spent 66. Only a march heavy enough for the budget to
        // band it is timed, and that one starts on an idle queue (below) so the first band's time is its own.
        const bool timed = bandTargetMs_ > 0.0 && !standIn && (!liveTiming_ || bands > 1);
        lastMarchTimed_ = timed;
        bool haveProfile = false;
        std::vector<std::uint32_t> edges; // timed: band b is rows [edges[b], edges[b + 1])
        if (timed) {
            haveProfile = rowMs_.size() == mh;
            if (rowMs_.size() != mh) {
                // no profile for this height yet: an even cost per row, from a budget of 2^22 units (ADR-2885). The rows are not
                // even: through dense cloud the top rows of a low, upward-looking camera cost 3x the average, and a first band of
                // 2^24 units took 63 to 76 ms against its 25 ms target (a GPU hang one run in three at that camera).
                const double first = std::max(1.0, std::ceil(static_cast<double>(marchUnits) / static_cast<double>(1ull << 22)));
                rowMs_.assign(mh, static_cast<float>(bandTargetMs_ * first / static_cast<double>(std::max(mh, 1u))));
            }
            edges.push_back(0);
            double filled = 0.0;
            for (std::uint32_t y = 0; y < mh; ++y) {
                if (filled > 0.0 && filled + rowMs_[y] > bandTargetMs_) {
                    edges.push_back(y);
                    filled = 0.0;
                }
                filled += rowMs_[y];
            }
            edges.push_back(mh);
            // never fewer bands than the work budget asks for
            while (edges.size() - 1 < bands && edges.size() - 1 < mh) {
                std::size_t widest = 0;
                for (std::size_t i = 0; i + 1 < edges.size(); ++i) {
                    if (edges[i + 1] - edges[i] > edges[widest + 1] - edges[widest]) {
                        widest = i;
                    }
                }
                if (edges[widest + 1] - edges[widest] < 2) {
                    break;
                }
                edges.insert(edges.begin() + static_cast<std::ptrdiff_t>(widest) + 1, (edges[widest] + edges[widest + 1]) / 2);
            }
            bands = static_cast<std::uint32_t>(edges.size() - 1);
        }
        // ADR-3274: each band is proved before the next is submitted; one that did not run ends the frame's work.
        gpu::WorkSlicer* slicer = f.timeline != nullptr ? f.timeline->slicer() : nullptr;
        if (slicer != nullptr && (slicer->failed() || slicer->paused())) {
            return;
        }
        if (timed && liveTiming_) { // ADR-3064: on an idle queue
            wgpu::CommandBuffer before = context_->finishStamped(*f.encoder, "before clouds march");
            context_->submit(before);
            context_->waitForQueue();
            *f.encoder = device.CreateCommandEncoder();
        }
        lastMarchBands_ = bands;
        if (bands <= 1 && !timed) {
            pass("clouds", {marchColorView_, marchDepthView_}, false, standIn ? standIn_ : march_, marchGroup);
        } else {
            double slowest = 0.0;
            for (std::uint32_t b = 0; b < bands; ++b) {
                const auto y0 = timed ? edges[b] : static_cast<std::uint32_t>(static_cast<std::uint64_t>(mh) * b / bands);
                const auto y1 = timed ? edges[b + 1] : static_cast<std::uint32_t>(static_cast<std::uint64_t>(mh) * (b + 1) / bands);
                pass("clouds", {marchColorView_, marchDepthView_}, b > 0, march_, marchGroup, y0, y1);
                if (b + 1 < bands || timed) {
                    // this band is the encoder's last work since the split before it: submit it and wait, so the next
                    // starts on an idle queue (and, timed, so its wall time is the band's own)
                    double ms = 0.0;
                    const std::string name = fmt::format("clouds march band {}/{}", b + 1, bands);
                    if (slicer != nullptr) {
                        if (!slicer->cutAndWait(*f.encoder, name)) {
                            historyValid_ = false;
                            return;
                        }
                        ms = slicer->lastPieceMs();
                    } else {
                        const gpu::Context::CheckedRun run = context_->runChecked(*f.encoder, name);
                        ms = run.ms;
                        *f.encoder = device.CreateCommandEncoder();
                    }
                    slowest = std::max(slowest, ms);
                    if (timing) {
                        std::fprintf(stderr, "[segment]   clouds march band %u/%u rows %u-%u of %u: %.1f ms%s\n", b + 1, bands, y0, y1, mh, ms,
                                     timed && haveProfile ? "" : " (no profile)");
                    }
                    if (timed) {
                        // the measured time keeps the band's rows in the shape they had, and rises at once or falls slowly
                        double had = 0.0;
                        for (std::uint32_t y = y0; y < y1; ++y) {
                            had += rowMs_[y];
                        }
                        for (std::uint32_t y = y0; y < y1; ++y) {
                            const double share = had > 0.0 ? rowMs_[y] / had : 1.0 / static_cast<double>(y1 - y0);
                            const double now = ms * share;
                            rowMs_[y] = static_cast<float>(now > rowMs_[y] ? now : 0.7 * rowMs_[y] + 0.3 * now);
                        }
                    }
                }
            }
            lastBandMaxMs_ = timed ? slowest : lastBandMaxMs_;
        }

        if (timing) {
            std::fprintf(stderr, "[segment]   clouds.march bands=%u (march %ux%u)\n", bands, mw, mh);
        }
        cut("clouds.march");
        // 2. the temporal resolve (into the history slot not written last frame)
        if (temporal) {
            const int write = 1 - historyIndex_;
            // with no usable history the resolve reads the march itself (weight 0), so the slot is still written
            const wgpu::TextureView& prev = historyUsable || round > 0 ? historyView_[historyIndex_] : marchColorView_;
            pass("clouds.resolve", {historyView_[write]}, false, resolve_,
                 group("clouds-resolve", resolveLayout_,
                       {bufferEntry(0, frameBuf), bufferEntry(1, uniforms_), viewEntry(2, marchColorView_),
                        viewEntry(3, marchDepthView_), viewEntry(4, prev), samplerEntryOf(5, clampSampler_)}));
            historyIndex_ = write;
            result = historyView_[write];
            historyValid_ = true;
        } else {
            historyValid_ = false;
        }
        cut("clouds.resolve");
        if (!last) {
            const std::string name = fmt::format("clouds converge {}/{}", round + 1, rounds);
            if (slicer != nullptr) {
                if (!slicer->cutAndWait(*f.encoder, name)) {
                    historyValid_ = false;
                    return;
                }
            } else {
                static_cast<void>(context_->runChecked(*f.encoder, name));
                *f.encoder = device.CreateCommandEncoder();
            }
        }
    } // ADR-3441: the rounds
    lastViewProj_ = f.viewProj;
    lastTime_ = now;

    // 3. the upsample, composited into HDR
    airColourView_ = result; // ADR-2581
    drawn_ = true;
    composite(result);
    cut("clouds.composite");
}

} // namespace avgen::rendering
