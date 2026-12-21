// ADR-1143 (thin film and anisotropy in pbr_shade): the parts with no GPU in them -- the scene-file
// blocks on every owner that authors a material, the parameters, the packing the shader decodes, and the
// CPU twin of the thin-film tint the shader evaluates. The ObjectUniforms layout (optics at 512, 528
// bytes in a 768-byte slot) is pinned by static_asserts in scene_renderer.hpp and, against the WGSL
// mirror, by test_renderer_layout_guards.cpp.

#include "assets/asset_registry.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "pathtrace/snapshot.hpp"
#include "rendering/height_pack.hpp"
#include "rendering/optics_pack.hpp"
#include "scene/composition.hpp"
#include "scene/material_optics.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/procedural.hpp"
#include "scene/scene.hpp"
#include "scene/sdf_object.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

using namespace avgen;
using Catch::Approx;

namespace {

// Hue in degrees (0..360) of a linear RGB triple, the HSV way.
float hueDegrees(const glm::vec3& c) {
    const float mx = std::max({c.r, c.g, c.b});
    const float mn = std::min({c.r, c.g, c.b});
    const float d = mx - mn;
    if (d <= 1e-6f) {
        return 0.0f;
    }
    float h = 0.0f;
    if (mx == c.r) {
        h = std::fmod((c.g - c.b) / d, 6.0f);
    } else if (mx == c.g) {
        h = (c.b - c.r) / d + 2.0f;
    } else {
        h = (c.r - c.g) / d + 4.0f;
    }
    h *= 60.0f;
    return h < 0.0f ? h + 360.0f : h;
}

constexpr float kSteelF0 = 0.56f; // a polished steel's normal-incidence reflectance (luminance)

} // namespace

TEST_CASE("Thin-film and anisotropy blocks read, write back exactly and refuse what they do not know",
          "[material_optics][adr1143]") {
    scene::ThinFilm t;
    REQUIRE(scene::readThinFilm(nlohmann::json::parse(R"({"thickness": 60, "ior": 2.2})"), t).has_value());
    CHECK(t.thickness == 60.0f);
    CHECK(t.ior == Approx(2.2f));
    CHECK(t.enabled());
    scene::ThinFilm tBack;
    REQUIRE(scene::readThinFilm(scene::thinFilmToJson(t), tBack).has_value());
    CHECK(scene::thinFilmToJson(tBack) == scene::thinFilmToJson(t));
    CHECK_FALSE(scene::thinFilmIsDefault(t));
    CHECK(scene::thinFilmIsDefault(scene::ThinFilm{}));
    CHECK_FALSE(scene::ThinFilm{}.enabled());

    scene::Anisotropy a;
    REQUIRE(scene::readAnisotropy(nlohmann::json::parse(R"({"strength": -0.5, "rotation": 1.25})"), a).has_value());
    CHECK(a.strength == -0.5f);
    CHECK(a.rotation == 1.25f);
    CHECK(a.enabled());
    scene::Anisotropy aBack;
    REQUIRE(scene::readAnisotropy(scene::anisotropyToJson(a), aBack).has_value());
    CHECK(scene::anisotropyToJson(aBack) == scene::anisotropyToJson(a));
    CHECK(scene::anisotropyIsDefault(scene::Anisotropy{}));

    // A key it does not know is named; a wrong type and a non-number are refused.
    scene::ThinFilm u;
    const auto bad = scene::readThinFilm(nlohmann::json::parse(R"({"thicknes": 60})"), u);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().message.find("thicknes") != std::string::npos);
    CHECK_FALSE(scene::readThinFilm(nlohmann::json::parse(R"({"thickness": "60"})"), u).has_value());
    CHECK_FALSE(scene::readThinFilm(nlohmann::json::parse(R"(60)"), u).has_value());
    scene::Anisotropy v;
    CHECK_FALSE(scene::readAnisotropy(nlohmann::json::parse(R"({"angle": 1})"), v).has_value());

    // Only an authored block is written: a default material adds no key to the file it writes.
    nlohmann::json m = nlohmann::json::object();
    scene::writeMaterialOptics(scene::Material{}, m);
    CHECK(m.empty());
    scene::Material film;
    film.thinFilm.thickness = 40.0f;
    scene::writeMaterialOptics(film, m);
    CHECK(m.contains("thinFilm"));
    CHECK_FALSE(m.contains("anisotropy"));
}

