#pragma once
// ADR-3383: what the volumetric march is compiled with.
//
// The march's loop carries the self-shadow march and every kind of placed medium behind uniform branches. A branch
// that is never taken still costs, as in the lit shader (ADR-1815): its code and the registers it holds stay in the
// loop. Each is a WGSL `override` bool in volume.wgsl, `true` by default, so the general pipeline is the shader as it
// is written. A frame that provably needs neither is drawn with a pipeline
// that has them compiled out, on the tiers that allow it (`QualitySettings::volumeSpecialised`).
// ADR-3384: and a frame of smoke -- placed volumes, with or without fogs beside them -- with one that shades through the
// volumes' grids alone and has no tornado or vortex in it.

#include "world/atmospherics.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace avgen::rendering {

enum VolumeFeature : std::uint32_t {
    kVolumeSelfShadow = 1u << 0, // VOL_SELF_SHADOW: a medium shades the light that crosses it
    kVolumeKinds = 1u << 1,      // VOL_KINDS: a placed medium that is not a fog
};
inline constexpr std::uint32_t kAllVolumeFeatures = kVolumeSelfShadow | kVolumeKinds;

// What this frame's march reads, from the numbers the shader's own branches test: the environment's self-shadow steps
// and strength, and the steps through the placed volumes that shade themselves.
[[nodiscard]] inline std::uint32_t volumeFeatures(const world::AtmosphericFrame& air, int shadowSteps,
                                                  float shadowStrength, float placedShadowSteps) {
    std::uint32_t mask = 0;
    if ((shadowSteps > 0 && shadowStrength > 0.0f) || placedShadowSteps > 0.0f) {
        mask |= kVolumeSelfShadow;
    }
    const std::size_t count = std::min<std::size_t>(air.mediumCount, world::kMaxMedia);
    for (std::size_t slot = 0; slot < count; ++slot) {
        if (static_cast<std::uint32_t>(air.media[slot].lane[15].x + 0.5f) !=
            static_cast<std::uint32_t>(world::EffectKind::VolumetricFog)) {
            mask |= kVolumeKinds;
        }
    }
    return mask;
}

// The pipelines the march can be drawn with.
enum class VolumeMarch : std::uint8_t {
    General, // the shader as it is written
    Plain,   // ADR-3383: fogs alone, or no medium, and nothing shades the light
    Smoke,   // ADR-3384: fogs and placed volumes in any number, where only placed volumes shade the light
};

// The pipeline a frame can be drawn with, from the same numbers `volumeFeatures` reads.
[[nodiscard]] inline VolumeMarch volumeMarchFor(const world::AtmosphericFrame& air, int shadowSteps,
                                                float shadowStrength, float placedShadowSteps) {
    if (volumeFeatures(air, shadowSteps, shadowStrength, placedShadowSteps) == 0) {
        return VolumeMarch::Plain;
    }
    if (shadowSteps > 0 && shadowStrength > 0.0f) {
        return VolumeMarch::General;
    }
    const std::size_t count = std::min<std::size_t>(air.mediumCount, world::kMaxMedia);
    for (std::size_t slot = 0; slot < count; ++slot) {
        const auto kind = static_cast<world::EffectKind>(static_cast<std::uint32_t>(air.media[slot].lane[15].x + 0.5f));
        if (kind != world::EffectKind::VolumetricFog && kind != world::EffectKind::Volume) {
            return VolumeMarch::General;
        }
    }
    return VolumeMarch::Smoke;
}

} // namespace avgen::rendering
