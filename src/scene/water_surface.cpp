#include "scene/water_surface.hpp"

#include "scene/struct_hash.hpp"

#include <cmath>

namespace avgen::scene {

using detail::StructHash;

Result<void> WaterSettings::validate() const {
    if (!(shallow > 0.0f) || shallow > 10000.0f) {
        return fail("water: shallow must be in (0, 10000] metres");
    }
    if (roughness < 0.0f || roughness > 1.0f) {
        return fail("water: roughness must be in [0, 1]");
    }
    if (emissiveIntensity < 0.0f || emissiveIntensity > 1000.0f) {
        return fail("water: emissiveIntensity must be in [0, 1000]");
    }
    if (!(clarity > 0.0f) || clarity > 1000.0f) {
        return fail("water: clarity must be in (0, 1000] metres");
    }
    if (maxOpacity < 0.0f || maxOpacity > 1.0f) {
        return fail("water: maxOpacity must be in [0, 1]");
    }
    if (edgeFade < 0.0f || edgeFade > 100.0f) {
        return fail("water: edgeFade must be in [0, 100] metres");
    }
    if (fresnel < 0.0f || fresnel > 1.0f) {
        return fail("water: fresnel must be in [0, 1]");
    }
    if (reflection < 0.0f || reflection > 20.0f) {
        return fail("water: reflection must be in [0, 20]");
    }
    if (specular < 0.0f || specular > 100.0f) {
        return fail("water: specular must be in [0, 100]");
    }
    if (ripple < 0.0f || ripple > 20.0f) {
        return fail("water: ripple must be in [0, 20]");
    }
    if (!(rippleScale > 0.0f) || rippleScale > 100.0f) {
        return fail("water: rippleScale must be in (0, 100] cycles per metre");
    }
    if (rippleSpeed < 0.0f || rippleSpeed > 100.0f) {
        return fail("water: rippleSpeed must be in [0, 100]");
    }
    if (chop < 0.0f || chop > 4.0f) {
        return fail("water: chop must be in [0, 4]");
    }
    if (foam < 0.0f || foam > 10.0f) {
        return fail("water: foam must be in [0, 10]");
    }
    if (foamWidth < 0.0f || foamWidth > 100.0f) {
        return fail("water: foamWidth must be in [0, 100] metres");
    }
    if (refraction < 0.0f || refraction > 20.0f) {
        return fail("water: refraction must be in [0, 20] metres");
    }
    if (glow < 0.0f || glow > 100.0f) {
        return fail("water: glow must be in [0, 100]");
    }
    if (!(glowScale > 0.0f) || glowScale > 100.0f) {
        return fail("water: glowScale must be in (0, 100] cycles per metre");
    }
    if (glowCoverage < 0.0f || glowCoverage > 1.0f) {
        return fail("water: glowCoverage must be in [0, 1]");
    }
    if (glowDepth < 0.0f || glowDepth > 1000.0f) {
        return fail("water: glowDepth must be in [0, 1000] metres");
    }
    if (sparkle < 0.0f || sparkle > 100.0f) {
        return fail("water: sparkle must be in [0, 100]");
    }
    if (swell < 0.0f || swell > 100.0f) {
        return fail("water: swell must be in [0, 100] metres");
    }
    // ADR-985. Written as `!(inside)` so a NaN fails too.
    if (!(cascade >= 0.0f && cascade <= 10.0f)) {
        return fail("water: cascade must be in [0, 10]");
    }
    // ADR-3182, ADR-3183. Written as `!(inside)` so a NaN fails too.
    if (!(flow >= 0.0f && flow <= 20.0f)) {
        return fail("water: flow must be in [0, 20] metres per second");
    }
    if (!(whitewater >= 0.0f && whitewater <= 4.0f)) {
        return fail("water: whitewater must be in [0, 4]");
    }
    if (!(wakeLength >= 0.5f && wakeLength <= 20.0f)) {
        return fail("water: wakeLength must be in [0.5, 20] metres");
    }
    // ADR-3199
    if (!(splash >= 0.0f && splash <= 4.0f)) {
        return fail("water: splash must be in [0, 4]");
    }
    // ADR-916. Written as `!(inside)` so a NaN fails too.
    if (!(tears >= 0.0f && tears <= 20.0f)) {
        return fail("water: tears must be in [0, 20]");
    }
    if (!(tearShear >= 0.0f && tearShear <= 8.0f)) {
        return fail("water: tearShear must be in [0, 8] metres");
    }
    if (!(tearCoverage >= 0.0f && tearCoverage <= 1.0f)) {
        return fail("water: tearCoverage must be in [0, 1]");
    }
    if (!(tearCell >= 0.05f && tearCell <= 50.0f)) {
        return fail("water: tearCell must be in [0.05, 50] metres");
    }
    // The seam field is sampled at the lattice's corners, so seams closer than two cells apart would be
    // sampled below their own frequency and break up into noise.
    if (!(tearSpacing >= 2.0f * tearCell && tearSpacing <= 2000.0f)) {
        return fail("water: tearSpacing must be at least twice tearCell and at most 2000 metres");
    }
    if (!(tearStretch >= 0.25f && tearStretch <= 20.0f)) {
        return fail("water: tearStretch must be in [0.25, 20]");
    }
    // Within a turn either way, the range of the `water/tears/direction` control and of the scene
    // wind's own direction, so a scene's angle is always one the control can show.
    if (!(std::fabs(tearAngle) <= 6.2832f)) {
        return fail("water: tearDirection's angle must be within one turn either way (|radians| <= 6.2832)");
    }
    if (!(tearDrift >= -20.0f && tearDrift <= 20.0f)) {
        return fail("water: tearDrift must be in [-20, 20] metres per second");
    }
    if (!(tearWind >= 0.0f && tearWind <= 1.0f)) {
        return fail("water: tearWind must be in [0, 1]");
    }
    // ADR-1286. Written as `!(inside)` so a NaN fails too.
    if (!(ssr >= 0.0f && ssr <= 1.0f)) {
        return fail("water: ssr must be in [0, 1]");
    }
    if (!(ssrDistance >= 1.0f && ssrDistance <= 2000.0f)) {
        return fail("water: ssrDistance must be in [1, 2000] metres");
    }
    if (!(ssrSteps >= 8.0f && ssrSteps <= 160.0f)) {
        return fail("water: ssrSteps must be in [8, 160]");
    }
    if (!(ssrGain >= 0.0f && ssrGain <= 20.0f)) {
        return fail("water: ssrGain must be in [0, 20]");
    }
    if (!(transmission >= 0.0f && transmission <= 1.0f)) {
        return fail("water: transmission must be in [0, 1]");
    }
    for (int i = 0; i < 3; ++i) {
        if (!(absorption[i] >= 0.0f && absorption[i] <= 100.0f)) {
            return fail("water: absorption must be in [0, 100] per metre in each channel");
        }
    }
    if (!(undulation >= 0.0f && undulation <= 20.0f)) {
        return fail("water: undulation must be in [0, 20]");
    }
    if (!(undulationScale > 0.0f && undulationScale <= 10.0f)) {
        return fail("water: undulationScale must be in (0, 10] cycles per metre");
    }
    if (!(roughnessVariation >= 0.0f && roughnessVariation <= 1.0f)) {
        return fail("water: roughnessVariation must be in [0, 1]");
    }
    if (!(streak >= 0.0f && streak <= 2.0f)) {
        return fail("water: streak must be in [0, 2]");
    }
    if (!(reflectionRays >= 1.0f && reflectionRays <= 16.0f)) {
        return fail("water: reflectionRays must be in [1, 16]");
    }
    if (!(tintPatches >= 0.0f && tintPatches <= 1.0f)) {
        return fail("water: tintPatches must be in [0, 1]");
    }
    if (!(tintPatchScale > 0.0f && tintPatchScale <= 10.0f)) {
        return fail("water: tintPatchScale must be in (0, 10] cycles per metre");
    }
    // ADR-1643
    if (!(flowStreaks >= 0.0f && flowStreaks <= 20.0f)) {
        return fail("water: flowStreaks must be in [0, 20]");
    }
    if (!(streakDensity >= 0.0f && streakDensity <= 1.0f)) {
        return fail("water: streakDensity must be in [0, 1]");
    }
    if (!(streakLength >= 0.5f && streakLength <= 200.0f)) {
        return fail("water: streakLength must be in [0.5, 200] metres");
    }
    if (!(streakLines >= 4.0f && streakLines <= 2000.0f)) {
        return fail("water: streakLines must be in [4, 2000]");
    }
    if (!(streakSpeed >= 0.0f && streakSpeed <= 8.0f)) {
        return fail("water: streakSpeed must be in [0, 8]");
    }
    if (!(streakHighlight >= 0.0f && streakHighlight <= 4.0f)) {
        return fail("water: streakHighlight must be in [0, 4]");
    }
    if (!(streakColorScale >= 0.001f && streakColorScale <= 10.0f)) {
        return fail("water: streakColorScale must be in [0.001, 10] cycles per metre");
    }
    // ADR-1650
    // ADR-2021
    for (int i = 0; i < 3; ++i) {
        if (!(ssrTint[i] >= 0.0f && ssrTint[i] <= 4.0f)) {
            return fail("water: ssrTint must be in [0, 4] in each channel");
        }
    }
    if (!(ssrBlur >= 0.0f && ssrBlur <= 4.0f)) {
        return fail("water: ssrBlur must be in [0, 4]");
    }
    if (!(ssrEdgeFade >= 0.001f && ssrEdgeFade <= 0.25f)) {
        return fail("water: ssrEdgeFade must be in [0.001, 0.25]");
    }
    if (!(skyMirror >= 0.0f && skyMirror <= 1.0f)) {
        return fail("water: skyMirror must be in [0, 1]");
    }
    if (!(glints >= 0.0f && glints <= 50.0f)) {
        return fail("water: glints must be in [0, 50]");
    }
    return {};
}

std::uint64_t WaterSettings::structuralHash() const {
    StructHash h;
    h.boolean(enabled);
    h.f32(shallow);
    // Only the fields that change the *mesh* are structural; colours are material uniforms.
    return h.value();
}

} // namespace avgen::scene
