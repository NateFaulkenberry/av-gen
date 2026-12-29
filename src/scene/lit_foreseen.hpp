#pragma once
// ADR-1815: the lit shader's optional features, and which of them a render can know it will need
// before its first frame. No GPU types, so the CPU suite can check it.

#include <cstdint>
#include <span>
#include <string>

namespace avgen::world {
struct EffectInstance;
}
namespace avgen::scene {
struct Scene;
}

namespace avgen::rendering {

enum LitFeature : std::uint32_t {
    kLitPrograms = 1u << 0,    // LIT_PROGRAMS: a material program on some drawn surface
    kLitFx = 1u << 1,          // LIT_FX: entity effect lanes (fxA.z != 0)
    kLitToon = 1u << 2,        // LIT_TOON: a cel material (toon0.x > 0.5)
    kLitStyled = 1u << 3,      // LIT_STYLED: the scene-wide stylised path (frame.lightCounts.z > 0.5)
    kLitOptics = 1u << 4,      // LIT_OPTICS: thin film or anisotropy (optics.x > 0 or optics.z != 0)
    kLitBands = 1u << 5,       // LIT_BANDS: reflection bands (frame.bandsSoft2.w > 0.5)
    kLitWaves = 1u << 6,       // LIT_WAVES: surface waves (frame.waveCount.x > 0)
    kLitAtmosGround = 1u << 7, // LIT_ATMOS_GROUND: the sky effects' ground illumination
    kLitAreaLights = 1u << 8,  // LIT_AREA_LIGHTS: a rect, disk, tube or sphere light
    kLitHeight = 1u << 9,      // LIT_HEIGHT: a height-mapped surface drawn with parallax (ADR-3147; texture mask bit 32)
};
inline constexpr std::uint32_t kAllLitFeatures = (1u << 10) - 1u;

// The lit features (ADR-1815) a render of `scene` can turn on, read ahead so that nothing has to be built partway
// through it. `effects` is the project's effect list; `driven` the parameter paths a route, a timeline track or a cue
// writes. A disabled effect or a hidden entity counts only when one of those paths can switch it on. What cannot be
// read here still joins the mask on the frame that first uses it, as before: this only ever adds.
[[nodiscard]] std::uint32_t foreseenLitFeatures(const scene::Scene& scene, std::span<const world::EffectInstance> effects,
                                                std::span<const std::string> driven);

} // namespace avgen::rendering
