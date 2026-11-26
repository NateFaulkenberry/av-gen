// ADR-2177: a glTF emissive texture, as glTF defines it, on the CPU side of the frame.
//
//   * the importer reads the emissive texture (sRGB), its factor and its strength, and the UV set and
//     KHR_texture_transform it names -- read into the vertex UV and baked there, because a vertex
//     carries one UV and the shader samples every texture through it;
//   * textures of one material that name different channels fall back to TEXCOORD_0, with a warning;
//   * the route audit counts a textured emitter as emitting exactly when glTF says it emits: the
//     texture multiplies the factor, so a zero factor emits nothing whatever the texture holds.
//
// What the GPU suite proves on pixels is in tests/rendering/test_emissive_texture_gpu.cpp.

#include "assets/asset_registry.hpp"
#include "assets/gltf_loader.hpp"
#include "core/time.hpp"
#include "params/liveness.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "scene/route_liveness.hpp"
#include "scene/scene.hpp"
#include "signals/signal_bus.hpp"
#include "signals/source.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

using namespace avgen;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
namespace fs = std::filesystem;

namespace {

// Four distinct texels, so a texture that arrives transposed, flipped or as another slot's image is caught.
const std::vector<std::uint8_t> kTexels = {
    255, 32,  0,   255, /**/ 0,   200, 40,  255, //
    10,  20,  250, 255, /**/ 128, 128, 128, 255, //
};

testsupport::GlbTexture texture(int texCoord = 0) {
    testsupport::GlbTexture t;
    t.width = 2;
    t.height = 2;
    t.rgba = kTexels;
    t.texCoord = texCoord;
    return t;
}

// A plane whose TEXCOORD_1 differs from its TEXCOORD_0 at every vertex.
testsupport::GlbMesh plane(const std::string& name) {
    testsupport::GlbMesh m;
    m.node = name;
    m.material = name + "_mat";
    m.color = glm::vec3(0.05f);
    testsupport::appendPlane(m, {-1.0f, -1.0f}, {1.0f, 1.0f}, 0.0f);
    m.uvs1 = {{0.1f, 0.2f}, {0.3f, 0.4f}, {0.5f, 0.6f}, {0.7f, 0.8f}};
    return m;
}

const scene::Entity& entityNamed(const scene::Scene& s, const std::string& name) {
    const auto it = std::find_if(s.entities.begin(), s.entities.end(),
                                 [&](const scene::Entity& e) { return e.name == name; });
    REQUIRE(it != s.entities.end());
    return *it;
}

bool hasRule(const std::vector<params::liveness::Finding>& findings, const std::string& rule) {
    return std::any_of(findings.begin(), findings.end(),
                       [&](const params::liveness::Finding& f) { return f.rule == rule; });
}

} // namespace

TEST_CASE("The glTF importer reads the emissive texture, its factor and strength, and its UV set and transform",
          "[assets][gltf][emissive][adr2177]") {
    testsupport::GlbMesh glow = plane("glow");
    glow.emissive = glm::vec3(1.0f, 0.5f, 0.25f);
    glow.emissiveStrength = 3.0f;
    glow.emissiveTexture = texture(1);
    glow.emissiveTexture.transform = true;
    glow.emissiveTexture.offset = {0.25f, 0.5f};
    glow.emissiveTexture.rotation = std::numbers::pi_v<float> / 2.0f;
    glow.emissiveTexture.scale = {2.0f, 0.5f};
    const std::vector<testsupport::GlbMesh> meshes{glow};
    const fs::path file = testsupport::writeMeshesGlb("emissive_texture_import", meshes);

    scene::Scene s;
    const auto summary = assets::loadGltf(file, s);
    REQUIRE(summary.has_value());
    INFO("warnings: " << nlohmann::json(summary->warnings).dump());
    CHECK(summary->warnings.empty());
    const scene::Entity& e = entityNamed(s, "glow");
    const scene::Material& m = e.material;

    // The factor and KHR_materials_emissive_strength, as the shader reads them.
    CHECK(m.emissiveColor == glm::vec3(1.0f, 0.5f, 0.25f));
    CHECK(m.emissiveIntensity == 3.0f);
    // The texture: decoded, in the sRGB colour space glTF gives every emissive texture, texel for texel.
    REQUIRE(m.emissiveTexture.valid());
    REQUIRE(m.emissiveTexture.texture < s.textures.size());
    const scene::TextureData& t = s.textures[m.emissiveTexture.texture];
    CHECK(t.format == scene::TextureFormat::Rgba8Srgb);
    CHECK(t.width == 2);
    CHECK(t.height == 2);
    CHECK(t.data == kTexels);
    CHECK_FALSE(m.baseColorTexture.valid());

    // The UVs: TEXCOORD_1 (the set the emissive texture names), through T * R * S. For a quarter turn
    // KHR_texture_transform's matrix is u' = sy v + ox, v' = -sx u + oy.
    REQUIRE(e.mesh < s.meshes.size());
    const auto& vertices = s.meshes[e.mesh].vertices;
    REQUIRE(vertices.size() == 4);
    for (std::size_t i = 0; i < 4; ++i) {
        const glm::vec2 raw = glow.uvs1[i];
        INFO("vertex " << i);
        CHECK_THAT(vertices[i].uv.x, WithinAbs(0.5f * raw.y + 0.25f, 1e-5));
        CHECK_THAT(vertices[i].uv.y, WithinAbs(-2.0f * raw.x + 0.5f, 1e-5));
    }
    fs::remove(file);
}

