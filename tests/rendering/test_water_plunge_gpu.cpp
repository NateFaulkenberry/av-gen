// What a falls does where it lands (ADR-3199): the boil and rings on the water there, and the spray over it.

#include "support/water_bench.hpp"
#include "support/water_shader_variant.hpp"

#include "gpu/readback.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/contact_answers.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::testsupport;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kWide = 480;
constexpr std::uint32_t kHigh = 270;

// A curtain 2 m wide and `drop` tall landing on a dark pool, seen from the pool. The curtain is its own surface.
const glm::vec3 kBall{0.3f, 0.5f, 0.8f};
struct Look {
    float splash = 1.0f;
    float drop = 2.0f;
    float cascade = 0.0f;
    float mirror = 0.0f; // the pool's frame reflection
    float ball = 0.0f;   // the radius of a black ball before the falls, at `kBall`
    glm::vec3 foam{0.9f, 0.9f, 0.9f};
    std::vector<scene::WaterContact> ripples; // rings where something touched the pool (ADR-3238)
    glm::vec3 eye{0.0f, 1.2f, 6.0f};
    glm::vec3 target{0.0f, 0.4f, 0.0f};
};

scene::Scene fallsScene(const Look& look) {
    scene::Scene s;
    s.answers.ripples = look.ripples;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.camera.position = look.eye;
    s.camera.target = look.target;
    s.camera.farPlane = 200.0f;
    scene::Entity& bed = s.addEntity("bed", s.addMesh(scene::makePlane(20.0f, 4)));
    bed.transform.position = {0.0f, -1.0f, 0.0f};
    bed.material.baseColor = glm::vec3(0.0f);
    bed.material.roughness = 1.0f;

    if (look.ball > 0.0f) {
        scene::Entity& ball = s.addEntity("ball", s.addMesh(scene::makeUvSphere(look.ball, 48, 32)));
        ball.transform.position = kBall;
        ball.material.baseColor = glm::vec3(0.0f);
        ball.material.roughness = 1.0f;
    }

    scene::WaterSettings pool;
    pool.shallowColor = glm::vec3(0.002f);
    pool.deepColor = glm::vec3(0.002f);
    pool.maxOpacity = 1.0f;
    pool.reflection = 0.0f;
    pool.fresnel = look.mirror;
    pool.specular = 0.0f;
    pool.foam = 0.0f;
    pool.foamColor = {0.0f, 0.0f, 1.0f}; // blue: not the colour the splash should be
    pool.ripple = 0.0f;
    pool.ssr = look.mirror;
    scene::Entity& pond = s.addEntity("pond", s.addMesh(scene::makePlane(10.0f, 2)));
    pond.style = scene::MeshStyle::Water;
    pond.material.program = "pond";
    pond.material.doubleSided = true;
    s.waters.push_back({"pond", pool, 0.05f});

    scene::MeshData sheet;
    const glm::vec3 lane(0.0f, 1.0f, 1.0f);
    for (const glm::vec3 p : {glm::vec3(-1, look.drop, 0), glm::vec3(1, look.drop, 0), glm::vec3(-1, -0.3f, 0),
                              glm::vec3(1, -0.3f, 0)}) {
        sheet.vertices.push_back({p, lane, {0.0f, 0.0f}});
    }
    sheet.indices = {0, 2, 1, 1, 2, 3};
    scene::WaterSettings falling = pool;
    falling.foamColor = look.foam;
    falling.splash = look.splash;
    falling.flow = 0.6f;
    falling.cascade = look.cascade;
    falling.ssr = 0.0f;
    falling.fresnel = 0.0f;
    scene::Entity& falls = s.addEntity("falls", s.addMesh(std::move(sheet)));
    falls.style = scene::MeshStyle::Water;
    falls.material.program = "falls";
    falls.material.doubleSided = true;
    s.waters.push_back({"falls", falling, 0.6f});
    return s;
}

struct Arm {
    std::unique_ptr<gpu::ShaderLibrary> shaders;
    std::unique_ptr<rendering::SceneRenderer> renderer;
};

struct Bench {
    std::unique_ptr<gpu::Context> ctx = makeWaterContext();

    Arm arm(std::vector<fs::path> dirs = {}) {
        dirs.push_back(waterShaderDir());
        Arm a;
        a.shaders = std::make_unique<gpu::ShaderLibrary>(*ctx, dirs);
        a.renderer = std::make_unique<rendering::SceneRenderer>(*ctx, *a.shaders);
        REQUIRE(a.renderer->init().has_value());
        a.renderer->setPassToggles(waterQuantitativeToggles());
        return a;
    }

