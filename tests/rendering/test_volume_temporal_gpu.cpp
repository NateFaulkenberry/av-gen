// Temporal stability of the volumetric march (§29), measured rather than described.
//
// **The brief is unusually blunt about this one.** §29: *"Mandatory. No crawling noise,
// shimmering, temporal popping, density flicker, unstable shadows or animated grain."* Six named
// artefacts, and the march has a mechanism for the last one by construction: `stepJitter` hashes
// the pixel **and the frame nonce**, and `FrameTime::frameNonce` is a function of `renderTime`. So
// the per-pixel march offset changes every frame, and `rendering/volume_renderer.cpp` has no
// history buffer to resolve it against -- ADR-143 rejected reprojection and ADR-460 re-confirmed
// the reopening trigger is shut. **Animated grain is not a risk here; it is the design.**
//
// Whether that is acceptable is a judgement about a picture. **How much of it there is, is a
// number**, and this file is the instrument for it.
//
// **The subject is held still on purpose, and that took two attempts.** The first measurement ran
// on the Tree of Life project over a third of a second and came back with a mean per-pixel
// temporal standard deviation of 8.17 levels with the jitter on and 2.10 with it off -- until the
// control asked whether consecutive frames were identical with the jitter OFF, and the answer was
// that they differ by up to 212 levels. The camera was moving. **The whole measurement was of
// camera motion, and the jitter arm differed from the static arm for a reason that had nothing to
// do with jitter.** So the scene here has a fixed camera, unlit boxes, no wind, no environment
// noise and a medium with no drift and no detail -- which makes the field a constant in time, so
// the ONLY thing `renderTime` can change is the jitter.
//
// How each case fails: remove `frameIndex` from `stepJitter`'s hash and case 2's measured grain
// goes to zero (which is the change §29 would be arguing for -- see ADR-577); make the jitter
// ignore `depthParams.z` and case 1 fails because 0 no longer means off.

#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"
#include "world/atmospherics.hpp"
#include "world/effects/effect_registry.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <cstdio>
#include <vector>

using namespace avgen;

namespace {

constexpr std::uint32_t kSize = 96;

std::unique_ptr<gpu::Context> makeContext() {
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    return std::move(*ctx);
}

// A medium that is a CONSTANT IN TIME: no drift, no detail, no breath. `fogShapeAt` is then a pure
// function of position, so `renderTime` reaches the picture through exactly one path -- the
// march's own per-pixel start offset.
scene::Scene stillScene(float jitter, float density = 1.4f, int steps = 32) {
    scene::Scene s;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.environment.showSkybox = false;
    s.environment.volumeDensity = 0.0f;   // no environment fog, and so no environment noise either
    s.environment.volumeScattering = 1.0f;
    s.environment.volumeAbsorption = 1.0f;
    s.environment.volumeAnisotropy = 0.0f;
    s.environment.volumeSteps = steps;    // 32 is the SHIPPED count: §29 is about what ships
    s.environment.volumeMaxDistance = 1200.0f;
    s.environment.volumeJitter = jitter;

    s.camera.position = {0.0f, 0.0f, 600.0f};
    s.camera.target = {0.0f, 0.0f, 0.0f};
    s.camera.fovYRadians = 0.87266f;
    s.camera.nearPlane = 1.0f;
    s.camera.farPlane = 2000.0f;

    scene::PunctualLight key;
    key.direction = glm::normalize(glm::vec3(-0.3f, -0.4f, -1.0f));
    key.intensity = 5.0f;
    key.volumetricStrength = 1.0f;
    s.addLight(key);

    world::EffectInstance e =
        world::makeEffect(world::EffectKind::VolumetricFog, "still");
    world::Vortex& v = e.vortex;
    v.field.center = {0.0f, 0.0f, 0.0f};
    v.field.radius = 170.0f;
    v.field.thickness = 130.0f;
    v.field.cloudNoise = 0.0f;      // no detail: nothing in the field is a function of time
    v.field.rotationSpeed = 0.0f;   // and nothing turns
    v.field.breathAmount = 0.0f;
    v.density = density;
    v.emission = 0.0f;
    v.scattering = 1.0f;
    e.values.setFloat("fog/shape", 1.0f); // a sphere
    e.values.setFloat("fog/edgeSoftness", 0.45f);
    e.values.setFloat("fog/driftSpeed", 0.0f);
    e.values.setFloat("fog/driftVertical", 0.0f);
    s.atmospherics.mediumCount = 1;
    world::packMediumSlot(e, 1.0f, s.atmospherics.media[0]);
    return s;
}

float luminanceAt(const gpu::ImageF& image, std::uint32_t x, std::uint32_t y) {
    const float* p = image.pixel(x, y);
    return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2];
}

