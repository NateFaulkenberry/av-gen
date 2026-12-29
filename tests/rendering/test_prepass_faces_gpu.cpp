// ADR-3365: the depth prepass lays down the faces the colour pass draws, and no others.
//
// It used to lay down both faces of everything while the colour pass left out the back faces of a single-sided surface:
// a wall whose front looks away from the camera drew nothing and hid what was behind it (a black hole). Here a red card
// stands before a lit green one. Where the red card's front faces the camera it is seen; where it faces away the green
// one is -- with the prepass (ambient occlusion on) as without it, for every kind of mesh, and mirrored as well.
//
// `AVGEN_EFFECT_DUMP=<dir>` writes the frames as PNGs.

#include "assets/image.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/face_culling.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/procedural.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kSize = 160;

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

enum class Kind { Static, Masked, Skinned, Procedural, ProceduralCulled, ProceduralBent, MeshedSdf };
constexpr Kind kKinds[] = {Kind::Static,     Kind::Masked,           Kind::Skinned,        Kind::Procedural,
                           Kind::ProceduralCulled, Kind::ProceduralBent, Kind::MeshedSdf};
const char* nameOf(Kind k) {
    switch (k) {
    case Kind::Static: return "static";
    case Kind::Masked: return "masked";
    case Kind::Skinned: return "skinned";
    case Kind::Procedural: return "procedural";
    case Kind::ProceduralCulled: return "procedural-culled";
    case Kind::ProceduralBent: return "procedural-bent";
    case Kind::MeshedSdf: return "meshed-sdf";
    }
    return "";
}

bool isProcedural(Kind k) { return k == Kind::Procedural || k == Kind::ProceduralCulled || k == Kind::ProceduralBent; }

// A 2 x 2 card in the XY plane, its front to +z (the camera) or away from it.
scene::MeshData card(bool facing) {
    scene::MeshData m = scene::makeQuad(1.0f);
    if (!facing) {
        m.indices = rendering::mirroredWinding(m.indices);
        for (scene::Vertex& v : m.vertices) {
            v.normal = -v.normal;
        }
    }
    return m;
}

scene::Scene stage() {
    scene::Scene s;
    s.environment.backgroundColor = {0.0f, 0.0f, 0.0f};
    s.environment.showSkybox = false;
    s.environment.sky.enabled = false;
    s.camera.position = {0.0f, 0.0f, 6.0f};
    s.camera.target = {0.0f, 0.0f, 0.0f};
    s.camera.fovYRadians = 0.5f;
    scene::Entity& behind = s.addEntity("behind", s.addMesh(scene::makeQuad(4.0f)));
    behind.transform.position = {0.0f, 0.0f, -2.0f};
    behind.material.baseColor = {0.05f, 0.8f, 0.05f};
    behind.material.roughness = 0.9f;
    scene::PunctualLight key;
    key.direction = {0.0f, 0.0f, -1.0f};
    key.intensity = 3.0f;
    key.castsShadow = false;
    s.addLight(key);
    return s;
}

scene::InstanceRecord record(glm::vec3 position, bool mirrored) {
    scene::InstanceRecord r{};
    r.position = glm::vec4(position, 1.0f);
    r.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
    r.scale = {mirrored ? -1.0f : 1.0f, 1.0f, 1.0f, 0.0f};
    r.color = {1.0f, 1.0f, 1.0f, 0.0f};
    r.emissive = {1.0f, 1.0f, 1.0f, 0.0f};
    return r;
}