TEST_CASE("Optics packing: off is exactly zero whatever the ior and rotation say", "[material_optics][adr1143]") {
    CHECK(rendering::packOptics(scene::Material{}) == glm::vec4(0.0f));
    // Explicitly zero thickness and strength with non-default ior and rotation: the same bytes.
    scene::Material zero;
    zero.thinFilm.thickness = 0.0f;
    zero.thinFilm.ior = 1.7f;
    zero.anisotropy.strength = 0.0f;
    zero.anisotropy.rotation = 1.2f;
    CHECK(rendering::packOptics(zero) == glm::vec4(0.0f));

    scene::Material on;
    on.thinFilm.thickness = 300.0f;
    on.thinFilm.ior = 2.4f;
    on.anisotropy.strength = 0.8f;
    on.anisotropy.rotation = 0.5f;
    CHECK(rendering::packOptics(on) == glm::vec4(300.0f, 2.4f, 0.8f, 0.5f));
    on.thinFilm.ior = 9.0f;
    on.anisotropy.strength = -3.0f;
    const glm::vec4 clamped = rendering::packOptics(on);
    CHECK(clamped.y == 5.0f);
    CHECK(clamped.z == -1.0f);
}

TEST_CASE("The thin-film tint is neutral at zero and walks the temper colours as the oxide thickens",
          "[material_optics][adr1143]") {
    // Zero thickness is exactly neutral, at every angle, for a metal and a dielectric.
    for (float cosV : {1.0f, 0.7f, 0.2f}) {
        CHECK(scene::thinFilmTint(cosV, 0.0f, 2.4f, kSteelF0, 1.0f) == glm::vec3(1.0f));
        CHECK(scene::thinFilmTint(cosV, 0.0f, 1.5f, 0.04f, 0.0f) == glm::vec3(1.0f));
    }
    // And continuous into it: a 1 nm film is within a percent of neutral.
    const glm::vec3 thin = scene::thinFilmTint(1.0f, 1.0f, 2.4f, kSteelF0, 1.0f);
    CHECK(glm::all(glm::lessThan(glm::abs(thin - glm::vec3(1.0f)), glm::vec3(0.01f))));

    // The first-order temper sequence on steel (Bhadeshia): straw, bronze, purple, blue, pale blue.
    // With an oxide of ior 2.4 it spans about 20..90 nm of physical thickness.
    const glm::vec3 straw = scene::thinFilmTint(1.0f, 30.0f, 2.4f, kSteelF0, 1.0f);
    const glm::vec3 purple = scene::thinFilmTint(1.0f, 55.0f, 2.4f, kSteelF0, 1.0f);
    const glm::vec3 blue = scene::thinFilmTint(1.0f, 70.0f, 2.4f, kSteelF0, 1.0f);
    INFO("straw " << straw.r << " " << straw.g << " " << straw.b);
    INFO("purple " << purple.r << " " << purple.g << " " << purple.b);
    INFO("blue " << blue.r << " " << blue.g << " " << blue.b);
    CHECK(straw.r > straw.g);
    CHECK(straw.g > straw.b); // warm: red over green over blue
    CHECK(hueDegrees(straw) > 30.0f);
    CHECK(hueDegrees(straw) < 60.0f);
    CHECK(purple.b > purple.g);
    CHECK(purple.r > purple.g); // red and blue over green
    CHECK(hueDegrees(purple) > 260.0f);
    CHECK(hueDegrees(purple) < 320.0f);
    CHECK(blue.b > blue.g);
    CHECK(blue.g > blue.r);
    CHECK(hueDegrees(blue) > 200.0f);
    CHECK(hueDegrees(blue) < 250.0f);

    // Monotone: from straw on, the hue only ever turns one way (down through red into the blues), so the
    // sequence cannot skip back -- a straw never appears between the purple and the blue.
    std::vector<float> unwrapped;
    for (float nm = 25.0f; nm <= 80.0f; nm += 2.5f) {
        const float h = hueDegrees(scene::thinFilmTint(1.0f, nm, 2.4f, kSteelF0, 1.0f));
        float u = h;
        if (!unwrapped.empty()) {
            while (u > unwrapped.back() + 180.0f) {
                u -= 360.0f;
            }
            while (u < unwrapped.back() - 180.0f) {
                u += 360.0f;
            }
        }
        unwrapped.push_back(u);
    }
    for (std::size_t i = 1; i < unwrapped.size(); ++i) {
        INFO("step " << i << ": " << unwrapped[i - 1] << " -> " << unwrapped[i]);
        CHECK(unwrapped[i] <= unwrapped[i - 1] + 1.0f);
    }
    CHECK(unwrapped.front() - unwrapped.back() > 150.0f); // straw to blue is a long way round

    // A thicker film repeats the sequence (second order) and still tints: 300 nm is not neutral.
    const glm::vec3 t300 = scene::thinFilmTint(1.0f, 300.0f, 2.4f, kSteelF0, 1.0f);
    CHECK(glm::length(t300 - glm::vec3(1.0f)) > 0.2f);
    // The colour moves with the view angle (the optical path shortens with cos theta_t).
    const glm::vec3 grazing = scene::thinFilmTint(0.3f, 55.0f, 2.4f, kSteelF0, 1.0f);
    CHECK(glm::length(grazing - purple) > 0.05f);
}

