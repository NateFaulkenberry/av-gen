// Flowing water on pixels (ADR-3182, ADR-3183).
//
// A channel sheet made by scene::buildWaterChannel (the mesh scene.create_water writes for a path) lies in a trough:
// a bed 0.8 m under it and a bank on either side. What these hold the renderer to:
//   * the ripples travel DOWNSTREAM: two frames a quarter second apart line up best when the earlier one is shifted down the
//     channel, and the same channel built the other way round lines up the other way (the control);
//   * no pulsing: over a whole advection cycle the water's mean luminance and its contrast stay in a narrow band;
//   * seek = play: a frame reached by playing the timeline is byte-identical to the same second reached by a seek;
//   * whitewater gathers behind a post standing in the current and on its upstream face, and not in the open water
//     upstream of it, nor anywhere on still water;
//   * a stepped path pours: its face whitens and the churn below it froths, while the pool above stays clean;
//   * whitewater at 0 is byte-identical to the shader with the whitewater code removed, and a terrain river's lanes
//     (never above 1) draw the bytes they did before a lane could run faster than its surface's speed.
// Luminance is read through a Reinhard curve so a handful of sun glints do not stand for the whole surface.
// With AVGEN_WATER_DUMP set, frames are written there as PNGs.

#include "support/water_bench.hpp"
#include "support/water_shader_variant.hpp"

#include "api/session.hpp"
#include "gpu/readback.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"
#include "scene/water_sheet.hpp"
#include "support/gltf_fixture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cmath>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
using namespace avgen::testsupport;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kSize = 320;

struct View {
    glm::vec3 eye;
    glm::vec3 target;
};

// Looking down on the channel from above its downstream end, so the image's vertical runs along it.
const View kTop{{0.0f, 22.0f, -7.0f}, {0.0f, 0.0f, 1.0f}};

scene::MeshData channelMesh(bool reversed, float width, bool step = false) {
    std::vector<scene::WaterChannelPoint> line;
    if (step) {
        for (const glm::vec3 p : {glm::vec3(0, 1.0f, -30), glm::vec3(0, 1.0f, -10), glm::vec3(0, 1.0f, -2),
                                  glm::vec3(0, 0.0f, -1.2f), glm::vec3(0, 0.0f, 6), glm::vec3(0, 0.0f, 30)}) {
            line.push_back({p, width});
        }
    } else {
        for (int i = 0; i <= 6; ++i) {
            line.push_back({glm::vec3(0.0f, 0.0f, -30.0f + 10.0f * static_cast<float>(i)), width});
        }
    }
    if (reversed) {
        std::reverse(line.begin(), line.end());
    }
    auto made = scene::buildWaterChannel(line);
    REQUIRE(made.has_value());
    scene::MeshData m;
    for (std::size_t i = 0; i < made->positions.size(); ++i) {
        m.vertices.push_back({made->positions[i], made->normals[i], made->uvs[i]});
    }
    m.indices = made->indices;
    return m;
}

scene::WaterSettings streamSettings() {
    scene::WaterSettings w;
    w.shallowColor = {0.08f, 0.20f, 0.17f};
    w.deepColor = {0.015f, 0.06f, 0.06f};
    w.shallow = 0.8f;
    w.clarity = 1.6f;
    w.edgeFade = 0.12f;
    w.maxOpacity = 0.9f;
    w.fresnel = 0.08f;
    w.reflection = 1.0f;
    w.specular = 3.0f;
    w.roughness = 0.06f;
    w.ripple = 0.6f;
    w.rippleScale = 0.8f;
    w.chop = 0.3f;
    w.foam = 0.0f;
    w.refraction = 0.0f;
    w.flow = 1.0f;
    return w;
}

struct Options {
    bool reversed = false;
    bool post = false;  // a post standing in the stream at the origin
    bool water = true;
    bool step = false;
};

