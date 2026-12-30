// A cascade's bias neither loses a small caster's shadow nor shades a lit surface with itself (ADR-3376).
//
// Both halves are held against the sun traced in closed form: a floor, casters that are boxes, and one directional light.
// A pixel counts as shadowed when its ray to the sun still meets a box that is `kMarginTexels` smaller in height and length
// (not in thickness, which the light crosses), and as lit when it misses every box that is as much larger on every side, so
// the filter's own penumbra is in neither. The visibility is the picture with the light casting divided by the picture with
// it not casting, in scene-linear light, each less the picture with the light out: the scene has a little light of its own
// that no shadow takes away.
//
// The casters are walls 20 cm thick. A far cascade's texel is about 8 cm, and before ADR-3376 the bias and the normal push
// together came to about 9 of them along the light. So the ground close behind such a wall was lit, and went dark as the
// camera drew near. That strip is what the first case reads: the points whose way to the sun leaves the wall again after
// `kStripFrom` to `kStripTo` metres. A map stores the wall's lit side, so that way is all the depth the lookup has.

#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/render_quality.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;

namespace {

constexpr std::uint32_t kWidth = 640;
constexpr std::uint32_t kHeight = 360;
constexpr float kMarginTexels = 2.5f; // the filter's reach: 1.5 texels, and the comparison sampler's own footprint

std::unique_ptr<gpu::Context> makeContext() {
    static bool logInit = false;
    if (!logInit) {
        log::init(log::Level::Warn);
        logInit = true;
    }
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    return std::move(*ctx);
}

struct Box {
    glm::vec3 centre;
    glm::vec3 half;
};

scene::MeshData boxMesh(glm::vec3 half) {
    scene::MeshData m;
    const glm::vec3 n[6] = {{0, 0, 1}, {0, 0, -1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
    for (const glm::vec3 normal : n) {
        const glm::vec3 u =
            std::abs(normal.y) > 0.5f ? glm::vec3(1, 0, 0) : glm::cross(glm::vec3(0, 1, 0), normal);
        const glm::vec3 v = glm::cross(normal, u);
        const glm::vec3 c = normal * half;
        const glm::vec3 du = u * half;
        const glm::vec3 dv = v * half;
        const auto base = static_cast<std::uint32_t>(m.vertices.size());
        m.vertices.push_back({c - du - dv, normal, {0, 0}});
        m.vertices.push_back({c + du - dv, normal, {1, 0}});
        m.vertices.push_back({c + du + dv, normal, {1, 1}});
        m.vertices.push_back({c - du + dv, normal, {0, 1}});
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    return m;
}

// A ball of flat facets with smooth normals, as a scanned or modelled mesh has: the normal the lookup is pushed along is
// not the facet's.
scene::MeshData ballMesh(float radius, int around, int down) {
    scene::MeshData m;
    for (int j = 0; j <= down; ++j) {
        for (int i = 0; i <= around; ++i) {
            const float theta = 3.14159265f * static_cast<float>(j) / static_cast<float>(down);
            const float phi = 6.28318531f * static_cast<float>(i) / static_cast<float>(around);
            const glm::vec3 n(std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi));
            m.vertices.push_back({n * radius, n, {0, 0}});
        }
    }
    const auto row = static_cast<std::uint32_t>(around + 1);
    for (std::uint32_t j = 0; j < static_cast<std::uint32_t>(down); ++j) {
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(around); ++i) {
            const std::uint32_t a = j * row + i;
            m.indices.insert(m.indices.end(), {a, a + 1, a + row, a + 1, a + row + 1, a + row});
        }
    }
    return m;
}

glm::vec3 lightFrom(float elevationDegrees) { // the direction towards the sun: from the left, a little behind
    const float e = glm::radians(elevationDegrees);
    const glm::vec3 flat = glm::normalize(glm::vec3(-1.0f, 0.0f, 0.18f));
    return glm::normalize(flat * std::cos(e) + glm::vec3(0.0f, std::sin(e), 0.0f));
}

scene::Scene baseScene(float elevationDegrees, bool casts) {
    scene::Scene s;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.environment.showSkybox = false;
    s.environment.environmentIntensity = 0.0f;
    s.environment.fallbackAmbient = false;
    s.camera.position = {0.0f, 4.0f, 0.0f};
    s.camera.target = {0.0f, 0.0f, -13.0f};
    s.camera.fovYRadians = 0.9f;
    s.camera.nearPlane = 0.5f;
    s.camera.farPlane = 300.0f;
    scene::PunctualLight key;
    key.name = "key";
    key.type = scene::PunctualLight::Type::Directional;
    key.direction = -lightFrom(elevationDegrees);
    key.color = glm::vec3(1.0f);
    key.intensity = 3.0f;
    key.castsShadow = casts;
    key.contactShadow = false;
    key.softness = 1.0f;
    s.addLight(key);
    return s;
}

template <class E> void matte(E& e) {
    e.material.baseColor = glm::vec3(0.8f);
    e.material.roughness = 1.0f;
    e.material.metallic = 0.0f;
}

// The boxes reach a metre into the floor, so only their sides and tops cast.
scene::Scene floorScene(float elevationDegrees, bool casts, const std::vector<Box>& boxes) {
    scene::Scene s = baseScene(elevationDegrees, casts);
    const auto ground = s.addMesh(boxMesh({150.0f, 0.5f, 150.0f}));
    auto& floor = s.addEntity("floor", ground);
    floor.transform.position = {0.0f, -0.5f, 0.0f};
    matte(floor);
    for (const Box& b : boxes) {
        auto& e = s.addEntity("caster", s.addMesh(boxMesh(b.half)));
        e.transform.position = b.centre;
        matte(e);
    }
    return s;
}

constexpr float kStripFrom = 0.35f;
constexpr float kStripTo = 0.8f;

std::vector<Box> shrines() {
    std::vector<Box> out;
    for (const float z : {-7.0f, -10.0f, -13.5f, -18.0f, -24.0f}) {
        for (const float x : {-6.5f, -1.5f, 3.5f}) {
            out.push_back({{x, 0.25f, z}, {0.1f, 1.25f, 0.9f}}); // 1.5 m above the floor, 20 cm along the light
        }
    }
    return out;
}

// Where a ray leaves the box, or a negative number when it misses it.
float leaves(const glm::vec3& from, const glm::vec3& direction, const Box& box, const glm::vec3& grow) {
    const glm::vec3 half = box.half + grow;
    float enter = 0.0f;
    float leave = 1e9f;
    for (int a = 0; a < 3; ++a) {
        if (half[a] <= 0.0f) {
            return -1.0f;
        }
        const float inv = 1.0f / (std::abs(direction[a]) < 1e-6f ? 1e-6f : direction[a]);
        const float t0 = (box.centre[a] - half[a] - from[a]) * inv;
        const float t1 = (box.centre[a] + half[a] - from[a]) * inv;
        enter = std::max(enter, std::min(t0, t1));
        leave = std::min(leave, std::max(t0, t1));
    }
    return enter < leave ? leave : -1.0f;
}

bool meets(const glm::vec3& from, const glm::vec3& direction, const Box& box, float grow) {
    return leaves(from, direction, box, glm::vec3(grow)) > 0.0f;
}

struct Tier {
    const char* name;
    std::uint32_t cascades;
    bool pcss;
    bool mask;
};

struct Pair {
    gpu::ImageF lit;
    gpu::ImageF shadowed;
    gpu::ImageF out; // the light switched off
    std::vector<rendering::ShadowView> views;
    // What the light adds to a pixel when it casts no shadow, and the share of that which its shadow leaves.
    [[nodiscard]] float light(std::uint32_t x, std::uint32_t y) const { return lit.pixel(x, y)[1] - out.pixel(x, y)[1]; }
    [[nodiscard]] float visibility(std::uint32_t x, std::uint32_t y) const {
        return (shadowed.pixel(x, y)[1] - out.pixel(x, y)[1]) / light(x, y);
    }
};

Pair renderPair(gpu::Context& ctx, gpu::ShaderLibrary& shaders, const Tier& tier, const scene::Scene& lit,
                const scene::Scene& shadowed, std::uint32_t resolution = 2048) {
    Pair out;
    scene::Scene unlit = lit;
    unlit.lights[0].intensity = 0.0f;
    const auto take = [&](const scene::Scene& s, bool casts, gpu::ImageF& into) {
        rendering::SceneRenderer renderer(ctx, shaders);
        REQUIRE(renderer.init().has_value());
        rendering::QualitySettings q = rendering::QualitySettings::forTier(
            tier.pcss ? rendering::QualityTier::Realtime : rendering::QualityTier::Preview);
        q.shadowResolution = resolution;
        q.cascadeCount = tier.cascades;
        q.contactShadows = false;
        q.ambientOcclusion = false;
        renderer.setQualitySettings(q);
        rendering::SceneRenderer::PassToggles toggles;
        toggles.shadowMask = tier.mask;
        renderer.setPassToggles(toggles);
        FrameTime time;
        time.deltaTime = 1.0 / 60.0;
        auto image = renderer.renderToImageFloat(s, time, kWidth, kHeight);
        REQUIRE(image.has_value());
        into = std::move(*image);
        if (casts) {
            out.views = renderer.shadows().views();
        }
    };
    take(unlit, false, out.out);
    take(lit, false, out.lit);
    take(shadowed, true, out.shadowed);
    REQUIRE(out.views.size() == tier.cascades);
    return out;
}

struct Eye {
    glm::vec3 position, forward, right, up;
    float tanY;
    explicit Eye(const scene::Scene& s)
        : position(s.camera.position), forward(glm::normalize(s.camera.target - s.camera.position)),
          right(glm::normalize(glm::cross(forward, glm::vec3(0, 1, 0)))), up(glm::cross(right, forward)),
          tanY(std::tan(s.camera.fovYRadians * 0.5f)) {}
    // Has a forward part of 1, so a distance along it is a view depth.
    [[nodiscard]] glm::vec3 ray(std::uint32_t x, std::uint32_t y) const {
        const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kWidth) * 2.0f - 1.0f;
        const float v = 1.0f - (static_cast<float>(y) + 0.5f) / static_cast<float>(kHeight) * 2.0f;
        return forward + right * (u * tanY * static_cast<float>(kWidth) / static_cast<float>(kHeight)) + up * (v * tanY);
    }
};

struct Tally {
    double sum = 0.0;
    std::uint32_t count = 0;
    std::uint32_t dim = 0; // under 0.9
    void add(float visibility) {
        sum += visibility;
        ++count;
        dim += visibility < 0.9f ? 1u : 0u;
    }
    [[nodiscard]] double mean() const { return count > 0 ? sum / count : 0.0; }
    [[nodiscard]] double dimShare() const { return count > 0 ? static_cast<double>(dim) / count : 0.0; }
};

constexpr float kBlend = 0.12f; // CASCADE_BLEND in shaders/shadows.wgsl

// 0 = the first cascade alone, 1 = where it is blended into the second, 2 = past that.
int zoneOf(const std::vector<rendering::ShadowView>& views, float viewDepth) {
    const float split = views[0].farDistance;
    return viewDepth > split ? 2 : viewDepth > split - (split - views[0].nearDistance) * kBlend ? 1 : 0;
}

const Tier kTiers[] = {{"two cascades", 2, false, false},
                       {"two cascades, through the mask", 2, false, true},
                       {"three cascades with soft shadows", 3, true, false}};
const char* const kZones[] = {"near", "crossfade", "far"};

// The floor around the boxes: where the traced sun says it is well inside a shadow, and where it says it is clear of all of them.
struct Floor {
    Tally core[3];
    Tally open[3];
    void measure(const Pair& pair, const Eye& eye, const glm::vec3& sun, const std::vector<Box>& boxes);
};

void Floor::measure(const Pair& pair, const Eye& eye, const glm::vec3& sun, const std::vector<Box>& boxes) {
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const glm::vec3 ray = eye.ray(x, y);
            if (ray.y >= -1e-3f) {
                continue;
            }
            const float depth = -eye.position.y / ray.y;
            if (depth > 26.0f || depth > pair.views.back().farDistance * 0.7f) {
                continue; // past the last row, or where the shadows themselves end
            }
            const glm::vec3 p = eye.position + ray * depth;
            float texel = 0.0f;
            for (const rendering::ShadowView& v : pair.views) {
                texel = v.texelWorldSize; // this depth's, or the next one's where the two are blended
                if (depth <= v.farDistance * (1.0f - kBlend)) {
                    break;
                }
            }
            const float margin = kMarginTexels * texel;
            bool hidden = pair.light(x, y) < 1e-3f;
            bool inside = false;
            bool outside = true;
            for (const Box& b : boxes) {
                hidden = hidden || meets(eye.position, ray, b, 0.05f); // the pixel shows a box, or the floor under one
                const float depthOfWall = leaves(p, sun, b, {0.0f, -margin, -margin});
                inside = inside || (depthOfWall > kStripFrom && depthOfWall < kStripTo);
                outside = outside && !meets(p, sun, b, margin);
            }
            if (hidden || (!inside && !outside)) {
                continue;
            }
            (inside ? core : open)[zoneOf(pair.views, depth)].add(pair.visibility(x, y));
        }
    }
}

} // namespace