TEST_CASE("A procedural node's material carries thin film and anisotropy through its file and its parameters",
          "[material_optics][adr1143]") {
    const auto j = nlohmann::json::parse(R"({
        "source": {"kind": "sphere", "radius": 1.0}, "distribution": {"kind": "single"},
        "material": {"baseColor": [0.6, 0.6, 0.6], "metallic": 1,
                     "thinFilm": {"thickness": 55, "ior": 2.3}, "anisotropy": {"strength": 0.8, "rotation": 0.4}}})");
    auto g = scene::ProceduralGeometry::fromJson(j);
    REQUIRE(g.has_value());
    CHECK(g->material.thinFilm.thickness == 55.0f);
    CHECK(g->material.thinFilm.ior == Approx(2.3f));
    CHECK(g->material.anisotropy.strength == Approx(0.8f));
    CHECK(g->material.anisotropy.rotation == Approx(0.4f));
    const nlohmann::json written = g->toJson();
    CHECK(written.at("material").at("thinFilm").at("thickness") == 55.0f);
    CHECK(written.at("material").at("anisotropy").at("rotation") == 0.4f);
    auto again = scene::ProceduralGeometry::fromJson(written);
    REQUIRE(again.has_value());
    CHECK(again->toJson() == written);

    // Never written unless authored; an unknown key inside the block is an error naming it.
    auto plain = scene::ProceduralGeometry::fromJson(nlohmann::json::parse(
        R"({"source": {"kind": "sphere", "radius": 1.0}, "distribution": {"kind": "single"}})"));
    REQUIRE(plain.has_value());
    CHECK_FALSE(plain->toJson().at("material").contains("thinFilm"));
    CHECK_FALSE(plain->toJson().at("material").contains("anisotropy"));
    const auto bad = scene::ProceduralGeometry::fromJson(nlohmann::json::parse(
        R"({"source": {"kind": "sphere", "radius": 1.0}, "distribution": {"kind": "single"},
            "material": {"thinFilm": {"depth": 3}}})"));
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().message.find("depth") != std::string::npos);

    // Registered whatever the file said, so either look can be switched on from the panel or a route.
    params::ParameterSet params;
    auto p = scene::registerProceduralParameters(params, *plain, "procedural/ball/");
    auto* thickness = params.findAs<float>("procedural/ball/material/thinFilm/thickness");
    auto* ior = params.findAs<float>("procedural/ball/material/thinFilm/ior");
    auto* strength = params.findAs<float>("procedural/ball/material/anisotropy/strength");
    auto* rotation = params.findAs<float>("procedural/ball/material/anisotropy/rotation");
    REQUIRE(thickness != nullptr);
    REQUIRE(ior != nullptr);
    REQUIRE(strength != nullptr);
    REQUIRE(rotation != nullptr);
    CHECK(thickness->value() == 0.0f);
    CHECK(ior->value() == Approx(2.4f));
    CHECK(strength->value() == 0.0f);
    thickness->setBase(70.0f);
    strength->setBase(-0.6f);
    rotation->setBase(1.0f);
    params.resetFinals();
    scene::ProceduralGeometry live = *plain;
    REQUIRE(scene::applyProceduralParameterValues(p, *plain, live));
    CHECK(live.material.thinFilm.thickness == 70.0f);
    CHECK(live.material.anisotropy.strength == Approx(-0.6f));
    CHECK(live.material.anisotropy.rotation == 1.0f);
    scene::unregisterProceduralParameters(params, p);
    CHECK(params.findAs<float>("procedural/ball/material/thinFilm/thickness") == nullptr);
    CHECK(params.findAs<float>("procedural/ball/material/anisotropy/rotation") == nullptr);
}