scene::Scene channelScene(const scene::WaterSettings& w, const View& view, const Options& o) {
    scene::Scene s;
    s.environment.backgroundColor = {0.35f, 0.45f, 0.6f};
    s.camera.position = view.eye;
    s.camera.target = view.target;
    s.camera.farPlane = 400.0f;
    scene::PunctualLight sun;
    // Behind the channel's far end, so its mirror image lands in the top view and the broad sheen shows the ripples.
    sun.direction = glm::normalize(glm::vec3(0.05f, -1.0f, 0.35f));
    sun.intensity = 3.0f;
    s.addLight(sun);
    const float bedY = -0.8f;
    scene::Entity& bed = s.addEntity("bed", s.addMesh(scene::makePlane(40.0f, 4)));
    bed.transform.position = {0.0f, bedY, 0.0f};
    bed.material.baseColor = {0.30f, 0.24f, 0.16f};
    bed.material.roughness = 1.0f;
    if (o.step) {
        // The upper reach's bed, a metre higher, ending at the lip.
        scene::Entity& upper = s.addEntity("upper", s.addMesh(scene::makeCube(1.0f)));
        upper.transform.position = {0.0f, -0.4f + 0.1f, -16.0f};
        upper.transform.scale = {3.5f, 0.5f, 14.0f};
        upper.material.baseColor = {0.30f, 0.24f, 0.16f};
        upper.material.roughness = 1.0f;
    }
    for (const float side : {-1.0f, 1.0f}) {
        scene::Entity& bank = s.addEntity(side < 0.0f ? "bankL" : "bankR", s.addMesh(scene::makeCube(1.0f)));
        bank.transform.position = {side * 11.5f, 0.0f, 0.0f};
        bank.transform.scale = {8.5f, o.step ? 1.6f : 0.4f, 40.0f};
        bank.material.baseColor = {0.18f, 0.40f, 0.12f};
        bank.material.roughness = 1.0f;
    }
    if (o.post) {
        scene::Entity& post = s.addEntity("post", s.addMesh(scene::makeCylinder(0.35f, 1.0f, 24, true)));
        post.transform.position = {0.0f, 0.0f, 0.0f};
        post.material.baseColor = {0.25f, 0.25f, 0.27f};
        post.material.roughness = 0.9f;
    }
    if (o.water) {
        scene::Entity& sheet = s.addEntity("stream", s.addMesh(channelMesh(o.reversed, 6.0f, o.step)));
        sheet.style = scene::MeshStyle::Water;
        sheet.material.program = "stream";
        sheet.material.doubleSided = true;
        s.waters.push_back({"stream", w, w.flow > 0.0f ? w.flow : 0.05f});
    }
    return s;
}

struct Arm {
    std::unique_ptr<gpu::ShaderLibrary> shaders;
    std::unique_ptr<rendering::SceneRenderer> renderer;
};

struct Bench {
    std::unique_ptr<gpu::Context> ctx;

    Arm arm(std::vector<fs::path> dirs = {}) {
        dirs.push_back(waterShaderDir());
        Arm a;
        a.shaders = std::make_unique<gpu::ShaderLibrary>(*ctx, dirs);
        a.renderer = std::make_unique<rendering::SceneRenderer>(*ctx, *a.shaders);
        REQUIRE(a.renderer->init().has_value());
        a.renderer->setPassToggles(waterQuantitativeToggles());
        return a;
    }

    gpu::ImageF render(Arm& a, const scene::WaterSettings& w, double seconds, const Options& o = {}, const View& v = kTop,
                       std::uint32_t width = kSize, std::uint32_t height = kSize) {
        scene::Scene s = channelScene(w, v, o);
        FrameTime time{};
        time.renderTime = seconds;
        time.deltaTime = 1.0 / 60.0;
        a.renderer->resetTemporalHistory();
        auto image = a.renderer->renderToImageFloat(s, time, width, height);
        REQUIRE(image.has_value());
        return std::move(*image);
    }
};

Bench makeBench() {
    Bench b;
    b.ctx = makeWaterContext();
    return b;
}

glm::vec2 project(const View& v, glm::vec3 p) {
    scene::Scene s;
    s.camera.position = v.eye;
    s.camera.target = v.target;
    s.camera.farPlane = 400.0f;
    const glm::vec4 clip = s.camera.projection(1.0f) * s.camera.view() * glm::vec4(p, 1.0f);
    const glm::vec2 ndc = glm::vec2(clip) / clip.w;
    return {(ndc.x * 0.5f + 0.5f) * static_cast<float>(kSize), (0.5f - ndc.y * 0.5f) * static_cast<float>(kSize)};
}

// Luminance through a Reinhard curve: a few sun glints are tens of times brighter than the water around them, and in
// linear light they, not the ripple pattern, would be the whole of every statistic.
std::vector<float> toned(const gpu::ImageF& img) {
    std::vector<float> l = luminance(img);
    for (float& v : l) {
        v = v / (1.0f + v);
    }
    return l;
}