TEST_CASE("a small caster keeps its shadow in every cascade, and lit ground stays lit", "[gpu][shadows][adr3376]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const Tier tier = GENERATE(from_range(std::begin(kTiers), std::end(kTiers)));
    const float elevation = GENERATE(25.0f, 35.0f, 50.0f);
    const std::vector<Box> boxes = shrines();
    const scene::Scene lit = floorScene(elevation, false, boxes);
    const scene::Scene dark = floorScene(elevation, true, boxes);
    const Pair pair = renderPair(*ctx, shaders, tier, lit, dark);
    const Eye eye(dark);
    const glm::vec3 sun = lightFrom(elevation);

    Floor floor;
    floor.measure(pair, eye, sun, boxes);
    const auto& [core, open] = floor;
    for (int z = 0; z < 3; ++z) {
        CAPTURE(tier.name, elevation, kZones[z], core[z].count, core[z].mean(), open[z].count, open[z].mean(),
                open[z].dimShare());
        if (z == 2) { // the zone the fix is for; the first split falls before the first row with three cascades
            CHECK(open[z].count > 2000u);
            CHECK(core[z].count > 40u);
        }
        if (open[z].count > 400u) {
            CHECK(open[z].mean() > 0.99);
            CHECK(open[z].dimShare() < 0.015);
        }
        if (core[z].count > 40u) {
            // The half-size mask reads up to 0.036 beside an edge. The crossfade blends two zones that both have the shadow, so
            // it should have it whole: 0.0015 at most. It is 0.068 with the old lookup, and was 0.06 while the second look
            // answered for only one of the two.
            CHECK(core[z].mean() < (z == 1 ? 0.01 : 0.06));
        }
    }
}