TEST_CASE("An SDF object's material carries thin film and anisotropy through its file and its parameters",
          "[material_optics][adr1143]") {
    const auto j = nlohmann::json::parse(R"({"name": "orb", "tree": {"root": {"kind": "sphere", "radius": 1.0}},
        "boundsMin": [-1.5, -1.5, -1.5], "boundsMax": [1.5, 1.5, 1.5],
        "material": {"baseColor": [0.6, 0.6, 0.6], "metallic": 1,
                     "thinFilm": {"thickness": 300}, "anisotropy": {"strength": 0.8}}})");
    auto o = scene::SdfObject::fromJson(j);
    REQUIRE(o.has_value());
    CHECK(o->material.thinFilm.thickness == 300.0f);
    CHECK(o->material.thinFilm.ior == Approx(2.4f)); // the default, kept
    CHECK(o->material.anisotropy.strength == Approx(0.8f));
    const nlohmann::json written = o->toJson();
    CHECK(written.at("material").at("thinFilm").at("thickness") == 300.0f);
    auto again = scene::SdfObject::fromJson(written);
    REQUIRE(again.has_value());
    CHECK(again->toJson() == written);

    params::ParameterSet params;
    auto p = scene::registerSdfParameters(params, *o, "sdf/orb/");
    auto* thickness = params.findAs<float>("sdf/orb/material/thinFilm/thickness");
    auto* strength = params.findAs<float>("sdf/orb/material/anisotropy/strength");
    REQUIRE(thickness != nullptr);
    REQUIRE(strength != nullptr);
    CHECK(thickness->value() == 300.0f);
    REQUIRE(params.findAs<float>("sdf/orb/material/thinFilm/ior") != nullptr);
    REQUIRE(params.findAs<float>("sdf/orb/material/anisotropy/rotation") != nullptr);
    thickness->setBase(60.0f);
    strength->setBase(0.0f);
    params.resetFinals();
    scene::SdfObject live = *o;
    scene::applySdfParameters(p, *o, live);
    CHECK(live.material.thinFilm.thickness == 60.0f);
    CHECK(live.material.anisotropy.strength == 0.0f);
    scene::unregisterSdfParameters(params, p);
    CHECK(params.findAs<float>("sdf/orb/material/thinFilm/thickness") == nullptr);
}

