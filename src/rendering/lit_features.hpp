#pragma once
// ADR-1815: lit-shader specialisation.
//
// The lit shader (pbr_shade.wgsl, lighting.wgsl) carries every feature a surface might use -- material programs, the
// entity effect lanes, cel and stylised lighting, thin film and anisotropy, reflection bands, surface waves, the sky's
// ground illumination, area lights -- behind uniform branches. A branch that is never taken still costs: its code and
// the registers it holds stay in the light loop, and on the render audit's material lab the general shader's lit pass
// was 8.3 ms where the same pixels, with the unused features compiled out, took 2.7 ms.
//
// Each feature is a WGSL `override` bool (`LIT_*`), `true` by default, so a pipeline that sets none of them is the
// general shader exactly. A specialised variant sets to `false` every feature its frame provably does not use; the
// mask is derived from what the GPU will read (the frame uniforms, the drawn objects' uniforms, the packed lights), so
// a gate is closed only where the general shader would have skipped the same branch.

#include "scene/lit_foreseen.hpp" // LitFeature

#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace avgen::rendering {

// Appends one constant per feature (1 = on, 0 = off) for a specialised pipeline; appends nothing for the general mask,
// so the general pipelines are created exactly as before.
inline void appendLitFeatureConstants(std::uint32_t mask, std::vector<wgpu::ConstantEntry>& out) {
    static constexpr std::array<const char*, 10> kNames = {"LIT_PROGRAMS", "LIT_FX",    "LIT_TOON",
                                                           "LIT_STYLED",   "LIT_OPTICS", "LIT_BANDS",
                                                           "LIT_WAVES",    "LIT_ATMOS_GROUND", "LIT_AREA_LIGHTS",
                                                           "LIT_HEIGHT"};
    if ((mask & kAllLitFeatures) == kAllLitFeatures) {
        return;
    }
    for (std::size_t i = 0; i < kNames.size(); ++i) {
        wgpu::ConstantEntry e{};
        e.key = kNames[i];
        e.value = (mask & (1u << i)) != 0 ? 1.0 : 0.0;
        out.push_back(e);
    }
}

// "programs+fx+..." for a log line; "general" for every feature.
inline std::string litFeatureNames(std::uint32_t mask) {
    static constexpr std::array<const char*, 10> kShort = {"programs", "fx",    "toon",       "styled", "optics",
                                                           "bands",    "waves", "atmosGround", "areaLights", "height"};
    if ((mask & kAllLitFeatures) == kAllLitFeatures) {
        return "general";
    }
    std::string s;
    for (std::size_t i = 0; i < kShort.size(); ++i) {
        if ((mask & (1u << i)) != 0) {
            s += s.empty() ? kShort[i] : std::string("+") + kShort[i];
        }
    }
    return s.empty() ? "none" : s;
}

} // namespace avgen::rendering