TEST_CASE("the nearest cascade takes the second look too", "[gpu][shadows][adr3376]") {
    // With a coarse map, so that the nearest cascade's texel is large beside the distance from the walls to their shadows. It
    // was left out at first, and a shadow that was dark in the second cascade faded as the camera came near.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const float elevation = 25.0f;
    const std::vector<Box> boxes = shrines();
    const scene::Scene dark = floorScene(elevation, true, boxes);
    const Pair pair = renderPair(*ctx, shaders, kTiers[1], floorScene(elevation, false, boxes), dark, 256);
    Floor floor;
    floor.measure(pair, Eye(dark), lightFrom(elevation), boxes);
    const Tally& core = floor.core[0];
    const Tally& open = floor.open[0];
    CAPTURE(pair.views[0].texelWorldSize, core.count, core.mean(), open.count, open.mean(), open.dimShare());
    CHECK(core.count > 100u);
    CHECK(core.mean() < 0.1);
    CHECK(open.mean() > 0.99);
    CHECK(open.dimShare() < 0.015);
}

TEST_CASE("a faceted ball with smooth normals does not shade its own lit side", "[gpu][shadows][adr3376]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const Tier tier = GENERATE(from_range(std::begin(kTiers), std::end(kTiers)));
    const float elevation = GENERATE(20.0f, 45.0f);
    constexpr float kRadius = 1.6f;
    const glm::vec3 centres[] = {{-2.6f, 1.2f, -7.5f}, {0.4f, 1.2f, -11.0f}, {4.5f, 1.2f, -17.0f}, {-6.0f, 1.2f, -20.0f}};
    const auto build = [&](bool casts) {
        scene::Scene s = floorScene(elevation, casts, {});
        const auto ball = s.addMesh(ballMesh(kRadius, 28, 14));
        for (const glm::vec3& c : centres) {
            auto& e = s.addEntity("ball", ball);
            e.transform.position = c;
            matte(e);
        }
        return s;
    };
    const scene::Scene lit = build(false);
    const scene::Scene dark = build(true);
    const Pair pair = renderPair(*ctx, shaders, tier, lit, dark);
    const Eye eye(dark);
    const glm::vec3 sun = lightFrom(elevation);

    Tally side;
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const glm::vec3 ray = glm::normalize(eye.ray(x, y));
            float nearest = 1e9f;
            glm::vec3 centre{0.0f};
            for (const glm::vec3& c : centres) { // a little inside the true ball, so a silhouette is not counted
                const glm::vec3 o = eye.position - c;
                const float b = glm::dot(o, ray);
                const float d = b * b - glm::dot(o, o) + kRadius * kRadius * 0.94f;
                if (d > 0.0f && -b - std::sqrt(d) < nearest) {
                    nearest = -b - std::sqrt(d);
                    centre = c;
                }
            }
            if (nearest > 1e8f || pair.light(x, y) < 1e-3f) {
                continue;
            }
            const glm::vec3 p = eye.position + ray * nearest;
            if (p.y < 0.3f || glm::dot(glm::normalize(p - centre), sun) < 0.25f) {
                continue; // beside the floor, or turning into its own shade
            }
            bool other = false;
            for (const glm::vec3& c : centres) {
                if (c != centre) {
                    const glm::vec3 o = p - c;
                    const float b = glm::dot(o, sun);
                    other = other || (b < 0.0f && b * b - glm::dot(o, o) + 4.0f * kRadius * kRadius > 0.0f);
                }
            }
            if (!other) {
                side.add(pair.visibility(x, y));
            }
        }
    }
    CAPTURE(tier.name, elevation, side.count, side.mean(), side.dimShare());
    CHECK(side.count > 3000u);
    CHECK(side.mean() > 0.99);
    CHECK(side.dimShare() < 0.01);
}