// Normalised cross-correlation of the luminance windows of `a` and of `b` shifted by `dy` rows.
double correlation(const std::vector<float>& a, const std::vector<float>& b, int x0, int x1, int y0, int y1, int dy) {
    double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
    std::size_t n = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const double va = a[static_cast<std::size_t>(y) * kSize + x];
            const double vb = b[static_cast<std::size_t>(y + dy) * kSize + x];
            sa += va;
            sb += vb;
            saa += va * va;
            sbb += vb * vb;
            sab += va * vb;
            ++n;
        }
    }
    const double cov = sab / n - (sa / n) * (sb / n);
    const double var = std::sqrt(std::max(saa / n - (sa / n) * (sa / n), 1e-20) * std::max(sbb / n - (sb / n) * (sb / n), 1e-20));
    return cov / var;
}

struct Window {
    int x0, x1, y0, y1;
};

// A window on the water, well inside the banks, between world z = z0 and z1, rows ordered.
Window waterWindow(const View& v, float z0, float z1, float halfWidth = 1.6f) {
    // The four corners' pixels; the window is what lies inside all of them (the image may mirror x or z).
    const std::array<glm::vec2, 4> c{project(v, {-halfWidth, 0.0f, z0}), project(v, {halfWidth, 0.0f, z0}),
                                     project(v, {-halfWidth, 0.0f, z1}), project(v, {halfWidth, 0.0f, z1})};
    const float nearL = std::min(c[0].x, c[1].x), nearR = std::max(c[0].x, c[1].x);
    const float farL = std::min(c[2].x, c[3].x), farR = std::max(c[2].x, c[3].x);
    Window w{static_cast<int>(std::max(nearL, farL)) + 1, static_cast<int>(std::min(nearR, farR)) - 1,
             static_cast<int>(std::min({c[0].y, c[1].y, c[2].y, c[3].y})) + 1,
             static_cast<int>(std::max({c[0].y, c[1].y, c[2].y, c[3].y})) - 1};
    w.x0 = std::max(w.x0, 0);
    w.y0 = std::max(w.y0, 0);
    w.x1 = std::min(w.x1, static_cast<int>(kSize));
    w.y1 = std::min(w.y1, static_cast<int>(kSize));
    REQUIRE(w.x1 - w.x0 > 8);
    REQUIRE(w.y1 - w.y0 > 8);
    return w;
}

// The row shift (in [-maxShift, maxShift]) at which frame `later` best matches frame `earlier`, and the peak.
std::pair<int, double> bestShift(const gpu::ImageF& earlier, const gpu::ImageF& later, const Window& w, int maxShift) {
    const auto a = toned(later);
    const auto b = toned(earlier);
    int best = 0;
    double peak = -2.0;
    for (int dy = -maxShift; dy <= maxShift; ++dy) {
        const double c = correlation(a, b, w.x0, w.x1, w.y0 + maxShift, w.y1 - maxShift, dy);
        if (c > peak) {
            peak = c;
            best = dy;
        }
    }
    return {best, peak};
}

// Mean of `img` minus `base` (luminance) over a world-space box on the water's surface.
double brighteningOver(const gpu::ImageF& img, const gpu::ImageF& base, const View& v, glm::vec2 x, glm::vec2 z) {
    const auto la = luminance(img);
    const auto lb = luminance(base);
    double sum = 0.0;
    std::size_t n = 0;
    for (int iz = 0; iz <= 8; ++iz) {
        for (int ix = 0; ix <= 8; ++ix) {
            const glm::vec3 p(glm::mix(x.x, x.y, ix / 8.0f), 0.0f, glm::mix(z.x, z.y, iz / 8.0f));
            const glm::vec2 px = project(v, p);
            const int cx = static_cast<int>(px.x);
            const int cy = static_cast<int>(px.y);
            if (cx < 0 || cy < 0 || cx >= static_cast<int>(kSize) || cy >= static_cast<int>(kSize)) {
                continue;
            }
            const std::size_t i = static_cast<std::size_t>(cy) * kSize + cx;
            sum += la[i] - lb[i];
            ++n;
        }
    }
    REQUIRE(n > 20);
    return sum / static_cast<double>(n);
}

// For reading the ripples themselves: a rougher surface, so the sun's mirror image is a broad sheen shaped by the
// coarse layer (the one at the water's own speed) rather than a scatter of capillary glints.
scene::WaterSettings sheenSettings() {
    scene::WaterSettings w = streamSettings();
    w.roughness = 0.3f;
    w.specular = 2.0f;
    w.rippleScale = 0.5f;
    w.ripple = 0.8f;
    w.chop = 0.0f;
    return w;
}

} // namespace