TEST_CASE("A terrain or orb node's material carries thin film and anisotropy into the scene",
          "[material_optics][adr1143][composition]") {
    assets::AssetRegistry registry{testsupport::processTempDir()};
    const auto text = R"({
      "format": "avgen-scene", "version": 1, "name": "optics",
      "nodes": [
        { "name": "ball", "kind": "orb", "material": { "baseColor": [0.6, 0.6, 0.6], "metallic": 1,
            "thinFilm": { "thickness": 45, "ior": 2.4 }, "anisotropy": { "strength": 0.7, "rotation": 0.3 } } },
        { "name": "ground", "kind": "terrain", "world": { "name": "small", "size": [40, 40] },
          "terrain": { "chunkSize": 20.0, "resolution": 4, "lodLevels": 1 },
          "material": { "baseColor": [0.3, 0.3, 0.3], "thinFilm": { "thickness": 65 } } }
      ]})";
    auto comp = scene::Composition::fromJson(nlohmann::json::parse(text), registry);
    REQUIRE(comp.has_value());
    const scene::CompositionNode* ball = (*comp)->findNode("ball");
    REQUIRE(ball != nullptr);
    CHECK(ball->terrainMaterial.thinFilm.thickness == 45.0f);
    CHECK(ball->terrainMaterial.anisotropy.strength == Approx(0.7f));

    params::ParameterSet params;
    params::Modulator modulator;
    (*comp)->attach(params, modulator);
    (*comp)->update(FrameTime{});
    bool sawOrb = false;
    for (const scene::Entity& e : (*comp)->scene().entities) {
        if (e.name == "ball") {
            sawOrb = true;
            CHECK(e.material.thinFilm.thickness == 45.0f);
            CHECK(e.material.anisotropy.rotation == Approx(0.3f));
            CHECK(rendering::packOptics(e.material) == glm::vec4(45.0f, 2.4f, 0.7f, 0.3f));
        }
    }
    CHECK(sawOrb);

    // The terrain's block is written back (a terrain node's material is the one composition saves).
    const nlohmann::json j = (*comp)->toJson();
    bool sawGround = false;
    for (const nlohmann::json& n : j.at("nodes")) {
        if (n.at("name") == "ground") {
            sawGround = true;
            CHECK(n.at("material").at("thinFilm").at("thickness") == 65.0f);
            CHECK_FALSE(n.at("material").contains("anisotropy"));
        }
    }
    CHECK(sawGround);

    // An unknown key in the block fails the load and names the node.
    const auto bad = scene::Composition::fromJson(nlohmann::json::parse(R"({
      "format": "avgen-scene", "version": 1, "name": "bad",
      "nodes": [ { "name": "ball", "kind": "orb", "material": { "anisotropy": { "power": 1 } } } ]})"),
                                                  registry);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().message.find("power") != std::string::npos);
    CHECK(bad.error().message.find("ball") != std::string::npos);
}

TEST_CASE("The CPU path tracer says it traces thin film and anisotropy as the bare material",
          "[material_optics][adr1143][pathtrace]") {
    scene::Scene s;
    const auto mesh = s.addMesh(scene::makeIcosphere(1.0f, 2));
    auto& filmed = s.addEntity("filmed", mesh);
    filmed.material.thinFilm.thickness = 55.0f;
    auto& brushed = s.addEntity("brushed", mesh);
    brushed.material.anisotropy.strength = 0.8f;
    auto& both = s.addEntity("both", mesh);
    both.material.thinFilm.thickness = 300.0f;
    both.material.anisotropy.strength = -0.5f;
    s.addEntity("plain", mesh);

    const auto find = [](const pathtrace::Snapshot& snap, const std::string& feature) -> const pathtrace::Capability* {
        for (const pathtrace::Capability& c : snap.capabilities.entries) {
            if (c.feature == feature) {
                return &c;
            }
        }
        return nullptr;
    };
    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    const pathtrace::Capability* film = find(snap, "thin-film material");
    const pathtrace::Capability* aniso = find(snap, "anisotropic material");
    REQUIRE(film != nullptr);
    REQUIRE(aniso != nullptr);
    CHECK(film->support == pathtrace::Support::Degraded);
    CHECK(film->count == 2);
    CHECK(aniso->support == pathtrace::Support::Degraded);
    CHECK(aniso->count == 2);
    CHECK(snap.capabilities.anyDegraded());

    // A scene that uses neither says nothing about either.
    scene::Scene plain;
    plain.addEntity("plain", plain.addMesh(scene::makeIcosphere(1.0f, 2)));
    const pathtrace::Snapshot clean = pathtrace::buildSnapshot(plain);
    CHECK(find(clean, "thin-film material") == nullptr);
    CHECK(find(clean, "anisotropic material") == nullptr);
}

