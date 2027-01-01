// Procedural materials (ADR-030, layers and geometric inputs in ADR-036): the CPU reference of
// the material op interpreter, validation, structural hashing, JSON and GPU packing.
// `shaders/material.wgsl` is a transliteration of `evaluateMaterialProgram`; the exact per-op
// formulas are in docs/procedural-materials.md.
//
// Conventions chosen here (the header fixes the op semantics; these are the remaining choices):
//
// * Input layouts: positions (x, y, z, 1); normal (x, y, z, 0); uv (u, v, 0, 0); scalar inputs
//   (objectId, instanceIndex, instanceId, time, depth, and every ADR-036 geometric scalar)
//   broadcast to all four components; vec4 inputs (instanceRandom, instanceColor,
//   instanceEmissive, audio, audioBands, beatPhase) as-is; viewDirection (x, y, z, 0);
//   triplanarWeights (wx, wy, wz, 0).
// * Fresnel uses the context's normal and viewDirection as given (both are expected to be unit
//   vectors; the shader passes normalised N and V).
// * Ramp mixes its three stops linearly (all four components), t = clamp(a.x, 0, 1).
// * Remap: when k.y == k.x the normalised value is taken as 0 (out = k.z) instead of dividing by
//   zero; clamping (f > 0.5) clamps to [min(k.z, k.w), max(k.z, k.w)].
// * Smoothstep with k.x == k.y degenerates to step(k.x, a). Threshold is step(f, a): 1 when
//   a >= f, else 0, per component.
// * HueShift and Saturate keep a.w; Palette writes w = 1.
// * Field: without a sampler the op writes zeros; the sampler broadcasts scalar fields itself.
// * Ops with out-of-range register indices (a program that failed validation) are skipped.
// * Outputs: baseColor = max(reg.rgb, 0); metallic / roughness / opacity / occlusion =
//   clamp(reg.x, 0, 1); emission = reg.rgb * emissionIntensity (not clamped); normal =
//   normalize(reg.xyz) (a zero-length register keeps (0, 0, 1)); height = reg.x (unclamped).
// * Layers share the register file with the base and with each other, run in array order, and are
//   composited with heightBlendWeight(); a layer's mask is clamped to [0, 1] and the running
//   height becomes mix(runningHeight, layerHeight, t).

#include "scene/material_program.hpp"
#include "scene/tile_terrain.hpp"

#include "core/color.hpp"
#include "core/file_fence.hpp"
#include "core/noise.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <utility>

namespace avgen::scene {

using nlohmann::json;

namespace {

// ADR-1069: Worley F1 and F2 and the nearest cell's hash -- the CPU twin of noise.wgsl's `worleyF1F2` (the same lattice,
// jitter and hashes as `noise::voronoiF1`, and as `world::worleyF1F2`, which `scene/` does not include).
glm::vec3 worleyF1F2(const glm::vec3& p, std::uint32_t seed) {
    const glm::vec3 c(std::floor(p.x), std::floor(p.y), std::floor(p.z));
    const glm::vec3 fr = p - c;
    float best = 8.0f;
    float second = 8.0f;
    float nearestHash = 0.0f;
    for (int z = -1; z <= 1; ++z) {
        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x) {
                const auto ix = static_cast<std::int32_t>(c.x) + x;
                const auto iy = static_cast<std::int32_t>(c.y) + y;
                const auto iz = static_cast<std::int32_t>(c.z) + z;
                const glm::vec3 jitter(noise::hash01(ix, iy, iz, seed), noise::hash01(ix, iy, iz, seed + 1u),
                                       noise::hash01(ix, iy, iz, seed + 2u));
                const glm::vec3 d =
                    glm::vec3(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)) + jitter - fr;
                const float dd = glm::dot(d, d);
                if (dd < best) {
                    second = best;
                    best = dd;
                    nearestHash = noise::hash01(ix, iy, iz, seed + 3u);
                } else if (dd < second) {
                    second = dd;
                }
            }
        }
    }
    return {std::sqrt(best), std::sqrt(second), nearestHash};
}

// ---- names ---------------------------------------------------------------------------------------

struct OpKindName {
    MaterialOpKind kind;
    const char* name;
};
constexpr OpKindName kOpKindNames[] = {
    {MaterialOpKind::Input, "input"},
    {MaterialOpKind::Constant, "constant"},
    {MaterialOpKind::Gradient, "gradient"},
    {MaterialOpKind::Noise, "noise"},
    {MaterialOpKind::Voronoi, "voronoi"},
    {MaterialOpKind::Fresnel, "fresnel"},
    {MaterialOpKind::Ramp, "ramp"},
    {MaterialOpKind::Remap, "remap"},
    {MaterialOpKind::Multiply, "multiply"},
    {MaterialOpKind::Add, "add"},
    {MaterialOpKind::Mix, "mix"},
    {MaterialOpKind::MixBy, "mixBy"},
    {MaterialOpKind::Power, "power"},
    {MaterialOpKind::Smoothstep, "smoothstep"},
    {MaterialOpKind::Threshold, "threshold"},
    {MaterialOpKind::HueShift, "hueShift"},
    {MaterialOpKind::Saturate, "saturate"},
    {MaterialOpKind::Palette, "palette"},
    {MaterialOpKind::Field, "field"},
    {MaterialOpKind::Triplanar, "triplanar"},
    {MaterialOpKind::WorldProject, "worldProject"},
    {MaterialOpKind::ObjectProject, "objectProject"},
    {MaterialOpKind::HeightBlend, "heightBlend"},
    {MaterialOpKind::DetailNormal, "detailNormal"},
    {MaterialOpKind::CurvatureMask, "curvatureMask"},
    {MaterialOpKind::EdgeWear, "edgeWear"},
    {MaterialOpKind::DecalBox, "decalBox"},
    {MaterialOpKind::Anisotropy, "anisotropy"},
    {MaterialOpKind::RoughnessFilter, "roughnessFilter"},
    {MaterialOpKind::MicroDetail, "microDetail"},
    {MaterialOpKind::Swizzle, "swizzle"},
    {MaterialOpKind::VoronoiEdge, "voronoiEdge"},
    {MaterialOpKind::Quantize, "quantize"}, // ADR-1162
    {MaterialOpKind::OklabRamp, "oklabRamp"}, // ADR-1470
    {MaterialOpKind::TextureTriplanar, "textureTriplanar"},             // ADR-1642
    {MaterialOpKind::TextureTriplanarNormal, "textureTriplanarNormal"}, // ADR-1642
    {MaterialOpKind::TileBorder, "tileBorder"},                         // ADR-1976
    {MaterialOpKind::TileContour, "tileContour"},                       // ADR-1970
};

struct InputName {
    MaterialInput input;
    const char* name;
};
constexpr InputName kInputNames[] = {
    {MaterialInput::WorldPosition, "worldPosition"},
    {MaterialInput::LocalPosition, "localPosition"},
    {MaterialInput::Normal, "normal"},
    {MaterialInput::Uv, "uv"},
    {MaterialInput::ObjectId, "objectId"},
    {MaterialInput::InstanceIndex, "instanceIndex"},
    {MaterialInput::InstanceId, "instanceId"},
    {MaterialInput::InstanceRandom, "instanceRandom"},
    {MaterialInput::InstanceColor, "instanceColor"},
    {MaterialInput::InstanceEmissive, "instanceEmissive"},
    {MaterialInput::Time, "time"},
    {MaterialInput::Audio, "audio"},
    {MaterialInput::AudioBands, "audioBands"},
    {MaterialInput::BeatPhase, "beatPhase"},
    {MaterialInput::ViewDirection, "viewDirection"},
    {MaterialInput::Depth, "depth"},
    {MaterialInput::Curvature, "curvature"},
    {MaterialInput::Convexity, "convexity"},
    {MaterialInput::Concavity, "concavity"},
    {MaterialInput::Cavity, "cavity"},
    {MaterialInput::Occlusion, "occlusion"},
    {MaterialInput::Height, "height"},
    {MaterialInput::NormalVariance, "normalVariance"},
    {MaterialInput::ObjectPosition, "objectPosition"},
    {MaterialInput::TriplanarWeights, "triplanarWeights"},
    {MaterialInput::CameraDistance, "cameraDistance"},
    {MaterialInput::MaterialId, "materialId"},
    {MaterialInput::Footprint, "footprint"},
    {MaterialInput::MaterialEmission, "materialEmission"},
    {MaterialInput::TileGlow, "tileGlow"}, // ADR-1963
    {MaterialInput::LandingGlow, "landingGlow"}, // ADR-1960
    {MaterialInput::WaterBody, "waterBody"},     // ADR-1965
    {MaterialInput::KeyLightDirection, "keyLightDirection"}, // ADR-1967
    {MaterialInput::KeyLightColor, "keyLightColor"},
    {MaterialInput::SkyAmbient, "skyAmbient"},
};

// ---- structural hashing (FNV-1a over the bit patterns, as in procedural.cpp) ----------------------

class StructHash {
public:
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            h_ = (h_ ^ ((v >> (8 * i)) & 0xFFu)) * 0x100000001b3ULL;
        }
    }
    void i32(int v) { u32(std::bit_cast<std::uint32_t>(v)); }
    void f32(float v) { u32(std::bit_cast<std::uint32_t>(v == 0.0f ? 0.0f : v)); } // -0 == +0
    void boolean(bool v) { u32(v ? 1u : 0u); }
    void v4(const glm::vec4& v) {
        f32(v.x);
        f32(v.y);
        f32(v.z);
        f32(v.w);
    }
    void str(std::string_view s) {
        u32(static_cast<std::uint32_t>(s.size()));
        for (const char c : s) {
            u32(static_cast<std::uint32_t>(static_cast<unsigned char>(c)));
        }
    }
    [[nodiscard]] std::uint64_t value() const { return h_; }

private:
    std::uint64_t h_ = 0xcbf29ce484222325ULL;
};

// ---- JSON helpers --------------------------------------------------------------------------------

json vec4ToJson(const glm::vec4& v) {
    return json::array({v.x, v.y, v.z, v.w});
}

Result<glm::vec4> readVec4(const json& j, const char* key, const glm::vec4& def) {
    if (!j.contains(key)) {
        return def;
    }
    const json& a = j.at(key);
    if (!a.is_array() || a.size() != 4) {
        return fail("'{}' must be an array of 4 numbers", key);
    }
    glm::vec4 out{};
    for (std::size_t i = 0; i < 4; ++i) {
        const json& e = a.at(i);
        if (!e.is_number()) {
            return fail("'{}' must be an array of 4 numbers", key);
        }
        out[static_cast<glm::length_t>(i)] = e.get<float>();
    }
    return out;
}

Result<float> readFloat(const json& j, const char* key, float def) {
    if (!j.contains(key)) {
        return def;
    }
    const json& v = j.at(key);
    if (!v.is_number()) {
        return fail("'{}' must be a number", key);
    }
    return v.get<float>();
}

