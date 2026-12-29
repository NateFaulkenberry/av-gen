// ADR-3369: ambient occlusion belongs to the surface, not to the screen.
//
// Two faults of the pass drew pictures of the screen instead. A half-resolution AO pixel's centre is exactly on the corner
// between four depth texels, and the last bit of an interpolated uv decided which was read: whole rows and columns got a
// wrong normal, and drew as fine lines on any surface at a shallow angle. And samples stepped over texels, whose y runs
// down, in a slice built in view space, whose y runs up: an occluder below a point counted as one above it, which drew
// dark patches on slopes and behind anything in the foreground, and moved them as the camera passed.
//
// Everything here reads the occlusion view (white = unoccluded). A plane must be white everywhere, at any angle, size and
// tier. The inside of a round pipe has one true occlusion, the same at every point, so it must look nearly even, show no
// lines, and keep each point's shade while the camera passes. Corners stay dark, and are what they should be.
//
// `AVGEN_EFFECT_DUMP=<dir>` writes every view as a PNG.

#include "assets/image.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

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

void dump(const gpu::Image8& img, const std::string& stem) {
    const char* dir = std::getenv("AVGEN_EFFECT_DUMP");
    if (dir != nullptr && dir[0] != '\0') {
        static_cast<void>(assets::writePng(fs::path(dir) / (stem + ".png"), img.width, img.height, img.rgba));
    }
}

// One quad on y = 0, 120 m a side.
scene::MeshData plane() {
    scene::MeshData m;
    for (const glm::vec2 c : {glm::vec2(-60, -60), glm::vec2(60, -60), glm::vec2(-60, 60), glm::vec2(60, 60)}) {
        scene::Vertex v{};
        v.position = {c.x, 0.0f, c.y};
        v.normal = {0.0f, 1.0f, 0.0f};
        m.vertices.push_back(v);
    }
    m.indices = {0, 2, 1, 1, 2, 3};
    return m;
}

scene::Scene surfaceScene(scene::MeshData mesh, glm::quat rotation) {
    scene::Scene s;
    s.environment.backgroundColor = {0.5f, 0.6f, 0.7f};
    s.environment.showSkybox = false;
    s.environment.ambientOcclusion = true;
    s.environment.aoRadius = 0.5f;
    s.camera.position = {0.0f, 0.0f, 0.0f};
    s.camera.target = {0.0f, 0.0f, -10.0f};
    s.camera.fovYRadians = 0.9f;
    s.camera.nearPlane = 0.1f;
    s.camera.farPlane = 200.0f;
    const scene::MeshId id = s.addMesh(std::move(mesh));
    scene::Entity& e = s.addEntity("surface", id);
    // the surface passes 1.6 m from the eye, along its own normal
    e.transform.rotation = rotation;
    e.transform.position = rotation * glm::vec3(0.0f, -1.6f, 0.0f);
    e.material.baseColor = glm::vec3(0.7f);
    e.material.roughness = 0.9f;
    e.material.doubleSided = true;
    return s;
}

struct Setup {
    const char* name;
    rendering::QualityTier tier;
    std::uint32_t width;
    std::uint32_t height;
    bool deliverable;  // an offline render's stateless resolve; false: the live view's
    bool depthNormals; // no prepass normal, as on a surface the depth prepass writes none for
};

// Half resolution at an even and an odd size, the same picture at supersample 2, full resolution (Offline), both resolve
// paths and both sources of the normal.
const std::vector<Setup>& setups() {
    static const std::vector<Setup> all = {
        {"realtime", rendering::QualityTier::Realtime, 640, 360, true, false},
        {"realtime-live", rendering::QualityTier::Realtime, 640, 360, false, false},
        {"realtime-depth-normals", rendering::QualityTier::Realtime, 640, 360, true, true},
        {"realtime-odd", rendering::QualityTier::Realtime, 641, 359, true, false},
        {"realtime-odd-depth-normals", rendering::QualityTier::Realtime, 641, 359, true, true},
        {"realtime-ss2", rendering::QualityTier::Realtime, 1280, 720, true, false},
        {"realtime-ss2-depth-normals", rendering::QualityTier::Realtime, 1280, 720, true, true},
        {"high", rendering::QualityTier::High, 640, 360, true, false},
        {"offline", rendering::QualityTier::Offline, 640, 360, true, false},
        {"offline-odd-depth-normals", rendering::QualityTier::Offline, 641, 359, true, true},
    };
    return all;
}