    gpu::ImageF render(Arm& a, const Look& look, double seconds, bool fresh = true) {
        FrameTime time{};
        time.renderTime = seconds;
        time.deltaTime = 1.0 / 60.0;
        if (fresh) {
            a.renderer->resetTemporalHistory();
        }
        auto image = a.renderer->renderToImageFloat(fallsScene(look), time, kWide, kHigh);
        REQUIRE(image.has_value());
        return std::move(*image);
    }
};

glm::vec2 project(const Look& look, glm::vec3 p) {
    scene::Scene s;
    s.camera.position = look.eye;
    s.camera.target = look.target;
    s.camera.farPlane = 200.0f;
    const glm::vec4 clip = s.camera.projection(static_cast<float>(kWide) / kHigh) * s.camera.view() * glm::vec4(p, 1.0f);
    const glm::vec2 ndc = glm::vec2(clip) / clip.w;
    return {(ndc.x * 0.5f + 0.5f) * kWide, (0.5f - ndc.y * 0.5f) * kHigh};
}

// The mean colour a frame has over `base` in the box of pixels round two world points.
glm::dvec3 added(const gpu::ImageF& img, const gpu::ImageF& base, const Look& look, glm::vec3 a, glm::vec3 b) {
    const glm::vec2 pa = project(look, a), pb = project(look, b);
    const int x0 = std::clamp(static_cast<int>(std::min(pa.x, pb.x)), 0, static_cast<int>(kWide) - 1);
    const int x1 = std::clamp(static_cast<int>(std::max(pa.x, pb.x)) + 1, 1, static_cast<int>(kWide));
    const int y0 = std::clamp(static_cast<int>(std::min(pa.y, pb.y)), 0, static_cast<int>(kHigh) - 1);
    const int y1 = std::clamp(static_cast<int>(std::max(pa.y, pb.y)) + 1, 1, static_cast<int>(kHigh));
    glm::dvec3 sum(0.0);
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const float* p = img.pixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            const float* q = base.pixel(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
            sum += glm::dvec3(p[0] - q[0], p[1] - q[1], p[2] - q[2]);
        }
    }
    REQUIRE((x1 - x0) * (y1 - y0) > 40);
    return sum / static_cast<double>((x1 - x0) * (y1 - y0));
}

} // namespace