std::vector<gpu::ImageF> sequence(rendering::SceneRenderer& renderer, const scene::Scene& s,
                                  int frames) {
    std::vector<gpu::ImageF> out;
    for (int i = 0; i < frames; ++i) {
        FrameTime time{};
        // A different SECOND each frame, because `FrameTime::frameNonce` is a function of
        // `renderTime` and not of `frameIndex` -- reading that rather than assuming it is the
        // difference between varying the jitter and varying nothing at all.
        time.renderTime = 1.0 + 0.05 * static_cast<double>(i);
        time.deltaTime = 1.0 / 60.0;
        time.frameIndex = static_cast<std::uint64_t>(i);
        auto image = renderer.renderToImageFloat(s, time, kSize, kSize);
        REQUIRE(image.has_value());
        out.push_back(std::move(*image));
    }
    return out;
}

// Mean per-pixel temporal standard deviation over the frame, in luminance, plus the share of
// pixels that move at all. The mean is the honest headline: a worst-case pixel on a silhouette
// says more about the edge than about the grain.
struct Temporal {
    double meanSd = 0.0;
    double movedFraction = 0.0;
    double peak = 0.0;
};

Temporal temporalOf(const std::vector<gpu::ImageF>& frames) {
    Temporal t;
    std::size_t counted = 0;
    std::size_t moved = 0;
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            double sum = 0.0;
            double lo = 1e30;
            double hi = -1e30;
            for (const auto& f : frames) {
                const double v = luminanceAt(f, x, y);
                sum += v;
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
            const double mean = sum / static_cast<double>(frames.size());
            double var = 0.0;
            for (const auto& f : frames) {
                const double d = luminanceAt(f, x, y) - mean;
                var += d * d;
            }
            const double sd = std::sqrt(var / static_cast<double>(frames.size()));
            t.meanSd += sd;
            t.peak = std::max(t.peak, sd);
            if (hi - lo > 1e-6) {
                ++moved;
            }
            ++counted;
        }
    }
    t.meanSd /= static_cast<double>(counted);
    t.movedFraction = static_cast<double>(moved) / static_cast<double>(counted);
    return t;
}

// Mean |neighbour difference| over lit pixels -- a crude high-pass, and the SPATIAL half of what
// the jitter does. The temporal measure above answers "does it crawl"; this one answers "is it
// speckled in a single frame", and §23 and §29 between them care about both. Measuring one and
// reporting it as "the grain" is the mistake this function exists to prevent.
double spatialGrain(const gpu::ImageF& f) {
    double sum = 0.0;
    std::size_t n = 0;
    for (std::uint32_t y = 1; y < kSize; ++y) {
        for (std::uint32_t x = 1; x < kSize; ++x) {
            const double v = luminanceAt(f, x, y);
            if (v <= 0.001) {
                continue;
            }
            sum += std::abs(v - luminanceAt(f, x - 1, y)) + std::abs(v - luminanceAt(f, x, y - 1));
            n += 2;
        }
    }
    return n > 0 ? sum / static_cast<double>(n) : 0.0;
}

} // namespace

TEST_CASE("with the march jitter off, a still medium is perfectly still", "[gpu][volume][temporal]") {
    // The control on the instrument AND the property. `volumeJitter` 0 means "start every pixel at
    // the middle of its first step" (ADR-461), which removes the only per-frame term in this
    // scene -- so the eight frames must be IDENTICAL, not nearly. If they are not, something else
    // in the pipeline is a function of time and the measurement below is not about jitter.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    const auto frames = sequence(renderer, stillScene(0.0f), 8);
    bool sawMedium = false;
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const float first = luminanceAt(frames.front(), x, y);
            sawMedium = sawMedium || first > 0.01f;
            for (std::size_t i = 1; i < frames.size(); ++i) {
                INFO("pixel (" << x << ", " << y << ") frame " << i);
                REQUIRE(luminanceAt(frames[i], x, y) == first);
            }
        }
    }
    CHECK(sawMedium); // eight black frames are identical for free
}