// One renderer for a whole case (a renderer's pipelines take seconds to build). Every view starts at a frame index that
// does not follow the last one, which drops the history; the live view then plays until its history has settled.
class Views {
public:
    explicit Views(gpu::Context& ctx) : shaders_(ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)}), renderer_(ctx, shaders_) {
        REQUIRE(renderer_.init().has_value());
        renderer_.setAuxDebugView(rendering::AuxDebugView::Occlusion);
    }
    gpu::Image8 occlusion(const scene::Scene& s, const Setup& setup) {
        renderer_.setQuality(setup.tier);
        rendering::QualitySettings q = renderer_.qualitySettings();
        q.aoDepthNormals = setup.depthNormals;
        renderer_.setQualitySettings(q);
        renderer_.setOfflineDeliverable(setup.deliverable);
        frame_ += 100;
        const int frames = setup.deliverable ? 1 : 16;
        for (int i = 0; i < frames; ++i) {
            FrameTime t{};
            t.frameIndex = frame_ + static_cast<std::uint64_t>(i);
            t.renderTime = static_cast<double>(i) / 30.0;
            t.deltaTime = 1.0 / 30.0;
            auto image = renderer_.renderToImage(s, t, setup.width, setup.height);
            REQUIRE(image.has_value());
            REQUIRE(renderer_.stats().ao.width > 0);
            if (i + 1 == frames) {
                return std::move(*image);
            }
        }
        FAIL("no frame was drawn");
        return {};
    }

private:
    gpu::ShaderLibrary shaders_;
    rendering::SceneRenderer renderer_;
    std::uint64_t frame_ = 0;
};

// How strongly the picture is ruled along its rows (or its columns), 0..255: in cells of `kRun` AO pixels along a row,
// each row's mean against the rows two to four away, and the 99th percentile of that over the frame. Noise averages out
// over the run and a shape on the surface crosses it; a line does neither. Read on the AO's own grid, which the view
// draws unfiltered.
double ruling(const gpu::Image8& image, bool half, bool rows) {
    constexpr int kRun = 24;
    constexpr int kReach = 4;
    const std::uint32_t scale = half ? 2 : 1;
    const int along = static_cast<int>((rows ? image.width : image.height) / scale);
    const int across = static_cast<int>((rows ? image.height : image.width) / scale);
    std::vector<double> all;
    for (int start = 0; start + kRun <= along; start += kRun) {
        std::vector<double> mean(static_cast<std::size_t>(across), 0.0);
        for (int c = 0; c < across; ++c) {
            for (int a = start; a < start + kRun; ++a) {
                const std::uint32_t x = static_cast<std::uint32_t>(rows ? a : c) * scale;
                const std::uint32_t y = static_cast<std::uint32_t>(rows ? c : a) * scale;
                mean[static_cast<std::size_t>(c)] += image.pixel(x, y)[0] / static_cast<double>(kRun);
            }
        }
        for (int c = kReach; c + kReach < across; ++c) {
            double around = 0.0;
            for (int d = 2; d <= kReach; ++d) {
                around += mean[static_cast<std::size_t>(c - d)] + mean[static_cast<std::size_t>(c + d)];
            }
            all.push_back(std::abs(mean[static_cast<std::size_t>(c)] - around / (2.0 * (kReach - 1))));
        }
    }
    REQUIRE(!all.empty());
    const auto at = all.begin() + static_cast<std::ptrdiff_t>(all.size() * 99 / 100);
    std::nth_element(all.begin(), at, all.end());
    return *at;
}

struct Pose {
    const char* name;
    glm::quat rotation;
};

// Ground, a side wall, and slopes between, all running away from the camera, plus one seen steeply.
std::vector<Pose> poses() {
    const auto about = [](float degrees, glm::vec3 axis) { return glm::angleAxis(glm::radians(degrees), axis); };
    const glm::vec3 forward(0.0f, 0.0f, 1.0f);
    const glm::vec3 right(1.0f, 0.0f, 0.0f);
    return {
        {"ground", glm::quat(1.0f, 0.0f, 0.0f, 0.0f)},
        {"wall", about(80.0f, forward)},
        {"slope-30", about(-30.0f, forward)},
        {"slope-55-pitched", about(55.0f, forward) * about(6.0f, right)},
        {"steep", about(40.0f, right)},
    };
}

} // namespace