void addCard(scene::Scene& s, Kind kind, bool facing, bool mirrored) {
    scene::Material red;
    red.baseColor = {0.8f, 0.05f, 0.05f};
    red.roughness = 0.9f;
    const glm::vec3 scale{mirrored ? -1.0f : 1.0f, 1.0f, 1.0f};
    if (isProcedural(kind)) {
        scene::ProceduralGeometry g;
        g.name = "card";
        g.source.kind = scene::PrimitiveKind::Mesh;
        g.source.asset = "card";
        g.source.assetMesh = std::make_shared<const scene::MeshData>(card(facing));
        g.instances = {record({0.0f, 0.0f, 0.0f}, mirrored), record({3.0f, 0.0f, 0.0f}, mirrored)};
        g.structureVersion = 1;
        g.meshHash = facing ? 0xCA4Du : 0xCA4Eu;
        g.lod.cull = kind == Kind::ProceduralCulled;
        g.material = red;
        if (kind == Kind::ProceduralBent) {
            scene::Deformer d;
            d.kind = scene::DeformerKind::Twist;
            d.space = scene::DeformSpace::Local;
            d.amount = 0.05f;
            g.deformers.push_back(d);
        }
        s.procedurals.push_back(std::move(g));
        return;
    }
    if (kind == Kind::MeshedSdf) {
        scene::SdfObject o;
        o.name = "card";
        o.renderMode = scene::SdfRenderMode::Mesh;
        o.mesh = card(facing);
        o.meshHash = facing ? 0xCA4Du : 0xCA4Eu;
        o.transform.scale = scale;
        o.material = red;
        s.sdfs.push_back(std::move(o));
        return;
    }
    scene::MeshData mesh = card(facing);
    if (kind == Kind::Skinned) {
        mesh.skin.assign(mesh.vertices.size(), scene::SkinInfluence{});
        for (scene::SkinInfluence& i : mesh.skin) {
            i.joints[0] = 0;
            i.weights = {1.0f, 0.0f, 0.0f, 0.0f};
        }
    }
    scene::Entity& e = s.addEntity("card", s.addMesh(std::move(mesh)));
    e.transform.scale = scale;
    e.material = red;
    if (kind == Kind::Masked) {
        e.material.alphaMode = scene::AlphaMode::Mask;
    }
    if (kind == Kind::Skinned) {
        scene::SkinnedRig rig;
        rig.name = "card";
        rig.skeleton.name = "card";
        scene::Joint root;
        root.name = "root";
        root.parent = -1;
        rig.skeleton.joints.push_back(root);
        rig.skeleton.palette = {0};
        rig.skeleton.inverseBind = {glm::mat4(1.0f)};
        rig.pose = scene::restPose(rig.skeleton);
        scene::skinningPalette(rig.skeleton, rig.pose, rig.scratchModel, rig.palette);
        rig.previousPalette = rig.palette;
        s.rigs.push_back(std::move(rig));
        s.entities.back().rig = 0;
    }
}

gpu::Image8 draw(rendering::SceneRenderer& renderer, const scene::Scene& s) {
    FrameTime t{};
    t.renderTime = 1.0;
    // Twice: the first frame of an object the cull pass draws may arrive before its counts.
    REQUIRE(renderer.renderToImage(s, t, kSize, kSize).has_value());
    auto img = renderer.renderToImage(s, t, kSize, kSize);
    REQUIRE(img.has_value());
    return std::move(*img);
}

std::uint32_t pickOf(Kind kind, const scene::Scene& s) {
    if (isProcedural(kind)) {
        return scene::packPickId(scene::PickSpace::Procedural, 0);
    }
    return kind == Kind::MeshedSdf ? scene::packPickId(scene::PickSpace::Sdf, 0)
                                   : scene::packPickId(scene::PickSpace::Entity, static_cast<std::uint32_t>(s.entities.size() - 1));
}

// The display curve washes a bright colour out, so half as much again is enough to name it.
char seenAt(const gpu::Image8& img, std::uint32_t x, std::uint32_t y) {
    const auto* p = img.pixel(x, y);
    if (2 * p[0] > 3 * p[1]) {
        return 'R';
    }
    if (2 * p[1] > 3 * p[0]) {
        return 'G';
    }
    return '-'; // the hole: nothing was drawn
}

} // namespace