TEST_CASE("The glTF importer honours an emissive texture's own set with no transform, and refuses a split channel",
          "[assets][gltf][emissive][adr2177]") {
    SECTION("an emissive texture on TEXCOORD_1, alone in its material, is sampled through TEXCOORD_1") {
        testsupport::GlbMesh glow = plane("glow");
        glow.emissive = glm::vec3(1.0f);
        glow.emissiveTexture = texture(1);
        const std::vector<testsupport::GlbMesh> meshes{glow};
        const fs::path file = testsupport::writeMeshesGlb("emissive_texture_set1", meshes);
        scene::Scene s;
        const auto summary = assets::loadGltf(file, s);
        REQUIRE(summary.has_value());
        CHECK(summary->warnings.empty());
        const auto& vertices = s.meshes[entityNamed(s, "glow").mesh].vertices;
        REQUIRE(vertices.size() == 4);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(vertices[i].uv == glow.uvs1[i]);
        }
        fs::remove(file);
    }
    SECTION("a base colour on TEXCOORD_0 and an emissive on TEXCOORD_1 cannot share one UV: set 0, and a warning") {
        testsupport::GlbMesh split = plane("split");
        split.emissive = glm::vec3(1.0f);
        split.emissiveTexture = texture(1);
        split.baseColorTexture = texture(0);
        const std::vector<testsupport::GlbMesh> meshes{split};
        const fs::path file = testsupport::writeMeshesGlb("emissive_texture_split", meshes);
        scene::Scene s;
        const auto summary = assets::loadGltf(file, s);
        REQUIRE(summary.has_value());
        REQUIRE(summary->warnings.size() == 1);
        CHECK_THAT(summary->warnings.front(), ContainsSubstring("split_mat"));
        CHECK_THAT(summary->warnings.front(), ContainsSubstring("emissive TEXCOORD_1"));
        const auto& vertices = s.meshes[entityNamed(s, "split").mesh].vertices;
        REQUIRE(vertices.size() == 4);
        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(vertices[i].uv == split.uvs[i]);
        }
        fs::remove(file);
    }
}

TEST_CASE("The route audit counts a textured emitter as emitting when its factor is not zero, and only then",
          "[liveness][scene][emissive][adr2177]") {
    // Three glTF nodes: an emitter whose colour lives in its texture (factor 1, as Blender exports one), the
    // same texture under a zero factor (glTF: texture x factor, so it emits nothing), and the factor alone.
    testsupport::GlbMesh textured = plane("textured");
    textured.emissive = glm::vec3(1.0f);
    textured.emissiveStrength = 4.0f;
    textured.emissiveTexture = texture();
    testsupport::GlbMesh blackFactor = plane("blackFactor");
    blackFactor.emissiveTexture = texture();
    blackFactor.emissiveStrength = 4.0f;
    testsupport::GlbMesh factorOnly = plane("factorOnly");
    factorOnly.emissive = glm::vec3(0.2f, 0.9f, 1.0f);
    const fs::path a = testsupport::writeMeshesGlb("emissive_audit_textured", std::vector{textured});
    const fs::path b = testsupport::writeMeshesGlb("emissive_audit_black", std::vector{blackFactor});
    const fs::path c = testsupport::writeMeshesGlb("emissive_audit_factor", std::vector{factorOnly});

    assets::AssetRegistry registry{testsupport::processTempDir()};
    params::ParameterSet params;
    params::Modulator modulator;
    signals::SignalBus bus;
    signals::SourceRack sources;
    const auto node = [](const std::string& name, const fs::path& file) {
        return nlohmann::json{{"name", name}, {"kind", "gltf"}, {"asset", file.filename().string()}};
    };
    const nlohmann::json document{{"format", "avgen-scene"}, {"version", 1}, {"name", "emissive-audit"},
                                  {"nodes", {node("lit", a), node("dark", b), node("plain", c)}}};
    auto loaded = scene::Composition::fromJson(document, registry);
    REQUIRE(loaded.has_value());
    std::unique_ptr<scene::Composition> composition = std::move(*loaded);
    composition->attach(params, modulator);
    composition->update(FrameTime{});
    sources.attach(bus, params);

    // The scene the audit reads carries the texture, so the verdict is about the material and not a lost import.
    const scene::Scene& scene = composition->scene();
    const auto litEntity = std::find_if(scene.entities.begin(), scene.entities.end(), [](const scene::Entity& e) {
        return e.material.emissiveTexture.valid() && e.material.emissiveColor != glm::vec3(0.0f);
    });
    REQUIRE(litEntity != scene.entities.end());

    scene::LivenessInputs in;
    in.bus = &bus;
    in.params = &params;
    in.sources = &sources;
    in.composition = composition.get();
    in.durationSeconds = 60.0;
    in.hasAudio = true;
    const scene::SceneLivenessFacts facts(in);
    const auto audit = [&](const std::string& path) {
        return params::liveness::Registry::standard().checkTarget(path, -1, facts);
    };
    CHECK_FALSE(hasRule(audit("nodes/lit/emissiveBoost"), "node-emits-nothing"));
    CHECK_FALSE(hasRule(audit("nodes/plain/emissiveBoost"), "node-emits-nothing"));
    // Before ADR-2177 the texture alone counted, and a boost on a black-factor surface was called live.
    CHECK(hasRule(audit("nodes/dark/emissiveBoost"), "node-emits-nothing"));

    composition.reset();
    fs::remove(a);
    fs::remove(b);
    fs::remove(c);
}