TEST_CASE("a falls boils the pool it lands in and throws spray over it, in its own foam's colour", "[gpu][renderer][water][plunge]") {
    Bench bench;
    Arm live = bench.arm();
    Look look;
    look.foam = {0.9f, 0.3f, 0.1f};
    Look dry = look;
    dry.splash = 0.0f;
    const double t = 5.0;
    const gpu::ImageF base = bench.render(live, dry, t);
    const gpu::ImageF wet = bench.render(live, look, t);
    dumpWater(wet, "plunge");
    const glm::dvec3 foot = added(wet, base, look, {-0.9f, 0.0f, 0.1f}, {0.9f, 0.0f, 0.7f});
    const glm::dvec3 away = added(wet, base, look, {-0.9f, 0.0f, 3.0f}, {0.9f, 0.0f, 4.5f});
    INFO("at the foot " << foot.r << " " << foot.g << " " << foot.b << ", well away " << away.r);
    CHECK(foot.r > 0.1);
    CHECK(foot.r > 2.0 * foot.b); // the falls' colour, not the pool's
    CHECK(std::abs(away.r) < 0.05 * foot.r);
    // Spray stands above the water beside the curtain, where there is nothing but black behind it.
    const auto lit = [&](const gpu::ImageF& img, float lo, float hi) {
        double most = 0.0;
        for (const float side : {-1.0f, 1.0f}) {
            most += added(img, base, look, {side * 1.05f, lo, 0.2f}, {side * 1.5f, hi, 0.2f}).r;
        }
        return most;
    };
    const double low = lit(wet, 0.1f, 0.35f), high = lit(wet, 1.2f, 1.8f);
    INFO("spray just over the water " << low << ", high beside the falls " << high);
    CHECK(low > 1e-4);
    CHECK(high < 0.05 * low);
    // A taller falls does more; a stronger setting does too.
    Look small = look;
    small.drop = 0.5f;
    Look smallDry = small;
    smallDry.splash = 0.0f;
    const double little = added(bench.render(live, small, t), bench.render(live, smallDry, t), look, {-1.5f, 0.0f, 0.1f},
                                {1.5f, 0.0f, 1.4f})
                              .r;
    const double big = added(wet, base, look, {-1.5f, 0.0f, 0.1f}, {1.5f, 0.0f, 1.4f}).r;
    INFO("a half-metre falls " << little << ", two metres " << big);
    CHECK(little > 0.005);
    CHECK(big > 1.3 * little);
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("a splash is the same frame however the second is reached, and moves between seconds", "[gpu][renderer][water][plunge]") {
    Bench bench;
    Arm played = bench.arm();
    Arm sought = bench.arm();
    const Look look;
    gpu::ImageF last = bench.render(played, look, 4.0);
    for (int i = 1; i <= 30; ++i) {
        last = bench.render(played, look, 4.0 + i / 60.0, false);
    }
    const gpu::ImageF seek = bench.render(sought, look, 4.0 + 30 / 60.0);
    CHECK(gpu::hashImage(last) == gpu::hashImage(seek));
    CHECK(gpu::hashImage(bench.render(sought, look, 4.0)) != gpu::hashImage(seek));
    // And backwards.
    bench.render(played, look, 9.0, false);
    CHECK(gpu::hashImage(bench.render(played, look, 4.0 + 30 / 60.0, false)) == gpu::hashImage(seek));
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("the pool's foam and the spray do not come and go together", "[gpu][renderer][water][plunge]") {
    // Every drop and every patch of lace is reborn at an instant of its own, so the whole holds steady.
    Bench bench;
    Arm live = bench.arm();
    const Look look;
    std::vector<double> light;
    for (int i = 0; i < 24; ++i) {
        const std::vector<float> l = luminance(bench.render(live, look, 6.0 + 0.17 * i));
        double sum = 0.0;
        for (const float v : l) {
            sum += v;
        }
        light.push_back(sum / static_cast<double>(l.size()));
    }
    const auto [lo, hi] = std::minmax_element(light.begin(), light.end());
    INFO("least " << *lo << ", most " << *hi);
    CHECK(*lo > 0.0);
    CHECK(*hi / *lo < 1.25);
}

TEST_CASE("a falls tears into white at a height of its own at each place across it, and the place keeps it",
          "[gpu][renderer][water][plunge][tear]") {
    Bench bench;
    Arm live = bench.arm();
    Look look;
    look.cascade = 1.0f;
    look.eye = {0.0f, 1.5f, 4.0f};
    look.target = {0.0f, 1.2f, 0.0f};
    // Metres under the lip where each place across the falls turns white: halfway from the white at the lip to
    // the white further down. Strands come
    // and go, so each is read from the mean of many seconds.
    constexpr int kPlaces = 25;
    constexpr int kRows = 100;
    const auto whitens = [&](double from) {
        std::vector<double> sum(static_cast<std::size_t>(kPlaces) * kRows, 0.0);
        for (int i = 0; i < 40; ++i) {
            const gpu::ImageF img = bench.render(live, look, from + 0.37 * i);
            if (i == 0) {
                dumpWater(img, "tear-" + std::to_string(static_cast<int>(from)));
            }
            for (int c = 0; c < kPlaces; ++c) {
                for (int r = 0; r < kRows; ++r) {
                    for (int k = -2; k <= 2; ++k) {
                        const glm::vec2 at = project(look, {-0.84f + 0.07f * static_cast<float>(c) + 0.012f * k,
                                                            look.drop - 0.012f * (static_cast<float>(r) + 0.5f), 0.0f});
                        sum[static_cast<std::size_t>(c * kRows + r)] +=
                            img.pixel(static_cast<std::uint32_t>(at.x), static_cast<std::uint32_t>(at.y))[0];
                    }
                }
            }
        }
        std::vector<double> out;
        for (int c = 0; c < kPlaces; ++c) {
            const double* column = sum.data() + static_cast<std::ptrdiff_t>(c) * kRows;
            double white = 0.0;
            for (int r = kRows - 40; r < kRows; ++r) {
                white += column[r] / 40.0;
            }
            REQUIRE(white > 0.1); // an upright curtain has its strands
            int r = 0;
            const double lip = column[1];
            while (r < kRows && column[r] < 0.5 * (lip + white)) {
                ++r;
            }
            out.push_back(0.012 * r);
        }
        return out;
    };
    const std::vector<double> early = whitens(5.0), late = whitens(60.0);
    double mean = 0.0, spread = 0.0, moved = 0.0;
    for (int c = 0; c < kPlaces; ++c) {
        mean += early[static_cast<std::size_t>(c)] / kPlaces;
    }
    for (int c = 0; c < kPlaces; ++c) {
        spread += std::abs(early[static_cast<std::size_t>(c)] - mean) / kPlaces;
        moved += std::abs(early[static_cast<std::size_t>(c)] - late[static_cast<std::size_t>(c)]) / kPlaces;
    }
    INFO("turns white " << mean << " m under the lip, give or take " << spread << "; a minute later " << moved << " from there");
    CHECK(mean > 0.05);
    CHECK(spread > 0.02);
    CHECK(moved < 0.5 * spread);
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("a pool shows the falls that lands in it, wherever the camera looks, with no straight edge",
          "[gpu][renderer][water][plunge][mirrored]") {
    Bench bench;
    Arm live = bench.arm();
    Look look;
    look.cascade = 1.0f;
    look.mirror = 1.0f;
    look.eye = {0.0f, 1.2f, 6.0f};
    look.target = {0.0f, 0.4f, 0.0f};
    Look none = look;
    none.splash = 0.0f; // no falls the pool knows of
    // Past the churn at the foot: the eye 1.2 m up and 6 m off sees the falls between a third and three fifths of its height
    // mirrored in the water 2.1 to 3 m out.
    const glm::vec3 lo(-0.6f, 0.0f, 2.1f), hi(0.6f, 0.0f, 3.0f);
    const gpu::ImageF with = bench.render(live, look, 5.0);
    const gpu::ImageF without = bench.render(live, none, 5.0);
    dumpWater(with, "mirrored");
    const double seen = added(with, without, look, lo, hi).r;
    const double beside = added(with, without, look, {1.6f, 0.0f, 2.1f}, {2.6f, 0.0f, 3.0f}).r;
    INFO("in the pool under the falls " << seen << ", beside it " << beside);
    CHECK(seen > 0.05);
    CHECK(std::abs(beside) < 0.02 * seen);

    // The sides thin out. Down the mirrored falls' own height the mean over many seconds never steps by much from one
    // pixel to the next across it.
    std::vector<double> across(kWide, 0.0);
    const int top = static_cast<int>(project(look, hi).y), bottom = static_cast<int>(project(look, lo).y);
    REQUIRE(std::abs(bottom - top) > 8);
    for (int i = 0; i < 40; ++i) {
        const double t = 5.0 + 0.37 * i;
        const gpu::ImageF a = bench.render(live, look, t);
        const gpu::ImageF b = bench.render(live, none, t);
        for (std::uint32_t x = 0; x < kWide; ++x) {
            for (int y = std::min(top, bottom); y < std::max(top, bottom); ++y) {
                across[x] += static_cast<double>(a.pixel(x, static_cast<std::uint32_t>(y))[0] -
                                                 b.pixel(x, static_cast<std::uint32_t>(y))[0]) /
                             (40.0 * std::abs(bottom - top));
            }
        }
    }
    double most = 0.0, step = 0.0;
    for (std::uint32_t x = 1; x < kWide; ++x) {
        most = std::max(most, across[x]);
        step = std::max(step, std::abs(across[x] - across[x - 1]));
    }
    INFO("across the falls the most is " << most << ", the largest step " << step);
    CHECK(step < 0.25 * most);

    // Looking down so the falls itself is above the picture changes nothing in the pool: it does not pop out of the water.
    Look down = look;
    down.target = {0.0f, 0.42f, 5.0f};
    Look downNone = down;
    downNone.splash = 0.0f;
    REQUIRE(project(down, {0.0f, 0.0f, 0.0f}).y < 0.0f);
    const double still = added(bench.render(live, down, 5.0), bench.render(live, downNone, 5.0), down, lo, hi).r;
    INFO("with the falls out of the picture " << still);
    CHECK(std::abs(still - seen) < 0.15 * seen);
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("a thing before the falls hides only its own shape of the falls in the pool", "[gpu][renderer][water][plunge][cutout]") {
    // A march that takes a ray slipping behind the ball for a hit cut a wider, square hole. With no ripple each pixel's ray is known.
    Bench bench;
    Arm live = bench.arm();
    Look look;
    look.cascade = 1.0f;
    look.mirror = 1.0f;
    Look with = look;
    with.ball = 0.2f;
    const gpu::ImageF open = bench.render(live, look, 5.0), hidden = bench.render(live, with, 5.0);
    dumpWater(hidden, "cutout");
    int behind = 0, beside = 0, lost = 0;
    for (int ix = -60; ix <= 60; ++ix) {
        for (int iz = 0; iz <= 120; ++iz) {
            const glm::vec3 p(0.3f + 0.01f * static_cast<float>(ix), 0.0f, 1.8f + 0.01f * static_cast<float>(iz));
            const glm::vec3 d = glm::normalize(p - look.eye);
            const glm::vec3 r(d.x, -d.y, d.z);
            const float miss = glm::length(glm::cross(kBall - p, r));
            const glm::vec2 at = project(look, p);
            const auto x = static_cast<std::uint32_t>(at.x), y = static_cast<std::uint32_t>(at.y);
            const float was = open.pixel(x, y)[0];
            if (was < 0.1f) {
                continue;
            }
            const bool gone = hidden.pixel(x, y)[0] < 0.5f * was;
            if (miss < 0.1f) {
                behind += gone ? 1 : 0;
            } else if (miss > 0.23f) {
                ++beside;
                lost += gone ? 1 : 0;
            }
        }
    }
    INFO("hidden by the ball " << behind << "; of " << beside << " places beside it, lost " << lost);
    CHECK(behind > 100);
    CHECK(beside > 1000);
    CHECK(lost < 5); // measured 0; without the soft outline 19
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("with no splash the surface is the one without the splash code", "[gpu][renderer][water][plunge][identity]") {
    int blocks = 0;
    std::string stripped = stripMarkedBlocks(readWaterShaderSource(), "---- plunge (ADR-3199) begin ----",
                                             "---- plunge (ADR-3199) end ----", &blocks);
    REQUIRE(blocks == 7);
    REQUIRE(stripped.find("plunge") == std::string::npos);
    stripped = stripMarkedBlocks(stripped, "---- contact ripples begin ----", "---- contact ripples end ----", &blocks);
    REQUIRE(blocks == 3);
    REQUIRE(stripped.find("waterContact") == std::string::npos);
    Bench bench;
    Arm live = bench.arm();
    Arm without = bench.arm({writeWaterShaderVariant("no-plunge", stripped)});
    Look look;
    look.splash = 0.0f;
    CHECK(gpu::hashImage(bench.render(live, look, 3.0)) == gpu::hashImage(bench.render(without, look, 3.0)));
    CHECK(bench.ctx->errorCount() == 0);
}

// The falls and the rings of a touch on the same pool, in one frame (ADR-3199 with ADR-3238): the two were made apart and
// nothing had drawn them together. With AVGEN_WATER_DUMP set, the frames are written there to be looked at.
TEST_CASE("a falls and the rings of a touch share one pool", "[gpu][renderer][water][plunge][contact]") {
    Bench bench;
    Arm live = bench.arm();
    Look falls;
    Look both = falls;
    both.ripples = {{glm::vec3(0.8f, 0.0f, 1.9f), 1.2f, 1.0f, 1.5f, 0.45f},
                    {glm::vec3(-1.1f, 0.0f, 2.6f), 0.8f, 0.8f, 1.5f, 0.2f}};
    Look rings = both;
    rings.splash = 0.0f;
    rings.drop = 0.0f;
    const double t = 5.0;
    const gpu::ImageF only = bench.render(live, falls, t);
    const gpu::ImageF together = bench.render(live, both, t);
    const gpu::ImageF ringsOnly = bench.render(live, rings, t);
    dumpWater(only, "falls-only");
    dumpWater(together, "falls-and-rings");
    dumpWater(ringsOnly, "rings-only");
    std::size_t changed = 0;
    for (std::size_t i = 0; i + 3 < only.rgba.size(); i += 4) {
        changed += (std::abs(only.rgba[i] - together.rgba[i]) > 0.002f || std::abs(only.rgba[i + 1] - together.rgba[i + 1]) > 0.002f ||
                    std::abs(only.rgba[i + 2] - together.rgba[i + 2]) > 0.002f)
                       ? 1
                       : 0;
    }
    INFO("pixels the rings changed in the falls' frame: " << changed);
    CHECK(changed > 50);
    // The falls is still there with the rings: its foot is lit as before, within a little.
    const glm::dvec3 foot = added(together, ringsOnly, falls, {-0.9f, 0.0f, 0.1f}, {0.9f, 0.0f, 0.7f});
    const glm::dvec3 footAlone = added(only, ringsOnly, falls, {-0.9f, 0.0f, 0.1f}, {0.9f, 0.0f, 0.7f});
    INFO("the falls' foot over the rings alone: with rings " << foot.r << ", without " << footAlone.r);
    CHECK(footAlone.r > 0.05);
    CHECK(foot.r > 0.7 * footAlone.r);
    CHECK(bench.ctx->errorCount() == 0);
}
