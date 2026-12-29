// ADR-3383: which frames the volumetric march draws with the pipeline that has the self-shadow march and the kinds
// that are not a fog compiled out. Getting this wrong is a medium drawn as a fog, or air that lost its shadow.

#include "rendering/render_quality.hpp"
#include "rendering/volume_features.hpp"
#include "world/effects/effect_registry.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen;
using rendering::QualitySettings;
using rendering::QualityTier;
using rendering::VolumeMarch;
using rendering::volumeFeatures;
using rendering::volumeMarchFor;

namespace {

world::AtmosphericFrame airOf(std::initializer_list<world::EffectKind> kinds) {
    world::AtmosphericFrame air;
    for (const world::EffectKind kind : kinds) {
        world::packMediumSlot(world::makeEffect(kind, "m"), 1.0f, air.media[air.mediumCount]);
        ++air.mediumCount;
    }
    return air;
}

} // namespace

TEST_CASE("a march with fogs alone and no self-shadow needs neither feature", "[volume][adr3383]") {
    CHECK(volumeFeatures(airOf({}), 0, 1.0f, 0.0f) == 0);
    CHECK(volumeFeatures(airOf({world::EffectKind::VolumetricFog}), 0, 1.0f, 0.0f) == 0);
    CHECK(volumeFeatures(airOf({world::EffectKind::VolumetricFog, world::EffectKind::VolumetricFog}), 0, 1.0f, 0.0f) ==
          0);
}

TEST_CASE("any other medium, in any slot, needs its kind", "[volume][adr3383]") {
    for (const world::EffectKind kind :
         {world::EffectKind::Tornado, world::EffectKind::Volume, world::EffectKind::Vortex}) {
        INFO("kind " << static_cast<int>(kind));
        CHECK(volumeFeatures(airOf({kind}), 0, 1.0f, 0.0f) == rendering::kVolumeKinds);
        CHECK(volumeFeatures(airOf({world::EffectKind::VolumetricFog, kind}), 0, 1.0f, 0.0f) ==
              rendering::kVolumeKinds);
    }
}

TEST_CASE("a medium that shades the light needs the self-shadow march", "[volume][adr3383]") {
    const world::AtmosphericFrame air = airOf({world::EffectKind::VolumetricFog});
    CHECK(volumeFeatures(air, 4, 1.0f, 0.0f) == rendering::kVolumeSelfShadow);
    CHECK(volumeFeatures(air, 4, 0.0f, 0.0f) == 0); // the shader's own test: no strength, no march
    CHECK(volumeFeatures(air, 0, 0.0f, 2.0f) == rendering::kVolumeSelfShadow); // a placed volume's own steps
}

TEST_CASE("smoke, with or without fogs beside it, has its own march", "[volume][adr3384]") {
    using enum world::EffectKind;
    CHECK(volumeMarchFor(airOf({Volume}), 0, 1.0f, 4.0f) == VolumeMarch::Smoke);
    CHECK(volumeMarchFor(airOf({Volume, Volume, Volume, Volume}), 0, 1.0f, 4.0f) == VolumeMarch::Smoke); // every slot
    CHECK(volumeMarchFor(airOf({Volume, VolumetricFog}), 0, 1.0f, 4.0f) == VolumeMarch::Smoke);
    CHECK(volumeMarchFor(airOf({VolumetricFog, VolumetricFog, VolumetricFog, Volume}), 0, 1.0f, 4.0f) ==
          VolumeMarch::Smoke);
    CHECK(volumeMarchFor(airOf({Volume}), 0, 1.0f, 0.0f) == VolumeMarch::Smoke); // smoke that does not shade itself
    CHECK(volumeMarchFor(airOf({Volume}), 4, 0.0f, 4.0f) == VolumeMarch::Smoke); // steps with no strength shade nothing
}

TEST_CASE("smoke beside anything else, or in air that shades itself, takes the general march", "[volume][adr3384]") {
    using enum world::EffectKind;
    CHECK(volumeMarchFor(airOf({Volume, Tornado}), 0, 1.0f, 4.0f) == VolumeMarch::General);
    CHECK(volumeMarchFor(airOf({Volume, VolumetricFog, Volume, Vortex}), 0, 1.0f, 4.0f) == VolumeMarch::General);
    CHECK(volumeMarchFor(airOf({Volume, VolumetricFog}), 4, 1.0f, 4.0f) == VolumeMarch::General);
    CHECK(volumeMarchFor(airOf({VolumetricFog}), 4, 1.0f, 0.0f) == VolumeMarch::General);
    // and fogs alone, or nothing, keep the smaller one
    CHECK(volumeMarchFor(airOf({VolumetricFog}), 0, 1.0f, 0.0f) == VolumeMarch::Plain);
    CHECK(volumeMarchFor(airOf({}), 0, 1.0f, 0.0f) == VolumeMarch::Plain);
}

TEST_CASE("every live tier may drop what a march does not use, and Offline never does", "[volume][adr3383]") {
    CHECK(QualitySettings::forTier(QualityTier::Preview).volumeSpecialised);
    CHECK(QualitySettings::forTier(QualityTier::Realtime).volumeSpecialised);
    CHECK(QualitySettings::forTier(QualityTier::High).volumeSpecialised);
    CHECK_FALSE(QualitySettings::forTier(QualityTier::Offline).volumeSpecialised);
}