TEST_CASE("the march's jitter is animated grain, and this is how much", "[gpu][volume][temporal]") {
    // §29 lists "animated grain" among six artefacts it calls mandatory to avoid, and the march
    // produces it by construction: `stepJitter` hashes the pixel AND the frame nonce, and nothing
    // accumulates across frames. This case does not judge it -- it measures it, so ADR-577's
    // recommendation rests on a number rather than on an adjective.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    const Temporal still = temporalOf(sequence(renderer, stillScene(0.0f), 8));
    const Temporal jittered = temporalOf(sequence(renderer, stillScene(1.0f), 8));

    INFO("jitter 0: mean per-pixel temporal SD " << still.meanSd << ", moved "
         << (100.0 * still.movedFraction) << "%, peak " << still.peak);
    INFO("jitter 1: mean per-pixel temporal SD " << jittered.meanSd << ", moved "
         << (100.0 * jittered.movedFraction) << "%, peak " << jittered.peak);

    // With the jitter off nothing moves at all -- the same claim as case 1, stated as the zero the
    // other arm is measured against.
    CHECK(still.meanSd == 0.0);
    CHECK(still.movedFraction == 0.0);
    // With it on, the picture is not still -- and the SIZE of that is the surprise, which is why
    // measuring beat asserting. At an optical depth of 1.4 and the shipped 32 steps the mean
    // per-pixel temporal SD is **1.4e-5 in scene-linear luminance**, against a medium sitting at
    // about 0.17. That is four orders of magnitude down: real, and nowhere near visible.
    //
    // The threshold is 1e-6 rather than the measured value, because this case's job is "the grain
    // is real and it is here", not "it is exactly 1.43e-5" -- a test pinned to a measurement
    // becomes a tripwire on every unrelated change to the march. The magnitude belongs in ADR-577,
    // where it can be read with the conditions it was taken under.
    //
    // **These units are scene-linear float, not 0-255 levels**, and the first version of this
    // assertion used a 0.05 threshold carried over from an 8-bit habit. It failed against working
    // code, which is the cheapest possible way to be reminded what `renderToImageFloat` returns.
    //
    // ADR-710 cut it again, by an order: with the steps spent inside the medium rather than across
    // the whole ray, the same case measures 1.24e-6 and 7% of pixels moved (from 1.4e-5 and more
    // than 10%). The claim is unchanged -- the grain is real and it is here -- so the thresholds
    // moved down with the measurement rather than the claim changing.
    CHECK(jittered.meanSd > 1e-7);
    CHECK(jittered.movedFraction > 0.01);
}


TEST_CASE("how the march's grain scales with depth and steps", "[.][gpu][volume][temporal][sweep]") {
    // A HIDDEN instrument, not a check -- `[.]` keeps it out of the default run. It exists because
    // the headline number above (1.4e-5 at optical depth 1.4 and 32 steps) is a single point on a
    // surface, and a single point is exactly the shape of evidence this project has been burned by.
    // An artist needs to know WHEN the grain matters, and "it depends on how thick the fog is and
    // how many steps you spend" is only useful with the numbers attached.
    //
    //     tools/gpu-lock.sh ./build/release/tests/avgen_render_tests \
    //         "how the march's grain scales with depth and steps" -s
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    for (const int steps : {16, 32, 64, 128}) {
        for (const float depth : {0.5f, 1.4f, 4.0f, 12.0f}) {
            const Temporal j = temporalOf(sequence(renderer, stillScene(1.0f, depth, steps), 6));
            // The medium's own brightness, so the grain can be read as a FRACTION of the thing it
            // is grain on -- an absolute SD says nothing without it.
            const auto ref = sequence(renderer, stillScene(0.0f, depth, steps), 1);
            double sum = 0.0;
            std::size_t lit = 0;
            for (std::uint32_t y = 0; y < kSize; ++y) {
                for (std::uint32_t x = 0; x < kSize; ++x) {
                    const float v = luminanceAt(ref.front(), x, y);
                    if (v > 0.001f) {
                        sum += v;
                        ++lit;
                    }
                }
            }
            const double mean = lit > 0 ? sum / static_cast<double>(lit) : 0.0;
            const auto lit1 = sequence(renderer, stillScene(1.0f, depth, steps), 1);
            const double spatialOn = spatialGrain(lit1.front());
            const double spatialOff = spatialGrain(ref.front());
            // `fprintf` rather than `WARN`, because Catch2 wraps its message text at the console
            // width and a wrapped number is a number a script cannot parse -- which cost one
            // re-run here. The lighting lab's `AVGEN_LAB_DUMP` uses the same escape for the same
            // reason.
            std::fprintf(stderr, "GRAIN %4d %6.1f %12.3e %10.4f %12.3e %12.3e %12.3e %8.3f\n",
                         steps, static_cast<double>(depth), j.meanSd, mean,
                         mean > 0.0 ? j.meanSd / mean : 0.0, spatialOn, spatialOff,
                         spatialOff > 0.0 ? spatialOn / spatialOff : 0.0);
        }
    }
}