Result<int> readInt(const json& j, const char* key, int def) {
    if (!j.contains(key)) {
        return def;
    }
    const json& v = j.at(key);
    if (!v.is_number_integer()) {
        return fail("'{}' must be an integer", key);
    }
    return v.get<int>();
}

Result<std::uint32_t> readU32(const json& j, const char* key, std::uint32_t def) {
    if (!j.contains(key)) {
        return def;
    }
    const json& v = j.at(key);
    if (!v.is_number_unsigned() && !(v.is_number_integer() && v.get<long long>() >= 0)) {
        return fail("'{}' must be a non-negative integer", key);
    }
    return v.get<std::uint32_t>();
}

Result<bool> readBool(const json& j, const char* key, bool def) {
    if (!j.contains(key)) {
        return def;
    }
    const json& v = j.at(key);
    if (!v.is_boolean()) {
        return fail("'{}' must be a boolean", key);
    }
    return v.get<bool>();
}

Result<std::string> readString(const json& j, const char* key, const std::string& def) {
    if (!j.contains(key)) {
        return def;
    }
    const json& v = j.at(key);
    if (!v.is_string()) {
        return fail("'{}' must be a string", key);
    }
    return v.get<std::string>();
}

// Assigns `target` from `reader(j, key, target)` or returns the error.
#define AVGEN_MAT_READ(target, key, reader)                                                             \
    do {                                                                                                \
        auto value_ = reader(j, key, target);                                                            \
        if (!value_) {                                                                                  \
            return std::unexpected(value_.error());                                                     \
        }                                                                                               \
        target = *value_;                                                                               \
    } while (false)

Result<MaterialOp> opFromJson(const json& j, std::size_t index) {
    if (!j.is_object()) {
        return fail("op {} must be an object", index);
    }
    auto kindName = readString(j, "kind", "");
    if (!kindName) {
        return std::unexpected(kindName.error());
    }
    const auto kind = materialOpKindFromName(*kindName);
    if (!kind) {
        return fail("op {}: unknown op kind '{}'", index, *kindName);
    }
    MaterialOp op;
    op.kind = *kind;
    AVGEN_MAT_READ(op.enabled, "enabled", readBool);
    AVGEN_MAT_READ(op.dst, "dst", readInt);
    AVGEN_MAT_READ(op.srcA, "srcA", readInt);
    AVGEN_MAT_READ(op.srcB, "srcB", readInt);
    AVGEN_MAT_READ(op.srcC, "srcC", readInt);
    AVGEN_MAT_READ(op.value, "value", readFloat);
    AVGEN_MAT_READ(op.constant, "constant", readVec4);
    AVGEN_MAT_READ(op.constant2, "constant2", readVec4);
    AVGEN_MAT_READ(op.constant3, "constant3", readVec4);
    AVGEN_MAT_READ(op.constant4, "constant4", readVec4);
    AVGEN_MAT_READ(op.seed, "seed", readU32);
    AVGEN_MAT_READ(op.field, "field", readString);
    AVGEN_MAT_READ(op.texture, "texture", readString); // ADR-1642
    if (j.contains("input")) {
        auto inputName = readString(j, "input", "");
        if (!inputName) {
            return std::unexpected(inputName.error());
        }
        const auto input = materialInputFromName(*inputName);
        if (!input) {
            return fail("op {}: unknown input '{}'", index, *inputName);
        }
        op.input = *input;
    }
    return op;
}

json opToJson(const MaterialOp& op) {
    const MaterialOp def;
    json j = json::object();
    j["kind"] = materialOpKindName(op.kind);
    if (op.enabled != def.enabled) {
        j["enabled"] = op.enabled;
    }
    if (op.dst != def.dst) {
        j["dst"] = op.dst;
    }
    if (op.srcA != def.srcA) {
        j["srcA"] = op.srcA;
    }
    if (op.srcB != def.srcB) {
        j["srcB"] = op.srcB;
    }
    if (op.srcC != def.srcC) {
        j["srcC"] = op.srcC;
    }
    if (op.value != def.value) {
        j["value"] = op.value;
    }
    if (op.constant != def.constant) {
        j["constant"] = vec4ToJson(op.constant);
    }
    if (op.constant2 != def.constant2) {
        j["constant2"] = vec4ToJson(op.constant2);
    }
    if (op.constant3 != def.constant3) {
        j["constant3"] = vec4ToJson(op.constant3);
    }
    if (op.constant4 != def.constant4) {
        j["constant4"] = vec4ToJson(op.constant4);
    }
    if (op.seed != def.seed) {
        j["seed"] = op.seed;
    }
    if (op.input != def.input) {
        j["input"] = materialInputName(op.input);
    }
    if (!op.field.empty()) {
        j["field"] = op.field;
    }
    if (!op.texture.empty()) { // ADR-1642
        j["texture"] = op.texture;
    }
    return j;
}

Result<MaterialLayer> layerFromJson(const json& j, std::size_t index) {
    if (!j.is_object()) {
        return fail("layer {} must be an object", index);
    }
    MaterialLayer layer;
    AVGEN_MAT_READ(layer.name, "name", readString);
    AVGEN_MAT_READ(layer.enabled, "enabled", readBool);
    if (j.contains("ops")) {
        const json& arr = j.at("ops");
        if (!arr.is_array()) {
            return fail("layer {}: 'ops' must be an array", index);
        }
        for (std::size_t i = 0; i < arr.size(); ++i) {
            auto op = opFromJson(arr.at(i), i);
            if (!op) {
                return std::unexpected(op.error());
            }
            layer.ops.push_back(std::move(*op));
        }
    }
    AVGEN_MAT_READ(layer.maskRegister, "mask", readInt);
    AVGEN_MAT_READ(layer.heightRegister, "height", readInt);
    AVGEN_MAT_READ(layer.blendRange, "blendRange", readFloat);
    AVGEN_MAT_READ(layer.baseColorRegister, "baseColor", readInt);
    AVGEN_MAT_READ(layer.metallicRegister, "metallic", readInt);
    AVGEN_MAT_READ(layer.roughnessRegister, "roughness", readInt);
    AVGEN_MAT_READ(layer.emissionRegister, "emission", readInt);
    AVGEN_MAT_READ(layer.emissionIntensity, "emissionIntensity", readFloat);
    AVGEN_MAT_READ(layer.normalRegister, "normal", readInt);
    AVGEN_MAT_READ(layer.occlusionRegister, "occlusion", readInt);
    return layer;
}

json layerToJson(const MaterialLayer& layer) {
    const MaterialLayer def;
    json j = json::object();
    if (!layer.name.empty()) {
        j["name"] = layer.name;
    }
    if (layer.enabled != def.enabled) {
        j["enabled"] = layer.enabled;
    }
    json arr = json::array();
    for (const MaterialOp& op : layer.ops) {
        arr.push_back(opToJson(op));
    }
    j["ops"] = std::move(arr);
    j["mask"] = layer.maskRegister;
    j["height"] = layer.heightRegister;
    j["blendRange"] = layer.blendRange;
    j["baseColor"] = layer.baseColorRegister;
    j["metallic"] = layer.metallicRegister;
    j["roughness"] = layer.roughnessRegister;
    j["emission"] = layer.emissionRegister;
    j["emissionIntensity"] = layer.emissionIntensity;
    j["normal"] = layer.normalRegister;
    j["occlusion"] = layer.occlusionRegister;
    return j;
}

// ---- evaluation helpers --------------------------------------------------------------------------

float saturate1(float x) {
    return std::clamp(x, 0.0f, 1.0f);
}

// ADR-1470: four stops blended in OKLab (rgb; w linear). Clamped: stops at 0, 1/3, 2/3, 1. Cyclic: t = fract(t),
// stops at 0, 1/4, 1/2, 3/4 and the first again at 1.
glm::vec4 oklabRamp4(const glm::vec4& c0, const glm::vec4& c1, const glm::vec4& c2, const glm::vec4& c3, float tIn,
                     bool cyclic) {
    const std::array<glm::vec4, 5> stops{c0, c1, c2, c3, c0};
    float x = 0.0f;
    int segments = 3;
    if (cyclic) {
        x = tIn - std::floor(tIn);
        segments = 4;
    } else {
        x = std::clamp(tIn, 0.0f, 1.0f);
    }
    const float s = x * static_cast<float>(segments);
    const int i = std::min(static_cast<int>(std::floor(s)), segments - 1);
    const float u = s - static_cast<float>(i);
    const glm::vec4& a = stops[static_cast<std::size_t>(i)];
    const glm::vec4& b = stops[static_cast<std::size_t>(i + 1)];
    return {color::mixOklab(glm::vec3(a), glm::vec3(b), u), a.w + (b.w - a.w) * u};
}

glm::vec4 mix4(const glm::vec4& a, const glm::vec4& b, float t) {
    return a * (1.0f - t) + b * t;
}