// ADR-1603: the refraction block -- read, written only when authored, its parameters, and its packing.
TEST_CASE("The refraction block reads, round-trips and packs to zero when off", "[material][refraction][adr1603]") {
    scene::Material m;
    CHECK_FALSE(m.refraction.enabled());
    REQUIRE(scene::readMaterialOptics(nlohmann::json::parse(
                                          R"({"refraction": {"strength": 0.04, "opacity": 0.2, "thickness": 3,
                                                             "absorption": [0.6, 0.2, 0.05]}})"),
                                      m)
                .has_value());
    CHECK(m.refraction.enabled());
    CHECK(m.refraction.opacity == 0.2f);
    CHECK(m.refraction.absorption == glm::vec3(0.6f, 0.2f, 0.05f));
    nlohmann::json written = nlohmann::json::object();
    scene::writeMaterialOptics(m, written);
    scene::Material back;
    REQUIRE(scene::readMaterialOptics(written, back).has_value());
    CHECK(scene::refractionToJson(back.refraction) == scene::refractionToJson(m.refraction));
    // a scalar absorption is grey; unknown keys and bad types fail and say where
    scene::Refraction grey;
    REQUIRE(scene::readRefraction(nlohmann::json{{"absorption", 0.5}}, grey).has_value());
    CHECK(grey.absorption == glm::vec3(0.5f));
    CHECK_FALSE(scene::readRefraction(nlohmann::json{{"ior", 1.5}}, grey).has_value());
    CHECK_FALSE(scene::readRefraction(nlohmann::json{{"absorption", "red"}}, grey).has_value());
    // an unauthored block writes nothing: every existing scene saves the file it had
    nlohmann::json none = nlohmann::json::object();
    scene::writeMaterialOptics(scene::Material{}, none);
    CHECK_FALSE(none.contains("refraction"));
    // packing: off is exactly zero whatever the other fields say
    scene::Material off = m;
    off.refraction.strength = 0.0f;
    CHECK(rendering::packRefraction(off, true).lane0 == glm::vec4(0.0f));
    CHECK(rendering::packRefraction(off, true).lane1 == glm::vec4(0.0f));
    CHECK(rendering::packRefraction(m, true).lane0 == glm::vec4(0.04f, 0.2f, 3.0f, 0.0f));
}

// ADR-1640: the dispersion key -- read, round-tripped, written only when authored, a parameter, and packed into lane0.w
// only while the ladder allows it.
TEST_CASE("Refraction dispersion reads, round-trips, and packs only while allowed", "[material][refraction][adr1640]") {
    scene::Material m;
    CHECK(m.refraction.dispersion == 0.0f);
    REQUIRE(scene::readMaterialOptics(
                nlohmann::json::parse(R"({"refraction": {"strength": 0.05, "opacity": 0.1, "dispersion": 0.35}})"), m)
                .has_value());
    CHECK(m.refraction.dispersion == 0.35f);
    nlohmann::json written = nlohmann::json::object();
    scene::writeMaterialOptics(m, written);
    REQUIRE(written["refraction"].contains("dispersion"));
    scene::Material back;
    REQUIRE(scene::readMaterialOptics(written, back).has_value());
    CHECK(back.refraction.dispersion == 0.35f);
    CHECK(scene::refractionToJson(back.refraction) == scene::refractionToJson(m.refraction));
    // a block without dispersion writes the four keys it wrote before ADR-1640
    scene::Material plain = m;
    plain.refraction.dispersion = 0.0f;
    CHECK_FALSE(scene::refractionToJson(plain.refraction).contains("dispersion"));
    CHECK(scene::refractionToJson(plain.refraction).size() == 4);
    // dispersion alone is authored (written), though it does nothing while strength is 0
    scene::Material onlyDispersion;
    onlyDispersion.refraction.dispersion = 0.2f;
    CHECK_FALSE(scene::refractionIsDefault(onlyDispersion.refraction));
    CHECK(rendering::packRefraction(onlyDispersion, true).lane0 == glm::vec4(0.0f));
    CHECK_FALSE(scene::readRefraction(nlohmann::json{{"dispersion", "lots"}}, plain.refraction).has_value());
    // packed into lane0.w, clamped to 2, and 0 when the ladder takes it away
    CHECK(rendering::packRefraction(m, true).lane0 == glm::vec4(0.05f, 0.1f, 2.0f, 0.35f));
    CHECK(rendering::packRefraction(m, false).lane0 == glm::vec4(0.05f, 0.1f, 2.0f, 0.0f));
    CHECK(rendering::packRefraction(plain, true).lane0 == rendering::packRefraction(plain, false).lane0);
    scene::Material wild = m;
    wild.refraction.dispersion = 9.0f;
    CHECK(rendering::packRefraction(wild, true).lane0.w == 2.0f);
    // its parameter
    params::ParameterSet ps;
    const auto p = scene::registerMaterialOpticsParameters(ps, "crystal/", "Crystal", m, nullptr);
    REQUIRE(p.refractionDispersion != nullptr);
    CHECK(ps.findAs<float>("crystal/material/refraction/dispersion") == p.refractionDispersion);
    CHECK(p.refractionDispersion->value() == 0.35f);
    p.refractionDispersion->setBase(0.6f);
    ps.resetFinals();
    scene::Material live = m;
    scene::applyMaterialOpticsParameters(p, live);
    CHECK(live.refraction.dispersion == 0.6f);
}