// ---- ADR-3366: a thin mist from far off --------------------------------------------------------

namespace {

constexpr std::uint32_t kMistW = 320;
constexpr std::uint32_t kMistH = 180;

// Ground mist 3 m deep seen from 45 m up with the environment's air on, twelve steps: a step at the
// Preview tier is longer than the mist is thick. Nothing in the scene moves but the jitter.
scene::Scene thinMist(int steps, float jitter, bool mist, float slide = 0.0f) {
    scene::Scene s;
    s.environment.backgroundColor = glm::vec3(0.0f);
    s.environment.showSkybox = false;
    s.environment.volumeDensity = 0.002f; // on, so the march keeps its environment grid
    s.environment.volumeScattering = 0.0f;
    s.environment.volumeAbsorption = 1.0f;
    s.environment.volumeSteps = steps;
    s.environment.volumeMaxDistance = 130.0f;
    s.environment.volumeJitter = jitter;
    s.camera.position = {30.0f + slide, 45.0f, 30.0f};
    s.camera.target = {slide, 0.0f, 0.0f};
    s.camera.fovYRadians = 0.87266f;
    s.camera.nearPlane = 0.5f;
    s.camera.farPlane = 500.0f;

    world::EffectInstance e = world::makeEffect(world::EffectKind::VolumetricFog, "mist");
    world::Vortex& v = e.vortex;
    v.field.center = {0.0f, 0.0f, 0.0f};
    v.field.radius = 65.0f;
    v.field.thickness = 3.2f;
    v.field.cloudNoise = 1.0f;
    v.field.contrast = 1.9f;
    v.field.rotationSpeed = 0.0f;
    v.field.breathAmount = 0.0f;
    v.density = 0.46f;
    v.emission = 0.55f;
    v.scattering = 0.0f;
    e.values.setFloat("fog/shape", 0.0f); // a bank
    e.values.setFloat("fog/edgeSoftness", 0.85f);
    e.values.setFloat("fog/heightFalloff", 1.4f);
    e.values.setFloat("fog/detailScale", 9.0f);
    e.values.setFloat("fog/driftSpeed", 0.0f);
    e.values.setFloat("fog/driftVertical", 0.0f);
    if (mist) {
        s.atmospherics.mediumCount = 1;
        world::packMediumSlot(e, 1.0f, s.atmospherics.media[0]);
    }
    return s;
}

std::vector<float> mistFrame(rendering::SceneRenderer& renderer, const scene::Scene& s, int i) {
    FrameTime time{};
    time.renderTime = 1.0 + static_cast<double>(i) / 60.0;
    time.deltaTime = 1.0 / 60.0;
    time.frameIndex = static_cast<std::uint64_t>(i);
    auto image = renderer.renderToImageFloat(s, time, kMistW, kMistH);
    REQUIRE(image.has_value());
    std::vector<float> out;
    out.reserve(static_cast<std::size_t>(kMistW) * kMistH);
    for (std::uint32_t y = 0; y < kMistH; ++y) {
        for (std::uint32_t x = 0; x < kMistW; ++x) {
            out.push_back(luminanceAt(*image, x, y));
        }
    }
    return out;
}

double meanOf(const std::vector<float>& f) {
    double sum = 0.0;
    for (const float v : f) {
        sum += static_cast<double>(v);
    }
    return sum / static_cast<double>(f.size());
}

struct Shimmer {
    double mean = 0.0;    // the mist's own mean brightness: with it minus without it
    double shimmer = 0.0; // RMS of a frame's departure from the mean of its two neighbours, over `mean`
};

// The departure from the neighbours' mean, not the frame-to-frame difference: a camera that slides moves
// the picture smoothly, which cancels in it, and a pixel that flickers does not.
Shimmer shimmerOf(rendering::SceneRenderer& renderer, int steps, float jitter, float metresPerFrame) {
    constexpr int kFrames = 8;
    std::vector<std::vector<float>> frames;
    Shimmer out;
    for (int i = 0; i < kFrames; ++i) {
        const float slide = metresPerFrame * static_cast<float>(i);
        frames.push_back(mistFrame(renderer, thinMist(steps, jitter, true, slide), i));
        out.mean += (meanOf(frames.back()) - meanOf(mistFrame(renderer, thinMist(steps, jitter, false, slide), i))) /
                    kFrames;
    }
    double sum = 0.0;
    std::size_t n = 0;
    for (std::size_t i = 1; i + 1 < frames.size(); ++i) {
        for (std::size_t p = 0; p < frames[i].size(); ++p) {
            const double d = static_cast<double>(frames[i][p]) -
                             0.5 * (static_cast<double>(frames[i - 1][p]) + static_cast<double>(frames[i + 1][p]));
            sum += d * d;
            ++n;
        }
    }
    out.shimmer = std::sqrt(sum / static_cast<double>(n)) / std::max(out.mean, 1e-9);
    return out;
}

} // namespace