float smoothstep1(float e0, float e1, float x) {
    if (e0 == e1) {
        return x < e0 ? 0.0f : 1.0f;
    }
    const float t = saturate1((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

// A decal box's per-axis falloff: 1 inside, 0 outside, `soft` wide at the boundary.
float decalFalloff(float q, float soft) {
    if (soft <= 1e-6f) {
        return q <= 1.0f ? 1.0f : 0.0f;
    }
    return smoothstep1(1.0f, 1.0f - soft, q);
}

glm::vec3 safeNormalize(const glm::vec3& v, const glm::vec3& fallback) {
    const float len2 = glm::dot(v, v);
    return len2 > 1e-12f ? v / std::sqrt(len2) : fallback;
}

glm::vec4 inputValue(MaterialInput input, const MaterialContext& ctx) {
    switch (input) {
    case MaterialInput::WorldPosition:
        return glm::vec4(ctx.worldPosition, 1.0f);
    case MaterialInput::LocalPosition:
    case MaterialInput::ObjectPosition:
        return glm::vec4(ctx.localPosition, 1.0f);
    case MaterialInput::Normal:
        return glm::vec4(ctx.normal, 0.0f);
    case MaterialInput::Uv:
        return glm::vec4(ctx.uv, 0.0f, 0.0f);
    case MaterialInput::ObjectId:
        return glm::vec4(ctx.objectId);
    case MaterialInput::InstanceIndex:
        return glm::vec4(ctx.instanceIndex);
    case MaterialInput::InstanceId:
        return glm::vec4(ctx.instanceId);
    case MaterialInput::InstanceRandom:
        return ctx.instanceRandom;
    case MaterialInput::InstanceColor:
        return ctx.instanceColor;
    case MaterialInput::InstanceEmissive:
        return ctx.instanceEmissive;
    case MaterialInput::Time:
        return glm::vec4(ctx.time);
    case MaterialInput::Audio:
        return ctx.audio;
    case MaterialInput::AudioBands:
        return ctx.audioBands;
    case MaterialInput::BeatPhase:
        return ctx.beat;
    case MaterialInput::ViewDirection:
        return glm::vec4(ctx.viewDirection, 0.0f);
    case MaterialInput::Depth:
    case MaterialInput::CameraDistance:
        return glm::vec4(ctx.depth);
    case MaterialInput::Curvature:
        return glm::vec4(ctx.curvature);
    case MaterialInput::Convexity:
        return glm::vec4(std::max(ctx.curvature, 0.0f));
    case MaterialInput::Concavity:
        return glm::vec4(std::max(-ctx.curvature, 0.0f));
    case MaterialInput::Cavity:
        return glm::vec4(ctx.cavity);
    case MaterialInput::Occlusion:
        return glm::vec4(ctx.occlusion);
    case MaterialInput::Height:
        return glm::vec4(ctx.height);
    case MaterialInput::NormalVariance:
        return glm::vec4(ctx.normalVariance);
    case MaterialInput::TriplanarWeights:
        return glm::vec4(triplanarWeights(ctx.normal, 4.0f), 0.0f);
    case MaterialInput::MaterialId:
        return glm::vec4(ctx.materialId);
    case MaterialInput::Footprint:
        return glm::vec4(ctx.footprint);
    case MaterialInput::MaterialEmission:
        return ctx.materialEmission;
    case MaterialInput::TileGlow:
        return ctx.tileGlow;
    case MaterialInput::LandingGlow:
        return ctx.landingGlow;
    case MaterialInput::KeyLightDirection: // ADR-1967
        return ctx.keyLightDirection;
    case MaterialInput::KeyLightColor:
        return ctx.keyLightColor;
    case MaterialInput::SkyAmbient:
        return ctx.skyAmbient;
    case MaterialInput::WaterBody: { // ADR-1965: the tile's water body, one-hot (sea, river, pond), and its class
        const float cls = std::floor(std::max(ctx.instanceEmissive.w, 0.0f) / kTileClassStride);
        return {cls < 0.5f ? 1.0f : 0.0f, std::abs(cls - 1.0f) < 0.5f ? 1.0f : 0.0f,
                std::abs(cls - 2.0f) < 0.5f ? 1.0f : 0.0f, cls};
    }
    }
    return glm::vec4(0.0f);
}

bool registerInRange(int r) {
    return r >= 0 && r < kMaterialRegisters;
}

bool outputRegisterOk(int r) {
    return r >= -1 && r < kMaterialRegisters;
}

// ADR-1642: the texture ops, exactly as shaders/material.wgsl's matTextureOp (which samples mip `lod`; this reference
// reads level 0, so parity is compared at a zero footprint). The three planes' uv and their world tangent (U) and
// image-up (B) axes are chosen so U x B is each face's outward normal, for an OpenGL-convention normal map.
constexpr float kTexturePlaneSkip = 1e-3f; // a plane weighing less is not sampled (the shader skips it too)

// ADR-1905: one plane's read, its tiling broken when `hex` > 0 -- exactly shaders/material.wgsl's matTextureTile
// (Mikkelsen 2022 hex tiling: a triangle grid, each vertex's read turned and shifted by a hash, the three blended by
// their barycentric weights to the 6th). The colour, or a normal map's decoded tangent x/y in .xy; nullopt if unread.
std::optional<glm::vec4> textureTile(const MaterialContext& ctx, const MaterialTexture& texture, glm::vec2 uv, bool isNormal,
                                     float hex, int plane) {
    if (!(hex > 0.0f)) {
        const std::optional<glm::vec4> s = ctx.textures->sample(texture, uv);
        if (!s || !isNormal) return s;
        return glm::vec4(glm::vec2(*s) * 2.0f - 1.0f, 0.0f, 0.0f);
    }
    const glm::vec2 st = uv * 1.7320508f;
    const glm::vec2 sk(st.x - 0.57735027f * st.y, 1.15470054f * st.y);
    const glm::vec2 base = glm::floor(sk);
    const glm::vec2 fr = sk - base;
    const float z = 1.0f - fr.x - fr.y;
    const float s = z <= 0.0f ? 1.0f : 0.0f;
    const float s2 = 2.0f * s - 1.0f;
    const glm::vec3 w(-z * s2, s - fr.y * s2, s - fr.x * s2);
    const std::array<glm::vec2, 3> vs{base + glm::vec2(s, s), base + glm::vec2(s, 1.0f - s), base + glm::vec2(1.0f - s, s)};
    glm::vec4 acc(0.0f);
    float wsum = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const float wc = std::max(w[i], 0.0f);
        const float wi = wc * wc * wc * wc * wc * wc;
        const glm::vec2 v = vs[static_cast<std::size_t>(i)];
        const auto cx = static_cast<std::int32_t>(v.x);
        const auto cy = static_cast<std::int32_t>(v.y);
        const float angle = hex * (noise::hash01(cx, cy, plane, 1905u) * 6.2831853f - 3.1415927f);
        const glm::vec2 off = glm::vec2(noise::hash01(cx, cy, plane, 1906u), noise::hash01(cx, cy, plane, 1907u)) * 7.0f;
        const float c = std::cos(angle);
        const float sn = std::sin(angle);
        const std::optional<glm::vec4> r =
            ctx.textures->sample(texture, glm::vec2(c * uv.x - sn * uv.y, sn * uv.x + c * uv.y) + off);
        if (!r) return std::nullopt;
        if (isNormal) {
            const glm::vec2 t = glm::vec2(*r) * 2.0f - 1.0f;
            acc += wi * glm::vec4(c * t.x + sn * t.y, -sn * t.x + c * t.y, 0.0f, 0.0f);
        } else {
            acc += wi * *r;
        }
        wsum += wi;
    }
    return acc / std::max(wsum, 1e-8f);
}

glm::vec4 textureOpValue(const MaterialOp& op, const MaterialContext& ctx, const MaterialProgram& program) {
    const bool isNormal = op.kind == MaterialOpKind::TextureTriplanarNormal;
    const glm::vec4 missing = isNormal ? glm::vec4(0.0f, 0.0f, 1.0f, 1.0f) : glm::vec4(1.0f);
    const MaterialTexture* texture = program.textureNamed(op.texture);
    if (texture == nullptr || ctx.textures == nullptr) {
        return missing;
    }
    const glm::vec3 p = ctx.worldPosition * op.value + glm::vec3(op.constant);
    const glm::vec3 n = safeNormalize(ctx.normal, glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::vec3 w = triplanarWeights(n, op.constant2.x);
    const glm::vec3 sg(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f, n.z >= 0.0f ? 1.0f : -1.0f);
    const std::array<glm::vec2, 3> uv{glm::vec2(-p.z * sg.x, -p.y), glm::vec2(p.x * sg.y, p.z),
                                      glm::vec2(p.x * sg.z, -p.y)};
    const std::array<glm::vec3, 3> tangentU{glm::vec3(0.0f, 0.0f, -sg.x), glm::vec3(sg.y, 0.0f, 0.0f),
                                            glm::vec3(sg.z, 0.0f, 0.0f)};
    const std::array<glm::vec3, 3> imageUp{glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f),
                                           glm::vec3(0.0f, 1.0f, 0.0f)};
    const float green = op.constant2.y < 0.0f ? -1.0f : 1.0f;
    const float strength = op.constant2.w != 0.0f ? op.constant2.w : 1.0f;
    glm::vec4 colour(0.0f);
    glm::vec3 perturb(0.0f);
    for (int i = 0; i < 3; ++i) {
        if (!(w[i] >= kTexturePlaneSkip)) {
            continue;
        }
        const glm::vec4& k3 = op.constant3; // ADR-1905: (hex, macro, macro scale in tiles (0 = 8), layer)
        const glm::vec2 uvi = uv[static_cast<std::size_t>(i)];
        const std::optional<glm::vec4> s = textureTile(ctx, *texture, uvi, isNormal, k3.x, i);
        if (!s) {
            return missing;
        }
        if (isNormal) {
            const glm::vec2 t(*s);
            perturb += w[i] * strength * (t.x * tangentU[static_cast<std::size_t>(i)] +
                                          green * t.y * imageUp[static_cast<std::size_t>(i)]);
        } else {
            glm::vec4 cs = *s;
            if (k3.w > 0.0f) {
                // ADR-1905: a second, 4.3x larger layer of the same image, turned 40 degrees, its own hex hashes
                const float ca = 0.76604444f;
                const float sa = 0.64278761f;
                const glm::vec2 uv2 = glm::vec2(ca * uvi.x - sa * uvi.y, sa * uvi.x + ca * uvi.y) * 0.23f + glm::vec2(0.37f, 0.61f);
                const std::optional<glm::vec4> s2 = textureTile(ctx, *texture, uv2, false, k3.x, i + 3);
                if (!s2) {
                    return missing;
                }
                cs = mix4(cs, *s2, 0.4f * k3.w);
            }
            colour += w[i] * cs;
        }
    }
    if (!isNormal) {
        const glm::vec4& k3 = op.constant3;
        if (k3.y > 0.0f) {
            // ADR-1905: world-space macro variation, in the op's own tile units
            const float m = noise::fbm3(p / (k3.z <= 0.0f ? 8.0f : k3.z), 1905u) * 2.0f - 1.0f;
            colour = glm::vec4(glm::vec3(colour) * std::max(1.0f + 0.8f * k3.y * m, 0.0f), colour.a);
        }
        return colour;
    }
    const glm::vec3 nw = safeNormalize(n + perturb, n);
    // Into the frame the shader applies a tangent-space normal in: (tangent, bitangent, normal), not orthonormal.
    const glm::vec3 t = ctx.tangent;
    const glm::vec3 b = ctx.bitangent;
    const float det = glm::dot(t, glm::cross(b, n));
    if (!(std::abs(det) > 1e-10f)) {
        return glm::vec4(0.0f, 0.0f, 1.0f, 1.0f);
    }
    const glm::vec3 ts(glm::dot(glm::cross(b, n), nw) / det, glm::dot(glm::cross(n, t), nw) / det,
                       glm::dot(glm::cross(t, b), nw) / det);
    return glm::vec4(safeNormalize(ts, glm::vec3(0.0f, 0.0f, 1.0f)), 1.0f);
}

glm::vec4 evaluateOp(const MaterialOp& op, const MaterialContext& ctx,
                     const std::array<glm::vec4, kMaterialRegisters>& regs, const MaterialProgram& program) {
    const glm::vec4& a = regs[static_cast<std::size_t>(op.srcA)];
    const glm::vec4& b = regs[static_cast<std::size_t>(op.srcB)];
    const glm::vec4& c = regs[static_cast<std::size_t>(op.srcC)];
    const glm::vec4& k = op.constant;
    const float f = op.value;
    switch (op.kind) {
    case MaterialOpKind::Input:
        return inputValue(op.input, ctx);
    case MaterialOpKind::Constant:
        return k;
    case MaterialOpKind::Gradient:
        return glm::vec4(saturate1(glm::dot(glm::vec3(a), glm::vec3(k)) * f + k.w));
    case MaterialOpKind::Noise:
        return glm::vec4(noise::fbm3(glm::vec3(a) * f + glm::vec3(k), op.seed));
    case MaterialOpKind::Voronoi:
        return glm::vec4(noise::voronoiF1(glm::vec3(a) * f + glm::vec3(k), op.seed));
    case MaterialOpKind::Fresnel:
        return glm::vec4(std::pow(1.0f - saturate1(glm::dot(ctx.normal, ctx.viewDirection)), f));
    case MaterialOpKind::Ramp: {
        const float t = saturate1(a.x);
        return t < 0.5f ? mix4(op.constant, op.constant2, t * 2.0f)
                        : mix4(op.constant2, op.constant3, (t - 0.5f) * 2.0f);
    }
    case MaterialOpKind::Remap: {
        const float inSpan = k.y - k.x;
        const glm::vec4 u = inSpan != 0.0f ? (a - glm::vec4(k.x)) / inSpan : glm::vec4(0.0f);
        glm::vec4 out = u * (k.w - k.z) + glm::vec4(k.z);
        if (f > 0.5f) {
            out = glm::clamp(out, glm::vec4(std::min(k.z, k.w)), glm::vec4(std::max(k.z, k.w)));
        }
        return out;
    }
    case MaterialOpKind::Multiply:
        return a * b;
    case MaterialOpKind::Add:
        return a + b;
    case MaterialOpKind::Mix:
        return mix4(a, b, f);
    case MaterialOpKind::MixBy:
        return mix4(a, b, c.x);
    case MaterialOpKind::Power: {
        const glm::vec4 base = glm::max(a, glm::vec4(0.0f));
        return {std::pow(base.x, f), std::pow(base.y, f), std::pow(base.z, f), std::pow(base.w, f)};
    }
    case MaterialOpKind::Smoothstep:
        return {smoothstep1(k.x, k.y, a.x), smoothstep1(k.x, k.y, a.y), smoothstep1(k.x, k.y, a.z),
                smoothstep1(k.x, k.y, a.w)};
    case MaterialOpKind::Threshold:
        return {a.x >= f ? 1.0f : 0.0f, a.y >= f ? 1.0f : 0.0f, a.z >= f ? 1.0f : 0.0f, a.w >= f ? 1.0f : 0.0f};
    case MaterialOpKind::HueShift:
        return glm::vec4(color::hueShift(glm::vec3(a), f + b.x), a.w);
    case MaterialOpKind::Saturate:
        return glm::vec4(color::saturate(glm::vec3(a), f), a.w);
    case MaterialOpKind::Palette: {
        const color::CosinePalette palette{glm::vec3(op.constant), glm::vec3(op.constant2), glm::vec3(op.constant3),
                                           glm::vec3(op.constant4)};
        return glm::vec4(palette.sample(a.x + f), 1.0f);
    }
    case MaterialOpKind::Field:
        return ctx.fields != nullptr ? ctx.fields->sample(op.field, ctx.worldPosition) : glm::vec4(0.0f);

    // ---- ADR-036 ----
    case MaterialOpKind::Triplanar: {
        const glm::vec3 p = glm::vec3(a) * f + glm::vec3(k);
        const glm::vec3 w = triplanarWeights(ctx.normal, op.constant2.x);
        const float sx = noise::fbm3(glm::vec3(p.y, p.z, 0.0f), op.seed);
        const float sy = noise::fbm3(glm::vec3(p.z, p.x, 0.0f), op.seed);
        const float sz = noise::fbm3(glm::vec3(p.x, p.y, 0.0f), op.seed);
        return glm::vec4(w.x * sx + w.y * sy + w.z * sz);
    }
    case MaterialOpKind::WorldProject:
        return glm::vec4(ctx.worldPosition * f + glm::vec3(k), 1.0f);
    case MaterialOpKind::ObjectProject:
        return glm::vec4(ctx.localPosition * f + glm::vec3(k), 1.0f);
    case MaterialOpKind::HeightBlend:
        return glm::vec4(heightBlendWeight(a.x, b.x, c.x, f));
    case MaterialOpKind::DetailNormal:
        return glm::vec4(reorientNormal(glm::vec3(a), glm::vec3(b)), 0.0f);
    case MaterialOpKind::CurvatureMask:
        return glm::vec4(smoothstep1(k.x, k.y, ctx.curvature * f));
    case MaterialOpKind::EdgeWear: {
        const float edge = saturate1(std::max(ctx.curvature, 0.0f) * f);
        const float nz = noise::fbm3(ctx.worldPosition * k.x + glm::vec3(k.y, k.z, k.w), op.seed);
        const float influence = saturate1(op.constant2.x);
        const float v = edge * (1.0f - influence + influence * nz);
        return glm::vec4(smoothstep1(op.constant2.y, op.constant2.z, v));
    }
    case MaterialOpKind::DecalBox: {
        const glm::vec3 half = glm::max(glm::abs(glm::vec3(op.constant2)), glm::vec3(1e-4f));
        const glm::vec3 q = (ctx.worldPosition - glm::vec3(k)) / half;
        const float soft = saturate1(f);
        const float mask =
            decalFalloff(std::abs(q.x), soft) * decalFalloff(std::abs(q.y), soft) * decalFalloff(std::abs(q.z), soft);
        return {q.x * 0.5f + 0.5f, q.y * 0.5f + 0.5f, mask, mask};
    }
    case MaterialOpKind::Anisotropy: {
        const float roughness = std::max(a.x, 0.0f);
        const float alpha = roughness * roughness;
        const float aniso = std::clamp(f, -0.95f, 0.95f);
        const float alphaT = alpha * (1.0f + aniso);
        const float alphaB = alpha * (1.0f - aniso);
        const glm::vec3 n = ctx.normal;
        const glm::vec3 dir = glm::vec3(k);
        const glm::vec3 tangent = dir - n * glm::dot(n, dir);
        if (glm::dot(tangent, tangent) <= 1e-10f) {
            return glm::vec4(roughness);
        }
        const glm::vec3 t = tangent / std::sqrt(glm::dot(tangent, tangent));
        const glm::vec3 viewTangent = ctx.viewDirection - n * glm::dot(n, ctx.viewDirection);
        float cos2 = 0.5f;
        if (glm::dot(viewTangent, viewTangent) > 1e-10f) {
            const float cosine = glm::dot(viewTangent / std::sqrt(glm::dot(viewTangent, viewTangent)), t);
            cos2 = saturate1(cosine * cosine);
        }
        const float alphaEff = std::sqrt(alphaT * alphaT * cos2 + alphaB * alphaB * (1.0f - cos2));
        return glm::vec4(std::sqrt(alphaEff));
    }
    case MaterialOpKind::RoughnessFilter: {
        const float roughness = std::max(a.x, 0.0f);
        const float alpha = roughness * roughness;
        const float kernel = std::min(2.0f * std::max(f, 0.0f) * std::max(ctx.normalVariance, 0.0f), 0.18f);
        return glm::vec4(std::sqrt(std::min(alpha + kernel, 1.0f)));
    }
    case MaterialOpKind::MicroDetail: {
        const glm::vec3 p = glm::vec3(a) * f + glm::vec3(k);
        const float fade = saturate1(1.0f - ctx.footprint * std::abs(f) * 2.0f);
        return glm::vec4(0.5f + (noise::fbm3(p, op.seed) - 0.5f) * fade);
    }
    case MaterialOpKind::Swizzle: {
        // `constant` names the source component of each output channel, clamped to 0..3. The
        // default all-zero constant broadcasts x, which is the case that matters: it takes a value
        // that arrived in some other channel and puts it where every mask op looks for it.
        const auto pick = [&a](float index) {
            return a[static_cast<glm::length_t>(std::clamp(static_cast<int>(index), 0, 3))];
        };
        return {pick(k.x), pick(k.y), pick(k.z), pick(k.w)};
    }
    case MaterialOpKind::VoronoiEdge: {
        const glm::vec3 w = worleyF1F2(glm::vec3(a) * f + glm::vec3(k), op.seed);
        return {w.y - w.x, w.x, w.z, w.y};
    }
    case MaterialOpKind::Quantize: {
        // ADR-1162: the cell centre in a's own units and a per-cell uniform random.
        if (!(f > 0.0f)) {
            return a;
        }
        const glm::vec3 cell = glm::floor(glm::vec3(a) * f + glm::vec3(k));
        const glm::vec3 centre = (cell + glm::vec3(0.5f) - glm::vec3(k)) / f;
        return {centre, noise::hash01(static_cast<std::int32_t>(cell.x), static_cast<std::int32_t>(cell.y),
                                      static_cast<std::int32_t>(cell.z), op.seed)};
    }
    case MaterialOpKind::OklabRamp:
        return oklabRamp4(op.constant, op.constant2, op.constant3, op.constant4, a.x, f < 0.0f);
    case MaterialOpKind::TileBorder: {
        // ADR-1976: the band per axis, never under `f` pixels, prefiltered under 4 pixels; the twin of matKTileBorder.
        const float sub = std::max(op.constant2.x, 1.0f);
        const auto smooth = [](float e0, float e1, float x) {
            const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };
        // (coverage, distance in pixels, (sub)tile size in pixels)
        const auto axis = [&](float half, float local, float fw) {
            const float pixel = std::max(fw, 1e-6f);
            const float cell = 2.0f * half / sub;
            const float h = 0.5f * cell;
            const float l = sub > 1.0f ? (local + half) - std::floor((local + half) / cell) * cell - h : local;
            const float d = h - std::abs(l);
            const float width = std::max(k.z, f * fw);
            const float t = std::clamp((d - (width - 0.5f * pixel)) / pixel, 0.0f, 1.0f);
            const float cover = 1.0f - t * t * (3.0f - 2.0f * t);
            const float size = cell / pixel;
            const float mean = std::min(2.0f * width / std::max(cell, 1e-6f), 1.0f);
            const float keep = smooth(2.0f, 4.0f, size);
            return glm::vec3(mean + (cover - mean) * keep, d / pixel, size);
        };
        const glm::vec3 bx = axis(k.x, a.x, ctx.localFootprint.x);
        const glm::vec3 bz = axis(k.y, a.z, ctx.localFootprint.y);
        const float top = a.y >= k.w - 1e-3f ? 1.0f : 0.0f;
        return {1.0f - (1.0f - bx.x) * (1.0f - bz.x), std::min(bx.y, bz.y), top, std::min(bx.z, bz.z)};
    }
    case MaterialOpKind::TileContour: {
        // ADR-1970: the twin of matKTileContour. b.w = crest + 2 * mask (bits +x, -x, +z, -z) + 32 * the landing glow in
        // 255ths (ADR-1960, scene::tilePackedEmissiveW).
        const float packedAll = std::max(b.w, 0.0f);
        const float classQ = std::floor(packedAll / kTileClassStride); // ADR-1965: the water body above everything
        const float packed = packedAll - kTileClassStride * classQ;
        const float landingQ = std::floor(packed / 32.0f);
        const float w = packed - 32.0f * landingQ;
        const float landing = std::clamp(landingQ / 255.0f, 0.0f, 1.0f);
        const auto mask = static_cast<std::uint32_t>(std::floor(w * 0.5f));
        const float crest = std::clamp(w - 2.0f * static_cast<float>(mask), 0.0f, 1.0f);
        const auto sideBand = [&](float half, float dist, float fw, float band) {
            const float pixel = std::max(fw, 1e-6f);
            const float width = std::max(band, f * fw);
            const float t = std::clamp((dist - (width - 0.5f * pixel)) / pixel, 0.0f, 1.0f);
            const float cover = 1.0f - t * t * (3.0f - 2.0f * t);
            const float size = 2.0f * half / pixel;
            const float mean = std::min(width / std::max(2.0f * half, 1e-6f), 1.0f);
            const float e = std::clamp((size - 2.0f) / 2.0f, 0.0f, 1.0f);
            return mean + (cover - mean) * (e * e * (3.0f - 2.0f * e));
        };
        const auto side = [&](float half, float dist, float fw) { return sideBand(half, dist, fw, k.z); };
        // ADR-1960: the landing outline's own band (constant.w), the contour's when 0
        const float landingBand = k.w > 0.0f ? k.w : k.z;
        float keep = 1.0f;
        // ADR-1995: each flagged side at its strength (1 - its dimming in 63rds, 6 bits a side)
        const float sides = std::max(ctx.tileSides, 0.0f);
        const auto strength = [&](int i) {
            const float place = std::ldexp(1.0f, 6 * i);
            const float q = std::floor(sides / place) - 64.0f * std::floor(sides / (64.0f * place));
            return 1.0f - q / 63.0f;
        };
        const auto flagged = [&](std::uint32_t bit, int i, float half, float dist, float fw) {
            if ((mask & bit) != 0u) {
                keep *= 1.0f - strength(i) * side(half, dist, fw);
            }
        };
        flagged(1u, 0, k.x, k.x - a.x, ctx.localFootprint.x);
        flagged(2u, 1, k.x, k.x + a.x, ctx.localFootprint.x);
        flagged(4u, 2, k.y, k.y - a.z, ctx.localFootprint.y);
        flagged(8u, 3, k.y, k.y + a.z, ctx.localFootprint.y);
        // ADR-1960: z = the landing outline -- all four sides, the contour's own band -- times the landing glow; w = the
        // glow itself (was: the flagged side count and "any side")
        float ring = 1.0f;
        if (landing > 0.0f) {
            ring *= 1.0f - sideBand(k.x, k.x - a.x, ctx.localFootprint.x, landingBand);
            ring *= 1.0f - sideBand(k.x, k.x + a.x, ctx.localFootprint.x, landingBand);
            ring *= 1.0f - sideBand(k.y, k.y - a.z, ctx.localFootprint.y, landingBand);
            ring *= 1.0f - sideBand(k.y, k.y + a.z, ctx.localFootprint.y, landingBand);
        }
        return {1.0f - keep, crest, (1.0f - ring) * landing, landing};
    }
    case MaterialOpKind::TextureTriplanar:
    case MaterialOpKind::TextureTriplanarNormal:
        return textureOpValue(op, ctx, program); // ADR-1642
    }
    return glm::vec4(0.0f);
}

// Runs `ops` over `regs`, skipping disabled ops and (as a program that failed validation would)
// ops with out-of-range registers. `budget` is the shared kMaxMaterialOps allowance.
void runOps(const std::vector<MaterialOp>& ops, const MaterialContext& ctx,
            std::array<glm::vec4, kMaterialRegisters>& regs, int& budget, const MaterialProgram& program) {
    for (const MaterialOp& op : ops) {
        if (!op.enabled) {
            continue;
        }
        if (budget <= 0) {
            return;
        }
        --budget;
        if (!registerInRange(op.dst) || !registerInRange(op.srcA) || !registerInRange(op.srcB) ||
            !registerInRange(op.srcC)) {
            continue;
        }
        regs[static_cast<std::size_t>(op.dst)] = evaluateOp(op, ctx, regs, program);
    }
}

} // namespace

// ---- names ---------------------------------------------------------------------------------------

const char* materialOpKindName(MaterialOpKind kind) {
    for (const auto& entry : kOpKindNames) {
        if (entry.kind == kind) {
            return entry.name;
        }
    }
    return "constant";
}

std::optional<MaterialOpKind> materialOpKindFromName(std::string_view name) {
    for (const auto& entry : kOpKindNames) {
        if (name == entry.name) {
            return entry.kind;
        }
    }
    return std::nullopt;
}

const char* materialInputName(MaterialInput input) {
    for (const auto& entry : kInputNames) {
        if (entry.input == input) {
            return entry.name;
        }
    }
    return "worldPosition";
}

std::optional<MaterialInput> materialInputFromName(std::string_view name) {
    for (const auto& entry : kInputNames) {
        if (name == entry.name) {
            return entry.input;
        }
    }
    return std::nullopt;
}

// ---- shared maths (ADR-036) ----------------------------------------------------------------------

float heightBlendWeight(float baseHeight, float layerHeight, float mask, float range) {
    const float m = saturate1(mask);
    const float a1 = baseHeight + (1.0f - m);
    const float a2 = layerHeight + m;
    const float top = std::max(a1, a2) - std::max(range, 1e-4f);
    const float b1 = std::max(a1 - top, 0.0f);
    const float b2 = std::max(a2 - top, 0.0f);
    return b2 / std::max(b1 + b2, 1e-6f);
}

glm::vec3 triplanarWeights(const glm::vec3& normal, float sharpness) {
    const float p = sharpness > 0.0f ? sharpness : 4.0f;
    glm::vec3 w{std::pow(std::abs(normal.x), p), std::pow(std::abs(normal.y), p), std::pow(std::abs(normal.z), p)};
    const float sum = w.x + w.y + w.z;
    if (sum <= 1e-8f) {
        return glm::vec3(1.0f / 3.0f);
    }
    return w / sum;
}

glm::vec3 reorientNormal(const glm::vec3& base, const glm::vec3& detail) {
    const glm::vec3 t = base + glm::vec3(0.0f, 0.0f, 1.0f);
    const glm::vec3 u = detail * glm::vec3(-1.0f, -1.0f, 1.0f);
    const glm::vec3 r = t * (glm::dot(t, u) / std::max(t.z, 1e-5f)) - u;
    return safeNormalize(r, glm::vec3(0.0f, 0.0f, 1.0f));
}

// ---- MaterialProgram -----------------------------------------------------------------------------

int MaterialProgram::totalOpCount() const {
    std::size_t count = ops.size();
    for (const MaterialLayer& layer : layers) {
        count += layer.ops.size();
    }
    return static_cast<int>(count);
}

namespace {

// Which source registers an op reads, per `evaluateOp`: the data flow ADR-904 follows. Every op
// reads some subset of srcA, srcB and srcC; the ones that read none write from an input, a constant
// or the fragment's own geometry.
struct OpReads {
    bool a = false;
    bool b = false;
    bool c = false;
};

OpReads opReads(MaterialOpKind kind) {
    switch (kind) {
    case MaterialOpKind::Input:
    case MaterialOpKind::Constant:
    case MaterialOpKind::Fresnel:
    case MaterialOpKind::Field:
    case MaterialOpKind::WorldProject:
    case MaterialOpKind::ObjectProject:
    case MaterialOpKind::CurvatureMask:
    case MaterialOpKind::EdgeWear:
    case MaterialOpKind::DecalBox:
    case MaterialOpKind::TextureTriplanar:       // ADR-1642: the world position and normal only
    case MaterialOpKind::TextureTriplanarNormal:
        return {};
    case MaterialOpKind::Gradient:
    case MaterialOpKind::Noise:
    case MaterialOpKind::Voronoi:
    case MaterialOpKind::Ramp:
    case MaterialOpKind::Remap:
    case MaterialOpKind::Power:
    case MaterialOpKind::Smoothstep:
    case MaterialOpKind::Threshold:
    case MaterialOpKind::Saturate:
    case MaterialOpKind::Palette:
    case MaterialOpKind::Triplanar:
    case MaterialOpKind::Anisotropy:
    case MaterialOpKind::RoughnessFilter:
    case MaterialOpKind::MicroDetail:
    case MaterialOpKind::Swizzle:
    case MaterialOpKind::VoronoiEdge:
    case MaterialOpKind::Quantize:
    case MaterialOpKind::OklabRamp:
    case MaterialOpKind::TileBorder:
        return {true, false, false};
    case MaterialOpKind::Multiply:
    case MaterialOpKind::Add:
    case MaterialOpKind::Mix:
    case MaterialOpKind::HueShift:
    case MaterialOpKind::DetailNormal:
    case MaterialOpKind::TileContour: // ADR-1970
        return {true, true, false};
    case MaterialOpKind::MixBy:
    case MaterialOpKind::HeightBlend:
        return {true, true, true};
    }
    return {true, true, true}; // an op this list does not know reads everything: the safe answer
}

// The layers the shader runs: the enabled ones, at most kMaxMaterialLayers, in order (as packed).
template <typename Fn>
void forEachRunLayer(const std::vector<MaterialLayer>& layers, Fn&& fn) {
    int count = 0;
    for (const MaterialLayer& layer : layers) {
        if (!layer.enabled || count >= kMaxMaterialLayers) {
            continue;
        }
        ++count;
        fn(layer);
    }
}

} // namespace

bool MaterialProgram::writesOpacity() const { return registerInRange(opacityRegister); }

bool MaterialProgram::unlitFastEligible() const {
    if (normalRegister >= 0 || occlusionRegister >= 0 || heightRegister >= 0 || !textures.empty()) {
        return false;
    }
    for (const MaterialLayer& layer : layers) {
        if (layer.enabled) {
            return false;
        }
    }
    for (const MaterialOp& op : ops) {
        if (!op.enabled) {
            continue;
        }
        switch (op.kind) {
        case MaterialOpKind::Input:
            switch (op.input) {
            case MaterialInput::Curvature: case MaterialInput::Convexity: case MaterialInput::Concavity:
            case MaterialInput::Cavity: case MaterialInput::Occlusion: case MaterialInput::Height:
            case MaterialInput::NormalVariance: case MaterialInput::TriplanarWeights: case MaterialInput::Footprint:
                return false;
            default:
                break;
            }
            break;
        case MaterialOpKind::Constant: case MaterialOpKind::Gradient: case MaterialOpKind::Noise:
        case MaterialOpKind::Voronoi: case MaterialOpKind::Fresnel: case MaterialOpKind::Ramp:
        case MaterialOpKind::Remap: case MaterialOpKind::Multiply: case MaterialOpKind::Add: case MaterialOpKind::Mix:
        case MaterialOpKind::MixBy: case MaterialOpKind::Power: case MaterialOpKind::Smoothstep:
        case MaterialOpKind::Threshold: case MaterialOpKind::HueShift: case MaterialOpKind::Saturate:
        case MaterialOpKind::Palette: case MaterialOpKind::Swizzle: case MaterialOpKind::VoronoiEdge:
        case MaterialOpKind::Quantize: case MaterialOpKind::OklabRamp: case MaterialOpKind::TileBorder:
        case MaterialOpKind::TileContour:
            break;
        default:
            return false;
        }
    }
    return true;
}

bool MaterialProgram::writesEmission() const {
    bool writes = registerInRange(emissionRegister);
    forEachRunLayer(layers, [&writes](const MaterialLayer& layer) {
        writes = writes || registerInRange(layer.emissionRegister);
    });
    return writes;
}

namespace {

// Whether an emission the program writes depends -- through the ops' data flow, not merely somewhere in
// the program -- on an input `reads` accepts. One flag per register, run over the ops exactly as `runOps`
// runs them (enabled ops only, the shared budget, out-of-range ops skipped): a register holds the input
// when the op that last wrote it read the input, or read a register that held it.
template <typename Pred>
bool emissionDependsOn(const MaterialProgram& program, Pred reads) {
    std::array<bool, kMaterialRegisters> held{};
    int budget = kMaxMaterialOps;
    const auto run = [&held, &budget, &reads](const std::vector<MaterialOp>& list) {
        for (const MaterialOp& op : list) {
            if (!op.enabled) {
                continue;
            }
            if (budget <= 0) {
                return;
            }
            --budget;
            if (!registerInRange(op.dst) || !registerInRange(op.srcA) || !registerInRange(op.srcB) ||
                !registerInRange(op.srcC)) {
                continue;
            }
            const OpReads r = opReads(op.kind);
            const bool input = op.kind == MaterialOpKind::Input && reads(op.input);
            const auto at = [&held](int reg) { return held[static_cast<std::size_t>(reg)]; };
            held[static_cast<std::size_t>(op.dst)] =
                input || (r.a && at(op.srcA)) || (r.b && at(op.srcB)) || (r.c && at(op.srcC));
        }
    };
    run(program.ops);
    bool depends = registerInRange(program.emissionRegister) &&
                   held[static_cast<std::size_t>(program.emissionRegister)];
    forEachRunLayer(program.layers, [&](const MaterialLayer& layer) {
        run(layer.ops);
        depends = depends || (registerInRange(layer.emissionRegister) &&
                              held[static_cast<std::size_t>(layer.emissionRegister)]);
    });
    return depends;
}

} // namespace

bool MaterialProgram::emissionReadsInstance() const {
    return emissionDependsOn(*this, [](MaterialInput in) {
        return in == MaterialInput::InstanceEmissive || in == MaterialInput::MaterialEmission;
    });
}

bool MaterialProgram::emissionReadsMaterial() const {
    return emissionDependsOn(*this, [](MaterialInput in) { return in == MaterialInput::MaterialEmission; });
}

Result<void> MaterialProgram::validate() const {
    if (gate.lane < -1 || gate.lane > 3) {
        return fail("material '{}': gate lane {} is not an instanceRandom component (0..3)", name, gate.lane);
    }
    if (gate.near < 0.0f || gate.far < 0.0f || (gate.far > 0.0f && gate.far <= gate.near)) {
        return fail("material '{}': gate distance band [{}, {}) m is empty", name, gate.near, gate.far);
    }
    if (layers.size() > static_cast<std::size_t>(kMaxMaterialLayers)) {
        return fail("material '{}': at most {} layers (got {})", name, kMaxMaterialLayers, layers.size());
    }
    if (totalOpCount() > kMaxMaterialOps) {
        return fail("material '{}': at most {} ops across the base and its layers (got {})", name, kMaxMaterialOps,
                    totalOpCount());
    }
    const auto checkOps = [this](const std::vector<MaterialOp>& list, const char* where) -> Result<void> {
        for (std::size_t i = 0; i < list.size(); ++i) {
            const MaterialOp& op = list[i];
            if (!registerInRange(op.dst) || !registerInRange(op.srcA) || !registerInRange(op.srcB) ||
                !registerInRange(op.srcC)) {
                return fail("material '{}': {}op {} ({}) uses a register outside 0..{}", name, where, i,
                            materialOpKindName(op.kind), kMaterialRegisters - 1);
            }
            if (op.kind == MaterialOpKind::Field && op.field.empty()) {
                return fail("material '{}': {}op {} (field) needs a field name", name, where, i);
            }
            if ((op.kind == MaterialOpKind::TextureTriplanar || op.kind == MaterialOpKind::TextureTriplanarNormal) &&
                textureNamed(op.texture) == nullptr) {
                return fail("material '{}': {}op {} ({}) names texture '{}', which is not in its 'textures'", name,
                            where, i, materialOpKindName(op.kind), op.texture);
            }
        }
        return Result<void>{};
    };
    if (auto ok = checkOps(ops, ""); !ok) {
        return ok;
    }
    // The shader samples every distinct field once before the interpreter loop, into a fixed file
    // of kMaxMaterialFields (ADR-050), so this is a hard limit rather than a performance hint.
    std::vector<std::string> fieldNames;
    const auto collectFields = [&fieldNames](const std::vector<MaterialOp>& list) {
        for (const MaterialOp& op : list) {
            if (op.enabled && op.kind == MaterialOpKind::Field &&
                std::find(fieldNames.begin(), fieldNames.end(), op.field) == fieldNames.end()) {
                fieldNames.push_back(op.field);
            }
        }
    };
    collectFields(ops);
    for (const MaterialLayer& layer : layers) {
        if (layer.enabled) {
            collectFields(layer.ops);
        }
    }
    if (fieldNames.size() > static_cast<std::size_t>(kMaxMaterialFields)) {
        return fail("material '{}': at most {} distinct fields across the base and its layers (got {})", name,
                    kMaxMaterialFields, fieldNames.size());
    }
    // ADR-1642: texture ops are sampled before the loop into a fixed set of slots, like fields.
    int textureOps = 0;
    const auto countTextureOps = [&textureOps](const std::vector<MaterialOp>& list) {
        for (const MaterialOp& op : list) {
            if (op.enabled &&
                (op.kind == MaterialOpKind::TextureTriplanar || op.kind == MaterialOpKind::TextureTriplanarNormal)) {
                ++textureOps;
            }
        }
    };
    countTextureOps(ops);
    for (const MaterialLayer& layer : layers) {
        if (layer.enabled) {
            countTextureOps(layer.ops);
        }
    }
    if (textureOps > kMaxMaterialTextureOps) {
        return fail("material '{}': at most {} texture ops across the base and its layers (got {})", name,
                    kMaxMaterialTextureOps, textureOps);
    }
    if (textures.size() > static_cast<std::size_t>(kMaxMaterialTextures)) {
        return fail("material '{}': at most {} textures (got {})", name, kMaxMaterialTextures, textures.size());
    }
    if (relief.active()) { // ADR-3150: the relief names base colour texture ops
        const auto colourOp = [this](int i) {
            return i >= 0 && static_cast<std::size_t>(i) < ops.size() && ops[static_cast<std::size_t>(i)].enabled &&
                   ops[static_cast<std::size_t>(i)].kind == MaterialOpKind::TextureTriplanar;
        };
        if ((relief.groundOp >= 0 && !colourOp(relief.groundOp)) || (relief.rockOp >= 0 && !colourOp(relief.rockOp))) {
            return fail("material '{}': its relief must name base texture ops (textureTriplanar)", name);
        }
        if (!(relief.groundDepth >= 0.0f && relief.rockDepth >= 0.0f && relief.softness > 0.0f && relief.cover >= 0.0f &&
              relief.cover <= 1.0f)) {
            return fail("material '{}': its relief's depths, cover or softness are out of range", name);
        }
    }
    for (std::size_t i = 0; i < textures.size(); ++i) {
        if (textures[i].name.empty() || textures[i].path.empty()) {
            return fail("material '{}': texture {} needs a 'name' and a 'path'", name, i);
        }
        for (std::size_t k = 0; k < i; ++k) {
            if (textures[k].name == textures[i].name) {
                return fail("material '{}': two textures are named '{}'", name, textures[i].name);
            }
        }
    }
    if (!outputRegisterOk(baseColorRegister) || !outputRegisterOk(metallicRegister) ||
        !outputRegisterOk(roughnessRegister) || !outputRegisterOk(emissionRegister) ||
        !outputRegisterOk(opacityRegister) || !outputRegisterOk(normalRegister) ||
        !outputRegisterOk(occlusionRegister) || !outputRegisterOk(heightRegister)) {
        return fail("material '{}': output registers must be in -1..{}", name, kMaterialRegisters - 1);
    }
    for (std::size_t li = 0; li < layers.size(); ++li) {
        const MaterialLayer& layer = layers[li];
        if (auto ok = checkOps(layer.ops, "layer "); !ok) {
            return ok;
        }
        if (!outputRegisterOk(layer.maskRegister) || !outputRegisterOk(layer.heightRegister) ||
            !outputRegisterOk(layer.baseColorRegister) || !outputRegisterOk(layer.metallicRegister) ||
            !outputRegisterOk(layer.roughnessRegister) || !outputRegisterOk(layer.emissionRegister) ||
            !outputRegisterOk(layer.normalRegister) || !outputRegisterOk(layer.occlusionRegister)) {
            return fail("material '{}': layer {} registers must be in -1..{}", name, li, kMaterialRegisters - 1);
        }
    }
    return {};
}

std::uint64_t MaterialProgram::structuralHash() const {
    StructHash h;
    const auto hashOps = [&h](const std::vector<MaterialOp>& list) {
        h.u32(static_cast<std::uint32_t>(list.size()));
        for (const MaterialOp& op : list) {
            h.u32(static_cast<std::uint32_t>(op.kind));
            h.boolean(op.enabled);
            h.i32(op.dst);
            h.i32(op.srcA);
            h.i32(op.srcB);
            h.i32(op.srcC);
            h.f32(op.value);
            h.v4(op.constant);
            h.v4(op.constant2);
            h.v4(op.constant3);
            h.v4(op.constant4);
            h.u32(op.seed);
            h.u32(static_cast<std::uint32_t>(op.input));
            h.str(op.field);
            if (!op.texture.empty()) { // ADR-1642: hashed only when named, so every older program keeps its hash
                h.str(op.texture);
            }
        }
    };
    h.str(name);
    hashOps(ops);
    h.i32(baseColorRegister);
    h.i32(metallicRegister);
    h.i32(roughnessRegister);
    h.i32(emissionRegister);
    h.f32(emissionIntensity);
    h.i32(opacityRegister);
    // ADR-036 members hash after the ADR-030 ones, so the hash of a program that uses none of them
    // still changes only when the program does.
    h.i32(normalRegister);
    h.i32(occlusionRegister);
    h.i32(heightRegister);
    // Hashed only when set, so a program without a gate keeps the hash it always had.
    if (gate.active()) {
        h.i32(gate.lane);
        h.f32(gate.below);
        h.f32(gate.near);
        h.f32(gate.far);
    }
    h.u32(static_cast<std::uint32_t>(layers.size()));
    for (const MaterialLayer& layer : layers) {
        h.str(layer.name);
        h.boolean(layer.enabled);
        hashOps(layer.ops);
        h.i32(layer.maskRegister);
        h.i32(layer.heightRegister);
        h.f32(layer.blendRange);
        h.i32(layer.baseColorRegister);
        h.i32(layer.metallicRegister);
        h.i32(layer.roughnessRegister);
        h.i32(layer.emissionRegister);
        h.f32(layer.emissionIntensity);
        h.i32(layer.normalRegister);
        h.i32(layer.occlusionRegister);
    }
    if (!textures.empty()) { // ADR-1642
        h.u32(static_cast<std::uint32_t>(textures.size()));
        for (const MaterialTexture& t : textures) {
            h.str(t.name);
            h.str(t.path);
            h.boolean(t.srgb);
            if (!t.alphaPath.empty()) { // ADR-3150: hashed only when set, so every other program hashes as before
                h.str(t.alphaPath);
            }
        }
    }
    if (relief.active()) { // ADR-3150
        h.i32(relief.groundOp);
        h.i32(relief.rockOp);
        h.boolean(relief.rock);
        h.f32(relief.groundDepth);
        h.f32(relief.rockDepth);
        h.f32(relief.slope.x);
        h.f32(relief.slope.y);
        h.f32(relief.cover);
        h.f32(relief.softness);
    }
    return h.value();
}

const MaterialTexture* MaterialProgram::textureNamed(std::string_view textureName) const {
    for (const MaterialTexture& t : textures) {
        if (t.name == textureName) {
            return &t;
        }
    }
    return nullptr;
}

std::string materialTextureKey(const MaterialTexture& texture) {
    std::string key = texture.resolvedPath.lexically_normal().string() + (texture.srgb ? "|srgb" : "|linear");
    if (!texture.alphaPath.empty()) { // ADR-3150: the same colour image with another alpha is another image
        key += "|alpha=" + texture.resolvedAlphaPath.lexically_normal().string();
    }
    return key;
}

void resolveMaterialTexturePaths(std::vector<MaterialTexture>& list, const std::filesystem::path& base) {
    for (MaterialTexture& t : list) {
        if (t.resolvedAlphaPath.empty() && !t.alphaPath.empty()) { // ADR-3150
            const std::filesystem::path authored = t.alphaPath;
            t.resolvedAlphaPath = (authored.is_relative() && !base.empty() ? base / authored : authored).lexically_normal();
        }
        if (!t.resolvedPath.empty() || t.path.empty()) {
            continue;
        }
        const std::filesystem::path authored = t.path;
        t.resolvedPath = (authored.is_relative() && !base.empty() ? base / authored : authored).lexically_normal();
    }
}

json MaterialProgram::toJson() const {
    json j = json::object();
    j["name"] = name;
    json arr = json::array();
    for (const MaterialOp& op : ops) {
        arr.push_back(opToJson(op));
    }
    j["ops"] = std::move(arr);
    j["baseColor"] = baseColorRegister;
    j["metallic"] = metallicRegister;
    j["roughness"] = roughnessRegister;
    j["emission"] = emissionRegister;
    j["emissionIntensity"] = emissionIntensity;
    j["opacity"] = opacityRegister;
    // ADR-036 members are written only when they are used, so a pre-layer program round-trips to
    // exactly the JSON it had before.
    if (normalRegister != -1) {
        j["normal"] = normalRegister;
    }
    if (occlusionRegister != -1) {
        j["occlusion"] = occlusionRegister;
    }
    if (heightRegister != -1) {
        j["height"] = heightRegister;
    }
    if (!layers.empty()) {
        json layerArray = json::array();
        for (const MaterialLayer& layer : layers) {
            layerArray.push_back(layerToJson(layer));
        }
        j["layers"] = std::move(layerArray);
    }
    if (!textures.empty()) { // ADR-1642: written only when used, so every older program round-trips unchanged
        json arr = json::array();
        for (const MaterialTexture& t : textures) {
            arr.push_back(json{{"name", t.name}, {"path", t.path}, {"colorSpace", t.srgb ? "srgb" : "linear"}});
        }
        j["textures"] = std::move(arr);
    }
    if (gate.active()) {
        json g = json::object();
        if (gate.lane >= 0) {
            g["lane"] = gate.lane;
            g["below"] = gate.below;
        }
        if (gate.near > 0.0f) {
            g["near"] = gate.near;
        }
        if (gate.far > 0.0f) {
            g["far"] = gate.far;
        }
        j["gate"] = std::move(g);
    }
    return j;
}

Result<MaterialProgram> MaterialProgram::fromJson(const json& j) {
    if (!j.is_object()) {
        return fail("material program must be an object");
    }
    MaterialProgram p;
    AVGEN_MAT_READ(p.name, "name", readString);
    if (j.contains("ops")) {
        const json& arr = j.at("ops");
        if (!arr.is_array()) {
            return fail("'ops' must be an array");
        }
        for (std::size_t i = 0; i < arr.size(); ++i) {
            auto op = opFromJson(arr.at(i), i);
            if (!op) {
                return std::unexpected(op.error());
            }
            p.ops.push_back(std::move(*op));
        }
    }
    if (j.contains("layers")) {
        const json& arr = j.at("layers");
        if (!arr.is_array()) {
            return fail("'layers' must be an array");
        }
        for (std::size_t i = 0; i < arr.size(); ++i) {
            auto layer = layerFromJson(arr.at(i), i);
            if (!layer) {
                return std::unexpected(layer.error());
            }
            p.layers.push_back(std::move(*layer));
        }
    }
    if (j.contains("textures")) { // ADR-1642
        const json& arr = j.at("textures");
        if (!arr.is_array()) {
            return fail("'textures' must be an array of {\"name\", \"path\", \"colorSpace\"}");
        }
        for (std::size_t i = 0; i < arr.size(); ++i) {
            const json& t = arr.at(i);
            if (!t.is_object()) {
                return fail("texture {} must be an object", i);
            }
            for (auto it = t.begin(); it != t.end(); ++it) {
                if (it.key() != "name" && it.key() != "path" && it.key() != "colorSpace") {
                    return fail("texture {} has no key '{}' (name, path, colorSpace)", i, it.key());
                }
            }
            MaterialTexture tex;
            auto texName = readString(t, "name", "");
            auto texPath = readString(t, "path", "");
            auto space = readString(t, "colorSpace", "srgb");
            if (!texName || !texPath || !space) {
                return fail("texture {}: 'name', 'path' and 'colorSpace' must be strings", i);
            }
            tex.name = *texName;
            tex.path = *texPath;
            if (*space != "srgb" && *space != "linear") {
                return fail("texture '{}': colorSpace must be \"srgb\" (colour) or \"linear\" (normal, roughness, "
                            "masks), not '{}'",
                            tex.name, *space);
            }
            tex.srgb = *space == "srgb";
            p.textures.push_back(std::move(tex));
        }
    }
    AVGEN_MAT_READ(p.baseColorRegister, "baseColor", readInt);
    AVGEN_MAT_READ(p.metallicRegister, "metallic", readInt);
    AVGEN_MAT_READ(p.roughnessRegister, "roughness", readInt);
    AVGEN_MAT_READ(p.emissionRegister, "emission", readInt);
    AVGEN_MAT_READ(p.emissionIntensity, "emissionIntensity", readFloat);
    AVGEN_MAT_READ(p.opacityRegister, "opacity", readInt);
    AVGEN_MAT_READ(p.normalRegister, "normal", readInt);
    AVGEN_MAT_READ(p.occlusionRegister, "occlusion", readInt);
    AVGEN_MAT_READ(p.heightRegister, "height", readInt);
    if (j.contains("gate")) {
        const json& g = j.at("gate");
        if (!g.is_object()) {
            return fail("'gate' must be an object: 'lane' (0..3) and 'below', and/or 'near' and 'far' metres");
        }
        auto lane = readInt(g, "lane", -1);
        auto below = readFloat(g, "below", 1.0f);
        auto nearM = readFloat(g, "near", 0.0f);
        auto farM = readFloat(g, "far", 0.0f);
        if (!lane || !below || !nearM || !farM) {
            return fail("'gate' members must be numbers");
        }
        if (g.contains("lane") && (*lane < 0 || *lane > 3)) {
            return fail("'gate' lane {} is not an instanceRandom component (0..3)", *lane);
        }
        p.gate.lane = *lane;
        p.gate.below = *below;
        p.gate.near = *nearM;
        p.gate.far = *farM;
    }
    if (auto ok = p.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    return p;
}

#undef AVGEN_MAT_READ

Result<MaterialProgram> MaterialProgram::loadFile(const std::filesystem::path& path) {
    if (auto may = fence::admit(path); !may) { // ADR-3500
        return std::unexpected(may.error());
    }
    std::ifstream in(path);
    if (!in) {
        return fail("cannot read material file '{}'", path.string());
    }
    json parsed;
    try {
        in >> parsed;
    } catch (const json::exception& e) {
        return fail("material file '{}': {}", path.string(), e.what());
    }
    auto program = fromJson(parsed);
    if (!program) {
        return fail("material file '{}': {}", path.string(), program.error().message);
    }
    resolveMaterialTexturePaths(program->textures, path.parent_path()); // ADR-1642: beside the file
    if (!parsed.is_object() || !parsed.contains("name")) {
        // A file that does not name itself is named by its path, minus the ".material" the library
        // files carry, rather than taking fromJson's generic default and colliding with the next one.
        std::string stem = path.stem().string();
        if (const auto dot = stem.rfind(".material"); dot != std::string::npos && dot + 9 == stem.size()) {
            stem.erase(dot);
        }
        if (!stem.empty()) {
            program->name = std::move(stem);
        }
    }
    return program;
}

// ---- evaluation ----------------------------------------------------------------------------------

MaterialResult evaluateMaterialProgram(const MaterialProgram& program, const MaterialContext& ctx,
                                       const MaterialResult& base) {
    MaterialResult result = base;
    result.registers = {};
    if (!program.gate.admits(ctx.instanceRandom, ctx.depth)) {
        return result; // the program-less surface: nothing below runs
    }
    MaterialContext local = ctx;
    int budget = kMaxMaterialOps;
    runOps(program.ops, local, result.registers, budget, program);

    const auto reg = [&result](int r) { return result.registers[static_cast<std::size_t>(r)]; };
    if (registerInRange(program.baseColorRegister)) {
        result.baseColor = glm::max(glm::vec3(reg(program.baseColorRegister)), glm::vec3(0.0f));
    }
    if (registerInRange(program.metallicRegister)) {
        result.metallic = saturate1(reg(program.metallicRegister).x);
    }
    if (registerInRange(program.roughnessRegister)) {
        result.roughness = saturate1(reg(program.roughnessRegister).x);
    }
    if (registerInRange(program.emissionRegister)) {
        result.emission = glm::vec3(reg(program.emissionRegister)) * program.emissionIntensity;
    }
    if (registerInRange(program.opacityRegister)) {
        result.opacity = saturate1(reg(program.opacityRegister).x);
    }
    if (registerInRange(program.normalRegister)) {
        result.normal = safeNormalize(glm::vec3(reg(program.normalRegister)), glm::vec3(0.0f, 0.0f, 1.0f));
    }
    if (registerInRange(program.occlusionRegister)) {
        result.occlusion = saturate1(reg(program.occlusionRegister).x);
    }
    if (registerInRange(program.heightRegister)) {
        result.height = reg(program.heightRegister).x;
    }

    // ---- layers (ADR-036): height-aware compositing over the running result ----
    int layerCount = 0;
    for (const MaterialLayer& layer : program.layers) {
        if (!layer.enabled || layerCount >= kMaxMaterialLayers) {
            continue;
        }
        ++layerCount;
        local.height = result.height;
        runOps(layer.ops, local, result.registers, budget, program);
        const float mask = registerInRange(layer.maskRegister) ? saturate1(reg(layer.maskRegister).x) : 1.0f;
        const float layerHeight = registerInRange(layer.heightRegister) ? reg(layer.heightRegister).x : 0.0f;
        const float t = heightBlendWeight(result.height, layerHeight, mask, layer.blendRange);
        if (registerInRange(layer.baseColorRegister)) {
            const glm::vec3 value = glm::max(glm::vec3(reg(layer.baseColorRegister)), glm::vec3(0.0f));
            result.baseColor = result.baseColor * (1.0f - t) + value * t;
        }
        if (registerInRange(layer.metallicRegister)) {
            result.metallic = result.metallic * (1.0f - t) + saturate1(reg(layer.metallicRegister).x) * t;
        }
        if (registerInRange(layer.roughnessRegister)) {
            result.roughness = result.roughness * (1.0f - t) + saturate1(reg(layer.roughnessRegister).x) * t;
        }
        if (registerInRange(layer.emissionRegister)) {
            const glm::vec3 value = glm::vec3(reg(layer.emissionRegister)) * layer.emissionIntensity;
            result.emission = result.emission * (1.0f - t) + value * t;
        }
        if (registerInRange(layer.normalRegister)) {
            const glm::vec3 value = safeNormalize(glm::vec3(reg(layer.normalRegister)), glm::vec3(0.0f, 0.0f, 1.0f));
            result.normal = safeNormalize(result.normal * (1.0f - t) + value * t, glm::vec3(0.0f, 0.0f, 1.0f));
        }
        if (registerInRange(layer.occlusionRegister)) {
            result.occlusion = result.occlusion * (1.0f - t) + saturate1(reg(layer.occlusionRegister).x) * t;
        }
        result.height = result.height * (1.0f - t) + layerHeight * t;
    }
    return result;
}

// ---- GPU packing ---------------------------------------------------------------------------------

MaterialProgramGpu packMaterialProgramWithSlots(const MaterialProgram& program,
                                                const std::vector<std::pair<std::string, int>>& slots,
                                                const MaterialTextureLayerFn& textureLayerOf) {
    MaterialProgramGpu gpu{};
    gpu.fieldSlots = glm::ivec4(-1);
    gpu.textureOps = glm::ivec4(-1); // ADR-1642
    int textureOps = 0;
    std::vector<std::string> fieldNames; // distinct field names, in order of first use
    gpu.outputs = glm::ivec4(program.baseColorRegister, program.metallicRegister, program.roughnessRegister,
                             program.emissionRegister);
    gpu.emissionIntensityPad = glm::vec4(program.emissionIntensity, 0.0f, 0.0f, 0.0f);
    int count = 0;
    std::vector<int> basePacked(program.ops.size(), -1); // ADR-3150: a base op's packed index (-1 = not packed)
    const auto packOps = [&](const std::vector<MaterialOp>& list) {
        for (const MaterialOp& op : list) {
            if (!op.enabled || count >= kMaxMaterialOps) {
                continue;
            }
            if (&list == &program.ops) {
                basePacked[static_cast<std::size_t>(&op - list.data())] = count;
            }
            MaterialOpGpu& g = gpu.ops[static_cast<std::size_t>(count)];
            g.kind = static_cast<std::uint32_t>(op.kind);
            g.input = static_cast<std::uint32_t>(op.input);
            g.seed = op.seed;
            g.fieldSlot = -1;
            g.fieldOrdinal = -1;
            if (op.kind == MaterialOpKind::Field) {
                const auto it = std::find_if(slots.begin(), slots.end(),
                                             [&op](const auto& slot) { return slot.first == op.field; });
                if (it != slots.end()) {
                    g.fieldSlot = it->second;
                }
                // Ops naming the same field share an ordinal, so the shader's pre-pass samples each
                // distinct field once. Beyond kMaxMaterialFields the ordinal stays -1 and the op
                // reads zero, which is what an unresolved field already does; validate() rejects
                // such a program, exactly as it does one with more than kMaxMaterialOps ops.
                const auto known = std::find(fieldNames.begin(), fieldNames.end(), op.field);
                if (known != fieldNames.end()) {
                    g.fieldOrdinal = static_cast<std::int32_t>(known - fieldNames.begin());
                } else if (fieldNames.size() < static_cast<std::size_t>(kMaxMaterialFields)) {
                    g.fieldOrdinal = static_cast<std::int32_t>(fieldNames.size());
                    gpu.fieldSlots[static_cast<int>(fieldNames.size())] = g.fieldSlot;
                    fieldNames.push_back(op.field);
                }
            }
            if ((op.kind == MaterialOpKind::TextureTriplanar || op.kind == MaterialOpKind::TextureTriplanarNormal) &&
                textureOps < kMaxMaterialTextureOps) {
                // ADR-1642: its layer and array, and the slot the pre-pass samples it into. Unloaded (layer -1), the
                // shader answers colour 1 / a flat normal, as the CPU reference does.
                const MaterialTexture* texture = program.textureNamed(op.texture);
                g.fieldSlot = texture != nullptr && textureLayerOf ? textureLayerOf(*texture) : -1;
                g.input = texture != nullptr && !texture->srgb ? 1u : 0u;
                g.fieldOrdinal = kMaxMaterialFields + textureOps;
                gpu.textureOps[textureOps] = count;
                ++textureOps;
            }
            g.registers = glm::ivec4(op.dst, op.srcA, op.srcB, op.srcC);
            g.value = op.value;
            g.constant = op.constant;
            g.constant2 = op.constant2;
            g.constant3 = op.constant3;
            g.constant4 = op.constant4;
            if (op.kind == MaterialOpKind::OklabRamp) {
                // ADR-1470: the stops go to the GPU already in OKLab (they are constants per frame), so a fragment
                // mixes two Lab colours and converts once instead of taking six cube roots.
                for (glm::vec4* c : {&g.constant, &g.constant2, &g.constant3, &g.constant4}) {
                    *c = glm::vec4(color::rgbToOklab(glm::max(glm::vec3(*c), glm::vec3(0.0f))), c->w);
                }
            }
            ++count;
        }
    };
    packOps(program.ops);
    const int baseCount = count;
    int layerCount = 0;
    for (const MaterialLayer& layer : program.layers) {
        if (!layer.enabled || layerCount >= kMaxMaterialLayers) {
            continue;
        }
        const int first = count;
        packOps(layer.ops);
        MaterialLayerGpu& g = gpu.layers[static_cast<std::size_t>(layerCount)];
        g.outputs = glm::ivec4(layer.baseColorRegister, layer.metallicRegister, layer.roughnessRegister,
                               layer.emissionRegister);
        g.aux = glm::ivec4(layer.normalRegister, layer.occlusionRegister, layer.maskRegister, layer.heightRegister);
        g.range = glm::ivec4(first, count - first, 0, 0);
        g.params = glm::vec4(layer.emissionIntensity, layer.blendRange, 0.0f, 0.0f);
        ++layerCount;
    }
    // The gate rides in the lanes the header had spare, all zero for a program without one -- which
    // is what every program packed before it wrote there: opacityCountPad.w = lane + 1 (0 = no
    // instance test), emissionIntensityPad = (intensity, below, near, far).
    gpu.opacityCountPad = glm::ivec4(program.opacityRegister, baseCount, layerCount,
                                     program.gate.lane >= 0 ? program.gate.lane + 1 : 0);
    gpu.emissionIntensityPad.y = program.gate.lane >= 0 ? program.gate.below : 0.0f;
    gpu.emissionIntensityPad.z = program.gate.near;
    gpu.emissionIntensityPad.w = program.gate.far;
    gpu.aux = glm::ivec4(program.normalRegister, program.occlusionRegister, program.heightRegister, count);
    // ADR-904: whether the program's emission replaces the material's, and whether it already carries
    // the instance's variation -- the two facts `shadeSurface` needs to apply that variation once.
    gpu.flags = glm::ivec4((program.writesEmission() ? kMaterialWritesEmission : 0) |
                               (program.emissionReadsInstance() ? kMaterialEmissionReadsInstance : 0),
                           0, 0, 0);
    // ADR-3150: the relief, by packed op index. An op that was not packed (disabled, past the budget) reads flat.
    gpu.relief = glm::ivec4(-1, -1, 0, 0);
    const MaterialRelief& relief = program.relief;
    const auto packedOf = [&](int op) {
        return op >= 0 && static_cast<std::size_t>(op) < basePacked.size() ? basePacked[static_cast<std::size_t>(op)] : -1;
    };
    if (relief.active()) {
        const int ground = packedOf(relief.groundOp);
        const int rock = packedOf(relief.rockOp);
        if (ground >= 0 || rock >= 0) {
            gpu.relief = glm::ivec4(ground, rock, relief.rock ? 1 : 0, 1);
            gpu.reliefDepth = glm::vec4(ground >= 0 ? relief.groundDepth : 0.0f, rock >= 0 ? relief.rockDepth : 0.0f,
                                        relief.cover, relief.softness);
            gpu.reliefSlope = glm::vec4(relief.slope, 0.0f, 0.0f);
        }
    }
    return gpu;
}

} // namespace avgen::scene