TEST_CASE("A wall whose front faces away hides nothing behind it, with the depth prepass as without",
          "[gpu][prepass-faces]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.setQuality(rendering::QualityTier::Offline);
    for (const Kind kind : kKinds) {
        for (const bool facing : {false, true}) {
            for (const bool mirrored : {false, true}) {
                for (const bool prepass : {false, true}) {
                    INFO(nameOf(kind) << ", front to the camera " << facing << ", mirrored " << mirrored << ", prepass "
                                      << prepass);
                    scene::Scene s = stage();
                    addCard(s, kind, facing, mirrored);
                    s.environment.ambientOcclusion = prepass;
                    const gpu::Image8 img = draw(renderer, s);
                    dump(img, std::string("faces-") + nameOf(kind) + (facing ? "-front" : "-back") +
                                  (mirrored ? "-mirrored" : "") + (prepass ? "-prepass" : ""));
                    CHECK(seenAt(img, kSize / 2, kSize / 2) == (facing ? 'R' : 'G'));
                    // What a click there picks is what is seen there.
                    const auto ids = gpu::readTextureR32Uint(*ctx, renderer.identifierTexture(), kSize, kSize);
                    REQUIRE(ids.has_value());
                    const std::uint32_t picked = (*ids)[std::size_t{kSize} * (kSize / 2) + kSize / 2] & 0xffffu;
                    CHECK(picked == (facing ? pickOf(kind, s) : scene::packPickId(scene::PickSpace::Entity, 0)));
                    CHECK(renderer.stats().procedural.objects ==
                          (isProcedural(kind) ? 1u : 0u));
                }
            }
        }
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("A double-sided card is seen from both sides, and a cut-out one only where it is not cut",
          "[gpu][prepass-faces]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.setQuality(rendering::QualityTier::Offline);
    for (const Kind kind : kKinds) {
        for (const bool facing : {false, true}) {
            INFO(nameOf(kind) << ", front to the camera " << facing);
            scene::Scene s = stage();
            addCard(s, kind, facing, false);
            s.environment.ambientOcclusion = true;
            scene::Material& m = isProcedural(kind)       ? s.procedurals.back().material
                                 : kind == Kind::MeshedSdf ? s.sdfs.back().material
                                                           : s.entities.back().material;
            m.doubleSided = true;
            // Double-sided or not is the whole answer: the light is behind the camera, so either side is lit.
            CHECK(seenAt(draw(renderer, s), kSize / 2, kSize / 2) == 'R');
            if (kind == Kind::Masked) {
                m.opacity = 0.2f;
                m.alphaCutoff = 0.5f;
                CHECK(seenAt(draw(renderer, s), kSize / 2, kSize / 2) == 'G');
            }
        }
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("A mirrored ball is lit as the ball it mirrors", "[gpu][prepass-faces]") {
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.setQuality(rendering::QualityTier::Offline);
    for (const bool procedural : {false, true}) {
        for (const bool doubleSided : {false, true}) {
            INFO("procedural " << procedural << ", double-sided " << doubleSided);
            const auto ball = [&](bool mirrored) {
                scene::Scene s = stage();
                s.environment.ambientOcclusion = true;
                scene::Material m;
                m.baseColor = {0.8f, 0.05f, 0.05f};
                m.roughness = 0.6f;
                m.doubleSided = doubleSided;
                scene::MeshData mesh = scene::makeUvSphere(1.0f, 48, 24);
                if (procedural) {
                    scene::ProceduralGeometry g;
                    g.name = "ball";
                    g.source.kind = scene::PrimitiveKind::Mesh;
                    g.source.asset = "ball";
                    g.source.assetMesh = std::make_shared<const scene::MeshData>(std::move(mesh));
                    g.instances = {record({0.0f, 0.0f, 0.0f}, mirrored)};
                    g.structureVersion = 1;
                    g.meshHash = 0xBA11u;
                    g.material = m;
                    s.procedurals.push_back(std::move(g));
                } else {
                    scene::Entity& e = s.addEntity("ball", s.addMesh(std::move(mesh)));
                    e.transform.scale.x = mirrored ? -1.0f : 1.0f;
                    e.material = m;
                }
                return draw(renderer, s);
            };
            const gpu::Image8 plain = ball(false);
            const gpu::Image8 mirrored = ball(true);
            REQUIRE(seenAt(plain, kSize / 2, kSize / 2) == 'R');
            std::size_t differ = 0;
            for (std::size_t i = 0; i < plain.rgba.size(); ++i) {
                differ += std::abs(int{plain.rgba[i]} - int{mirrored.rgba[i]}) > 8 ? 1u : 0u;
            }
            INFO(differ << " of " << plain.rgba.size() << " values differ by more than 8");
            CHECK(differ < plain.rgba.size() / 200);
        }
    }
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("A scatter with some copies mirrored shows them all", "[gpu][prepass-faces]") {
    // One draw has one winding, so such an object draws both faces, in the prepass and in the colour alike.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.setQuality(rendering::QualityTier::Offline);
    scene::Scene s = stage();
    s.environment.ambientOcclusion = true;
    addCard(s, Kind::Procedural, true, false);
    scene::ProceduralGeometry& g = s.procedurals.back();
    g.instances = {record({-1.05f, 0.0f, 0.0f}, false), record({1.05f, 0.0f, 0.0f}, true)};
    const gpu::Image8 img = draw(renderer, s);
    dump(img, "faces-mixed");
    // 6 m away with a 0.5 rad field of view the half height is 1.53 m
    CHECK(seenAt(img, kSize / 4, kSize / 2) == 'R');
    CHECK(seenAt(img, kSize * 3 / 4, kSize / 2) == 'R');
    CHECK(ctx->errorCount() == 0);
}

TEST_CASE("A single-sided wall seen from behind still casts its shadow", "[gpu][prepass-faces][shadows]") {
    // The shadow views keep drawing both faces: the wall that is not seen still stops the light.
    auto ctx = makeContext();
    gpu::ShaderLibrary shaders(*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(*ctx, shaders);
    REQUIRE(renderer.init().has_value());
    renderer.setQuality(rendering::QualityTier::Offline);
    for (const Kind kind : kKinds) {
        INFO(nameOf(kind));
        const auto brightness = [&](bool casts) {
            scene::Scene s = stage();
            s.environment.ambientOcclusion = true;
            s.environment.environmentIntensity = 0.0f;
            s.lights.back().castsShadow = casts;
            addCard(s, kind, false, false);
            return int{draw(renderer, s).pixel(kSize / 2, kSize / 2)[1]};
        };
        const int lit = brightness(false);
        const int shadowed = brightness(true);
        INFO("green behind the wall: lit " << lit << ", in its shadow " << shadowed);
        CHECK(lit > 60);
        CHECK(shadowed * 2 < lit);
    }
    CHECK(ctx->errorCount() == 0);
}