TEST_CASE("a thin mist seen from far off does not shimmer", "[gpu][volume][temporal][cell]") {
    // ADR-3366. The camera still and sliding, on the two live tiers, at the brightness a 256-step march
    // gives. Take `fogCellAt` out of `fs_volume` and the shimmer is most of the mist's own brightness.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    renderer.setQuality(rendering::QualityTier::Realtime);
    const Shimmer reference = shimmerOf(renderer, 256, 0.0f, 0.0f);
    REQUIRE(reference.mean > 1e-3);
    for (const auto tier : {rendering::QualityTier::Preview, rendering::QualityTier::Realtime}) {
        renderer.setQuality(tier);
        for (const float slide : {0.0f, 0.1f}) {
            for (const float jitter : {0.5f, 1.0f}) {
                const Shimmer s = shimmerOf(renderer, 12, jitter, slide);
                std::fprintf(stderr, "MIST tier %d slide %.1f jitter %.1f mean %.5f (ref %.5f) shimmer %.4f\n",
                             static_cast<int>(tier), static_cast<double>(slide), static_cast<double>(jitter), s.mean,
                             reference.mean, s.shimmer);
                INFO("tier " << static_cast<int>(tier) << " slide " << slide << " jitter " << jitter << ": shimmer "
                             << s.shimmer << " of " << s.mean << ", 256 steps " << reference.mean);
                CHECK(s.shimmer < 0.1);
                CHECK(s.mean > 0.93 * reference.mean);
                CHECK(s.mean < 1.07 * reference.mean);
            }
        }
        // No randomness at all must not leave stripes instead: against 256 steps, pixel by pixel.
        const std::vector<float> fine = mistFrame(renderer, thinMist(256, 0.0f, true), 0);
        const std::vector<float> coarse = mistFrame(renderer, thinMist(12, 0.0f, true), 0);
        double sum = 0.0;
        for (std::size_t p = 0; p < fine.size(); ++p) {
            sum += std::pow(static_cast<double>(fine[p]) - static_cast<double>(coarse[p]), 2.0);
        }
        const double stripes = std::sqrt(sum / static_cast<double>(fine.size())) / reference.mean;
        std::fprintf(stderr, "MIST tier %d stripes %.4f\n", static_cast<int>(tier), stripes);
        INFO("stripes " << stripes);
        CHECK(stripes < 0.3);
    }
}

// ---- ADR-3366: the same mist from inside it, close to the ground -------------------------------