TEST_CASE("a stream's ripples travel downstream, and the other way when it runs the other way",
          "[gpu][renderer][water][water-flow]") {
    Bench bench = makeBench();
    Arm live = bench.arm();
    scene::WaterSettings w = sheenSettings();
    // Downstream is +z; on screen that is the direction from z = 0 to z = 1.
    const float rowsPerMetre = project(kTop, {0, 0, 1}).y - project(kTop, {0, 0, 0}).y;
    INFO("rows per metre down the channel: " << rowsPerMetre);
    REQUIRE(std::abs(rowsPerMetre) > 4.0f);
    const Window win = waterWindow(kTop, -6.0f, 8.0f);
    const int maxShift = 18;
    for (const bool reversed : {false, true}) {
        const gpu::ImageF t0 = bench.render(live, w, 20.0, {.reversed = reversed});
        const gpu::ImageF t1 = bench.render(live, w, 20.25, {.reversed = reversed});
        dumpWater(t0, fmt::format("flow-{}-t0", reversed ? "rev" : "fwd"));
        dumpWater(t1, fmt::format("flow-{}-t1", reversed ? "rev" : "fwd"));
        const auto [shift, peak] = bestShift(t0, t1, win, maxShift);
        const double still = correlation(toned(t1), toned(t0), win.x0, win.x1, win.y0 + maxShift, win.y1 - maxShift, 0);
        INFO((reversed ? "reversed" : "forward") << ": best shift " << shift << " rows (peak " << peak << ", unshifted " << still
                                                 << ")");
        // The later frame matches the earlier one moved downstream: later(y) = earlier(y - travel).
        const float downstreamSign = rowsPerMetre > 0.0f ? 1.0f : -1.0f;
        const float expected = downstreamSign * (reversed ? -1.0f : 1.0f);
        CHECK(static_cast<float>(-shift) * expected > 1.5f);
        CHECK(peak > still + 0.05);
        CHECK(peak > 0.4);
    }
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("a stream does not pulse: its brightness and contrast hold through a whole advection cycle",
          "[gpu][renderer][water][water-flow]") {
    Bench bench = makeBench();
    Arm live = bench.arm();
    const scene::WaterSettings w = sheenSettings();
    const Window win = waterWindow(kTop, -8.0f, 10.0f);
    // kFlowPeriod is 8 s; sixteen frames across it, offset so no frame sits on a cycle boundary, each phase averaged
    // over four cycles (each cycle re-seeds the pattern, so drift averages down and anything tied to the cycle does
    // not). Brightness and contrast must not swing at the 4 s harmonic, where a crossfade's breath would sit.
    // This holds the whole surface, whose three layers have periods of their own and hide each other's dips: gross
    // pulsing. The blend itself is held one layer at a time in the next case.
    constexpr int kFrames = 16;
    constexpr int kCycles = 4;
    std::vector<double> means(kFrames, 0.0), deviations(kFrames, 0.0);
    for (int c = 0; c < kCycles; ++c) {
        for (int i = 0; i < kFrames; ++i) {
            const gpu::ImageF img = bench.render(live, w, 30.13 + 8.0 * c + 0.5 * i);
            const auto lum = toned(img);
            double s = 0, ss = 0;
            std::size_t n = 0;
            for (int y = win.y0; y < win.y1; ++y) {
                for (int x = win.x0; x < win.x1; ++x) {
                    const double v = lum[static_cast<std::size_t>(y) * kSize + x];
                    s += v;
                    ss += v * v;
                    ++n;
                }
            }
            const double mean = s / static_cast<double>(n);
            means[i] += mean / kCycles;
            deviations[i] += std::sqrt(std::max(ss / static_cast<double>(n) - mean * mean, 0.0)) / kCycles;
        }
    }
    // The amplitude of the 4 s harmonic as a fraction of the series' average.
    const auto breath = [](const std::vector<double>& v) {
        double avg = 0, re = 0, im = 0;
        for (double x : v) {
            avg += x;
        }
        avg /= static_cast<double>(v.size());
        for (std::size_t i = 0; i < v.size(); ++i) {
            const double a = 2.0 * 3.14159265358979 * 2.0 * static_cast<double>(i) / static_cast<double>(v.size());
            re += (v[i] - avg) * std::cos(a);
            im += (v[i] - avg) * std::sin(a);
        }
        return 2.0 * std::sqrt(re * re + im * im) / static_cast<double>(v.size()) / avg;
    };
    const auto [mlo, mhi] = std::minmax_element(means.begin(), means.end());
    const auto [dlo, dhi] = std::minmax_element(deviations.begin(), deviations.end());
    const double meanBreath = breath(means), deviationBreath = breath(deviations);
    std::string series;
    for (int i = 0; i < kFrames; ++i) {
        series += fmt::format(" {:.4f}/{:.4f}", means[i], deviations[i]);
    }
    INFO("mean " << *mlo << ".." << *mhi << ", deviation " << *dlo << ".." << *dhi << "; breath: mean " << meanBreath
                 << ", deviation " << deviationBreath << "; per phase (mean/deviation):" << series);
    CHECK(*dlo > 0.0);
    CHECK(meanBreath < 0.025);
    CHECK(deviationBreath < 0.04);
    CHECK(*dhi / *dlo < 1.5);
}

TEST_CASE("one ripple layer keeps its contrast while its two samples change places",
          "[gpu][renderer][water][water-flow][pulse]") {
    // The broad layer alone, every place in its cycle at once: so a frame is wholly in the middle of a crossfade (half
    // of each sample) or wholly on one sample. Blended by plain weights, two unrelated patterns at a half each have
    // 0.71 of the contrast of one, and the water would breathe twice a cycle.
    std::string alone = replaceOnce(readWaterShaderSource(), "    // Layer 2: shorter, quicker, angled off the current",
                                    "    return g;\n    // Layer 2: shorter, quicker, angled off the current");
    alone = replaceOnce(alone, "    return noiseD(p * (1.0 / 80.0) + vec2<f32>(-71.3, 23.9)).x + 1.0;", "    return 0.0;");
    const std::string linear = replaceOnce(
        alone, "    out.weight = vec2<f32>(w0, w1) * inverseSqrt(w0 * w0 + w1 * w1);", "    out.weight = vec2<f32>(w0, w1);");
    const fs::path aloneDir = writeWaterShaderVariant("one-layer", alone);
    const fs::path linearDir = writeWaterShaderVariant("one-layer-linear", linear);
    Bench bench = makeBench();
    Arm live = bench.arm({aloneDir});
    Arm plain = bench.arm({linearDir});
    scene::WaterSettings w = sheenSettings();
    w.ripple = 0.2f; // small, so what is seen goes as the slope
    const Window win = waterWindow(kTop, -8.0f, 10.0f);
    // How far each pixel strays from its own mean over many cycles, each of which is a new pattern. Taken pixel by pixel,
    // so the sheen's own shape, which never moves, is no part of it.
    constexpr int kCycles = 16;
    const auto swing = [&](Arm& a, double into) {
        std::vector<double> sum(static_cast<std::size_t>(kSize) * kSize, 0.0), squares(sum.size(), 0.0);
        for (int c = 4; c < 4 + kCycles; ++c) {
            const std::vector<float> lum = luminance(bench.render(a, w, 8.0 * c + into));
            for (std::size_t i = 0; i < lum.size(); ++i) {
                sum[i] += static_cast<double>(lum[i]);
                squares[i] += static_cast<double>(lum[i]) * static_cast<double>(lum[i]);
            }
        }
        double variance = 0.0;
        for (int y = win.y0; y < win.y1; ++y) {
            for (int x = win.x0; x < win.x1; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * kSize + static_cast<std::size_t>(x);
                variance += squares[i] / kCycles - (sum[i] / kCycles) * (sum[i] / kCycles);
            }
        }
        return std::sqrt(std::max(variance, 0.0));
    };
    // A quarter through a cycle it is half and half; half way through, one sample alone.
    const double singleLive = swing(live, 4.0);
    REQUIRE(singleLive > 0.0);
    const double held = swing(live, 2.0) / singleLive, dipped = swing(plain, 2.0) / swing(plain, 4.0);
    INFO("contrast in the crossfade against one sample's: " << held << ", with plain weights " << dipped);
    CHECK(held > 0.85);
    CHECK(held < 1.18);
    CHECK(dipped < 0.82); // the control: a blend that breathes is seen
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("whitewater gathers behind and before a post in the current, not in open water, and not on still water",
          "[gpu][renderer][water][water-flow][whitewater]") {
    Bench bench = makeBench();
    Arm live = bench.arm();
    scene::WaterSettings w = streamSettings();
    w.ripple = 0.3f;
    w.wakeLength = 3.0f;
    const double t = 14.0;
    w.whitewater = 0.0f;
    const gpu::ImageF base = bench.render(live, w, t, {.post = true});
    w.whitewater = 1.5f;
    const gpu::ImageF white = bench.render(live, w, t, {.post = true});
    dumpWater(base, "whitewater-0");
    dumpWater(white, "whitewater-1.5");
    const double wake = brighteningOver(white, base, kTop, {-0.4f, 0.4f}, {0.6f, 2.6f});
    const double lip = brighteningOver(white, base, kTop, {-0.25f, 0.25f}, {-0.75f, -0.45f});
    const double open = brighteningOver(white, base, kTop, {-1.2f, 1.2f}, {-7.0f, -3.0f});
    INFO("wake " << wake << ", lip " << lip << ", open water upstream " << open);
    CHECK(wake > 0.02);
    CHECK(lip > 0.01);
    CHECK(std::abs(open) < 0.1 * wake);
    CHECK(wake > 8.0 * std::abs(open));
    // Still water: the same post, no current, no whitewater anywhere.
    w.flow = 0.0f;
    w.whitewater = 0.0f;
    const gpu::ImageF stillBase = bench.render(live, w, t, {.post = true});
    w.whitewater = 1.5f;
    const gpu::ImageF stillWhite = bench.render(live, w, t, {.post = true});
    const double stillWake = brighteningOver(stillWhite, stillBase, kTop, {-0.4f, 0.4f}, {0.6f, 2.6f});
    INFO("still water's wake " << stillWake);
    CHECK(std::abs(stillWake) < 0.1 * wake);
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("a post at the bottom of the picture leaves no ruled edge of foam up the current",
          "[gpu][renderer][water][water-flow][whitewater][frame-edge]") {
    // The lip's two probes look down the current, here toward the eye and off the bottom of the frame. Cut off there,
    // they drew the post's outline in foam twice, each copy ending on one straight row.
    const std::string now = readWaterShaderSource();
    const std::string cut = replaceOnce(replaceOnce(now, "let seen = smoothstep(0.0, kWakeFrame, inside);", "let seen = 1.0;"),
                                        "const kLipReach: f32 = 0.45;", "const kLipReach: f32 = 1.5;");
    const fs::path cutDir = writeWaterShaderVariant("cut-probes", cut);
    Bench bench = makeBench();
    Arm live = bench.arm();
    Arm before = bench.arm({cutDir});
    scene::WaterSettings w = streamSettings();
    w.wakeLength = 3.0f;
    const View low{{0.0f, 6.0f, 2.5f}, {0.0f, 0.0f, -5.0f}}; // the frame ends on the water half a metre behind the post
    // The foam in the middle of the stream, behind the post, where nothing blocks the water and no foam belongs. (The
    // banks have theirs, and are left out.)
    const auto foamBehind = [&](Arm& a, const char* name) {
        w.whitewater = 0.0f;
        const gpu::ImageF base = bench.render(a, w, 14.0, {.post = true}, low);
        w.whitewater = 1.5f;
        const gpu::ImageF white = bench.render(a, w, 14.0, {.post = true}, low);
        dumpWater(white, name);
        const auto lb = luminance(base), lw = luminance(white);
        int foam = 0;
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = kSize * 3 / 8; x < kSize * 5 / 8; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * kSize + x;
                foam += lw[i] - lb[i] > 0.08f ? 1 : 0;
            }
        }
        return foam;
    };
    const int fixed = foamBehind(live, "frame-edge"), cutOff = foamBehind(before, "frame-edge-cut");
    INFO("foam behind the post: " << fixed << " px, with the probes cut off at the frame " << cutOff);
    // Measured 2026-12-24: 381 px of the 25,600 there with the probes cut off, 7 now.
    CHECK(cutOff > 200); // the control
    CHECK(fixed < 50);
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("whitewater at 0 is the shader without it, and a river's lanes draw what they did",
          "[gpu][renderer][water][water-flow][whitewater][identity]") {
    const std::string live = readWaterShaderSource();
    int blocks = 0;
    const std::string noWhite = stripMarkedBlocks(live, "---- whitewater (ADR-3183) begin ----",
                                                  "---- whitewater (ADR-3183) end ----", &blocks);
    REQUIRE(blocks == 2);
    REQUIRE(noWhite.find("whitewaterAt") == std::string::npos);
    // The lane clamp as it was: a lane a fraction of its surface's fastest body, never above 1.
    const std::string oldLanes = replaceOnce(live,
                                             "    let laneSpeed = clamp(in.flow.y, 0.0, 4.0);\n"
                                             "    let speedFraction = min(laneSpeed, 1.0);\n",
                                             "    let speedFraction = clamp(in.flow.y, 0.0, 1.0);\n"
                                             "    let laneSpeed = speedFraction;\n");
    const fs::path noWhiteDir = writeWaterShaderVariant("no-whitewater", noWhite);
    const fs::path oldLanesDir = writeWaterShaderVariant("old-lanes", oldLanes);
    Bench bench = makeBench();
    Arm withCode = bench.arm();
    Arm withoutCode = bench.arm({noWhiteDir});
    Arm before = bench.arm({oldLanesDir});
    const auto same = [&](Arm& a, Arm& b, const scene::WaterSettings& w, double t, const Options& o) {
        if (gpu::hashImage(bench.render(a, w, t, o)) == gpu::hashImage(bench.render(b, w, t, o))) {
            return true;
        }
        // ADR-1563: a code difference is in every render; render noise is in one. Ask again.
        const bool second = gpu::hashImage(bench.render(a, w, t, o)) == gpu::hashImage(bench.render(b, w, t, o));
        if (second) {
            WARN("one render pair differed and a second did not (render noise, ADR-1563)");
        }
        return second;
    };
    scene::WaterSettings w = streamSettings();
    w.foam = 0.5f;
    w.wakeLength = 7.0f; // live, and must not matter at 0
    for (const double t : {3.0, 41.5}) {
        INFO("t " << t);
        CHECK(same(withCode, withoutCode, w, t, {.post = true}));
    }
    // A terrain's lanes are a fraction of its fastest body, never above 1. This even channel's are too (its midstream
    // runs at exactly its ordinary speed, its banks slower), so it is drawn exactly as the old clamp drew it.
    const scene::WaterSettings river = streamSettings();
    for (const double t : {3.0, 41.5}) {
        INFO("lanes, t " << t);
        CHECK(same(withCode, before, river, t, {}));
    }
    // THE CONTROL: with whitewater on, the code does change the picture.
    w.whitewater = 1.5f;
    CHECK(gpu::hashImage(bench.render(withCode, w, 14.0, {.post = true})) !=
          gpu::hashImage(bench.render(withoutCode, w, 14.0, {.post = true})));
    CHECK(bench.ctx->errorCount() == 0);
}

TEST_CASE("a stream made by scene.create_water plays to the frame a seek lands on, byte for byte",
          "[gpu][renderer][water][water-flow][seek]") {
    const fs::path root = fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_wfg_" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "work");
    app::Engine toolEngine{app::EngineMode::Offline};
    api::LocalHost host{toolEngine};
    api::SessionOptions so;
    so.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    so.permissions.writeRoots = {root / "work"};
    auto made = api::Session::create(std::move(so), host);
    REQUIRE(made.has_value());
    auto& session = **made;
    session.pump();
    const auto created = session.call("project.create", json{{"path", "brook/"}, {"scene", "empty"}});
    REQUIRE(created.success);
    const fs::path folder = fs::path(created.result.at("folder").get<std::string>());
    const fs::path sceneFile = folder / "brook.scene.json";
    // A trough: a mud bed 0.8 m down and grass banks either side of a 6 m channel down z.
    std::array<GlbMesh, 2> meshes;
    meshes[0].node = "bed";
    meshes[0].material = "Bed";
    meshes[0].color = {0.30f, 0.24f, 0.16f};
    meshes[0].roughness = 1.0f;
    appendPlane(meshes[0], {-40.0f, -40.0f}, {40.0f, 40.0f}, -0.8f);
    meshes[1].node = "banks";
    meshes[1].material = "Bank";
    meshes[1].color = {0.18f, 0.40f, 0.12f};
    meshes[1].roughness = 1.0f;
    appendBox(meshes[1], {-20.0f, -0.8f, -40.0f}, {-3.0f, 0.4f, 40.0f});
    appendBox(meshes[1], {3.0f, -0.8f, -40.0f}, {20.0f, 0.4f, 40.0f});
    fs::create_directories(folder / "assets/models");
    fs::copy_file(writeMeshesGlb("water_flow_trough", meshes), folder / "assets/models/trough.glb",
                  fs::copy_options::overwrite_existing);
    REQUIRE(session.call("scene.create_node", json{{"name", "trough"}, {"asset", "asset://project/models/trough.glb"}}).success);
    const auto water = session.call("scene.create_water", json{{"name", "brook"},
                                                               {"path", {{0, -30}, {0, -10}, {0, 10}, {0, 30}}},
                                                               {"width", 7.0},
                                                               {"level", 0.0},
                                                               {"flow", 1.0},
                                                               {"reflections", "sky"},
                                                               {"water", {{"whitewater", 1.0}}}});
    INFO((water.error ? water.error->message : std::string()));
    REQUIRE(water.success);
    REQUIRE(session.call("project.save", json::object()).success);

    const auto frameAt = [&](double seconds, bool play) {
        WaterBench bench = WaterBench::make(kSize, kSize, sceneFile);
        WaterBench::Arm arm = bench.arm();
        bench.aim(kTop.eye, kTop.target);
        REQUIRE(bench.scene().waters.size() == 1);
        CHECK(bench.scene().waters[0].fastestFlow == 1.0f);
        if (play) {
            // Every frame of the timeline from the start, as playback steps it.
            const int frames = static_cast<int>(std::lround(seconds * 60.0));
            for (int i = 0; i <= frames; ++i) {
                bench.time.renderTime = static_cast<double>(i) / 60.0;
                bench.time.deltaTime = 1.0 / 60.0;
                bench.time.frameIndex = static_cast<std::uint64_t>(i);
                bench.engine->update(bench.time);
            }
            bench.time.renderTime = seconds;
            bench.engine->update(bench.time);
        } else {
            bench.hold(seconds);
        }
        return bench.render(arm);
    };
    const gpu::ImageF seek = frameAt(2.5, false);
    const gpu::ImageF play = frameAt(2.5, true);
    const gpu::ImageF later = frameAt(3.0, false);
    dumpWater(seek, "flow-seek");
    dumpWater(play, "flow-play");
    std::size_t differing = 0;
    float most = 0.0f;
    for (std::size_t i = 0; i < seek.rgba.size(); ++i) {
        const float d = std::abs(seek.rgba[i] - play.rgba[i]);
        differing += d > 0.0f ? 1 : 0;
        most = std::max(most, d);
    }
    INFO(differing << " of " << seek.rgba.size() << " values differ, by up to " << most);
    CHECK(gpu::hashImage(seek) == gpu::hashImage(play));
    CHECK(gpu::hashImage(seek) != gpu::hashImage(later)); // the control: the water moves between the two seconds
    session.pump();
    fs::remove_all(root);
}

TEST_CASE("a stepped stream pours white down its face and churns below it, and the pool above stays clean",
          "[gpu][renderer][water][water-flow][cascade]") {
    Bench bench = makeBench();
    Arm live = bench.arm();
    scene::WaterSettings w = streamSettings();
    w.flow = 0.6f;
    const Options stepped{.step = true};
    const double t = 9.0;
    const gpu::ImageF base = bench.render(live, w, t, stepped);
    w.cascade = 1.2f;
    w.whitewater = 1.0f;
    const gpu::ImageF white = bench.render(live, w, t, stepped);
    dumpWater(base, "falls-off");
    dumpWater(white, "falls-on");
    if (std::getenv("AVGEN_WATER_DUMP") != nullptr) {
        // A larger, lower look at it for the review folder.
        const View side{{4.5f, 2.6f, 6.0f}, {0.0f, 0.4f, -2.0f}};
        dumpWater(bench.render(live, w, t, stepped, side, 1280, 720), "falls-review");
    }
    // The face runs from z = -2 (y 1) to z = -1.2 (y 0); on it, the probe points sit on the face's own height.
    const double face = brighteningOver(white, base, kTop, {-1.2f, 1.2f}, {-1.75f, -1.45f});
    const double below = brighteningOver(white, base, kTop, {-1.2f, 1.2f}, {-0.6f, 2.0f});
    const double above = brighteningOver(white, base, kTop, {-1.2f, 1.2f}, {-9.0f, -5.0f});
    INFO("face " << face << ", below " << below << ", above " << above);
    CHECK(face > 0.03);
    CHECK(below > 0.01);
    CHECK(std::abs(above) < 0.2 * below);
    CHECK(bench.ctx->errorCount() == 0);
}