TEST_CASE("A plane is unoccluded at every angle, size and tier (ADR-3369)", "[gpu][ao][adr3369]") {
    auto ctx = makeContext();
    Views views(*ctx);
    for (const Pose& pose : poses()) {
        const scene::Scene s = surfaceScene(plane(), pose.rotation);
        for (const Setup& setup : setups()) {
            const gpu::Image8 view = views.occlusion(s, setup);
            dump(view, std::string("plane-") + pose.name + "-" + setup.name);
            int darkest = 255;
            std::size_t dark = 0;
            for (std::size_t i = 0; i < view.rgba.size(); i += 4) {
                darkest = std::min(darkest, static_cast<int>(view.rgba[i]));
                dark += view.rgba[i] < 253 ? 1u : 0u;
            }
            INFO(pose.name << " / " << setup.name << ": darkest " << darkest << " of 255, " << dark
                           << " pixels under 253");
            CHECK(dark == 0);
        }
    }
    CHECK(ctx->errorCount() == 0);
}

namespace {
// Inside a round pipe, looking along it: a smooth concave wall at a shallow angle all round, with no edge anywhere. The
// axis is off the view's, so nothing on the surface follows the screen.
constexpr float kPipeRadius = 4.0f;
const glm::vec3 kPipeCentre(0.6f, 1.8f, 0.0f);

glm::quat pipeRotation() {
    return glm::rotation(glm::vec3(0.0f, 0.0f, -1.0f), glm::normalize(glm::vec3(0.12f, 0.1f, -1.0f)));
}

scene::Scene pipeScene() {
    scene::MeshData pipe;
    constexpr std::uint32_t kAround = 512;
    for (std::uint32_t i = 0; i <= kAround; ++i) {
        const float a = 6.28318531f * static_cast<float>(i) / static_cast<float>(kAround);
        const glm::vec3 out(std::cos(a), std::sin(a), 0.0f);
        for (const float z : {20.0f, -150.0f}) {
            scene::Vertex v{};
            v.position = out * kPipeRadius + glm::vec3(0.0f, 0.0f, z);
            v.normal = -out;
            pipe.vertices.push_back(v);
        }
    }
    for (std::uint32_t i = 0; i < kAround; ++i) {
        const std::uint32_t a = i * 2;
        pipe.indices.insert(pipe.indices.end(), {a, a + 2, a + 1, a + 1, a + 2, a + 3});
    }
    scene::Scene s = surfaceScene(std::move(pipe), pipeRotation());
    s.environment.aoRadius = 2.0f;
    s.entities[0].transform.position = kPipeCentre;
    return s;
}
} // namespace