namespace {

// The eye 2 m up in the mist and black ground 15 to 30 m ahead, so a step is short enough for the mist's
// shape and far too long for its detail, which the flow bends. Nothing moves but the jitter.
scene::Scene lowMist(int steps, float jitter, bool mist) {
    scene::Scene s = thinMist(steps, jitter, false);
    s.camera.position = {2.6f, 2.2f, 28.0f};
    s.camera.target = {-4.0f, -1.5f, 0.0f};
    s.camera.nearPlane = 0.1f;
    scene::Entity& ground = s.addEntity("ground", s.addMesh(scene::makePlane(300.0f, 1)));
    ground.material.baseColor = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    if (mist) {
        world::EffectInstance e = world::makeEffect(world::EffectKind::VolumetricFog, "mist");
        world::Vortex& v = e.vortex;
        v.field.center = {0.0f, 0.3f, -8.0f};
        v.field.radius = 65.0f;
        v.field.thickness = 3.2f;
        v.field.cloudNoise = 1.0f;
        v.field.contrast = 1.9f;
        v.field.rotationSpeed = 0.0f;
        v.field.breathAmount = 0.0f;
        v.density = 0.46f;
        v.emission = 0.55f;
        v.scattering = 0.0f;
        e.values.setFloat("fog/shape", 0.0f);
        e.values.setFloat("fog/edgeSoftness", 0.85f);
        e.values.setFloat("fog/heightFalloff", 1.4f);
        e.values.setFloat("fog/detailScale", 9.0f);
        e.values.setFloat("fog/driftSpeed", 0.0f);
        e.values.setFloat("fog/driftVertical", 0.0f);
        e.values.setFloat("fog/turbulence", 0.5f);
        e.values.setFloat("fog/turbulenceScale", 6.0f);
        e.values.setFloat("fog/turbulenceSpeed", 0.0f);
        s.atmospherics.mediumCount = 1;
        world::packMediumSlot(e, 1.0f, s.atmospherics.media[0]);
    }
    return s;
}

} // namespace

TEST_CASE("a thin mist seen from inside it does not flicker", "[gpu][volume][temporal][cell]") {
    // ADR-3366. Measured only where the mist is: over the whole picture the bare ground hides it, which is
    // how it was missed. Read the detail once a step again and a patch flickers by a tenth of its light.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {std::filesystem::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());

    for (const auto tier : {rendering::QualityTier::Preview, rendering::QualityTier::Realtime}) {
        renderer.setQuality(tier);
        const std::vector<float> bare = mistFrame(renderer, lowMist(12, 0.0f, false), 0);
        std::vector<float> fine = mistFrame(renderer, lowMist(256, 0.0f, true), 0);
        double all = 0.0;
        for (std::size_t p = 0; p < fine.size(); ++p) {
            fine[p] -= bare[p];
            all += static_cast<double>(fine[p]) / static_cast<double>(fine.size());
        }
        REQUIRE(all > 1e-4);
        std::vector<std::size_t> inside; // the pixels that hold at least the picture's mean of mist
        double reference = 0.0;
        for (std::size_t p = 0; p < fine.size(); ++p) {
            if (static_cast<double>(fine[p]) >= all) {
                inside.push_back(p);
                reference += static_cast<double>(fine[p]);
            }
        }
        reference /= static_cast<double>(inside.size());
        REQUIRE(inside.size() > fine.size() / 20);

        constexpr int kFrames = 8;
        std::vector<std::vector<float>> frames;
        double mean = 0.0;
        for (int i = 0; i < kFrames; ++i) {
            frames.push_back(mistFrame(renderer, lowMist(12, 0.5f, true), i));
            for (const std::size_t p : inside) {
                mean += static_cast<double>(frames.back()[p] - bare[p]) / static_cast<double>(inside.size() * kFrames);
            }
        }
        double sum = 0.0;
        for (std::size_t i = 1; i + 1 < frames.size(); ++i) {
            for (const std::size_t p : inside) {
                sum += std::pow(static_cast<double>(frames[i][p]) -
                                    0.5 * (static_cast<double>(frames[i - 1][p]) + static_cast<double>(frames[i + 1][p])),
                                2.0);
            }
        }
        const double flicker = std::sqrt(sum / static_cast<double>(inside.size() * (kFrames - 2))) / mean;
        std::fprintf(stderr, "MIST LOW tier %d inside %zu of %zu mean %.5f (ref %.5f) flicker %.4f\n",
                     static_cast<int>(tier), inside.size(), fine.size(), mean, reference, flicker);
        INFO("tier " << static_cast<int>(tier) << ": flicker " << flicker << " of " << mean << ", 256 steps "
                     << reference);
        CHECK(flicker < (tier == rendering::QualityTier::Preview ? 0.1 : 0.05));
        CHECK(mean > 0.93 * reference);
        CHECK(mean < 1.07 * reference);
    }
}