TEST_CASE("a scene can raise the number of cascades and not lower it, and Draft and the live ladder still can",
          "[gpu][shadows][adr3376]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    const auto count = [&](rendering::QualityTier tier, std::uint32_t asked, std::uint32_t ceiling, bool draft) {
        rendering::SceneRenderer renderer(*ctx, shaders);
        REQUIRE(renderer.init().has_value());
        rendering::QualitySettings q = rendering::QualitySettings::forTier(tier);
        q.cascadeCeiling = ceiling;
        renderer.setQualitySettings(q);
        if (draft) {
            rendering::DraftRequest request;
            request.mode = rendering::ViewMode::Draft;
            REQUIRE(renderer.setDraft(request).empty());
        }
        scene::Scene s = floorScene(40.0f, true, {});
        s.environment.shadowCascades = asked;
        REQUIRE(renderer.renderToImage(s, FrameTime{}, 64, 64).has_value());
        return renderer.shadows().stats().cascades;
    };
    using rendering::QualityTier;
    CHECK(count(QualityTier::High, 2, 4, false) == 4u); // the scene's 2 used to win, in final renders as well
    CHECK(count(QualityTier::Preview, 4, 4, false) == 4u);
    CHECK(count(QualityTier::High, 0, 4, false) == 4u);
    CHECK(count(QualityTier::Realtime, 4, 2, false) == 2u); // the live ladder's rung
    CHECK(count(QualityTier::High, 4, 4, true) == 1u);
}

