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

TEST_CASE("High takes nothing of the smaller bias and the second look", "[gpu][shadows][adr3376]") {
    // The shaders with both spoiled: a push of a hundred texels, and a second look that finds a caster everywhere. High's
    // picture is the same to the byte, because it never comes to them. Offline's is not, so the spoiled shaders were read.
    const std::filesystem::path source(AVGEN_SHADER_SOURCE_DIR);
    const std::filesystem::path spoiled = std::filesystem::temp_directory_path() / "avgen-adr3376-spoiled";
    std::filesystem::create_directories(spoiled);
    {
        std::ifstream in(source / "shadows.wgsl", std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const auto swap = [&](const std::string& from, const std::string& to) {
            const auto at = text.find(from);
            REQUIRE(at != std::string::npos);
            text.replace(at, from.size(), to);
        };
        swap("return clamp(missing, CASCADE_PUSH_FLOOR, most);", "return 100.0;");
        swap("return 1.0 - clamp(cover * 2.0 - 1.0, 0.0, 1.0);", "return 0.0;");
        std::ofstream(spoiled / "shadows.wgsl", std::ios::binary) << text;
    }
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
