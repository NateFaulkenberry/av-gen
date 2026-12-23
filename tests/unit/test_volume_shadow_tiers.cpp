// ADR-3191: a placed volume's shadow march follows the tier, and the live tiers shade at most one volume.
//
// A volume that shades itself costs 26 ms at 1080p against 11 unshaded, and three of them 75 ms: the fixed 8 steps
// meant a live frame paid the offline price. These cases pin the steps by tier, the ladder's ceilings, and which
// volume keeps its shadow when there are more than the tier allows.

#include "app/interactive_resolution.hpp"
#include "rendering/render_quality.hpp"
#include "rendering/volume_shadow_choice.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen;
using rendering::QualitySettings;
using rendering::QualityTier;

TEST_CASE("the placed volume's shadow steps follow the tier", "[volume][adr3191]") {
    CHECK(QualitySettings::forTier(QualityTier::Preview).volumeShadowSteps == 0);
    CHECK(QualitySettings::forTier(QualityTier::Realtime).volumeShadowSteps == 2);
    CHECK(QualitySettings::forTier(QualityTier::High).volumeShadowSteps == 4);
    CHECK(QualitySettings::forTier(QualityTier::Offline).volumeShadowSteps == 8);
}

TEST_CASE("only the offline tier shades every placed volume", "[volume][adr3191]") {
    CHECK(QualitySettings::forTier(QualityTier::Preview).volumeShadowedMax == 1);
    CHECK(QualitySettings::forTier(QualityTier::Realtime).volumeShadowedMax == 1);
    CHECK(QualitySettings::forTier(QualityTier::High).volumeShadowedMax == 1);
    CHECK(QualitySettings::forTier(QualityTier::Offline).volumeShadowedMax == 0);
}

TEST_CASE("the live ladder lowers a placed volume's shadow steps and never raises them", "[volume][adr3191]") {
    using app::LiveQualityLevel;
    CHECK(app::liveVolumeShadowStepsCeiling(LiveQualityLevel::Ultra) == 8);
    CHECK(app::liveVolumeShadowStepsCeiling(LiveQualityLevel::High) == 4);
    CHECK(app::liveVolumeShadowStepsCeiling(LiveQualityLevel::Medium) == 2);
    CHECK(app::liveVolumeShadowStepsCeiling(LiveQualityLevel::Low) == 0);
    CHECK(app::liveVolumeShadowStepsCeiling(LiveQualityLevel::Emergency) == 0);
    const QualitySettings base = QualitySettings::forTier(QualityTier::Realtime); // 2 steps
    app::LiveQualityRung ultra;
    ultra.level = LiveQualityLevel::Ultra;
    app::LiveQualityRung low;
    low.level = LiveQualityLevel::Low;
    CHECK(app::applyLiveRung(base, base, ultra, 0.5f).volumeShadowSteps == 2); // a ceiling, not a floor
    CHECK(app::applyLiveRung(base, base, low, 0.5f).volumeShadowSteps == 0);
}

TEST_CASE("over the cap the volume nearest the camera keeps its shadow", "[volume][adr3191]") {
    const std::vector<glm::vec3> centres{{30.0f, 0.0f, 0.0f}, {5.0f, 0.0f, 0.0f}, {12.0f, 0.0f, 0.0f}};
    const glm::vec3 eye(0.0f);
    // All three want it, one allowed: the one at 5 m.
    CHECK(rendering::chooseShadowedVolumes(centres, {true, true, true}, eye, 1) == std::vector<bool>{false, true, false});
    // The nearest is among those that ask: a volume with shadow off is never chosen, and does not use the one place.
    CHECK(rendering::chooseShadowedVolumes(centres, {true, false, true}, eye, 1) == std::vector<bool>{false, false, true});
    // No cap: every one that asks.
    CHECK(rendering::chooseShadowedVolumes(centres, {true, true, true}, eye, 0) == std::vector<bool>{true, true, true});
    // Under the cap: unchanged.
    CHECK(rendering::chooseShadowedVolumes(centres, {false, true, false}, eye, 1) == std::vector<bool>{false, true, false});
    // The choice follows the camera, and a tie goes to the lower slot.
    CHECK(rendering::chooseShadowedVolumes(centres, {true, true, true}, glm::vec3(40.0f, 0.0f, 0.0f), 1) ==
          std::vector<bool>{true, false, false});
    CHECK(rendering::chooseShadowedVolumes({{3.0f, 0.0f, 0.0f}, {-3.0f, 0.0f, 0.0f}}, {true, true}, eye, 1) ==
          std::vector<bool>{true, false});
}