TEST_CASE("one pass takes the second look at the cascades: the mask, or a pass of its own", "[gpu][shadows][adr3376]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    const scene::Scene s = floorScene(40.0f, true, shrines());
    const auto widthAt = [&](rendering::QualityTier tier, std::uint32_t ceiling) {
        rendering::QualitySettings q = rendering::QualitySettings::forTier(tier);
        q.cascadeCeiling = ceiling;
        renderer.setQualitySettings(q);
        REQUIRE(renderer.renderToImage(s, FrameTime{}, 128, 128).has_value());
        CHECK_FALSE((renderer.closeCasters().active() && renderer.shadowMask().active()));
        return renderer.closeCasters().active() ? renderer.closeCasters().stats().width : 0u;
    };
    using rendering::QualityTier;
    CHECK(widthAt(QualityTier::Realtime, 4) == 0u); // the mask takes it
    CHECK(widthAt(QualityTier::Offline, 4) == 128u); // a sample for every pixel
    CHECK(widthAt(QualityTier::Offline, 1) == 0u);   // one cascade is Draft's, which is after speed
    CHECK(widthAt(QualityTier::High, 4) == 0u);      // and High keeps the lookup it had
}

namespace {

// A folder with a shadows.wgsl in which each `first` is replaced with its `second`. The caller removes it.
std::filesystem::path spoiledShadows(const char* name, const std::vector<std::pair<std::string, std::string>>& swaps) {
    const std::filesystem::path folder = std::filesystem::temp_directory_path() / name;
    std::filesystem::create_directories(folder);
    std::ifstream in(std::filesystem::path(AVGEN_SHADER_SOURCE_DIR) / "shadows.wgsl", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    for (const auto& [was, becomes] : swaps) {
        const auto at = text.find(was);
        REQUIRE(at != std::string::npos);
        text.replace(at, was.size(), becomes);
    }
    std::ofstream(folder / "shadows.wgsl", std::ios::binary) << text;
    return folder;
}

} // namespace

TEST_CASE("High takes nothing of the smaller bias and the second look", "[gpu][shadows][adr3376]") {
    // The shaders with both spoiled: a push of a hundred texels, and a second look that finds a caster everywhere. High's
    // picture is the same to the byte, because it never comes to them. Offline's is not, so the spoiled shaders were read.
    const std::filesystem::path source(AVGEN_SHADER_SOURCE_DIR);
    const std::filesystem::path spoiled = spoiledShadows(
        "avgen-adr3376-spoiled", {{"return clamp(missing, CASCADE_PUSH_FLOOR, most);", "return 100.0;"},
                                  {"return 1.0 - clamp(cover * 2.0 - 1.0, 0.0, 1.0);", "return 0.0;"}});
    auto ctx = makeContext();
    const auto picture = [&](std::vector<std::filesystem::path> from, rendering::QualityTier tier) {
        gpu::ShaderLibrary shaders(*ctx, std::move(from));
        rendering::SceneRenderer renderer(*ctx, shaders);
        REQUIRE(renderer.init().has_value());
        renderer.setQuality(tier);
        scene::Scene s = floorScene(35.0f, true, shrines());
        s.environment.shadowCascades = 4;
        auto image = renderer.renderToImage(s, FrameTime{}, kWidth, kHeight);
        REQUIRE(image.has_value());
        CHECK(renderer.shadows().stats().cascades == 4u);
        return gpu::hashImage(*image);
    };
    using rendering::QualityTier;
    CHECK(picture({source}, QualityTier::High) == picture({spoiled, source}, QualityTier::High));
    CHECK(picture({source}, QualityTier::Offline) != picture({spoiled, source}, QualityTier::Offline));
    std::filesystem::remove_all(spoiled);
}

// ---- ADR-3377: the contact march meets the surface it starts on ----

namespace {

// Towards a sun ahead of the camera and to its left. The march then goes away from the eye, behind what the depth buffer
// shows, which is where a surface can meet itself. With the sun behind the camera it cannot.
glm::vec3 lightAhead(float elevationDegrees, float leftDegrees) {
    const float e = glm::radians(elevationDegrees);
    const float a = glm::radians(leftDegrees);
    return {-std::cos(e) * std::sin(a), std::sin(e), -std::cos(e) * std::cos(a)};
}

struct ContactPair {
    gpu::ImageF off; // with the light off, so what is left is the scene's own
    gpu::ImageF without;
    gpu::ImageF with;
    // The share of the light that is left where there was any, for the pixels `counts` says to count.
    template <class F> [[nodiscard]] Tally lit(F&& counts) const {
        Tally out;
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            for (std::uint32_t x = 0; x < kWidth; ++x) {
                const float rest = off.pixel(x, y)[1];
                const float before = without.pixel(x, y)[1] - rest;
                if (before > 1e-2f && counts(x, y)) {
                    out.add((with.pixel(x, y)[1] - rest) / before);
                }
            }
        }
        return out;
    }
};

ContactPair renderContact(gpu::Context& ctx, gpu::ShaderLibrary& shaders, scene::Scene s, std::uint32_t steps) {
    s.lights[0].contactShadow = true;
    s.lights[0].castsShadow = false; // no map, so the march is the only shadow
    s.post.bloomEnabled = false; // it would light what is dark
    ContactPair out;
    for (gpu::ImageF* into : {&out.without, &out.with, &out.off}) {
        if (into == &out.off) {
            s.lights[0].intensity = 0.0f;
        }
        rendering::SceneRenderer renderer(ctx, shaders);
        REQUIRE(renderer.init().has_value());
        rendering::QualitySettings q = rendering::QualitySettings::forTier(rendering::QualityTier::Realtime);
        q.ambientOcclusion = false;
        q.contactShadows = into == &out.with;
        q.contactSteps = steps;
        renderer.setQualitySettings(q);
        FrameTime time;
        time.deltaTime = 1.0 / 60.0;
        auto image = renderer.renderToImageFloat(s, time, kWidth, kHeight);
        REQUIRE(image.has_value());
        *into = std::move(*image);
    }
    return out;
}

gpu::ShaderLibrary rendersShaders(gpu::Context& ctx) {
    return gpu::ShaderLibrary(ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)}).forRenders();
}

} // namespace