// ---- ADR-3147: the height map's lane ---------------------------------------------------------------------------------

TEST_CASE("A height map is marched only where the march can be right, with the tier's sample counts",
          "[material_optics][height-maps]") {
    scene::Material m;
    m.heightTexture.texture = 3;
    m.heightDepth = 0.03f;
    const auto realtime = rendering::QualitySettings::forTier(rendering::QualityTier::Realtime);
    const glm::vec4 lane = rendering::packHeight(m, realtime, true);
    CHECK(lane.x == Approx(0.03f));
    CHECK(lane.y == Approx(12.0f));
    CHECK(lane.z == Approx(6.0f));
    CHECK(lane.w == 0.0f);
    // every reason it is drawn flat packs exactly zero
    CHECK(rendering::packHeight(m, realtime, false) == glm::vec4(0.0f)); // not on the GPU
    scene::Material noMap = m;
    noMap.heightTexture = {};
    CHECK(rendering::packHeight(noMap, realtime, true) == glm::vec4(0.0f));
    scene::Material flat = m;
    flat.heightDepth = 0.0f;
    CHECK(rendering::packHeight(flat, realtime, true) == glm::vec4(0.0f));
    for (const auto mode : {scene::AlphaMode::Mask, scene::AlphaMode::Blend}) {
        scene::Material cut = m;
        cut.alphaMode = mode;
        CHECK(rendering::packHeight(cut, realtime, true) == glm::vec4(0.0f));
    }
    scene::Material unlit = m;
    unlit.unlit = true;
    CHECK(rendering::packHeight(unlit, realtime, true) == glm::vec4(0.0f));
    CHECK(rendering::packHeight(m, rendering::QualitySettings::forTier(rendering::QualityTier::Preview), true) ==
          glm::vec4(0.0f));
    // a depth beyond the most the scene may say is held to it
    scene::Material deep = m;
    deep.heightDepth = 3.0f;
    CHECK(rendering::packHeight(deep, realtime, true).x == Approx(scene::kMaxHeightDepth));
    // an arm or a tier asking for more steps than the shader's loops allow is held to them
    auto greedy = realtime;
    greedy.parallaxSteps = 500;
    greedy.parallaxShadowSteps = 500;
    CHECK(rendering::packHeight(m, greedy, true).y == Approx(float(rendering::kMaxParallaxSteps)));
    CHECK(rendering::packHeight(m, greedy, true).z == Approx(float(rendering::kMaxParallaxShadowSteps)));
}

TEST_CASE("The parallax ladder only rises from Preview to Offline", "[material_optics][height-maps]") {
    using rendering::QualitySettings;
    using rendering::QualityTier;
    const auto p = QualitySettings::forTier(QualityTier::Preview);
    const auto r = QualitySettings::forTier(QualityTier::Realtime);
    const auto h = QualitySettings::forTier(QualityTier::High);
    const auto o = QualitySettings::forTier(QualityTier::Offline);
    CHECK(p.parallaxSteps == 0);
    CHECK(p.parallaxShadowSteps == 0);
    CHECK(r.parallaxSteps > 0);
    CHECK(r.parallaxShadowSteps > 0);
    CHECK(h.parallaxSteps > r.parallaxSteps);
    CHECK(h.parallaxShadowSteps > r.parallaxShadowSteps);
    CHECK(o.parallaxSteps > h.parallaxSteps);
    CHECK(o.parallaxShadowSteps > h.parallaxShadowSteps);
    CHECK(o.parallaxSteps <= rendering::kMaxParallaxSteps);
    CHECK(o.parallaxShadowSteps <= rendering::kMaxParallaxShadowSteps);
}

