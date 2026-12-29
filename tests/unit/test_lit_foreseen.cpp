// The lit features a render starts with (ADR-1815): read ahead from the scene, the effect list and the parameter paths
// that routes, tracks and cues write. An effect or an entity that nothing can switch on costs nothing.

#include "scene/lit_foreseen.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"
#include "world/atmospherics.hpp"
#include "world/effects/effect_instance.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace avgen;
using rendering::foreseenLitFeatures;

TEST_CASE("foreseen lit features: a disabled effect that nothing can enable adds none", "[render][litfeatures]") {
    const scene::Scene s;
    world::EffectInstance comet = world::bioluminescentComet("comet");
    comet.ground.mode = world::GroundGlow::Strong;
    comet.ground.intensity = 1.0f;
    std::vector<world::EffectInstance> effects{comet};
    CHECK(foreseenLitFeatures(s, effects, {}) == rendering::kLitAtmosGround);
    effects[0].enabled = false;
    CHECK(foreseenLitFeatures(s, effects, {}) == 0u);
    const std::vector<std::string> elsewhere{"fx/another/enabled", "camera/lens/focalLength"};
    CHECK(foreseenLitFeatures(s, effects, elsewhere) == 0u);
    const std::vector<std::string> enables{"fx/" + comet.id + "/enabled"};
    CHECK(foreseenLitFeatures(s, effects, enables) == rendering::kLitAtmosGround);
}

TEST_CASE("foreseen lit features: what a route, a track or a cue can switch on", "[render][litfeatures]") {
    scene::Scene s;
    CHECK(foreseenLitFeatures(s, {}, {}) == 0u);
    const std::vector<std::string> stylized{"scene/stylized"};
    CHECK(foreseenLitFeatures(s, {}, stylized) == rendering::kLitStyled);

    s.materialPrograms.emplace_back().name = "paint";
    scene::Entity& hidden = s.addEntity("later", s.addMesh(scene::makeIcosphere(1.0f, 1)));
    hidden.material.program = "paint";
    hidden.visible = false;
    CHECK(foreseenLitFeatures(s, {}, {}) == 0u);
    const std::vector<std::string> shows{"nodes/later/visible"};
    CHECK(foreseenLitFeatures(s, {}, shows) == rendering::kLitPrograms);

    scene::PunctualLight panel;
    panel.name = "panel";
    panel.type = scene::PunctualLight::Type::Rect;
    panel.enabled = false;
    s.lights.push_back(panel);
    CHECK(foreseenLitFeatures(s, {}, {}) == 0u);
    const std::vector<std::string> lights{"lights/panel/enabled"};
    CHECK(foreseenLitFeatures(s, {}, lights) == rendering::kLitAreaLights);
}

TEST_CASE("foreseen lit features: a program the scene does not carry is never drawn", "[render][litfeatures]") {
    scene::Scene s;
    scene::Entity& pool = s.addEntity("pool", s.addMesh(scene::makeIcosphere(1.0f, 1)));
    pool.material.program = "pool_water";
    CHECK(foreseenLitFeatures(s, {}, {}) == 0u);
}