TEST_CASE("a coarse mesh with smooth normals gets no contact shadow from its own facets", "[gpu][shadows][adr3377]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders = rendersShaders(*ctx);
    const std::uint32_t steps = GENERATE(12u, 24u); // more steps made it worse
    const bool point = GENERATE(false, true);
    scene::Scene s = baseScene(35.0f, false);
    s.lights[0].direction = -lightAhead(20.0f, 45.0f);
    if (point) {
        s.lights[0].type = scene::PunctualLight::Type::Point;
        s.lights[0].position = {-12.0f, 7.0f, -22.0f};
        s.lights[0].range = 60.0f;
        s.lights[0].intensity = 400.0f;
    }
    // Nothing else is in the picture, and a ball is convex, so every contact shadow in it is false.
    const auto ball = s.addMesh(ballMesh(1.6f, 9, 6));
    for (const glm::vec3 c : {glm::vec3{-2.4f, 1.5f, -7.0f}, glm::vec3{2.2f, 1.2f, -9.0f}, glm::vec3{-1.0f, 0.5f, -14.0f}}) {
        auto& e = s.addEntity("boulder", ball);
        e.transform.position = c;
        matte(e);
    }
    const Tally lit = renderContact(*ctx, shaders, s, steps).lit([](auto, auto) { return true; });
    INFO(steps << " steps, point " << point << ": " << lit.count << " lit, " << lit.mean() << " left, dim " << lit.dimShare());
    CHECK(lit.count > 4000u);
    CHECK(lit.mean() > 0.99);
    CHECK(lit.dimShare() < 0.01);
}