TEST_CASE("The CPU path tracer says it traces a height-mapped material flat", "[material_optics][height-maps][pathtrace]") {
    scene::Scene s;
    const auto mesh = s.addMesh(scene::makeIcosphere(1.0f, 2));
    auto& bark = s.addEntity("bark", mesh);
    bark.material.heightTexture.texture = 0;
    bark.material.heightDepth = 0.02f;
    s.addEntity("plain", mesh);
    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    const pathtrace::Capability* found = nullptr;
    for (const pathtrace::Capability& c : snap.capabilities.entries) {
        if (c.feature == "height-mapped material") {
            found = &c;
        }
    }
    REQUIRE(found != nullptr);
    CHECK(found->support == pathtrace::Support::Degraded);
    CHECK(found->count == 1);
}

// ---- ADR-3150: a terrain's relief takes the same lane -------------------------------------------------------------

TEST_CASE("A terrain's relief is marched only where it can be, with the terrain ladder's counts",
          "[material_optics][height-maps][terrain]") {
    scene::MaterialRelief r;
    r.groundOp = 3;
    r.rockOp = 4;
    r.rock = true;
    r.groundDepth = 0.03f;
    r.rockDepth = 0.07f;
    const auto realtime = rendering::QualitySettings::forTier(rendering::QualityTier::High); // the first tier that marches
    const glm::vec4 lane = rendering::packRelief(r, realtime);
    CHECK(lane.x == Approx(0.07f)); // the deepest layer
    CHECK(lane.y == Approx(float(realtime.reliefSteps)));
    CHECK(lane.z == Approx(float(realtime.reliefShadowSteps)));
    CHECK(lane.w == 0.0f);
    // every reason it is not marched packs exactly zero
    CHECK(rendering::packRelief(scene::MaterialRelief{}, realtime) == glm::vec4(0.0f));
    scene::MaterialRelief flat = r;
    flat.groundDepth = 0.0f;
    flat.rockDepth = 0.0f;
    CHECK(rendering::packRelief(flat, realtime) == glm::vec4(0.0f));
    scene::MaterialRelief noMaps = r;
    noMaps.groundOp = -1;
    noMaps.rockOp = -1; // depths, but no height map to read them from
    CHECK(rendering::packRelief(noMaps, realtime) == glm::vec4(0.0f));
    CHECK(rendering::packRelief(r, rendering::QualitySettings::forTier(rendering::QualityTier::Preview)) == glm::vec4(0.0f));
    // Realtime draws the blend only: the march is over the live budget (see QualitySettings::reliefSteps)
    CHECK(rendering::packRelief(r, rendering::QualitySettings::forTier(rendering::QualityTier::Realtime)) == glm::vec4(0.0f));
    auto off = realtime;
    off.materialProgramsOff = true;
    CHECK(rendering::packRelief(r, off) == glm::vec4(0.0f));
    auto greedy = realtime;
    greedy.reliefSteps = 500;
    greedy.reliefShadowSteps = 500;
    CHECK(rendering::packRelief(r, greedy).y == Approx(float(rendering::kMaxParallaxSteps)));
    CHECK(rendering::packRelief(r, greedy).z == Approx(float(rendering::kMaxParallaxShadowSteps)));
}

TEST_CASE("The terrain relief ladder only rises from Preview to Offline, and costs no more steps than a model's",
          "[material_optics][height-maps][terrain]") {
    using rendering::QualitySettings;
    using rendering::QualityTier;
    const auto p = QualitySettings::forTier(QualityTier::Preview);
    const auto r = QualitySettings::forTier(QualityTier::Realtime);
    const auto h = QualitySettings::forTier(QualityTier::High);
    const auto o = QualitySettings::forTier(QualityTier::Offline);
    CHECK(p.reliefSteps == 0);
    CHECK(p.reliefShadowSteps == 0);
    CHECK(r.reliefSteps == 0); // the live view draws the height blend; the march starts at High
    CHECK(r.reliefShadowSteps == 0);
    CHECK(h.reliefSteps > r.reliefSteps);
    CHECK(h.reliefShadowSteps > r.reliefShadowSteps);
    CHECK(o.reliefSteps > h.reliefSteps);
    CHECK(o.reliefShadowSteps > h.reliefShadowSteps);
    CHECK(o.reliefSteps <= rendering::kMaxParallaxSteps);
    for (const auto& q : {r, h, o}) {
        CHECK(q.reliefSteps <= q.parallaxSteps); // a terrain step reads two layers: never more of them than a model's
    }
}