TEST_CASE("The inside of a pipe is shaded evenly, with no lines along the screen (ADR-3369)", "[gpu][ao][adr3369]") {
    // Its true visibility at this radius, integrated over the hemisphere, is 0.944 everywhere. The pass finds a little
    // less occlusion than that; the faults found up to 0.67 of it, by place on the screen.
    auto ctx = makeContext();
    Views views(*ctx);
    const scene::Scene s = pipeScene();
    for (const Setup& setup : setups()) {
        const gpu::Image8 view = views.occlusion(s, setup);
        dump(view, std::string("pipe-") + setup.name);
        const bool half = setup.tier != rendering::QualityTier::Offline;
        const double rows = ruling(view, half, true);
        const double columns = ruling(view, half, false);
        double sum = 0.0;
        double darkest = 1.0;
        for (std::size_t i = 0; i < view.rgba.size(); i += 4) {
            sum += view.rgba[i] / 255.0;
            darkest = std::min(darkest, view.rgba[i] / 255.0);
        }
        const double mean = sum / static_cast<double>(view.rgba.size() / 4);
        INFO(setup.name << ": ruled along rows " << rows << ", along columns " << columns << " (of 255); visibility mean "
                        << mean << ", darkest " << darkest);
        CHECK(rows < 2.0);
        CHECK(columns < 2.0);
        CHECK(darkest > 0.85);
        CHECK(mean > 0.93);
        CHECK(mean < 0.999);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("A surface point keeps its occlusion while the camera passes it (ADR-3369)", "[gpu][ao][adr3369]") {
    auto ctx = makeContext();
    Views views(*ctx);
    scene::Scene s = pipeScene();
    std::vector<glm::vec3> points; // round the pipe's lower three quarters, at three distances along it
    for (const float degrees : {200.0f, 230.0f, 250.0f, 270.0f, 290.0f, 310.0f, 340.0f}) {
        for (const float along : {12.0f, 15.0f, 18.0f}) {
            const float a = glm::radians(degrees);
            points.push_back(kPipeCentre +
                             pipeRotation() * glm::vec3(kPipeRadius * std::cos(a), kPipeRadius * std::sin(a), -along));
        }
    }
    for (const Setup& setup : setups()) {
        if (!setup.deliverable) {
            continue; // the live view's history at a jump is another matter (each pose here is a cut)
        }
        std::vector<double> low(points.size(), 1.0);
        std::vector<double> high(points.size(), 0.0);
        std::vector<int> seen(points.size(), 0);
        const float aspect = static_cast<float>(setup.width) / static_cast<float>(setup.height);
        for (int step = 0; step < 6; ++step) {
            s.camera.position = {0.0f, 0.0f, -1.25f * static_cast<float>(step)};
            s.camera.target = s.camera.position + glm::vec3(0.0f, 0.0f, -10.0f);
            const gpu::Image8 view = views.occlusion(s, setup);
            const float tanHalf = std::tan(s.camera.fovYRadians * 0.5f);
            for (std::size_t i = 0; i < points.size(); ++i) {
                const glm::vec3 d = points[i] - s.camera.position;
                const float x = d.x / (-d.z * tanHalf * aspect) * 0.5f + 0.5f;
                const float y = 0.5f - d.y / (-d.z * tanHalf) * 0.5f;
                if (d.z > -1.0f || x < 0.02f || x > 0.98f || y < 0.02f || y > 0.98f) {
                    continue;
                }
                const double v = view.pixel(static_cast<std::uint32_t>(x * static_cast<float>(view.width)),
                                            static_cast<std::uint32_t>(y * static_cast<float>(view.height)))[0] / 255.0;
                low[i] = std::min(low[i], v);
                high[i] = std::max(high[i], v);
                ++seen[i];
            }
        }
        double worst = 0.0;
        int followed = 0;
        for (std::size_t i = 0; i < points.size(); ++i) {
            if (seen[i] >= 3) {
                worst = std::max(worst, high[i] - low[i]);
                ++followed;
            }
        }
        INFO(setup.name << ": the largest change of visibility at one of " << followed << " points is " << worst);
        CHECK(followed >= 12);
        CHECK(worst < 0.06);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("A corner keeps its occlusion (ADR-3369)", "[gpu][ao][adr3369]") {
    // The other side of the cases above: "white everywhere" must not be how they pass. Two walls meet at a right
    // angle on a vertical line in the middle of the frame, 4 m away.
    auto ctx = makeContext();
    Views views(*ctx);
    scene::Scene s = surfaceScene(plane(), glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
    s.environment.aoRadius = 1.0f;
    const scene::MeshId mesh = s.entities[0].mesh;
    s.addEntity("wall", mesh);
    s.entities[1].material = s.entities[0].material;
    const glm::vec3 up(0.0f, 1.0f, 0.0f);
    s.entities[0].transform.rotation = glm::rotation(up, glm::normalize(glm::vec3(1.0f, 0.0f, 1.0f)));
    s.entities[1].transform.rotation = glm::rotation(up, glm::normalize(glm::vec3(-1.0f, 0.0f, 1.0f)));
    s.entities[0].transform.position = s.entities[1].transform.position = {0.0f, 0.0f, -4.0f};
    for (const Setup& setup : setups()) {
        const gpu::Image8 view = views.occlusion(s, setup);
        dump(view, std::string("corner-") + setup.name);
        // the mean of a few columns over the middle half of the frame's height
        const auto columnMean = [&](double at) {
            const auto x0 = static_cast<std::uint32_t>(at * view.width) - 2;
            double sum = 0.0;
            int n = 0;
            for (std::uint32_t y = view.height / 4; y < view.height * 3 / 4; ++y) {
                for (std::uint32_t x = x0; x < x0 + 4; ++x, ++n) {
                    sum += view.pixel(x, y)[0] / 255.0;
                }
            }
            return sum / n;
        };
        const double seam = columnMean(0.50);
        // close enough to the seam for every size: the search ends at 96 pixels, half as far along the wall at
        // supersample 2 as at 1
        const double near = columnMean(0.48);
        const double open = std::min(columnMean(0.30), columnMean(0.70));
        INFO(setup.name << ": visibility at the seam " << seam << ", beside it " << near << ", out on the walls "
                        << open);
        CHECK(seam > 0.40);
        CHECK(seam < 0.70);
        CHECK(near < 0.85);
        CHECK(open > 0.97);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("A floor and the wall behind it darken each other alike (ADR-3369)", "[gpu][ao][adr3369]") {
    // The seam runs across the frame, so the floor's occluder is above it on the screen and the wall's is below: the case
    // the flipped slice got wrong. It left the floor white up to the wall.
    auto ctx = makeContext();
    Views views(*ctx);
    scene::Scene s = surfaceScene(plane(), glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
    s.environment.aoRadius = 1.0f;
    s.camera.target = {0.0f, -1.6f, -4.0f};
    s.addEntity("wall", s.entities[0].mesh);
    s.entities[1].material = s.entities[0].material;
    s.entities[1].transform.rotation = glm::angleAxis(glm::radians(90.0f), glm::vec3(1.0f, 0.0f, 0.0f));
    s.entities[1].transform.position = {0.0f, 0.0f, -4.0f};
    for (const Setup& setup : setups()) {
        const gpu::Image8 view = views.occlusion(s, setup);
        dump(view, std::string("floor-wall-") + setup.name);
        const auto rowMean = [&](double at) {
            const auto y = static_cast<std::uint32_t>(at * view.height);
            double sum = 0.0;
            for (std::uint32_t x = view.width / 4; x < view.width * 3 / 4; ++x) {
                sum += view.pixel(x, y)[0] / 255.0;
            }
            return sum / (view.width / 2);
        };
        const double floor = rowMean(0.52);
        const double wall = rowMean(0.48);
        const double open = std::min(rowMean(0.10), rowMean(0.90));
        INFO(setup.name << ": visibility of the floor at the seam " << floor << ", of the wall " << wall << ", away from it "
                        << open);
        CHECK(floor < 0.80);
        CHECK(floor > 0.40);
        CHECK(wall < 0.80);
        CHECK(wall > 0.40);
        CHECK(open > 0.97);
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("Two thin rails leave the ground behind them light (ADR-3369)", "[gpu][ao][adr3369]") {
    // Bars 6 cm high in front of open ground, 0.5 and 0.9 m above it. The depth buffer has only their fronts; taken as
    // endlessly deep they covered all the ground seen past them (mean visibility 0.74 at the Offline tier).
    auto ctx = makeContext();
    Views views(*ctx);
    scene::Scene s = surfaceScene(plane(), glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
    s.environment.aoRadius = 3.0f;
    s.camera.target = {0.0f, -1.2f, -5.0f};
    for (const float y : {-1.1f, -0.7f}) {
        scene::Entity& rail = s.addEntity("rail", s.entities[0].mesh);
        rail.material = s.entities[0].material;
        rail.transform.rotation = glm::angleAxis(glm::radians(90.0f), glm::vec3(1.0f, 0.0f, 0.0f));
        rail.transform.scale = {1.0f, 1.0f, 0.06f / 120.0f};
        rail.transform.position = {0.0f, y, -4.0f};
    }
    for (const Setup& setup : setups()) {
        const gpu::Image8 view = views.occlusion(s, setup);
        dump(view, std::string("rails-") + setup.name);
        // the ground from 2 m to 10 m away: the lower part of the frame, the bars' own rows with it
        double sum = 0.0;
        std::size_t n = 0;
        for (std::uint32_t y = view.height * 2 / 5; y < view.height; ++y) {
            for (std::uint32_t x = 0; x < view.width; ++x, ++n) {
                sum += view.pixel(x, y)[0] / 255.0;
            }
        }
        const double mean = sum / static_cast<double>(n);
        INFO(setup.name << ": mean visibility of the ground " << mean);
        CHECK(mean > 0.87);
        CHECK(mean < 0.995); // the bars do count
    }
    CHECK(ctx->errorCount() == 0);
}