namespace {

// A lumpy stone of flat facets with smooth normals: not convex, so one facet can stand above the plane of the next.
scene::MeshData lumpMesh(float radius, int around, int down, float lumps, float phase) {
    scene::MeshData m = ballMesh(radius, around, down);
    std::vector<glm::vec3> sum(m.vertices.size(), glm::vec3(0.0f));
    const auto at = [&](std::uint32_t v) { // the pole and the seam are one vertex each
        const std::uint32_t row = static_cast<std::uint32_t>(around) + 1;
        const std::uint32_t j = v / row;
        const std::uint32_t i = v % row;
        return j == 0 || j == static_cast<std::uint32_t>(down) ? j * row : j * row + i % static_cast<std::uint32_t>(around);
    };
    for (std::uint32_t v = 0; v < m.vertices.size(); ++v) {
        const std::uint32_t row = static_cast<std::uint32_t>(around) + 1;
        const auto j = static_cast<float>(v / row);
        if (at(v) % row != 0 || (v / row != 0 && v / row != static_cast<std::uint32_t>(down))) {
            const float turn = 6.28318531f * static_cast<float>(at(v) % row) / static_cast<float>(around);
            m.vertices[v].position *= 1.0f + lumps * std::sin(2.4f * j + phase) * std::cos(3.0f * turn + 1.7f * j);
        }
    }
    for (std::size_t k = 0; k + 2 < m.indices.size(); k += 3) {
        const glm::vec3 p = m.vertices[m.indices[k]].position;
        glm::vec3 n = glm::cross(m.vertices[m.indices[k + 1]].position - p, m.vertices[m.indices[k + 2]].position - p);
        n = glm::dot(n, p) < 0.0f ? -n : n;
        for (std::size_t c = 0; c < 3; ++c) {
            sum[at(m.indices[k + c])] += n;
        }
    }
    for (std::uint32_t v = 0; v < m.vertices.size(); ++v) {
        m.vertices[v].normal = glm::normalize(sum[at(v)]);
    }
    return m;
}

} // namespace

TEST_CASE("a facet turned away from the light gets no contact shadow from the stone it is part of", "[gpu][shadows][adr3377]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders = rendersShaders(*ctx);
    const std::uint32_t steps = GENERATE(12u, 24u);
    const glm::vec3 sun = lightAhead(35.0f, 90.0f);
    scene::Scene s = baseScene(35.0f, false);
    s.lights[0].direction = -sun;
    s.camera.position = {0.0f, 1.8f, 0.0f};
    s.camera.target = {0.0f, 0.4f, -5.5f};
    std::vector<std::array<glm::vec3, 3>> facets;
    float phase = 0.0f;
    for (const float z : {-4.5f, -6.5f}) {
        for (const float x : {-2.4f, -0.8f, 0.8f, 2.4f}) {
            const scene::MeshData mesh = lumpMesh(0.6f, 12, 8, 0.3f, phase);
            phase += 1.0f;
            const glm::vec3 at(x, 0.4f, z);
            for (std::size_t k = 0; k + 2 < mesh.indices.size(); k += 3) {
                facets.push_back({mesh.vertices[mesh.indices[k]].position + at, mesh.vertices[mesh.indices[k + 1]].position + at,
                                  mesh.vertices[mesh.indices[k + 2]].position + at});
            }
            auto& e = s.addEntity("stone", s.addMesh(mesh));
            e.transform.position = at;
            matte(e);
        }
    }
    const Eye eye(s);
    // Whether the nearest facet on this pixel's ray is turned away from the sun.
    const auto turnedAway = [&](std::uint32_t x, std::uint32_t y) {
        const glm::vec3 ray = eye.ray(x, y);
        float nearest = 1e9f;
        bool away = false;
        for (const auto& [a, b, c] : facets) {
            const glm::vec3 e1 = b - a;
            const glm::vec3 e2 = c - a;
            const glm::vec3 h = glm::cross(ray, e2);
            const float det = glm::dot(e1, h);
            if (std::abs(det) < 1e-9f) {
                continue;
            }
            const glm::vec3 from = eye.position - a;
            const float u = glm::dot(from, h) / det;
            const glm::vec3 q = glm::cross(from, e1);
            const float v = glm::dot(ray, q) / det;
            const float t = glm::dot(e2, q) / det;
            if (u >= 0.0f && v >= 0.0f && u + v <= 1.0f && t > 0.05f && t < nearest) {
                nearest = t;
                const glm::vec3 n = glm::cross(e1, e2);
                away = glm::dot(n, sun) * -glm::dot(n, ray) <= 0.0f;
            }
        }
        return away;
    };
    const Tally lit = renderContact(*ctx, shaders, s, steps).lit(turnedAway);
    INFO(steps << " steps: " << lit.count << " lit by the smooth normal alone, " << lit.mean() << " left");
    CHECK(lit.count > 1500u);
    CHECK(lit.mean() > 0.97);
}

TEST_CASE("far flat ground gets no contact shadow from itself", "[gpu][shadows][adr3377]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders = rendersShaders(*ctx);
    const std::uint32_t steps = GENERATE(12u, 24u);
    const float elevation = GENERATE(6.0f, 25.0f);
    // Nothing stands on it, so every contact shadow in the picture is false.
    scene::Scene s = floorScene(elevation, false, {});
    s.lights[0].direction = -lightAhead(elevation, 45.0f);
    s.camera.position = {0.0f, 1.25f, 0.0f};
    s.camera.target = {0.0f, 0.6f, -6.0f};
    const Tally lit = renderContact(*ctx, shaders, s, steps).lit([](auto, auto) { return true; });
    INFO(steps << " steps, sun at " << elevation << ": " << lit.count << " lit, " << lit.dim << " dim");
    CHECK(lit.count > 10000u);
    CHECK(lit.dim == 0u);
}

TEST_CASE("thin things keep their contact shadow on the ground, under a low light as well", "[gpu][shadows][adr3377]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders = rendersShaders(*ctx);
    const std::uint32_t steps = GENERATE(12u, 24u);
    const float elevation = GENERATE(10.0f, 25.0f, 50.0f);
    std::vector<Box> posts;
    for (const float z : {-2.4f, -3.2f, -4.0f}) {
        for (const float x : {-1.2f, -0.4f, 0.4f, 1.2f}) {
            posts.push_back({{x, 0.25f, z}, {0.03f, 0.45f, 0.06f}});
        }
    }
    const glm::vec3 sun = lightAhead(elevation, 60.0f);
    scene::Scene s = floorScene(elevation, false, posts);
    s.lights[0].direction = -sun;
    s.camera.position = {0.0f, 1.2f, 0.0f};
    s.camera.target = {0.0f, 0.0f, -3.0f};
    const Eye eye(s);
    const Tally foot = renderContact(*ctx, shaders, s, steps).lit([&](std::uint32_t x, std::uint32_t y) {
        const glm::vec3 ray = eye.ray(x, y);
        if (ray.y >= -1e-3f) {
            return false;
        }
        const float depth = -eye.position.y / ray.y;
        const glm::vec3 p = eye.position + ray * depth;
        // Within the first third of the ray, before the march fades (shaders/shadows.wgsl, contactShadow).
        const float reach = 0.6f * std::max(depth * 0.05f, 0.25f) * 0.33f;
        bool near = false;
        for (const Box& b : posts) {
            if (meets(p, -ray, b, 0.01f)) { // it stands between the eye and the ground
                return false;
            }
            const Box within{b.centre, b.half - glm::vec3(0.012f)};
            near = near || (meets(p, sun, within, 0.0f) && meets(p + sun * reach, -sun, within, 0.0f));
        }
        return near;
    });
    INFO(steps << " steps, sun at " << elevation << ": " << foot.count << " pixels, " << foot.mean() << " left");
    CHECK(foot.count > 12u); // under the high light most of it is hidden behind the posts
    CHECK(foot.mean() < 0.05);
}

TEST_CASE("the live view takes nothing of what a render's contact march does", "[gpu][shadows][adr3377]") {
    // Both rules spoiled, so that the march never finds anything. The live view's picture is the same to the byte.
    const std::filesystem::path source(AVGEN_SHADER_SOURCE_DIR);
    const std::filesystem::path spoiled = spoiledShadows(
        "avgen-adr3377-spoiled",
        {{"return smoothstep(0.0, 0.5, dot(facet, toLight) / max(dot(normal, toLight), 1e-3));", "return 0.0;"},
         {"return dot(frame.cameraPos.xyz + along * sampled - worldPos, plane);", "return -1.0;"}});
    auto ctx = makeContext();
    const auto picture = [&](std::vector<std::filesystem::path> dirs, bool render) {
        const gpu::ShaderLibrary live(*ctx, std::move(dirs));
        gpu::ShaderLibrary shaders = render ? live.forRenders() : live;
        rendering::SceneRenderer renderer(*ctx, shaders);
        REQUIRE(renderer.init().has_value());
        renderer.setQuality(rendering::QualityTier::High);
        scene::Scene s = floorScene(35.0f, true, shrines());
        s.lights[0].contactShadow = true;
        auto image = renderer.renderToImage(s, FrameTime{}, kWidth, kHeight);
        REQUIRE(image.has_value());
        return gpu::hashImage(*image);
    };
    CHECK(picture({source}, false) == picture({spoiled, source}, false));
    CHECK(picture({source}, true) != picture({spoiled, source}, true)); // and the spoiled shaders were read
    std::filesystem::remove_all(spoiled);
}
