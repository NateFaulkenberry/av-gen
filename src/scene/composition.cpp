#include "api/open_for_write.hpp"
#include "scene/composition.hpp"
#include "scene/water_sheet.hpp"

#include "scene/ecology_lights.hpp"
#include "scene/follow_reference.hpp"

#include "params/run_writes.hpp"
#include "params/timeline.hpp"

#include "core/color.hpp"
#include "core/file_fence.hpp"

#include "core/json_keys.hpp"
#include "core/log.hpp"
#include "core/noise.hpp"
#include "core/phase_profiler.hpp"
#include "core/phase2_probe.hpp" // diagnostic: the sightline counters (QA pass W1)
#include "assets/asset_library.hpp"
#include "assets/image.hpp"
#include "assets/mesh_lod.hpp"
#include "entity/gait.hpp"
#include "entity/obstacles.hpp"
#include "contact/feet.hpp"
#include "scene/camera.hpp"
#include "scene/first_step.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/asset_parts.hpp"
#include "scene/material_optics.hpp"
#include "scene/mesh_metrics.hpp"
#include "scene/particle_io.hpp"
#include "scene/scatter_anchors.hpp"
#include "scene/sky.hpp"
#include "scene/tile_terrain.hpp"
#include "world/effects/effect_lights.hpp"
#include "world/effects/effect_stack.hpp"
#include "world/effects/effect_trigger.hpp"
#include "spatial/detail.hpp"

#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/quaternion.hpp>

#include <algorithm>
#include <bit>
#include <future>
#include <optional>
#include <array>
#include "world/camera_clearance.hpp"
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <cmath>
#include <numbers>
#include <fstream>
#include <limits>
#include <mutex>
#include <map>
#include <string_view>
#include <unordered_map>
#include <nlohmann/json.hpp>
#include <span>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace avgen::scene {

// Every key `Composition::fromJsonImpl` reads, in the three objects a scene file is mostly made of.
// Kept beside the parser rather than derived from it because there is no way to derive it: the
// parser reads a key wherever it happens to need it, and a list that is generated from the code is
// a list that agrees with the code about a typo. Adding a key to the parser and not to this list
// costs one spurious warning; the reverse costs what ADR-278 is about.
constexpr std::string_view kSceneKeys[] = {
    "format",     "version",        "name",           "camera",        "cameraDirection",
    "lightRig",   "lights",         "navBodyRadius",  "navCellSize",   "navWadeDepth",
    "wind",       "post",           "environment",    "composition",   "heroes",
    "effects", "entityProfiles", "entities", "fields",
    "staging",    "graph",          "grids",          "materialPrograms", "nodes",
    "worldEvents", "ecosystem", "astral", "clouds", "attractorWorld", "flight", "meshWire", "corruption", "lunarWorld", "portal", "portals", "looks", "crowd", "contacts"};
constexpr std::string_view kEnvironmentKeys[] = {
    "map", "lightRig", "intensity", "stylized", "rotation", "skyIntensity",
    "dayNight",
    "skyBloom", "skyTint", "ecologyLight", "ecologyLightRange", "ecologyGlowCell", "ecologyPoolReach",
    "ecologyPoolFaintest", "skybox",
    "proceduralSkyBackground",
    "lightFromEnvironment", "fallbackAmbient", "fogColor", "fogSky", "fogSkyDistance", "fogSkyBeyond", "background", "fogHeightAmount", "styledSkyAmbient",
    "styledGroundAmbient", "styledAmbientFloor", "volumeDensity", "fogHeight", "fogHeightFalloff",
    "fogUpperDensity", "fogHeightCurve", "fogGroundFollow", "fogPooling", "fogSpectral", "waterSurface", "waterDownwelling", "horizonDensity",
    "volumeScattering", "volumeAbsorption", "volumeAnisotropy", "volumeLocalLights", "volumeNoise",
    "volumeNoiseScale", "volumeNoiseSpeed", "volumeEmission", "volumeMaxDistance",
    "shadowCascades", "shadowResolution", "shadowRange", "shadowCasterReach", "shadowSplitLambda", "aoFadeStart", "aoFadeEnd", "aoRadius", "horizonFill", "tileDynamics", "ambientOcclusion", "contactShadows", "depthPrepass", "glossyReflections", "volumeSteps", "volumeJitter", "volumeDensityField",
    "volumeShadowSteps", "volumeShadowStrength",
    "volumeColorField", "sky", "volumetricLight",
    "vortex", "bands"};
constexpr std::string_view kSkyKeys[] = {
    "enabled", "background", "useKeyLight", "zenithColor", "horizonColor", "groundColor",
    "sunColor", "sunDirection", "haze", "sunIntensity", "sunSize", "sunGlow", "intensity", "cirrus"};

// Every key a `"lights"` entry may carry. Named after the `PunctualLight` field it sets, except
// where `LightRig`'s file format already had a name for the same quantity -- `color`, `temperature`,
// `tint`, `intensity`, `castsShadow`, `contactShadow`, `shadowStrength`, `softness`, `volumetric` --
// which are spelled the rig's way. Two spellings for one quantity across two lighting formats is
// how `coneDegrees` happened, one format over.
constexpr std::string_view kAuthoredLightKeys[] = {
    "name",        "type",          "role",           "node",       "position",   "direction",
    "up",          "color",         "intensity",      "temperature", "tint",      "range",
    "innerCone",   "outerCone",     "width",          "height",     "radius",     "castsShadow",
    "contactShadow", "shadowStrength", "shadowBias",  "softness",   "volumetric", "diffuseOnly",
    "specularOnly", "enabled", "id", "flicker", "flickerRate", "volumetricShadow", "angularRadius"};

std::span<const std::string_view> sceneFileKeys() { return kSceneKeys; }
std::span<const std::string_view> sceneEnvironmentKeys() { return kEnvironmentKeys; }
std::span<const std::string_view> sceneSkyKeys() { return kSkyKeys; }
std::span<const std::string_view> sceneLightKeys() { return kAuthoredLightKeys; }

namespace {
// Ecology lights are rebuilt every frame and identified by name, because the rig removes its own
// lights by resizing from the back and the two sets must not be able to eat each other.
constexpr std::string_view kEcologyLightPrefix = "ecology.glow.";
// The clustered path takes 256 lights in total (kMaxSceneLights); leave room for the rig. ADR-703:
// and for LIGHTMOD's effect pool (a Glow's spill light), whose 16 slots are reserved here rather
// than fought over -- ecology takes everything that is left, so a second allocator asking for "the
// rest" would win or lose by where the camera stood. The pool is appended by the renderer after
// these, so authored + ecology + effect lights still total 224 at most.
constexpr std::size_t kMaxEcologyLights = 224 - world::kEffectLightBudget;
constexpr int kMaxTerrainLodIndex = world::kMaxTerrainLods - 1;
} // namespace

// A 64-bit digest of the scene's texture table: name, dimensions, format and every pixel.
//
// What it is for. `Scene::textureVersion` is the renderer's "re-upload everything" signal, and a
// flatten used to bump it unconditionally -- so every structural edit re-uploaded the whole table
// whether or not a single texel had changed. Measured on Glowmere: 528 uploads over 12 flattens for
// starring a hero and 704 over 16 for a brush edit, which is 44 a flatten in both, because the
// count is a property of *any* flatten and not of what the edit was. Neither of those edits touches
// a texture.
//
// Word-wise rather than the byte-at-a-time FNV-1a the rest of this file hashes structure with. The
// structure hashes run over a few hundred floats; this runs over megabytes of pixels, and a digest
// that costs more than the upload it is avoiding is not a saving. The metadata still goes in, so
// two different images that happen to share a pixel buffer length are not confused for each other.
//
// A 64-bit digest can in principle collide, and a collision here is a stale texture on the GPU. The
// alternative -- keeping the previous table alive and comparing it byte for byte -- doubles the
// resident texture memory of every flatten to remove a probability of about 2^-64 per edit, which
// is the wrong trade. tests/unit/test_composition.cpp changes one texel and requires the version to
// move, which is the arm that would fail if this were hashing nothing (ADR-182).
std::uint64_t textureTableDigest(const std::vector<TextureData>& textures) {
    std::uint64_t h = 0xcbf29ce484222325ULL;
    const auto mix = [&h](std::uint64_t v) {
        h ^= v;
        h *= 0x9e3779b97f4a7c15ULL;
        h = (h << 31) | (h >> 33);
    };
    mix(textures.size());
    for (const TextureData& texture : textures) {
        mix(texture.width);
        mix(texture.height);
        mix(static_cast<std::uint64_t>(texture.format));
        mix(texture.data.size());
        for (const char c : texture.name) {
            mix(static_cast<std::uint8_t>(c));
        }
        const std::size_t words = texture.data.size() / 8;
        const std::uint8_t* bytes = texture.data.data();
        // Eight lanes at once: one chain waits on its own multiply for every word.
        std::array<std::uint64_t, 8> lanes{};
        for (std::size_t l = 0; l < lanes.size(); ++l) {
            lanes[l] = h + l;
        }
        std::size_t i = 0;
        for (; i + lanes.size() <= words; i += lanes.size()) {
            std::array<std::uint64_t, 8> in; // NOLINT(cppcoreguidelines-pro-type-member-init): filled by the copy
            std::memcpy(in.data(), bytes + i * 8, sizeof(in));
            for (std::size_t l = 0; l < lanes.size(); ++l) {
                std::uint64_t v = (lanes[l] ^ in[l]) * 0x9e3779b97f4a7c15ULL;
                lanes[l] = (v << 31) | (v >> 33);
            }
        }
        for (const std::uint64_t lane : lanes) {
            mix(lane);
        }
        for (; i < words; ++i) {
            std::uint64_t word = 0;
            std::memcpy(&word, bytes + i * 8, 8);
            mix(word);
        }
        for (std::size_t i = words * 8; i < texture.data.size(); ++i) {
            mix(bytes[i]);
        }
    }
    return h;
}

namespace {

using nlohmann::json;

// ---- parameter descriptors --------------------------------------------------------------------

params::ParamDesc<float> floatDesc(std::string path, float def, float lo, float hi, float softLo,
                                   float softHi) {
    params::ParamDesc<float> d;
    d.path = std::move(path);
    d.defaultValue = def;
    d.hardMin = lo;
    d.hardMax = hi;
    d.softMin = softLo;
    d.softMax = softHi;
    return d;
}

params::ParamDesc<glm::vec3> vec3Desc(std::string path, glm::vec3 def, float lo, float hi, float softLo,
                                      float softHi) {
    params::ParamDesc<glm::vec3> d;
    d.path = std::move(path);
    d.defaultValue = def;
    d.hardMin = glm::vec3(lo);
    d.hardMax = glm::vec3(hi);
    d.softMin = glm::vec3(softLo);
    d.softMax = glm::vec3(softHi);
    return d;
}

params::ParamDesc<bool> boolDesc(std::string path, bool def) {
    params::ParamDesc<bool> d;
    d.path = std::move(path);
    d.defaultValue = def;
    d.hardMin = false;
    d.hardMax = true;
    return d;
}

// Node names and prefixes become parameter path segments; keep them free of separators.
glm::vec3 safeNormalize(const glm::vec3& v, const glm::vec3& fallback) {
    const float len2 = glm::dot(v, v);
    return len2 > 1e-12f ? v * (1.0f / std::sqrt(len2)) : fallback;
}

std::string sanitise(std::string name) {
    for (auto& c : name) {
        if (c == '/' || c == ' ' || c == '.') {
            c = '_';
        }
    }
    return name;
}

bool hasRouteTo(const params::Modulator& modulator, std::string_view target) {
    const auto& routes = modulator.routes();
    return std::any_of(routes.begin(), routes.end(),
                       [&](const params::ModRoute& r) { return r.target == target; });
}

// Every pointer in `ParticleParameters`, in declaration order.
//
// Its only caller unregisters, removing each parameter by its own `path()`, so this is correct by
// construction PROVIDED it visits everything -- and an omission is silent: the parameter simply
// outlives the node it belonged to. Seven did. `softness` (ADR-367) and `windInfluence`,
// `tumbleRate`, `leafAspect`, `twoSided`, `stretch`, `trailWidth` (ADR-370, ADR-040) were declared
// between `emissive` and `enabled`, and this walked from one straight to the other, so deleting a
// particle node left seven `particles/<name>/...` parameters registered against a node that no
// longer existed. Found by an invariant in `test_composition.cpp`, which had asserted a hard-coded
// count of 26 and so could only ever report the wrong total, never which ones.
//
// **Keep this in declaration order and add to it when the struct grows.**
template <typename F>
void forEachParticleParam(ParticleParameters& p, F&& f) {
    f(p.spawnRate);
    f(p.burst);
    f(p.lifetime);
    f(p.speed);
    f(p.spread);
    f(p.position);
    f(p.extent);
    f(p.gravity);
    f(p.drag);
    f(p.turbulence);
    f(p.turbulenceScale);
    f(p.turbulenceSpeed);
    f(p.attractorPosition);
    f(p.attractorStrength);
    f(p.orbit);
    for (auto*& fs : p.fieldStrength) {
        f(fs);
    }
    f(p.size);
    f(p.colorStart);
    f(p.colorEnd);
    f(p.emissive);
    f(p.softness);
    f(p.windInfluence);
    f(p.tumbleRate);
    f(p.leafAspect);
    f(p.twoSided);
    f(p.stretch);
    f(p.trailWidth);
    // ADR-520, in declaration order. See the paragraph above: an omission here is silent.
    f(p.collisionHeight);
    f(p.splashSize);
    f(p.sizeVariance);
    f(p.sizeSkew);
    f(p.dragSizeBias);
    f(p.pulseRate);
    f(p.pulseDepth);
    f(p.pulseSync);
    f(p.pulseSharpness);
    f(p.clusterRadius);
    f(p.pauseRate);
    f(p.pauseFraction);
    f(p.scatterStrength);
    f(p.scatterAnisotropy);
    f(p.enabled);
    // Registered only when the system has the block (latent, tendon, heat, shard, density, flake), or since ADR-3210
    // for every system (direction). They were missing here, so a deleted particle node left them behind.
    f(p.direction);
    f(p.latentCoherence);
    f(p.latentStrength);
    f(p.latentFlow);
    f(p.latentRelease);
    f(p.latentWidth);
    f(p.tendonSpeed);
    f(p.heatInject);
    f(p.heatSpeed);
    f(p.shardFraction);
    f(p.shardPixels);
    f(p.densityWeight);
    f(p.flakeTemper);
    f(p.flakeGlint);
    f(p.flakeTumble);
    f(p.flakeFree);
    f(p.flakeBound);
    f(p.flakeSparkle);
    f(p.flakeFuse);
}

// The guard that keeps the walk above whole: ParticleParameters is nothing but pointers (and the field-force array),
// so a pointer added to the struct and not to the walk changes this size and stops the build, here, at the line to edit.
static_assert(sizeof(ParticleParameters) == sizeof(void*) * (60 + kMaxFieldForces),
              "ParticleParameters gained or lost a parameter pointer: add it to forEachParticleParam (and to this count)");

// ---- transforms --------------------------------------------------------------------------------

bool uniformScale(const glm::vec3& s) {
    return std::abs(s.x - s.y) < 1e-6f && std::abs(s.x - s.z) < 1e-6f;
}

// outer * inner: applies `inner` first. Exact TRS composition when the outer scale is uniform,
// matrix decomposition otherwise.
Transform compose(const Transform& outer, const Transform& inner) {
    if (uniformScale(outer.scale)) {
        Transform t;
        t.position = outer.position + outer.rotation * (inner.position * outer.scale.x);
        t.rotation = outer.rotation * inner.rotation;
        t.scale = inner.scale * outer.scale.x;
        return t;
    }
    return Transform::fromMatrix(outer.matrix() * inner.matrix());
}

glm::vec3 transformPoint(const Transform& t, const glm::vec3& p) {
    return t.position + t.rotation * (p * t.scale);
}

glm::vec3 transformDirection(const Transform& t, const glm::vec3& d) {
    const glm::vec3 r = t.rotation * d;
    const float len = glm::length(r);
    return len > 1e-12f ? r / len : d;
}

// The scale factor a nested particle system inherits (its extents and sizes are lengths).
float lengthScale(const Transform& t) {
    return std::cbrt(std::abs(t.scale.x * t.scale.y * t.scale.z));
}

// The JSON primitives this file used to carry its own byte-identical copies of. They live in
// `spatial/detail.hpp`, which `composition_data.cpp` next door and `graph/detail.hpp` already
// share; the duplicate here was seventy lines that had to be kept in step with those by hand,
// and nothing checked that it was. The namespace is named for the module the helpers grew up in
// rather than for what it holds -- docs/reports/qa-2026-09-22.md records that as a naming problem
// deliberately left alone, because renaming it touches seven modules to no behavioural end.
using spatial::detail::readBool;
using spatial::detail::readFloat;
using spatial::detail::readInt;
using spatial::detail::readString;
using spatial::detail::vecToJson;

// `spatial::detail` spells the vector reader `readVecN`; this file was written against `readVec`
// at twenty-seven call sites, and renaming them would have buried the deduplication in churn.
template <glm::length_t N>
Result<glm::vec<N, float>> readVec(const json& j, const char* key, const glm::vec<N, float>& def) {
    return spatial::detail::readVecN<N>(j, key, def);
}


PunctualLight defaultKeyLight() {
    PunctualLight key;
    key.name = "key";
    key.direction = glm::normalize(glm::vec3(-0.4f, -1.0f, -0.35f));
    key.color = glm::vec3(1.0f, 0.97f, 0.92f);
    key.intensity = 3.0f;
    // ADR-034: the key casts. A world with no authored lighting still gets contact and form,
    // which is the single largest reason the old frames read as computer generated.
    key.castsShadow = true;
    key.softness = 1.0f;
    key.temperature = 5600.0f;
    return key;
}

// ---- authored lights (ADR-278) -----------------------------------------------------------------

// Angles are **degrees** here and radians in `PunctualLight`, deliberately: every other angle a
// person writes in this repository is in degrees -- a node's `rotation`, a rig's `azimuth`,
// `elevation` and `cone` -- and a format that is radians in one file and degrees in its sibling is
// a format somebody will get wrong exactly once, in the dark.
Result<Composition::AuthoredLight> authoredLightFromJson(const json& e, std::string_view where) {
    if (!e.is_object()) {
        return fail("light must be an object");
    }
    Composition::AuthoredLight out;
    PunctualLight& l = out.light;
    if (e.contains("id") && e["id"].is_string()) {
        out.id = e["id"].get<std::string>();
    }
    auto name = readString(e, "name", "");
    if (!name) {
        return std::unexpected(name.error());
    }
    if (name->empty()) {
        // Required rather than defaulted. A light's name is how it is reported when `packLight`
        // refuses it, how the `lights` overlay labels it, and half of any parameter path it ever
        // gets; a light nobody can name is a light nobody can find in a frame that has thirty.
        return fail("light: 'name' is required");
    }
    l.name = *name;
    auto node = readString(e, "node", "");
    if (!node) {
        return std::unexpected(node.error());
    }
    out.node = *node;
    auto type = readString(e, "type", lightTypeName(l.type));
    if (!type) {
        return std::unexpected(type.error());
    }
    if (auto parsed = lightTypeFromName(*type)) {
        l.type = *parsed;
    } else {
        return fail("light '{}': unknown type '{}'", l.name, *type);
    }
    auto role = readString(e, "role", lightRoleName(l.role));
    if (!role) {
        return std::unexpected(role.error());
    }
    if (auto parsed = lightRoleFromName(*role)) {
        l.role = *parsed;
    } else {
        return fail("light '{}': unknown role '{}'", l.name, *role);
    }
    float innerDegrees = glm::degrees(l.innerConeAngle);
    float outerDegrees = glm::degrees(l.outerConeAngle);
    float angularDegrees = glm::degrees(l.angularRadius); // ADR-2491
    struct FloatField {
        const char* key;
        float* target;
    };
    for (const FloatField f : {FloatField{"intensity", &l.intensity},
                               FloatField{"temperature", &l.temperature},
                               FloatField{"tint", &l.tint},
                               FloatField{"range", &l.range},
                               FloatField{"innerCone", &innerDegrees},
                               FloatField{"outerCone", &outerDegrees},
                               FloatField{"width", &l.width},
                               FloatField{"height", &l.height},
                               FloatField{"radius", &l.radius},
                               FloatField{"shadowStrength", &l.shadowStrength},
                               FloatField{"shadowBias", &l.shadowBias},
                               FloatField{"softness", &l.softness},
                               FloatField{"volumetric", &l.volumetricStrength},
                               FloatField{"flicker", &l.flicker},
                               FloatField{"flickerRate", &l.flickerRate},
                               FloatField{"angularRadius", &angularDegrees}}) {
        auto v = readFloat(e, f.key, *f.target);
        if (!v) {
            return fail("light '{}': {}", l.name, v.error().message);
        }
        *f.target = *v;
    }
    l.innerConeAngle = glm::radians(innerDegrees);
    l.outerConeAngle = glm::radians(outerDegrees);
    if (!(angularDegrees >= 0.0f) || !(angularDegrees <= 45.0f)) {
        return fail("light '{}': angularRadius must be between 0 and 45 degrees (got {})", l.name, angularDegrees);
    }
    l.angularRadius = glm::radians(angularDegrees);
    struct VecField {
        const char* key;
        glm::vec3* target;
    };
    for (const VecField v : {VecField{"position", &l.position}, VecField{"direction", &l.direction},
                             VecField{"up", &l.up}, VecField{"color", &l.color}}) {
        auto value = readVec<3>(e, v.key, *v.target);
        if (!value) {
            return fail("light '{}': {}", l.name, value.error().message);
        }
        *v.target = *value;
    }
    struct BoolField {
        const char* key;
        bool* target;
    };
    for (const BoolField b : {BoolField{"castsShadow", &l.castsShadow},
                              BoolField{"contactShadow", &l.contactShadow},
                              BoolField{"diffuseOnly", &l.diffuseOnly},
                              BoolField{"specularOnly", &l.specularOnly},
                              BoolField{"enabled", &l.enabled},
                              BoolField{"volumetricShadow", &l.volumetricShadow}}) { // ADR-2214
        auto value = readBool(e, b.key, *b.target);
        if (!value) {
            return fail("light '{}': {}", l.name, value.error().message);
        }
        *b.target = *value;
    }

    // ADR-272 §2 one level up. `packLight` drops a light whose position, colour, intensity or range
    // is not finite and uploads it black, on purpose -- but a light that is black because its file
    // has a typo in it is a light somebody will look for in the renderer. Refused here, with the
    // file, the light and the value in the message.
    const auto finite3 = [](const glm::vec3& v) {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    };
    if (!finite3(l.position) || !finite3(l.direction) || !finite3(l.color) ||
        !std::isfinite(l.intensity) || !std::isfinite(l.range)) {
        return fail("light '{}': position, direction, colour, intensity and range must be finite", l.name);
    }
    if (l.intensity < 0.0f) {
        return fail("light '{}': intensity {} is negative", l.name, l.intensity);
    }
    const bool aimed = l.type == PunctualLight::Type::Directional || l.type == PunctualLight::Type::Spot;
    if (aimed && glm::length(l.direction) < 1e-6f) {
        return fail("light '{}': a {} light needs a non-zero 'direction'", l.name, lightTypeName(l.type));
    }
    if (glm::length(l.direction) > 1e-6f) {
        // The struct's comment says "normalised by users" and every producer in the engine obliges.
        // A file is a user who cannot be asked, so it is obliged here rather than trusted: the two
        // fixtures' [-0.35, -0.72, -0.6] is 1.00045 long, which is the shader's falloff off by a
        // factor nobody would ever find by looking.
        l.direction = glm::normalize(l.direction);
    }
    json_keys::warnUnknownKeys(e, kAuthoredLightKeys,
                               std::string(where) + ": light '" + l.name + "'");
    return out;
}

json authoredLightToJson(const Composition::AuthoredLight& a, bool everyField = false) {
    // `name` and `type` always, because they are the light's identity and a file that has to be
    // read by a person should say what kind of light it is even when it is the default kind.
    // Everything else only when it is not the default, so a scene round-trips to what it authored
    // rather than to a 26-key dump of a struct.
    const PunctualLight def;
    const PunctualLight& l = a.light;
    json e = json::object();
    e["name"] = l.name;
    e["type"] = lightTypeName(l.type);
    // Only when it has stopped matching the name -- i.e. only after a rename. A scene nobody has
    // renamed therefore stays byte-identical, and the key shows up exactly when it is the only
    // thing keeping the parameter paths pointing at this light.
    if (!a.id.empty() && a.id != sanitise(l.name)) {
        e["id"] = a.id;
    }
    if (!a.node.empty()) {
        e["node"] = a.node;
    }
    if (everyField || l.role != def.role) e["role"] = lightRoleName(l.role);
    if (everyField || l.position != def.position) e["position"] = vecToJson(l.position);
    if (everyField || l.direction != def.direction) e["direction"] = vecToJson(l.direction);
    if (everyField || l.up != def.up) e["up"] = vecToJson(l.up);
    if (everyField || l.color != def.color) e["color"] = vecToJson(l.color);
    if (everyField || l.intensity != def.intensity) e["intensity"] = l.intensity;
    if (everyField || l.temperature != def.temperature) e["temperature"] = l.temperature;
    if (everyField || l.tint != def.tint) e["tint"] = l.tint;
    if (everyField || l.range != def.range) e["range"] = l.range;
    if (everyField || l.innerConeAngle != def.innerConeAngle) e["innerCone"] = glm::degrees(l.innerConeAngle);
    if (everyField || l.outerConeAngle != def.outerConeAngle) e["outerCone"] = glm::degrees(l.outerConeAngle);
    if (everyField || l.width != def.width) e["width"] = l.width;
    if (everyField || l.height != def.height) e["height"] = l.height;
    if (everyField || l.radius != def.radius) e["radius"] = l.radius;
    if (everyField || l.castsShadow != def.castsShadow) e["castsShadow"] = l.castsShadow;
    if (everyField || l.contactShadow != def.contactShadow) e["contactShadow"] = l.contactShadow;
    if (everyField || l.shadowStrength != def.shadowStrength) e["shadowStrength"] = l.shadowStrength;
    if (everyField || l.shadowBias != def.shadowBias) e["shadowBias"] = l.shadowBias;
    if (everyField || l.softness != def.softness) e["softness"] = l.softness;
    if (everyField || l.volumetricStrength != def.volumetricStrength) e["volumetric"] = l.volumetricStrength;
    if (everyField || l.volumetricShadow != def.volumetricShadow) e["volumetricShadow"] = l.volumetricShadow; // ADR-2214
    if (everyField || l.flicker != def.flicker) e["flicker"] = l.flicker;
    if (everyField || l.flickerRate != def.flickerRate) e["flickerRate"] = l.flickerRate;
    if (everyField || l.angularRadius != def.angularRadius) e["angularRadius"] = glm::degrees(l.angularRadius); // ADR-2491
    if (everyField || l.diffuseOnly != def.diffuseOnly) e["diffuseOnly"] = l.diffuseOnly;
    if (everyField || l.specularOnly != def.specularOnly) e["specularOnly"] = l.specularOnly;
    if (everyField || l.enabled != def.enabled) e["enabled"] = l.enabled;
    return e;
}

// Field references inside nested scenes point at the nested file's field names; after flattening
// every field is renamed "<prefix><name>", so the references follow (idempotent: a name that
// already starts with the prefix is left alone, which also covers the per-frame re-application).
// The generated ground material's name, before this composition's prefix is applied. One place, so
// the node that names it and the pass that creates it cannot drift apart.

// ADR-256: the surface class of a scatter layer, from the thing that already knows.
//
// **The asset library's own category first**, because that is where the knowledge came from and a
// second heuristic over the same asset is two classifications that can disagree -- the failure
// `entity::classifyAsset` records in its own first comment.
//
// `entity::classifyScatterLayer` is deliberately NOT used as the primary path even though it reads
// the same field, because it is a *navigation* classifier and its collapse is wrong here: it maps
// Terrain, Water, Particle and Atmosphere onto Vegetation, which is correct for "can a walker pass
// through it" and false about what the surface is. It is used only as the fallback, where it is the
// filename-and-layer-name keyword table and nothing else exists -- which is Glowmere's case, whose
// scene file predates categories entirely.
SurfaceClass scatterSurfaceClass(const world::ScatterLayer& layer) {
    if (const std::optional<assets::AssetCategory> c = assets::assetCategoryFromName(layer.category)) {
        switch (*c) {
        case assets::AssetCategory::Flora:
        case assets::AssetCategory::Fungi:
        case assets::AssetCategory::Organic:
        case assets::AssetCategory::Floating:
            return SurfaceClass::Vegetation;
        case assets::AssetCategory::Rock:
        case assets::AssetCategory::Crystal:
            return SurfaceClass::Rock;
        case assets::AssetCategory::Structure:
        case assets::AssetCategory::Architectural:
            return SurfaceClass::Architecture;
        case assets::AssetCategory::Creature:
            return SurfaceClass::Character;
        case assets::AssetCategory::Terrain:
            return SurfaceClass::Terrain;
        case assets::AssetCategory::Water:
            return SurfaceClass::Water;
        case assets::AssetCategory::Particle:
        case assets::AssetCategory::Atmosphere:
            return SurfaceClass::Effect;
        case assets::AssetCategory::Unknown:
            break;
        }
    }
    switch (entity::classifyScatterLayer(layer)) {
    case spatial::ObstacleType::Vegetation:
    case spatial::ObstacleType::Trunk: // a tree is vegetation; only navigation cares that it is solid
        return SurfaceClass::Vegetation;
    case spatial::ObstacleType::Rock:
        return SurfaceClass::Rock;
    case spatial::ObstacleType::Structure:
        return SurfaceClass::Architecture;
    case spatial::ObstacleType::Creature:
        return SurfaceClass::Character;
    case spatial::ObstacleType::Custom:
        break;
    }
    return SurfaceClass::Unclassified;
}

std::string terrainGroundProgramName(const std::string& node) {
    return node + "_ground";
}

std::string terrainWaterProgramName(const std::string& node) {
    return node + "_water";
}

// ADR-2020: the name a gltf node's water material's entities and WaterSurface share.
std::string gltfWaterProgramName(const std::string& node, const std::string& material) {
    return node + "_water_" + material;
}

std::string prefixed(const std::string& prefix, const std::string& name) {
    if (name.empty() || prefix.empty() || name.compare(0, prefix.size(), prefix) == 0) {
        return name;
    }
    return prefix + name;
}

// ---- a gltf node's materialTextures -------------------------------------------------------------

constexpr const char* kMaterialTextureSlots[] = {"baseColor", "normal", "orm",     "occlusion",
                                                 "roughness", "metallic", "emissive", "height"};

std::string* materialTextureSlot(CompositionNode::MaterialTextures& m, std::string_view slot) {
    if (slot == "baseColor") return &m.baseColor;
    if (slot == "normal") return &m.normal;
    if (slot == "orm") return &m.orm;
    if (slot == "occlusion") return &m.occlusion;
    if (slot == "roughness") return &m.roughness;
    if (slot == "metallic") return &m.metallic;
    if (slot == "emissive") return &m.emissive;
    if (slot == "height") return &m.height;
    return nullptr;
}

json materialTexturesToJson(const std::vector<CompositionNode::MaterialTextures>& sets) {
    json out = json::object();
    for (const CompositionNode::MaterialTextures& set : sets) {
        CompositionNode::MaterialTextures copy = set;
        json one = json::object();
        for (const char* slot : kMaterialTextureSlots) {
            if (const std::string* path = materialTextureSlot(copy, slot); path != nullptr && !path->empty()) {
                one[slot] = json{{"asset", *path}};
            }
        }
        if (set.uvScale != glm::vec2(1.0f)) {
            one["uvScale"] = json::array({set.uvScale.x, set.uvScale.y});
        }
        if (set.normalDirectX) {
            one["normalConvention"] = "directx";
        }
        if (set.heightDepth >= 0.0f) {
            one["heightDepth"] = set.heightDepth;
        }
        if (set.tileMetres > 0.0f) {
            one["tileMetres"] = set.tileMetres;
        }
        if (set.antiTiling >= 0.0f) {
            one["antiTiling"] = set.antiTiling;
        }
        if (set.slope.x >= 0.0f) {
            one["slope"] = json::array({set.slope.x, set.slope.y});
        }
        if (set.cover >= 0.0f) {
            one["cover"] = set.cover;
        }
        if (set.blendSoftness >= 0.0f) {
            one["blendSoftness"] = set.blendSoftness;
        }
        out[set.material] = std::move(one);
    }
    return out;
}

// A terrain node's sets are these two and take these maps (the generated ground material reads three images' worth of
// texture ops, four in all: kMaxMaterialTextureOps).
constexpr int kTerrainMapBudget = kMaxMaterialTextureOps;

Result<std::vector<CompositionNode::MaterialTextures>> materialTexturesFromJson(const json& j, const std::string& node,
                                                                              bool terrain = false) {
    if (!j.is_object()) {
        return fail("node '{}': 'materialTextures' must be an object of glTF material name -> maps", node);
    }
    std::vector<CompositionNode::MaterialTextures> out;
    for (const auto& [material, mj] : j.items()) {
        const std::string where = fmt::format("node '{}': materialTextures '{}'", node, material);
        if (!mj.is_object()) {
            return fail("{}: must be an object of map slot -> {{\"asset\": file}}", where);
        }
        CompositionNode::MaterialTextures m;
        m.material = material;
        if (terrain && material != "ground" && material != "rock") {
            return fail("{}: a terrain's material sets are named \"ground\" and \"rock\"", where);
        }
        for (const auto& [key, value] : mj.items()) {
            if (terrain && (key == "uvScale" || key == "occlusion" || key == "roughness" || key == "metallic" || key == "emissive")) {
                return fail("{}: '{}' does not apply to terrain; a terrain set takes baseColor, normal, orm, height, heightDepth, "
                            "normalConvention, tileMetres, antiTiling and (rock) slope, cover and blendSoftness",
                            where, key);
            }
            if (!terrain && (key == "tileMetres" || key == "antiTiling" || key == "slope" || key == "cover" ||
                             key == "blendSoftness")) {
                return fail("{}: '{}' applies to terrain nodes only", where, key);
            }
            if ((key == "cover" || key == "blendSoftness") && material != "rock") {
                return fail("{}: '{}' belongs to \"rock\": it is how rock meets the ground", where, key);
            }
            if (key == "tileMetres") {
                if (!value.is_number() || !(value.get<float>() >= 0.1f && value.get<float>() <= 1000.0f)) {
                    return fail("{}: 'tileMetres' must be a number from 0.1 to 1000", where);
                }
                m.tileMetres = value.get<float>();
            } else if (key == "antiTiling") {
                if (!value.is_number() || !(value.get<float>() >= 0.0f && value.get<float>() <= 1.0f)) {
                    return fail("{}: 'antiTiling' must be a number from 0 to 1", where);
                }
                m.antiTiling = value.get<float>();
            } else if (key == "slope") {
                if (material != "rock" || !value.is_array() || value.size() != 2 || !value[0].is_number() ||
                    !value[1].is_number() || !(value[0].get<float>() >= 0.0f) || !(value[1].get<float>() > value[0].get<float>()) ||
                    value[1].get<float>() > 4.0f) {
                    return fail("{}: 'slope' belongs to \"rock\" and must be [low, high] with 0 <= low < high <= 4", where);
                }
                m.slope = glm::vec2(value[0].get<float>(), value[1].get<float>());
            } else if (key == "cover") {
                if (!value.is_number() || !(value.get<float>() >= 0.0f && value.get<float>() <= 1.0f)) {
                    return fail("{}: 'cover' must be a number from 0 to 1", where);
                }
                m.cover = value.get<float>();
            } else if (key == "blendSoftness") {
                if (!value.is_number() || !(value.get<float>() >= 0.01f && value.get<float>() <= 1.0f)) {
                    return fail("{}: 'blendSoftness' must be a number from 0.01 to 1", where);
                }
                m.blendSoftness = value.get<float>();
            } else if (key == "heightDepth") {
                if (!value.is_number() || !(value.get<float>() >= 0.0f && value.get<float>() <= kMaxHeightDepth)) {
                    return fail("{}: 'heightDepth' must be a number of metres from 0 to {}", where, kMaxHeightDepth);
                }
                m.heightDepth = value.get<float>();
            } else if (key == "uvScale") {
                glm::vec2 scale{1.0f};
                if (value.is_number()) {
                    scale = glm::vec2(value.get<float>());
                } else if (value.is_array() && value.size() == 2 && value[0].is_number() && value[1].is_number()) {
                    scale = glm::vec2(value[0].get<float>(), value[1].get<float>());
                } else {
                    return fail("{}: 'uvScale' must be a number or [u, v]", where);
                }
                if (!(scale.x > 0.0f && scale.y > 0.0f && scale.x <= 1024.0f && scale.y <= 1024.0f)) {
                    return fail("{}: 'uvScale' must be above 0 and at most 1024", where);
                }
                m.uvScale = scale;
            } else if (key == "normalConvention") {
                const std::string c = value.is_string() ? value.get<std::string>() : std::string{};
                if (c != "opengl" && c != "directx") {
                    return fail("{}: 'normalConvention' must be \"opengl\" or \"directx\"", where);
                }
                m.normalDirectX = c == "directx";
            } else if (std::string* slot = materialTextureSlot(m, key); slot != nullptr) {
                if (!value.is_object() || !value.contains("asset") || !value["asset"].is_string() ||
                    value["asset"].get<std::string>().empty()) {
                    return fail("{}: '{}' must be {{\"asset\": \"<image file>\"}}", where, key);
                }
                *slot = value["asset"].get<std::string>();
            } else {
                return fail("{}: unknown key '{}'; the keys are {}", where, key,
                            terrain ? "baseColor, normal, orm, height, heightDepth, normalConvention, tileMetres, antiTiling, "
                                      "slope, cover, blendSoftness"
                                    : "baseColor, normal, orm, occlusion, roughness, metallic, emissive, height, heightDepth, "
                                      "uvScale, normalConvention");
            }
        }
        if (!m.orm.empty() && (!m.occlusion.empty() || !m.roughness.empty() || !m.metallic.empty())) {
            return fail("{}: 'orm' is the packed map; it cannot be combined with occlusion, roughness or metallic", where);
        }
        if (terrain && !m.height.empty() && m.baseColor.empty()) {
            return fail("{}: a terrain set's height map rides in its colour map, so it needs a 'baseColor' too", where);
        }
        out.push_back(std::move(m));
    }
    if (terrain) {
        int maps = 0;
        for (CompositionNode::MaterialTextures m : out) {
            maps += int(!m.baseColor.empty()) + int(!m.normal.empty()) + int(!m.orm.empty());
        }
        if (maps > kTerrainMapBudget) {
            return fail("node '{}': a terrain's ground and rock sets name {} maps; the ground material can read at most {} "
                        "(for example ground colour, normal and ORM with rock colour, or both sets with colour and normal)",
                        node, maps, kTerrainMapBudget);
        }
    }
    return out;
}

// One decode per (file, modification time, size, colour space) for the life of the process: a re-baked map is read again,
// an unchanged one is not, and the registry's own cache (which never notices a changed file) is not asked.
std::shared_ptr<const TextureData> decodeMapImage(const std::filesystem::path& file, bool srgb, std::string& error) {
    static std::mutex mutex;
    static std::map<std::string, std::shared_ptr<const TextureData>> cache;
    std::error_code ec;
    const auto stamp = std::filesystem::last_write_time(file, ec).time_since_epoch().count();
    const auto size = std::filesystem::file_size(file, ec);
    const std::string key = fmt::format("{}|{}|{}|{}", file.string(), stamp, size, srgb ? "srgb" : "linear");
    {
        std::lock_guard lock(mutex);
        if (const auto it = cache.find(key); it != cache.end()) {
            return it->second;
        }
    }
    auto image = assets::loadImage(file, srgb);
    if (!image) {
        error = image.error().message;
        return nullptr;
    }
    if (image->isHdr()) {
        error = "a high dynamic range image cannot be a material map; use an 8-bit PNG, JPEG or TGA";
        return nullptr;
    }
    auto shared = std::make_shared<const TextureData>(std::move(*image));
    std::lock_guard lock(mutex);
    if (cache.size() >= 48) {
        cache.clear();
    }
    cache[key] = shared;
    return shared;
}

// Applies one material's maps to an entity that carries that material. Returns false (with `problems` appended) for a map
// that did not load, which is then left as the asset had it.
void applyMaterialTextures(const assets::AssetRegistry& registry, const CompositionNode::MaterialTextures& mt,
                           const std::string& nodeName, Scene& scene, TextureSharing& sharing, Entity& e,
                           std::map<std::pair<MeshId, std::uint64_t>, MeshId>& tiledMeshes,
                           std::vector<std::string>& problems) {
    const auto problem = [&](std::string message) {
        message = fmt::format("gltf node '{}': material '{}': {}", nodeName, mt.material, message);
        if (std::ranges::find(problems, message) == problems.end()) {
            log::warn("{}", message);
            problems.push_back(std::move(message));
        }
    };
    const auto load = [&](const std::string& written, bool srgb) -> std::shared_ptr<const TextureData> {
        const std::filesystem::path file = registry.resolve(written);
        std::string error;
        auto tex = decodeMapImage(file, srgb, error);
        if (!tex) {
            problem(fmt::format("map '{}' did not load: {}", written, error));
        }
        return tex;
    };
    const auto place = [&](const TextureData& tex, const std::string& source) {
        TextureData copy = tex;
        copy.source = source;
        return TextureRef{sharing.add(scene.textures, {copy}).front(), 0, WrapMode::Repeat, WrapMode::Repeat, true};
    };
    const auto fromFile = [&](const std::string& written, bool srgb, bool flipGreen) -> std::optional<TextureRef> {
        auto tex = load(written, srgb);
        if (!tex) {
            return std::nullopt;
        }
        const std::string source = registry.resolve(written).string() + (flipGreen ? "|flipg" : "");
        if (!flipGreen) {
            return place(*tex, source);
        }
        TextureData flipped = *tex;
        for (std::size_t i = 1; i < flipped.data.size(); i += 4) {
            flipped.data[i] = static_cast<std::uint8_t>(255 - flipped.data[i]);
        }
        return place(flipped, source);
    };
    Material& m = e.material;
    if (!mt.baseColor.empty()) {
        if (auto ref = fromFile(mt.baseColor, true, false)) {
            m.baseColorTexture = *ref;
            m.baseColor = glm::vec3(1.0f); // the image is the colour, not a tint on the asset's factor
        }
    }
    if (!mt.normal.empty()) {
        if (auto ref = fromFile(mt.normal, false, mt.normalDirectX)) {
            m.normalTexture = *ref;
            m.normalScale = 1.0f;
        }
    }
    if (!mt.emissive.empty()) {
        if (auto ref = fromFile(mt.emissive, true, false)) {
            m.emissiveTexture = *ref;
            m.emissiveColor = glm::vec3(1.0f);
            if (m.emissiveIntensity <= 0.0f) {
                m.emissiveIntensity = 1.0f;
            }
        }
    }
    std::optional<TextureRef> packed;
    if (!mt.orm.empty()) {
        packed = fromFile(mt.orm, false, false);
    } else if (!mt.occlusion.empty() || !mt.roughness.empty() || !mt.metallic.empty()) {
        // Separate single-channel maps, packed into one: R occlusion, G roughness, B metallic. A missing one is full
        // occlusion-free, fully rough, non-metal -- the values the factors would have given.
        const std::string* names[3] = {&mt.occlusion, &mt.roughness, &mt.metallic};
        std::shared_ptr<const TextureData> channel[3];
        bool ok = true;
        std::uint32_t width = 0, height = 0;
        for (int c = 0; c < 3; ++c) {
            if (names[c]->empty()) {
                continue;
            }
            channel[c] = load(*names[c], false);
            if (!channel[c]) {
                ok = false;
                continue;
            }
            if (width == 0) {
                width = channel[c]->width;
                height = channel[c]->height;
            } else if (channel[c]->width != width || channel[c]->height != height) {
                problem("the occlusion, roughness and metallic maps must be the same size to be packed");
                ok = false;
            }
        }
        if (ok && width > 0) {
            TextureData out;
            out.name = "orm";
            out.width = width;
            out.height = height;
            out.format = TextureFormat::Rgba8Unorm;
            out.data.assign(static_cast<std::size_t>(width) * height * 4, 255);
            for (std::size_t px = 0; px < static_cast<std::size_t>(width) * height; ++px) {
                out.data[px * 4 + 0] = channel[0] ? channel[0]->data[px * 4] : 255;
                out.data[px * 4 + 1] = channel[1] ? channel[1]->data[px * 4] : 255;
                out.data[px * 4 + 2] = channel[2] ? channel[2]->data[px * 4] : 0;
            }
            packed = place(out, fmt::format("orm|{}|{}|{}", registry.resolve(mt.occlusion).string(),
                                            registry.resolve(mt.roughness).string(), registry.resolve(mt.metallic).string()));
        }
    }
    if (!mt.height.empty()) {
        if (auto ref = fromFile(mt.height, false, false)) {
            m.heightTexture = *ref;
            m.heightDepth = mt.heightDepth >= 0.0f ? mt.heightDepth : kDefaultHeightDepth;
        }
    }
    if (packed) {
        m.metallicRoughnessTexture = *packed;
        m.occlusionTexture = *packed;
        m.roughness = 1.0f; // the maps are the whole value
        m.metallic = 1.0f;
        m.occlusionStrength = 1.0f;
    }
    if (mt.uvScale != glm::vec2(1.0f) && e.mesh < scene.meshes.size()) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &mt.uvScale, sizeof bits);
        const auto key = std::make_pair(e.mesh, bits);
        auto it = tiledMeshes.find(key);
        if (it == tiledMeshes.end()) {
            MeshData tiled = scene.meshes[e.mesh];
            for (Vertex& v : tiled.vertices) {
                v.uv *= mt.uvScale;
            }
            const auto id = static_cast<MeshId>(scene.meshes.size());
            scene.meshes.push_back(std::move(tiled));
            it = tiledMeshes.emplace(key, id).first;
        }
        e.mesh = it->second;
    }
}

void prefixFieldReferences(ProceduralGeometry& pg, const std::string& prefix) {
    for (auto& e : pg.effectors) {
        e.field = prefixed(prefix, e.field);
    }
    for (auto& d : pg.deformers) {
        d.field = prefixed(prefix, d.field);
        d.spline = prefixed(prefix, d.spline);
    }
    pg.emissiveField = prefixed(prefix, pg.emissiveField);
    pg.distribution.spline = prefixed(prefix, pg.distribution.spline);
    pg.source.reference = prefixed(prefix, pg.source.reference);
    pg.material.program = prefixed(prefix, pg.material.program);
}
void prefixFieldReferences(ParticleSystem& ps, const std::string& prefix) {
    for (auto& f : ps.fieldForces) {
        f.field = prefixed(prefix, f.field);
    }
    ps.spline = prefixed(prefix, ps.spline);
    // The terrain's scatter objects are named with the same prefix (scatterObjectName below).
    ps.scatterAnchor.terrain = prefixed(prefix, ps.scatterAnchor.terrain);
    // ADR-1140: the latent names an SDF node of the same scene file, which is flattened under the same prefix.
    ps.latent.sdf = prefixed(prefix, ps.latent.sdf);
}
void prefixSdfReferences(spatial::SdfNode& node, const std::string& prefix) {
    node.reference = prefixed(prefix, node.reference);
    for (auto& child : node.children) {
        prefixSdfReferences(child, prefix);
    }
}
void prefixFieldReferences(SdfObject& so, const std::string& prefix) {
    prefixSdfReferences(so.tree.root, prefix);
    so.material.program = prefixed(prefix, so.material.program);
    so.density.particles = prefixed(prefix, so.density.particles); // ADR-1142: a particles node of the same file
}
void prefixFieldReferences(MaterialProgram& mp, const std::string& prefix) {
    for (auto& op : mp.ops) {
        op.field = prefixed(prefix, op.field);
    }
}
// A node's transform applied to a spline: the generated control points become explicit points.
void foldSplineFrame(spatial::Spline& sp, const Transform& outer) {
    std::vector<spatial::SplinePoint> pts = sp.controlPoints();
    const glm::mat4 m = outer.matrix();
    const glm::mat3 r = glm::mat3(m);
    for (auto& pt : pts) {
        pt.position = glm::vec3(m * glm::vec4(pt.position, 1.0f));
        pt.tangent = r * pt.tangent;
    }
    sp.points = std::move(pts);
    sp.generator = spatial::SplineGenerator::Points;
    sp.noiseAmount = 0.0f; // already applied by controlPoints()
}
void prefixFieldReferences(spatial::FieldSpec& f, const std::string& prefix) {
    for (auto& child : f.children) {
        child = prefixed(prefix, child);
    }
    f.reference = prefixed(prefix, f.reference);
}
// Folds a node/world transform into the field's own frame (world = outer * field frame).
void foldFieldFrame(spatial::FieldSpec& f, const Transform& outer) {
    const Transform folded = Transform::fromMatrix(outer.matrix() * f.localToWorld());
    f.position = folded.position;
    f.rotationDegrees = eulerDegrees(folded.rotation);
    f.scale = folded.scale;
}

constexpr float kFitFovRadians = 0.87f;

// Names of a nested scene's objects inside the flattened scene. An attached child already names
// its objects "nodes_<node>_<name>" (its parameter prefix sanitised), which is unique and matches
// the parameter paths; an unattached child gets the same prefix applied here.
std::string nestedPrefixFor(const std::string& outerPrefix, const std::string& nodeName, bool childAttached) {
    return childAttached ? std::string() : sanitise(outerPrefix) + "nodes_" + nodeName + "_";
}

// A model drawn as one object per material shares ONE bend frame: the whole model's mesh-space bounds, on the lead
// and on every part (see ProceduralGeometry::windFrame). One material needs nothing: its mesh is the model.
void shareWindFrame(ProceduralGeometry& lead, std::vector<ProceduralGeometry>& subs, const std::vector<AssetPart>& parts) {
    if (parts.size() < 2) {
        return;
    }
    glm::vec3 lo(std::numeric_limits<float>::max());
    glm::vec3 hi(std::numeric_limits<float>::lowest());
    for (const AssetPart& part : parts) {
        if (part.mesh == nullptr || part.mesh->vertices.empty()) {
            continue;
        }
        const auto [bmin, bmax] = part.mesh->bounds();
        lo = glm::min(lo, bmin);
        hi = glm::max(hi, bmax);
    }
    if (!(lo.x <= hi.x)) {
        return;
    }
    lead.windFrame = std::make_pair(lo, hi);
    for (ProceduralGeometry& sub : subs) {
        sub.windFrame = lead.windFrame;
    }
}

} // namespace

glm::quat quatFromEulerDegrees(const glm::vec3& degrees) {
    return glm::quat(glm::radians(degrees));
}

// Inverse of glm::quat(vec3): that constructor builds Rz * Ry * Rx. glm::eulerAngles recovers
// the middle angle with asin, which loses precision near +-90 degrees; atan2 does not.
//
// **Which of the two answers it gives matters, and it is not the one asin picks (ADR-240).** A
// ZYX decomposition always has exactly two solutions -- (x, y, z) and (x+180, 180-y, z+180) -- and
// the textbook form returns the one with the middle angle inside [-90, 90]. For a node yawed more
// than a quarter turn that is the *flipped* one: a pure 140.97 degree yaw comes back as
// (180, 39.03, -180). Numerically identical, and wrong for this engine in two ways that cost a
// day to find.
//
//   * Everything downstream treats the triple as (pitch, yaw, roll) by position. The entity layer
//     adds a body's steering to component 1 and the ground follower adds a slope's lean to 0 and 2
//     (`applyOffsets`, `GroundFollower`). In the flipped branch component 1 is `180 - yaw`, so a
//     body turning +d degrees is *drawn turning -d*: the gap between where it walks and where it
//     faces opens at twice the rate it turns, reaching a full reversal after a quarter turn. That
//     is "moving backward while playing a forward-walking animation", and also the sideways and
//     every angle in between, because 2d takes every value.
//   * It is what a scene *saves*. An author writes `[0, 140.97, 0]` and gets `[180, 39.03, -180]`
//     back on the next save.
//
// So the branch is chosen rather than inherited: whichever of the two is nearer to upright, which
// is the one an author would have written. Both reproduce `q` exactly through
// `quatFromEulerDegrees`; this is a choice of representation, not an approximation.
glm::vec3 eulerDegrees(const glm::quat& q) {
    const glm::mat3 m = glm::mat3_cast(q); // m[column][row]
    const float m00 = m[0][0];
    const float m10 = m[0][1];
    const float m20 = m[0][2];
    const float m01 = m[1][0];
    const float m11 = m[1][1];
    const float m21 = m[1][2];
    const float m22 = m[2][2];
    const float cy = std::sqrt(m00 * m00 + m10 * m10);
    const float y = std::atan2(-m20, cy);
    float x = 0.0f;
    float z = 0.0f;
    if (cy > 1e-6f) {
        x = std::atan2(m21, m22);
        z = std::atan2(m10, m00);
    } else {
        x = std::atan2(-m20 * m01, m11); // gimbal lock: fold roll into pitch
        return glm::degrees(glm::vec3(x, y, z));
    }
    const glm::vec3 principal = glm::degrees(glm::vec3(x, y, z));
    // The other solution, folded back into (-180, 180].
    const auto fold = [](float degrees) {
        float d = std::fmod(degrees + 180.0f, 360.0f);
        if (d < 0.0f) {
            d += 360.0f;
        }
        return d - 180.0f;
    };
    const glm::vec3 other(fold(principal.x + 180.0f), fold(180.0f - principal.y),
                          fold(principal.z + 180.0f));
    const float uprightPrincipal = std::abs(principal.x) + std::abs(principal.z);
    const float uprightOther = std::abs(other.x) + std::abs(other.z);
    return uprightOther < uprightPrincipal ? other : principal;
}


// ---- node kinds --------------------------------------------------------------------------------

const char* nodeKindName(NodeKind kind) {
    switch (kind) {
    case NodeKind::Gltf:
        return "gltf";
    case NodeKind::Orb:
        return "orb";
    case NodeKind::Grid:
        return "grid";
    case NodeKind::Particles:
        return "particles";
    case NodeKind::Scene:
        return "scene";
    case NodeKind::Procedural:
        return "procedural";
    case NodeKind::Field:
        return "field";
    case NodeKind::Spline:
        return "spline";
    case NodeKind::Sdf:
        return "sdf";
    case NodeKind::Terrain:
        return "terrain";
    case NodeKind::City:
        return "city";
    case NodeKind::Group:
        return "group";
    }
    return "gltf";
}

std::span<const NodeKind> allNodeKinds() {
    static constexpr NodeKind kKinds[] = {NodeKind::Gltf,       NodeKind::Orb,   NodeKind::Grid,   NodeKind::Particles,
                                          NodeKind::Scene,      NodeKind::Procedural, NodeKind::Field, NodeKind::Spline,
                                          NodeKind::Sdf,        NodeKind::Terrain, NodeKind::Group, NodeKind::City};
    return kKinds;
}

Result<NodeKind> nodeKindFromName(const std::string& name) {
    for (const NodeKind kind : allNodeKinds()) {
        if (name == nodeKindName(kind)) {
            return kind;
        }
    }
    return fail("unknown node kind '{}'", name);
}

// ---- lifetime ----------------------------------------------------------------------------------

Composition::Composition(assets::AssetRegistry& registry, std::string name)
    : registry_(registry)
    , name_(std::move(name)) {
    scene_.environment.gridIntensity = 0.6f;
    scene_.environment.backgroundColor = glm::vec3(0.02f, 0.02f, 0.03f);
}

Composition::~Composition() = default;

// ---- nodes -------------------------------------------------------------------------------------

std::string Composition::nestedPrefix(const CompositionNode& node) const {
    return nestedPrefixFor(prefix_, node.name, node.child != nullptr && node.child->attached());
}
void Composition::rebuildProcedurals() {
    // Every object sees the complete list (Procedural sources reference siblings by name, spline
    // distributions read scene_.splines); generateCloud resolves references recursively so the
    // order of the vector does not matter.
    const GenerationContext ctx{&scene_.procedurals, &scene_.splines, 0};
    if (interactiveRebuildBudgetMs_ <= 0.0) {
        // Offline, and every non-editor caller: regenerate whatever wants to. No clock is read, so
        // the result depends only on the scene and the time, which is what determinism means.
        for (ProceduralGeometry& pg : scene_.procedurals) {
            pg.rebuild(ctx);
        }
        return;
    }

    proceduralRebuild_.resize(scene_.procedurals.size());
    const auto now = std::chrono::steady_clock::now();
    const double sinceLastFrameMs =
        lastRebuildPollTime_.time_since_epoch().count() == 0
            ? 0.0
            : std::chrono::duration<double, std::milli>(now - lastRebuildPollTime_).count();
    lastRebuildPollTime_ = now;

    for (std::size_t i = 0; i < scene_.procedurals.size(); ++i) {
        ProceduralGeometry& pg = scene_.procedurals[i];
        ProceduralRebuildState& state = proceduralRebuild_[i];

        // Cheap objects never defer: the machinery would cost more than the work.
        if (state.lastMs <= interactiveRebuildBudgetMs_) {
            const auto started = std::chrono::steady_clock::now();
            if (pg.rebuild(ctx)) {
                state.lastMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                        started)
                                   .count();
            }
            state.deferring = false;
            state.settledForMs = 0.0;
            state.heldForMs = 0.0;
            continue;
        }

        const std::uint64_t wanted = pg.contextualHash(ctx);
        if (!advanceRebuildDeferral(state, wanted, pg.builtHash, sinceLastFrameMs)) {
            continue;
        }
        const auto started = std::chrono::steady_clock::now();
        if (pg.rebuild(ctx)) {
            state.lastMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        }
        state.deferring = false;
        state.settledForMs = 0.0;
        state.heldForMs = 0.0;
    }
}

std::size_t Composition::proceduralsAwaitingRebuild() const {
    return static_cast<std::size_t>(
        std::count_if(proceduralRebuild_.begin(), proceduralRebuild_.end(),
                      [](const ProceduralRebuildState& s) { return s.deferring; }));
}

void Composition::rebuildSdfs() {
    for (SdfObject& so : scene_.sdfs) {
        so.rebuild(currentTime_, &scene_.fields);
    }
}

// ---- procedural graph (ADR-028) --------------------------------------------------------------

Result<void> Composition::setGraph(graph::Graph g, params::Modulator* modulator) {
    if (auto ok = g.validate(); !ok) {
        return ok;
    }
    if (modulator != nullptr) {
        graphModulator_ = modulator;
    }
    graph_ = std::move(g);
    graphDirty_ = true;
    return {};
}

void Composition::clearGraph() {
    for (const std::string& name : graphNodes_) {
        removeNode(name);
    }
    graphNodes_.clear();
    for (const std::string& name : graphMaterials_) {
        eraseMaterialProgram(name);
    }
    graphMaterials_.clear();
    if (graphModulator_ != nullptr) {
        auto& routes = graphModulator_->routes();
        routes.erase(std::remove_if(routes.begin(), routes.end(),
                                    [](const params::ModRoute& r) { return r.fromGraph; }),
                     routes.end());
    }
    graph_.reset();
    graphDirty_ = false;
    graphWarnings_.clear();
    dirty_ = true;
}

Result<void> Composition::evaluateGraph(double time) {
    graphDirty_ = false;
    if (!graph_) {
        return {};
    }
    graph::GraphOutput out;
    if (auto ok = graph_->evaluate(out, time); !ok) {
        return ok;
    }
    graphWarnings_ = out.warnings;
    for (const std::string& warning : graphWarnings_) {
        log::warn("graph '{}': {}", graph_->name, warning);
    }
    // Replace what the previous evaluation installed (hand-added nodes are untouched).
    const std::vector<std::string> previousNodes = graphNodes_;
    const std::vector<std::string> previousMaterials = graphMaterials_;
    graphNodes_.clear();
    graphMaterials_.clear();
    for (const std::string& name : previousNodes) {
        removeNode(name);
    }
    for (const std::string& name : previousMaterials) {
        eraseMaterialProgram(name);
    }
    if (graphModulator_ != nullptr) {
        auto& routes = graphModulator_->routes();
        routes.erase(std::remove_if(routes.begin(), routes.end(),
                                    [](const params::ModRoute& r) { return r.fromGraph; }),
                     routes.end());
    }
    // Material programs first: objects reference them by name.
    for (MaterialProgram& mp : out.materialPrograms) {
        const std::string name = mp.name;
        if (auto added = addMaterialProgram(std::move(mp)); !added) {
            log::warn("graph '{}': material program '{}': {}", graph_->name, name, added.error().message);
            continue;
        }
        graphMaterials_.push_back(name);
    }
    const auto install = [&](CompositionNode node) {
        const std::string wanted = node.name;
        auto added = addNode(std::move(node));
        if (!added) {
            log::warn("graph '{}': node '{}': {}", graph_->name, wanted, added.error().message);
            return;
        }
        graphNodes_.push_back((*added)->name);
    };
    for (ProceduralGeometry& pg : out.procedurals) {
        CompositionNode node;
        node.name = pg.name;
        node.kind = NodeKind::Procedural;
        node.procedural = std::move(pg);
        install(std::move(node));
    }
    for (spatial::FieldSpec& f : out.fields) {
        CompositionNode node;
        node.name = f.name;
        node.kind = NodeKind::Field;
        node.field = std::move(f);
        install(std::move(node));
    }
    for (spatial::Spline& sp : out.splines) {
        CompositionNode node;
        node.name = sp.name;
        node.kind = NodeKind::Spline;
        node.spline = std::move(sp);
        install(std::move(node));
    }
    for (SdfObject& so : out.sdfs) {
        CompositionNode node;
        node.name = so.name;
        node.kind = NodeKind::Sdf;
        node.sdf = std::move(so);
        install(std::move(node));
    }
    for (ParticleSystem& ps : out.particles) {
        CompositionNode node;
        node.name = ps.name;
        node.kind = NodeKind::Particles;
        node.particles = std::move(ps);
        install(std::move(node));
    }
    if (graphModulator_ != nullptr) {
        for (params::ModRoute& r : out.routes) {
            r.fromGraph = true;
            graphModulator_->addRoute(std::move(r));
        }
    }
    dirty_ = true;
    return {};
}

Result<std::string> Composition::bakeGeneratorToPoints(const std::string& nodeName, glm::vec2 centreGen, float radius) {
    CompositionNode* source = findNode(nodeName);
    if (source == nullptr || source->kind != NodeKind::Procedural || !source->procedural.isGenerator()) {
        return fail("'{}' is not a generator node", nodeName);
    }
    if (!(radius > 0.0f)) {
        return fail("bake radius must be > 0");
    }
    const ProceduralGeometry& rest = source->procedural;
    std::vector<Transform> placements =
        generatorBake(rest.distribution.generator, rest.variation.seed, centreGen - glm::vec2(radius),
                      centreGen + glm::vec2(radius), kMaxBakedPoints);
    if (placements.empty()) {
        return fail("the region of '{}' around ({}, {}) holds no elements", nodeName, centreGen.x, centreGen.y);
    }
    CompositionNode baked;
    baked.kind = NodeKind::Procedural;
    baked.parent = source->parent;
    baked.transform = source->transform;
    baked.tags = source->tags;
    baked.emissiveBoost = source->emissiveBoost;
    baked.importance = source->importance;
    baked.temporalSlot = source->temporalSlot; // ADR-1934
    baked.proceduralMaterialAuthored = source->proceduralMaterialAuthored;
    baked.procedural = rest;
    baked.procedural.distribution.kind = DistributionKind::Points;
    baked.procedural.distribution.setPoints(std::move(placements));
    // A Points object has CPU records, so the cull is the author's choice again; keep the generator's.
    std::string name = nodeName + "-baked";
    for (int k = 2; findNode(name) != nullptr; ++k) {
        name = nodeName + "-baked-" + std::to_string(k);
    }
    baked.name = name;
    baked.procedural.name = name;
    auto added = addNode(std::move(baked));
    if (!added) {
        return std::unexpected(added.error());
    }
    if (CompositionNode* again = findNode(nodeName); again != nullptr) {
        again->visible = false;
    }
    dirty_ = true;
    return name;
}

Result<void> Composition::setEcosystem(Ecosystem ecosystem) {
    if (auto ok = ecosystem.validate(); !ok) {
        return ok;
    }
    ecosystem_ = std::move(ecosystem);
    if (params_ != nullptr) {
        ecosystemParams_ = registerEcosystemParameters(*params_, ecosystem_, "ecosystem/" + sanitise(prefix_));
        for (const auto& layer : ecosystemParams_.layers) {
            for (const params::IParameter* q : layer.all) {
                registeredPaths_.push_back(q->path());
            }
        }
    }
    dirty_ = true;
    return {};
}

void Composition::setAstral(AstralForge astral) {
    astral_ = std::move(astral);
    astralSong_.reset();
    astralSongTrack_ = nullptr;
    astralHeardSong_.reset();
    astralLive_.reset();
    if (params_ != nullptr) { // attached already: register its knobs now
        if (astralParams_) {
            for (const params::IParameter* q : astralParams_->all) {
                params_->remove(q->path());
            }
            astralParams_.reset();
        }
        if (astral_.enabled) {
            astralParams_ = registerAstralParameters(*params_, astral_, "astral/" + sanitise(prefix_));
            for (const params::IParameter* q : astralParams_->all) {
                registeredPaths_.push_back(q->path());
            }
        }
    }
    dirty_ = true;
}

void Composition::updateAstral() {
    AstralForge& live = scene_.astral;
    if (!astral_.enabled) {
        live = AstralForge{};
        return;
    }
    // the authored block, with this frame's parameter finals
    const std::uint32_t epoch = live.epoch;
    live = astral_;
    live.epoch = epoch;
    float collapse = 0.0f;
    if (astralParams_) {
        collapse = applyAstralParameters(*astralParams_, astral_, live);
    }
    const bool collapseEdge = collapse >= 0.5f && astralCollapseLevel_ < 0.5f;
    astralCollapseLevel_ = collapse;
    live.time = currentTime_;
    const bool haveTrack = analysisTrack_ != nullptr && analysisDuration_ > 0.0;
    const bool historyLive = audioHistory_ != nullptr && audioHistory_->live();
    const bool songMode = astral_.conductor == AstralConductorMode::Song ||
                          (astral_.conductor == AstralConductorMode::Auto && haveTrack && !historyLive);
    if (songMode && haveTrack) {
        if (astralSongTrack_ != analysisTrack_.get() || !astralSong_) {
            auto song = std::make_shared<AstralSong>();
            song->song = astral::buildSong(*analysisTrack_, analysisDuration_);
            song->score = astral::buildScore(song->song);
            log::info("astral: song {:.1f} s, {:.1f} bpm, {} sections, {} phrases, {} low onsets", song->song.duration,
                      song->song.tempoBpm, song->song.sections.size(), song->score.phrases.size(),
                      song->song.lowT.size());
            astralSong_ = std::move(song);
            astralSongTrack_ = analysisTrack_.get();
            astralHeardSong_.reset();
        }
        // ADR-1361: the performer's Response controls, as the history carries them. Neutral: the song itself.
        const spatial::AudioResponse heard = audioHistory_ != nullptr ? audioHistory_->response() : spatial::AudioResponse{};
        if (!astralHeardSong_ || heard != astralHeardResponse_) {
            if (heard.neutral()) {
                astralHeardSong_ = astralSong_;
            } else {
                auto song = std::make_shared<AstralSong>();
                song->song = astral::conditionSong(astralSong_->song, heard);
                song->score = astral::buildScore(song->song);
                const auto opens = [](const astral::Score& sc) {
                    return std::count_if(sc.phrases.begin(), sc.phrases.end(), [](const astral::Phrase& p) { return p.lowOpens; });
                };
                log::info("astral: heard through the Response (hits {:.2f}, levels {:.2f}, attack {:.2f}x, release {:.2f}x): "
                          "{} of {} low onsets, {} of {} phrases low-opened",
                          heard.hitSensitivity, heard.levelSensitivity, heard.attack, heard.release,
                          song->song.lowT.size(), astralSong_->song.lowT.size(), opens(song->score),
                          opens(astralSong_->score));
                astralHeardSong_ = std::move(song);
            }
            astralHeardResponse_ = heard;
        }
        live.song = astralHeardSong_;
        live.state = astral::conductSong(currentTime_, astralHeardSong_->song, astralHeardSong_->score, live.live);
    } else if (audioHistory_ != nullptr) {
        live.song.reset();
        live.state = astralLive_.update(*audioHistory_, audioHistory_->now(currentTime_), live.live, collapseEdge);
    } else {
        live.song.reset();
        astral::State s; // no audio at all: the god forms on its own and holds
        s.archA = s.archB = static_cast<float>(live.live.god >= 0 ? live.live.god : astral::kSeraph);
        s.C = 0.9f;
        astral::defaults(s);
        s.eye = {0.0f, 0.4f, 25.0f};
        s.target = {0.0f, 0.2f, 0.0f};
        astral::applyControls(s, live.live);
        live.state = s;
    }
}

void Composition::applyAstralCamera(float& fovDegrees) {
    const AstralForge& a = scene_.astral;
    if (!a.enabled || a.cameraDrive < 0.5f) {
        astralShot_ = -1;
        return;
    }
    scene_.camera.position = a.state.eye;
    scene_.camera.target = a.state.target;
    fovDegrees = a.state.fovDeg;
    if (a.state.shot != astralShot_) {
        if (astralShot_ >= 0) { // ADR-912: a new shot is a cut (temporal history resets)
            cameraCutThisFrame_ = true;
            ++cameraCutSerial_;
        }
        astralShot_ = a.state.shot;
    }
}

void Composition::setAttractorWorld(AttractorWorldBlock block) {
    attractorWorld_ = std::move(block);
    if (attractorWorld_.enabled && (!attractorWorld_.world || attractorWorld_.world->hash != attractorWorld_.gen.hash())) {
        const std::uint64_t before = attractorWorldGenerations();
        attractorWorld_.world = acquireAttractorWorld(attractorWorld_.gen);
        if (attractorWorldGenerations() != before) { // a cache hit generated nothing: say nothing
            log::info("attractorWorld: seed {} generated in {:.2f} s ({}^2, height {:.0f}..{:.0f} m)", attractorWorld_.gen.seed,
                      attractorWorld_.world->generateSeconds, attractorWorld_.world->res, attractorWorld_.world->minHeight,
                      attractorWorld_.world->maxHeight);
            if (const auto& tm = attractorWorld_.world->terrainMesh) {
                const double mib = static_cast<double>(tm->vertices * sizeof(Vertex) + tm->triangles * 3 * sizeof(std::uint32_t)) / (1024.0 * 1024.0);
                log::info("attractorWorld: terrain mesh {} vertices, {} triangles in {} chunks ({:.1f} MiB vertex+index), "
                          "{:.2f} m sampling, built in {:.2f} s; river {} triangles",
                          tm->vertices, tm->triangles, tm->chunks.size(), mib, tm->sampleSpacing, tm->buildSeconds,
                          tm->riverIndices.size() / 3);
            }
        }
    }
    if (params_ != nullptr) { // attached already: register its knobs now
        if (attractorParams_) {
            for (const params::IParameter* q : attractorParams_->all) {
                params_->remove(q->path());
            }
            attractorParams_.reset();
        }
        if (attractorWorld_.enabled) {
            attractorParams_ = registerAttractorWorldParameters(*params_, attractorWorld_, "attractorWorld/" + sanitise(prefix_));
            for (const params::IParameter* q : attractorParams_->all) {
                registeredPaths_.push_back(q->path());
            }
        }
    }
    dirty_ = true;
}

void Composition::setClouds(Clouds clouds) {
    clouds_ = std::move(clouds);
    if (params_ != nullptr) { // attached already: register its knobs now (ADR-2100)
        if (cloudParams_) {
            for (const params::IParameter* q : cloudParams_->all) {
                params_->remove(q->path());
            }
            cloudParams_.reset();
        }
        if (clouds_.active()) {
            cloudParams_ = registerCloudParameters(*params_, clouds_, "clouds/" + sanitise(prefix_));
            for (const params::IParameter* q : cloudParams_->all) {
                registeredPaths_.push_back(q->path());
            }
        }
    }
    dirty_ = true;
}

void Composition::setMeshWire(MeshWire wire) {
    meshWire_ = std::move(wire);
    if (params_ != nullptr) { // attached already: register its knobs now
        if (meshWireParams_) {
            for (const params::IParameter* q : meshWireParams_->all) {
                params_->remove(q->path());
            }
            meshWireParams_.reset();
        }
        if (!meshWire_.targets.empty()) {
            meshWireParams_ = registerMeshWireParameters(*params_, meshWire_, "meshWire/" + sanitise(prefix_));
            for (const params::IParameter* q : meshWireParams_->all) {
                registeredPaths_.push_back(q->path());
            }
        }
    }
}

void Composition::setCorruption(Corruption corruption) { // ADR-1873
    corruption_ = std::move(corruption);
    if (params_ != nullptr) {
        if (corruptionParams_) {
            for (const params::IParameter* q : corruptionParams_->all) {
                params_->remove(q->path());
            }
            corruptionParams_.reset();
        }
        if (!corruption_.targets.empty()) {
            corruptionParams_ = registerCorruptionParameters(*params_, corruption_, "corruption/" + sanitise(prefix_));
            for (const params::IParameter* q : corruptionParams_->all) {
                registeredPaths_.push_back(q->path());
            }
        }
    }
    dirty_ = true; // the targets and the echo copies are made when the scene is flattened
}

// ADR-1873: this frame's corruption -- its finals, the field scale and the opening from the camera's distance to the
// focus, the previous frame's time for the velocity target; and the echo copies shown only while it acts.
void Composition::updateCorruption() {
    Corruption& live = scene_.corruption;
    const float prev = corruptionTime_;
    if (corruptionParams_) {
        applyCorruptionParameters(*corruptionParams_, corruption_, live);
    } else {
        live = corruption_;
    }
    // ADR-1895: a later leg opens at its own site
    if (portal_.hasEntry) {
        live.focus = portal_.entry;
        live.axis = portal_.entryAxis;
    }
    // Gate C: over a generated ground (lunarWorld) the focus's y is a height above that ground, as a portal's exit is
    if (lunar_.world) live.focus.y += lunar_.world->sample(live.focus.x, live.focus.z);
    // ADR-1895: the camera this world's journey is on (on a later leg the root's camera is only placed on the return
    // path at the end of the frame)
    glm::vec3 eye = scene_.camera.position;
    if (legs_.size() > 1 && activeLeg_ > 0) {
        if (const auto pose = ownCameraAt(currentTime_)) eye = pose->eye;
    }
    const float distance = glm::distance(eye, live.focus);
    live.liveAmount = corruptionFieldScale(live, distance);
    live.liveOpen = corruptionOpening(live, distance);
    // ADR-1885: once the camera has crossed this world's portal it is done (the world may be seen again later,
    // through another portal or on a return, without it)
    // (ADR-1895: the active leg's portal; after every leg is home there is none)
    if ((portalCrossing_ < 1e28 && currentTime_ >= portalCrossing_) ||
        (legs_.size() > 1 && legForTime(currentTime_) >= static_cast<int>(legs_.size()))) {
        live.liveAmount = 0.0f;
        live.liveOpen = 0.0f;
    }
    const auto now = static_cast<float>(currentTime_);
    live.prevTime = std::isfinite(prev) && prev <= now ? prev : now;
    corruptionTime_ = now;
    const bool active = live.active();
    // the opening's light: the seam's warm glow, then the other world's light as it opens, on the rock around it
    if (corruptionLight_ >= 0 && static_cast<std::size_t>(corruptionLight_) < scene_.lights.size()) {
        PunctualLight& l = scene_.lights[static_cast<std::size_t>(corruptionLight_)];
        const glm::vec3 axis = glm::length(live.axis) > 1e-6f ? glm::normalize(live.axis) : glm::vec3(0, 0, -1);
        l.position = live.focus - axis * 10.0f;
        const float o = live.liveOpen;
        l.intensity = live.light * (0.12f * live.liveAmount + o * o);
        l.color = glm::mix(live.glowColor, glm::vec3(0.85f, 0.88f, 0.95f), o);
    }
    for (const std::size_t i : corruptionEchoes_) {
        if (i < scene_.entities.size()) {
            scene_.entities[i].visible = active;
            scene_.entities[i].castsShadow = active;
        }
    }
}

void Composition::updateAttractorWorld() {
    AttractorWorldBlock& live = scene_.attractorWorld;
    if (!attractorWorld_.enabled) {
        live = AttractorWorldBlock{};
        return;
    }
    live.enabled = true;
    live.camera = attractorWorld_.camera;
    live.gen = attractorWorld_.gen;
    live.look = attractorWorld_.look;
    live.liveGen = attractorWorld_.gen;
    live.live = attractorWorld_.look;
    live.cameraMode = static_cast<int>(attractorWorld_.camera);
    if (attractorParams_) {
        applyAttractorWorldParameters(*attractorParams_, attractorWorld_, live);
    }
    // A structural change regenerates (never a look change). The world is shared: the authored block keeps it so a
    // rebuild does not regenerate, and the scene copy points at the same one.
    const auto install = [&](std::shared_ptr<const AttractorWorld> world) {
        attractorWorld_.world = std::move(world);
        log::info("attractorWorld: seed {} regenerated in {:.2f} s", attractorWorld_.world->gen.seed,
                  attractorWorld_.world->generateSeconds);
        cameraCutThisFrame_ = true; // a new world is a new picture: no temporal history across it
        ++cameraCutSerial_;
        dirty_ = true; // ADR-1857: its terrain meshes are part of the flattened scene
    };
    const std::uint64_t want = live.liveGen.hash();
    // ADR-1851: collect a finished worker; install it if it is still what the knobs ask for.
    if (attractorPending_.valid() &&
        attractorPending_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        auto world = attractorPending_.get();
        if (attractorPendingHash_ == want && (!attractorWorld_.world || attractorWorld_.world->hash != want)) {
            install(std::move(world));
        }
    }
    if ((!attractorWorld_.world || attractorWorld_.world->hash != want) && live.liveGen.validate()) {
        if (interactiveRebuildBudgetMs_ > 0.0 && attractorWorld_.world) {
            if (!attractorPending_.valid()) { // one at a time; a newer request starts when this one lands
                attractorPendingHash_ = want;
                attractorPending_ = std::async(std::launch::async, [gen = live.liveGen] { return acquireAttractorWorld(gen); });
            }
        } else {
            if (attractorPending_.valid()) {
                attractorPending_.wait(); // never leave a worker writing the cache under a synchronous generation
                (void)attractorPending_.get();
            }
            install(acquireAttractorWorld(live.liveGen));
        }
    }
    live.world = attractorWorld_.world;
    // ADR-1857: the key light follows the look parameters every frame (no rebuild)
    if (live.world && attractorSunLight_ >= 0 && static_cast<std::size_t>(attractorSunLight_) < scene_.lights.size()) {
        PunctualLight& sun = scene_.lights[static_cast<std::size_t>(attractorSunLight_)];
        sun.direction = -attractorSunDirection(*live.world, live.live);
        sun.intensity = attractorWorld_.sunLux * live.live.sunIntensity;
        sun.color = attractorSunColor(live.live);
        // ADR-1907: the key's shadow follows the look too
        sun.shadowBias = live.live.sunShadowBias >= 0.0f ? live.live.sunShadowBias : attractorWorld_.sunShadowBias;
        sun.contactShadow = live.live.sunContact > 0.5f;
        sun.castsShadow = live.live.sunCasts > 0.5f;
    }
    // ADR-1862: the program's audio-reactive inputs ride on the chunks' material emission (the `materialEmission`
    // input): r contour, g glow. The program writes its own emission, so the carrier is never drawn as itself.
    for (const std::size_t i : attractorChunks_) {
        if (i < scene_.entities.size()) {
            Material& m = scene_.entities[i].material;
            m.emissiveColor = glm::vec3(live.live.contour * live.live.contourGain, live.live.glow, 0.0f); // ADR-1894
            m.emissiveIntensity = 1.0f;
        }
    }
}

// ADR-1956: the flight. The table is built from the ground node's own tiles spec and pitch and the scene's moving
// ground (its authored terms; a route's extra amplitude is the spec's headroom, live rings its margin), and rebuilt only
// when one of those changes -- never per frame. The pose is then a lookup at the timeline's time: seek equals play.
void Composition::applyFlightCamera(float& fovDegrees) {
    flightRollDegrees_ = 0.0f;
    flightActive_ = false;
    if (ensureFlightTable() == nullptr) {
        return;
    }
    const FlightPose pose = flightPoseAt(flight_, flightTable_, currentTime_);
    scene_.camera.position = pose.eye;
    scene_.camera.target = pose.target;
    flightUp_ = pose.up;
    flightActive_ = true;
    scene_.camera.farPlane = std::max(scene_.camera.farPlane, 4000.0f);
    if (flight_.fov > 0.0f) {
        fovDegrees = flight_.fov;
    }
    flightRollDegrees_ = pose.rollDegrees;
}

const FlightTable* Composition::ensureFlightTable(bool evenDisabled) {
    if ((!flight_.enabled && !evenDisabled) || flight_.route.size() < 2) {
        return nullptr;
    }
    const ProceduralGeometry* ground = nullptr;
    for (const ProceduralGeometry& p : scene_.procedurals) {
        if (p.distribution.generator.isTiles() &&
            (flight_.ground.empty() || p.name == flight_.ground ||
             (p.name.size() > flight_.ground.size() && p.name.ends_with(flight_.ground)))) {
            ground = &p;
            break;
        }
    }
    if (ground == nullptr) {
        return nullptr;
    }
    const TileDynamics& dyn = volumeSetting_.tileDynamics;
    const glm::vec3 offset(ground->distributionTransform.matrix()[3]);
    // The key is cheap (no JSON per frame): the flight's and the moving ground's numbers, the tiles' own hash, the
    // pitch and the offset.
    std::uint64_t key = 1469598103934665603ull;
    const auto mix = [&key](float v) {
        key ^= std::bit_cast<std::uint32_t>(v);
        key *= 1099511628211ull;
    };
    for (const float v : {flight_.startTime, flight_.duration, flight_.speed, flight_.minClearance,
                          flight_.clearanceRadius, flight_.amplitudeHeadroom, flight_.climbRate, flight_.fallRate,
                          flight_.smoothing, flight_.groundSmoothing, flight_.lookAhead, flight_.pitchBias,
                          flight_.pitchMin, flight_.pitchMax, flight_.bankLimit, flight_.bankGain,
                          flight_.loop ? 1.0f : 0.0f, ground->distribution.generator.cellSize, offset.x, offset.y,
                          offset.z, dyn.amplitude, dyn.breathingAmplitude, dyn.breathingPeriod,
                          dyn.breathingWavelength, dyn.rolling.x, dyn.rolling.y, dyn.rings.amplitude, dyn.rings.speed,
                          dyn.rings.wavelength, dyn.rings.width, dyn.rings.decay}) {
        mix(v);
    }
    for (const FlightWaypoint& w : flight_.route) {
        mix(w.position.x);
        mix(w.position.y);
        mix(w.altitude);
        mix(w.speed);
    }
    for (const TileWave& w : dyn.waves) {
        for (const float v : {w.circular ? 1.0f : 0.0f, w.amplitude, w.wavelength, w.speed, w.direction, w.centre.x,
                              w.centre.y, w.sharpness, w.onLand, w.onWater, w.phase}) {
            mix(v);
        }
    }
    for (const TileEvent& e : dyn.events) {
        mix(e.time);
        mix(e.position.x);
        mix(e.position.y);
        mix(e.strength);
    }
    key ^= ground->distribution.generator.tiles.hash();
    key *= 1099511628211ull;
    for (const FlightWaypoint& w : flight_.route) {
        for (const float v : {w.from, w.to, w.offset, w.snapRadius, w.nadir, static_cast<float>(w.follow.size()),
                              static_cast<float>(w.snap.size()), w.follow.empty() ? 0.0f : static_cast<float>(w.follow[0]),
                              w.snap.empty() ? 0.0f : static_cast<float>(w.snap[0])}) {
            mix(v);
        }
    }
    if (key != flightKey_ || !flightTable_.valid()) {
        // named features (request 1979): resolved in the ground's own space, then back to the world
        FlightSpec local = flight_;
        for (FlightWaypoint& w : local.route) w.position -= glm::vec2(offset.x, offset.z);
        auto resolved = resolveFlightRoute(local, ground->distribution.generator.tiles);
        if (!resolved) {
            log::warn("flight: {}", resolved.error().message);
            flightKey_ = key;
            flightTable_ = {};
            return nullptr;
        }
        for (FlightWaypoint& w : resolved->route) w.position += glm::vec2(offset.x, offset.z);
        flightResolved_ = std::move(*resolved);
        const FlightGround tiles = tileFlightGround(ground->distribution.generator.tiles, dyn,
                                                    ground->distribution.generator.cellSize, flight_.amplitudeHeadroom);
        // world <-> the ground's generator space: a translation (the tiles' transform is never rotated or scaled)
        const FlightGround world = [tiles, offset](float x, float z, float t) {
            return tiles(x - offset.x, z - offset.z, t) + offset.y;
        };
        const auto built = std::chrono::steady_clock::now();
        flightTable_ = buildFlightTable(flightResolved_, world, flightLiveMargin(dyn, flight_.amplitudeHeadroom));
        flightKey_ = key;
        if (flightTable_.lap > 0.0f) { // ADR-2010
            log::info("flight: a looped route, {:.1f} s a lap; {} samples (three laps) in {:.0f} ms", flightTable_.lap,
                      flightTable_.eye.size(),
                      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - built).count());
        }
    }
    return flightTable_.valid() ? &flightTable_ : nullptr;
}

void Composition::applyAttractorCamera(float& fovDegrees) {
    attractorRollDegrees_ = 0.0f;
    const AttractorWorldBlock& a = scene_.attractorWorld;
    const auto mode = static_cast<AttractorCameraMode>(a.cameraMode);
    if (!a.active() || mode == AttractorCameraMode::Scene) {
        return;
    }
    const AttractorCameraPose pose = attractorCamera(*a.world, mode, currentTime_);
    scene_.camera.position = pose.eye;
    scene_.camera.target = pose.target;
    scene_.camera.farPlane = std::max(scene_.camera.farPlane, a.world->extent * 2.0f);
    fovDegrees = mode == AttractorCameraMode::Flight ? 44.0f : a.world->fovDeg; // the flight wants a wider lens
    attractorRollDegrees_ = pose.rollDegrees; // composed with camera/roll below
}

Result<void> Composition::addGrid(spatial::GridField grid) {
    if (auto ok = grid.validate(); !ok) {
        return ok;
    }
    for (const spatial::GridField& existing : grids_) {
        if (existing.name == grid.name) {
            return fail("grid '{}' already exists", grid.name);
        }
    }
    grids_.push_back(std::move(grid));
    if (params_ != nullptr) { // ADR-1122: a grid added after attach gets its behaviour knobs too
        gridParams_.push_back(registerGridParameters(*params_, grids_.back(),
                                                     "grid/" + sanitise(prefix_) + grids_.back().name + "/"));
        for (const params::IParameter* q : gridParams_.back().all) {
            registeredPaths_.push_back(q->path()); // so `unregisterParameters` frees them with the rest
        }
    }
    dirty_ = true;
    return {};
}

// ADR-074. Validated as a set, and all-or-nothing: a scene that declares a hero the director cannot
// use should say so at load rather than silently render without it. Note the deliberate absence of
// `dirty_ = true` -- see the header; heroes describe nodes that are already placed.
Result<void> Composition::setEffects(std::vector<world::EffectInstance> effects) {
    // The whole set or none of it (ADR-702, and the rule `setHeroes` follows): an effect whose id
    // collides with another's is two things writing one parameter path, and an effect dropped for
    // being invalid is an effect that never fires with nothing saying why.
    if (auto ok = world::validateEffects(effects); !ok) {
        return ok;
    }
    effects_ = std::move(effects);
    // Deliberately no `dirty_`: an effect places nothing, occludes nothing and is not an obstacle,
    // so there is nothing for a flatten to do. What reads them is the Engine, per frame.
    return {};
}

// ADR-278. The whole set or none of it, for the reason `setEffects` states: a duplicate name is
// two lights that cannot be told apart in a warning, in an overlay or in a parameter path. Unlike
// the effects this *is* dirty -- a light is part of the picture, and `rebuild` is where the picture
// is assembled.
// ADR-358. `direction` is the direction the light TRAVELS; the angles describe where it comes
// FROM, which is the half a person can point at. Azimuth is measured clockwise from +Z through +X
// so that 0 and 90 land on the two axes a scene file is usually written against, and elevation is
// signed from the horizon. A light travelling straight down comes from elevation +90, where the
// azimuth is degenerate and is reported as whatever the horizontal components say -- 0 for a
// perfectly vertical light, which is the only value that round-trips.
void Composition::lightAngles(const glm::vec3& travelDirection, float& azimuthDegrees,
                              float& elevationDegrees) {
    const float length = glm::length(travelDirection);
    const glm::vec3 toSource = length > 1e-6f ? -travelDirection / length : glm::vec3(0.0f, 1.0f, 0.0f);
    elevationDegrees = glm::degrees(std::asin(std::clamp(toSource.y, -1.0f, 1.0f)));
    azimuthDegrees = glm::degrees(std::atan2(toSource.x, toSource.z));
}

glm::vec3 Composition::lightDirectionFromAngles(float azimuthDegrees, float elevationDegrees) {
    const float a = glm::radians(azimuthDegrees);
    const float e = glm::radians(std::clamp(elevationDegrees, -89.99f, 89.99f));
    const float c = std::cos(e);
    return -glm::vec3(c * std::sin(a), std::sin(e), c * std::cos(a));
}

// A light's identity, derived from its display name when the file gave none. See the note on
// `AuthoredLight` for why the two are separate at all.
std::string Composition::authoredLightId(const AuthoredLight& light) {
    return light.id.empty() ? sanitise(light.light.name) : light.id;
}

std::string Composition::uniqueAuthoredLightId(std::string_view name, std::span<const std::string> taken) {
    const std::string base = sanitise(std::string(name));
    const auto used = [&](const std::string& candidate) {
        return std::find(taken.begin(), taken.end(), candidate) != taken.end();
    };
    if (!base.empty() && !used(base)) {
        return base;
    }
    // Suffixed rather than randomised, because an id reaches a project file and a person reading
    // `lights/fill-2/intensity` can tell which light that is.
    const std::string stem = base.empty() ? std::string("light") : base;
    for (int n = 2; n < 100000; ++n) {
        std::string candidate = stem + "-" + std::to_string(n);
        if (!used(candidate)) {
            return candidate;
        }
    }
    return stem;
}

Result<void> Composition::setAuthoredLights(std::vector<AuthoredLight> lights) {
    for (std::size_t i = 0; i < lights.size(); ++i) {
        if (lights[i].light.name.empty()) {
            return fail("lights[{}]: a light needs a name", i);
        }
        // The id is stamped here rather than left to be re-derived at every use, so that
        // `authoredLights()` is self-describing and nothing downstream has to remember the rule.
        if (lights[i].id.empty()) {
            lights[i].id = sanitise(lights[i].light.name);
        }
        // `ecology.glow.` is reserved, and this guard is the whole of what stands between a user
        // and a genuinely nasty failure. `updateEcologyLights` removes last frame's glow by
        // `std::erase_if` over **all** of `scene_.lights` on this name prefix -- not over the
        // ecology range -- so an authored light called "ecology.glow.x" would be deleted on the
        // first frame the ecology produced anything, AND would shift every authored light after it
        // relative to `authoredLightFirst_`, leaving the parameter block driving the wrong light.
        // It was unreachable while only a text editor could name a light. A Lights panel is exactly
        // what makes it reachable, so it is refused here rather than left as a trap.
        // Normalised here as well as in the reader, so a light built in C++ and the same light
        // round-tripped through a file are the same light. They were not: `PunctualLight`'s default
        // direction is (-0.4, -1, -0.35), which is 1.1435 long, so a parsed light carried a unit
        // vector and a constructed one did not -- and `toJson` then wrote `direction` for one and
        // omitted it for the other. That made a light added in the editor differ from its own
        // serialisation, which is the difference `authoredLightsAgainst` is measuring.
        if (glm::length(lights[i].light.direction) > 1e-6f) {
            lights[i].light.direction = glm::normalize(lights[i].light.direction);
        }
        if (lights[i].light.name.starts_with(kEcologyLightPrefix)) {
            return fail("lights[{}]: '{}' is reserved for the procedural ecology; choose another name",
                        i, lights[i].light.name);
        }
        for (std::size_t k = 0; k < i; ++k) {
            // Ids must be unique because they are the parameter path: two lights answering to
            // `lights/key/intensity` is one knob driving whichever the loop reaches last.
            if (lights[k].id == lights[i].id) {
                return fail("lights[{}]: duplicate light id '{}'", i, lights[i].id);
            }
            // Names too, and this is a narrower claim than it looks. Under a stable id a display
            // name could be anything, but `DayNight` binds its sun and its moon to lights **by
            // name** (`sunLight`, `moonLight`), so two lights called "moon" is an ambiguity with a
            // silent winner. Relaxing this means moving that binding onto ids first.
            if (lights[k].light.name == lights[i].light.name) {
                return fail("lights[{}]: duplicate light name '{}'", i, lights[i].light.name);
            }
        }
    }
    // The knobs belong to the lights, so a new set of lights is a new set of knobs. Unregistered
    // against the OLD names first -- `unregisterAuthoredLightParameters` walks `authoredLights_` --
    // or the previous rig's paths stay in the set for ever, which is how a parameter panel comes to
    // list a light the scene no longer has (ADR-358).
    const bool attached = params_ != nullptr;
    if (attached) {
        unregisterAuthoredLightParameters();
    }
    authoredLights_ = std::move(lights);
    authoredLightsRest_ = authoredLights_;
    if (attached) {
        registerAuthoredLightParameters(*params_);
    }
    dirty_ = true;
    return {};
}

nlohmann::json Composition::materialTexturesJson() const {
    json out = json::object();
    for (const auto& node : nodes_) {
        if (node && !node->materialTextures.empty()) {
            out[node->name] = materialTexturesToJson(node->materialTextures);
        }
    }
    return out;
}

Result<void> Composition::setMaterialTexturesJson(const nlohmann::json& all) {
    if (!all.is_object()) {
        return fail("materialTextures: expected an object of node name -> maps");
    }
    std::map<std::string, std::vector<CompositionNode::MaterialTextures>> parsed;
    for (const auto& [name, block] : all.items()) {
        if (findNode(name) == nullptr) {
            return fail("materialTextures: no node named '{}'", name);
        }
        auto read = materialTexturesFromJson(block, name, findNode(name)->kind == NodeKind::Terrain);
        if (!read) {
            return std::unexpected(read.error());
        }
        parsed[name] = std::move(*read);
    }
    for (auto& node : nodes_) {
        if (!node) {
            continue;
        }
        const auto it = parsed.find(node->name);
        node->materialTextures = it == parsed.end() ? std::vector<CompositionNode::MaterialTextures>{} : it->second;
    }
    dirty_ = true;
    return {};
}

Result<void> Composition::setHeroes(std::vector<world::HeroPoint> heroes) {
    for (std::size_t i = 0; i < heroes.size(); ++i) {
        if (auto ok = heroes[i].validate(); !ok) {
            return std::unexpected(ok.error());
        }
        // Names are how everything downstream refers to a hero -- a focus request, a reaction
        // profile installed against it, a director's choice of subject. Two heroes called the same
        // thing would make every one of those ambiguous, and the ambiguity would surface as the
        // wrong object being framed rather than as an error.
        for (std::size_t j = 0; j < i; ++j) {
            if (heroes[j].name == heroes[i].name) {
                return fail("hero '{}' is declared twice", heroes[i].name);
            }
        }
    }
    heroes_ = std::move(heroes);
    // Anchored where their objects stand *now*, so the first sync after this reports no motion. A
    // hero declared at the same moment its object is placed must not read as having been dragged.
    heroAnchors_.assign(heroes_.size(), std::nullopt);
    for (std::size_t i = 0; i < heroes_.size(); ++i) {
        if (const CompositionNode* node = findNode(heroes_[i].name)) {
            heroAnchors_[i] = nodeWorldTransform(*node).position;
        }
    }
    // The authored positions start as the ones the file gave, which is the whole point: this is
    // the value `toJson` writes back, so it must survive everything the simulation does. The base
    // anchors are deliberately left unadopted -- see their declaration.
    heroBasePositions_.resize(heroes_.size());
    for (std::size_t i = 0; i < heroes_.size(); ++i) {
        heroBasePositions_[i] = heroes_[i].position;
    }
    heroBaseAnchors_.assign(heroes_.size(), std::nullopt);
    heroMotionPending_ = false;
    ++heroRevision_;
    // ADR-193: a hero is an obstacle. `rebuild()` is the only thing that calls
    // `obstaclesFromHeroes`, so a hero declared without one is a solid the navigation layer never
    // hears about -- the director frames it, the editor draws its ring, and walkers stroll through
    // it. Heroes are declared rarely and a flatten is expensive, but a flatten that does not happen
    // is a world that disagrees with itself.
    dirty_ = true;
    return {};
}

std::vector<world::HeroPoint> Composition::authoredHeroes() const {
    std::vector<world::HeroPoint> out = heroes_;
    for (std::size_t i = 0; i < out.size() && i < heroBasePositions_.size(); ++i) {
        out[i].position = heroBasePositions_[i];
    }
    return out;
}

// A hero describes an object that is already placed (ADR-074), so moving the object has to move the
// description with it. Before this it did not: the position was a snapshot taken at declaration, so
// dragging a hero's object left the director framing the empty space it used to occupy, and the
// editor's own hero mark stayed behind on the ground.
//
// Translation only, and by delta. A hero's position is allowed to sit somewhere other than the
// middle of its object -- an authored one deliberately does -- so re-measuring from the bounds would
// silently discard that. Size is not followed either: scaling an object is a rarer, more deliberate
// act than moving it, and re-measuring `radius` and `height` would overwrite numbers a person may
// have chosen. Undeclaring and declaring again is the way to take a fresh measurement.
//
// A hero that names an assembly rather than a node has no anchor and is left alone; there is no one
// object whose movement would be the assembly's.
void Composition::syncHeroesToNodes() {
    if (heroes_.empty()) {
        return;
    }
    heroAnchors_.resize(heroes_.size());
    heroBaseAnchors_.resize(heroes_.size());
    heroBasePositions_.resize(heroes_.size());
    bool moved = false;
    for (std::size_t i = 0; i < heroes_.size(); ++i) {
        const CompositionNode* node = findNode(heroes_[i].name);
        if (node == nullptr) {
            heroAnchors_[i].reset();
            heroBaseAnchors_[i].reset();
            continue;
        }
        // The authoring half, independent of the live half below. Only a change to the node's
        // *base* -- an author moving it -- carries the hero's authored position with it.
        const glm::vec3 base = nodeWorldBaseTransform(*node).position;
        if (!heroBaseAnchors_[i]) {
            heroBaseAnchors_[i] = base;
        } else {
            const glm::vec3 baseDelta = base - *heroBaseAnchors_[i];
            if (glm::dot(baseDelta, baseDelta) >= 1e-8f) {
                heroBasePositions_[i] += baseDelta;
                heroBaseAnchors_[i] = base;
            }
        }
        const glm::vec3 at = nodeWorldTransform(*node).position;
        if (!heroAnchors_[i]) {
            // First sight of this node: adopt where it is without moving the hero. A node that
            // arrives later -- an undone deletion, a renamed object -- must not teleport the hero
            // by the whole distance between them.
            heroAnchors_[i] = at;
            continue;
        }
        const glm::vec3 delta = at - *heroAnchors_[i];
        if (glm::dot(delta, delta) < 1e-8f) {
            continue;
        }
        heroes_[i].position += delta;
        heroAnchors_[i] = at;
        moved = true;
    }
    if (moved) {
        markHeroesMoved();
        return;
    }
    settleHeroes();
}

void Composition::setAimFollow(std::vector<AimFollow> shots) { aimFollow_ = std::move(shots); }

// ADR-217. Resolving the actor's hero name happens here, once, rather than in the camera director:
// the chain scenario -> actor -> body entity -> node is staging's business and the camera has no
// reason to learn it. A scenario or an actor that is not there leaves the hero empty, which makes
// the whole feature inert rather than wrong.

// The aim, and only the aim.
//
// Not the position: the camera's path is the bake, and moving it would be re-cutting the shot one
// frame at a time -- the distance to the subject, the framing, the clearance the path was lifted to
// keep, all of it is in those keys. What a walking hero breaks is which way the camera is pointed,
// and that is one vector.
//
// An offset from where the hero stood at the cut, rather than the hero's position outright. Two
// reasons, both of them things that would otherwise be lost: the shot may not have been aimed at the
// hero's centre (a look mode can aim ahead of it, or hold a direction), and the bake lifts keys
// clear of terrain and canopy. Adding the hero's *movement* to whatever the keys say keeps both.
void Composition::applyDirectedAim() {
    if (aimFollow_.empty() || heroes_.empty()) {
        return;
    }
    // ADR-245: the aim-follow table and the ADR-217 hold are the *Auto-director's* mechanisms --
    // they nudge the shot it baked onto the main camera. While an authored or event camera has the
    // frame, that shot is not what is on screen, and dragging its aim would move a camera nobody
    // pointed at the heroes. The main camera keeps them; every other camera is left alone.
    if (activeCamera_.camera != kMainCamera || activeCamera_.blending()) {
        return;
    }
    // Free mode only. The other two place the camera themselves -- an orbit around the root, a
    // spline the author drew -- and a directed sequence always writes mode 1, so this is asking
    // whether the shot on the timeline is still the one driving the camera.
    if ((cameraMode_ != nullptr ? cameraMode_->value() : cameraModeSetting_) != 1) {
        return;
    }
    const AimFollow* active = nullptr;
    for (const AimFollow& shot : aimFollow_) {
        if (currentTime_ >= shot.startSeconds && currentTime_ < shot.endSeconds) {
            active = &shot;
            break;
        }
    }
    // How far a shot's hero has walked since the cut. A hero that was unstarred or renamed since
    // the cut leaves the shot the aim it was baked with, which is the last place that hero was known
    // to be -- a stale table is inert.
    const auto walkedSinceCut = [&](const AimFollow& shot) -> std::optional<glm::vec3> {
        const auto hero = std::find_if(heroes_.begin(), heroes_.end(),
                                       [&](const world::HeroPoint& h) { return h.name == shot.hero; });
        if (hero == heroes_.end()) {
            return std::nullopt;
        }
        return hero->position - shot.heroAtCut;
    };
    const auto ease = [](double u) {
        u = std::clamp(u, 0.0, 1.0);
        return static_cast<float>(u * u * (3.0 - (2.0 * u)));
    };
    // ADR-891: a continuous take's boundaries are joins, not cuts. Across one, the offset is handed
    // from the outgoing shot's to the incoming one's over the join, rather than dropped. Both ends
    // are read from where the heroes are *now*, so this stays a function of the playhead and the
    // world: a scrub lands on the same aim a play does, with no memory of the frame before.
    std::optional<glm::vec3> raw;
    if (active != nullptr) {
        raw = walkedSinceCut(*active);
        const double into = currentTime_ - active->startSeconds;
        if (active->joinInSeconds > 0.0 && into < active->joinInSeconds) {
            glm::vec3 from(0.0f);
            for (const AimFollow& shot : aimFollow_) {
                if (&shot != active && std::abs(shot.endSeconds - active->startSeconds) < 1e-6) {
                    from = walkedSinceCut(shot).value_or(glm::vec3(0.0f));
                    break;
                }
            }
            raw = glm::mix(from, raw.value_or(glm::vec3(0.0f)), ease(into / active->joinInSeconds));
        }
    } else {
        // Between follow entries: a shot that aims down its move rather than at a subject. After
        // a join, the last subject's offset is let go over the join rather than in one frame.
        for (const AimFollow& shot : aimFollow_) {
            const double after = currentTime_ - shot.endSeconds;
            if (shot.joinOutSeconds > 0.0 && after >= 0.0 && after < shot.joinOutSeconds) {
                if (const auto walked = walkedSinceCut(shot)) {
                    raw = *walked * (1.0f - ease(after / shot.joinOutSeconds));
                }
                break;
            }
        }
    }
    if (raw.has_value()) {
        // ADR-890: the nudge belongs to the film's main camera, so it lands only on a frame that
        // *is* the film's. This runs after `applyViewportView` (it has to: the hero has only just
        // moved), which put the editor's viewpoint or a looked-through rig on screen if the person
        // asked for one -- and adding the hero's walk to that is the director steering a camera it
        // does not own: "I have control of the camera and it is still moved by the director".
        //
        // ADR-911: unfiltered. The one-pole smoother that sat here (ADR-245's
        // `aimFollowSmoothingMs`) integrated across frames, so it was not seek-exact, and nothing
        // could reach it: its constant defaulted to 0 and no file, tool or panel ever set it. It
        // was removed rather than kept as a knob nobody can turn.
        if (!viewportOwnsFrame_) {
            scene_.camera.target += *raw;
        }
    }
}

// The two halves of the debounce, shared by "a hero followed its object" and "somebody edited one".
void Composition::markHeroesMoved() {
    // Everything that reads a hero's *position* -- the editor's mark, the clearance field, the
    // obstacles entities walk around -- is already correct, because it reads `heroes_`. Only the
    // revision waits, because the one thing that is expensive to redo is the directed shot.
    heroMotionPending_ = true;
    heroSettleAt_ = currentTime_ + heroSettleSeconds_;
}

void Composition::settleHeroes() {
    if (heroMotionPending_ && currentTime_ >= heroSettleAt_) {
        heroMotionPending_ = false;
        ++heroPlacementRevision_;
    }
}

Result<void> Composition::editHero(const std::string& name, const world::HeroPoint& value) {
    const auto it = std::find_if(heroes_.begin(), heroes_.end(),
                                 [&](const world::HeroPoint& h) { return h.name == name; });
    if (it == heroes_.end()) {
        return fail("no hero called '{}'", name);
    }
    if (value.name != name) {
        // Renaming is a change to the *set*: it decides which object the hero stands on and whether
        // two heroes now collide. `setHeroes` is where that is checked.
        return fail("hero '{}' cannot be renamed here", name);
    }
    if (auto ok = value.validate(); !ok) {
        return ok;
    }
    const std::size_t index = static_cast<std::size_t>(std::distance(heroes_.begin(), it));
    *it = value;
    // An authoring edit, so it writes the authored position as well as the live one -- otherwise
    // moving a hero in the editor would be discarded by the next save.
    if (index < heroBasePositions_.size()) {
        heroBasePositions_[index] = value.position;
    }
    if (index < heroBaseAnchors_.size()) {
        // Re-adopt: the hero has been placed outright, so whatever offset it had from its node is
        // replaced rather than carried.
        heroBaseAnchors_[index].reset();
    }
    markHeroesMoved();
    return {};
}

Result<void> Composition::setEntities(std::vector<entity::EntityDesc> entities) {
    for (std::size_t i = 0; i < entities.size(); ++i) {
        if (entities[i].name.empty()) {
            return fail("entities[{}] has no name", i);
        }
        for (std::size_t k = 0; k < i; ++k) {
            if (entities[k].name == entities[i].name) {
                return fail("entity '{}' is declared twice", entities[i].name);
            }
        }
    }
    entityDescs_ = std::move(entities);
    if (params_ != nullptr) {
        installEntities();
    }
    return {};
}

Result<void> Composition::setStaging(stage::StagingDesc staging) {
    stagingDesc_ = std::move(staging);
    if (params_ != nullptr) {
        staging_.unregisterParameters(*params_);
    }
    if (auto ok = staging_.setDesc(stagingDesc_); !ok) {
        return ok;
    }
    if (params_ != nullptr) {
        staging_.registerParameters(*params_, prefix_ + "staging/");
    }
    return {};
}

namespace {

// What somebody set of the parameters under `prefix`, across their being registered again (ADR-3276).
class SetValues {
public:
    SetValues(const params::ParameterSet& params, std::string prefix) : prefix_(std::move(prefix)) {
        for (const params::IParameter* p : params.ordered()) {
            // A property's value (`state/`) is the entity's own, which puts it back itself.
            if (!p->path().starts_with(prefix_) || p->path().find("/state/", prefix_.size()) != std::string::npos) {
                continue;
            }
            Value v{p->path(), {}, {}};
            for (std::size_t i = 0; i < p->componentCount(); ++i) {
                v.set.push_back(p->baseComponent(i));
                v.described.push_back(p->defaultComponent(i));
            }
            if (v.set != v.described) {
                values_.push_back(std::move(v));
            }
        }
    }
    // Where the description still says what it said: one that has changed since is the later word.
    void putBack(params::ParameterSet& params) const {
        for (const Value& v : values_) {
            params::IParameter* p = params.find(v.path);
            if (p == nullptr || p->componentCount() != v.set.size()) {
                continue;
            }
            bool same = true;
            for (std::size_t i = 0; i < v.set.size(); ++i) {
                same = same && p->defaultComponent(i) == v.described[i];
            }
            if (!same) {
                continue;
            }
            for (std::size_t i = 0; i < v.set.size(); ++i) {
                p->setBaseComponent(i, v.set[i]);
            }
            p->resetFinal();
        }
    }

private:
    struct Value {
        std::string path;
        std::vector<float> set;
        std::vector<float> described;
    };
    std::string prefix_;
    std::vector<Value> values_;
};

} // namespace

void Composition::installEntities() {
    if (params_ == nullptr) {
        return;
    }
    if (dirty_) {
        // Material part names and node anchors are both products of a rebuild, and an entity bound
        // against a stale one binds to the wrong thing.
        rebuild();
    }
    // A project's values are in place before its characters are set up over its nodes, and an edit may set them up again.
    const SetValues behaviour(*params_, prefix_ + "entity/");
    const SetValues staged(*params_, prefix_ + "staging/");
    entityWorld_.unregisterParameters(*params_);
    entityWorld_.setEntities(entityDescs_, worldSeed());

    // What the entity layer is allowed to know about this composition: for every node, where its
    // transform parameters live, where its material knobs live, what its material parts are called
    // and where the scene put it.
    std::vector<entity::NodeBinding> bindings;
    bindings.reserve(nodes_.size());
    std::vector<std::pair<std::string, glm::vec3>> landmarks;
    std::vector<std::string> terrainLandmarks;
    std::vector<std::pair<std::string, std::vector<std::string>>> landmarkTags; // ADR-833
    landmarks.reserve(nodes_.size() + heroes_.size());
    for (const auto& nodePtr : nodes_) {
        const CompositionNode& node = *nodePtr;
        entity::NodeBinding binding;
        binding.node = node.name;
        binding.exists = true;
        binding.transformPrefix = prefix_ + "nodes/" + node.name + "/";
        if (node.kind == NodeKind::Procedural) {
            binding.geometryPrefix = "procedural/" + sanitise(prefix_) + node.name + "/";
        } else if (node.kind == NodeKind::Particles) {
            // Particle knobs are registered under the system's name rather than the node's path
            // (registerParticleParameters takes no prefix), and the system is named for the node.
            binding.geometryPrefix = "particles/" + sanitise(prefix_) + node.name + "/";
        }
        binding.partNames = node.materialPartNames;
        // From the **bases**: see `nodeWorldBaseTransform`. An anchor is an authoring fact, and
        // reading it off this instant's finals made it depend on when the bindings happened to be
        // taken relative to a project load.
        const Transform placed = nodeWorldBaseTransform(node);
        binding.anchor = placed.position;
        // The facing half of the anchor (ADR-240). Read off the composed orientation rather than
        // off the euler parameter, so a node placed under a rotated parent reports the direction it
        // actually points -- which is the same rule `anchor` already follows for position.
        const glm::vec3 forward = placed.rotation * glm::vec3(0.0f, 0.0f, 1.0f);
        binding.facing = std::atan2(forward.x, forward.z);
        landmarks.emplace_back(node.name, binding.anchor);
        if (std::vector<std::string> words = semanticTagsOf(node); !words.empty()) {
            landmarkTags.emplace_back(node.name, std::move(words)); // ADR-833
        }
        // Phase D §23: a terrain is the ground itself, not a place on it -- both aliens of the
        // autonomy demo opened by walking "to the ground". It stays in the landmark list (the
        // pre-Phase-D deciders and their golden traces read it) and is *tagged* "terrain", by what
        // the node is and never by its name, so an aware decider can refuse it.
        if (node.kind == NodeKind::Terrain) {
            terrainLandmarks.push_back(node.name);
        }
        bindings.push_back(std::move(binding));
    }
    // Heroes are landmarks too: "look at the elder" is the natural thing for an author to write,
    // and a hero's declared height is what makes a character look at its crown rather than its
    // roots.
    for (const world::HeroPoint& hero : heroes_) {
        landmarks.emplace_back(hero.name, hero.position + glm::vec3(0.0f, hero.height * 0.5f, 0.0f));
    }
    entityWorld_.setBindings(std::move(bindings));
    entityWorld_.setTerrainLandmarks(std::move(terrainLandmarks));
    entityWorld_.setLandmarkTags(std::move(landmarkTags));
    entityWorld_.setLandmarks(std::move(landmarks));

    // The ground an entity walks on is the ground the terrain was built from -- the same WorldMap
    // and the same ecology -- so a walker can never be above or below the surface it is standing
    // on, and never needs a second description of it kept in step by hand.
    entityWorld_.setNavigator(buildNavigator());
    entityWorld_.setExtraInterestPoints(glowInterestPoints());
    // Phase D §26: how far each named world event carries, as the scene authored it.
    entityWorld_.setEventProfiles(eventProfiles_);

    // Fields go in here rather than in a pass of their own, because they bind against the same node
    // table, the same landmarks and the same entity set -- a field that resolved its source against
    // a stale anchor is the same bug as an entity bound to a stale material part. Before
    // registerParameters, because a field's knobs are parameters too and a scene swap has just
    // cleared the ones it had; bind() is what matches fields to entities once the anchors are set.
    entityWorld_.setFields(fieldDescs_);
    entityWorld_.registerParameters(*params_, prefix_ + "entity/");
    behaviour.putBack(*params_);
    entityWorld_.bind(*params_, prefix_ + "entity/");

    // The director's knobs, registered here for the same reason a field's are: a scene swap has
    // just cleared them, and a track or a route bound before its target exists is a track that does
    // nothing, silently, for ever (ADR-075).
    staging_.unregisterParameters(*params_);
    if (auto ok = staging_.setDesc(stagingDesc_); !ok) {
        entityWorld_.recordProblems({ok.error().message});
        log::warn("staging: {}", ok.error().message);
    }
    staging_.registerParameters(*params_, prefix_ + "staging/");
    staged.putBack(*params_);

    // Hand every entity that declared clips a sink onto the node's rig. An entity that declared
    // none gets one too and it does nothing -- which is the point: a craft, a rock and a character
    // are the same kind of thing here, and only the data says which.
    animationSinks_.clear();
    matchAssets_.clear();
    for (const entity::EntityDesc& desc : entityDescs_) {
        entity::Entity* live = entityWorld_.find(desc.name);
        if (live == nullptr) {
            continue;
        }
        animationSinks_.push_back(std::make_unique<AnimationSink>(*this, desc.driven(), *live));
        live->setPoseSink(animationSinks_.back().get());
        // ADR-274: and the other half of the same seam. `setSkeleton` had zero call sites for as
        // long as it existed, which is why every socket in this engine silently rode the entity's
        // own frame. One line, and it is the line between the engine and every socket, attachment,
        // carried prop and aim.
        live->setSkeleton(animationSinks_.back().get());
        // Phase B. The chain the entity advances, and the sink draws from. Installed
        // unconditionally for the same reason `setSkeleton` is: whether a body opted in is a
        // question `Entity::advanceMotion` answers per frame, and a pointer installed only for
        // opted-in bodies would have to be reinstalled every time a scene was edited.
        live->setMotionChain(&animationSinks_.back()->chain());
        // ADR-337: the third. Installed unconditionally, like the other two, because whether a
        // clip was opted in is a question about the *rig* -- which may not be built yet when this
        // runs -- and the source answers "nothing" for a body playing a clip nobody named. A
        // source that were only installed for opted-in bodies would have to be re-installed every
        // time a scene was edited, and the honest default here is the cheap one.
        live->setRootMotionSource(animationSinks_.back().get());
    }

    // ADR-337: a root-motion opt-in on a node **no entity drives** deletes motion instead of
    // transferring it. There is nothing to hand the displacement to, so the compensation lands on
    // the pose and the clip's travel simply disappears -- a body that used to descend stands
    // still. It is precisely the class of silent wrongness ADR-274 charged a metre for, so it is
    // named at load rather than discovered in a render.
    for (const auto& nodePtr : nodes_) {
        if (nodePtr->animation.rootMotion.empty()) {
            continue;
        }
        const bool driven = std::any_of(entityDescs_.begin(), entityDescs_.end(),
                                        [&](const entity::EntityDesc& d) {
                                            return d.driven() == nodePtr->name;
                                        });
        if (!driven) {
            log::warn("node '{}': root motion is opted in for {} clip(s) but no entity drives this "
                      "node, so the displacement has nowhere to go and is removed from the pose "
                      "rather than handed to a body",
                      nodePtr->name, nodePtr->animation.rootMotion.size());
        }
    }

    fieldRoutesChecked_ = false; // the "a route cannot drive a field knob" scan runs again
    for (const std::string& line : entityWorld_.fieldReport()) {
        // Unconditional, at info. Which determinism guarantee a field has (ADR-091) is a thing an
        // author has to be able to read rather than infer, and a line that is only printed when
        // something is wrong is a line nobody learns to look for.
        log::info("composition '{}': {}", name_, line);
    }

    if (modulator_ != nullptr) {
        auto& routes = modulator_->routes();
        routes.erase(std::remove_if(routes.begin(), routes.end(),
                                    [](const params::ModRoute& r) { return r.fromEntity; }),
                     routes.end());
        std::vector<std::string> problems;
        std::size_t installed = 0;
        for (params::ModRoute& route : entityWorld_.compileReactions(*params_, problems)) {
            route.fromEntity = true;
            modulator_->addRoute(std::move(route));
            ++installed;
        }
        if (!entityWorld_.empty()) {
            // Say what was installed, not only what failed. "No warnings" and "nothing happened"
            // look identical in a log, and this project has shipped the second while reading it as
            // the first.
            log::info("composition '{}': {} entit{} installed, {} reaction{} bound, {} unresolved",
                      name_, entityWorld_.size(), entityWorld_.size() == 1 ? "y" : "ies",
                      installed, installed == 1 ? "" : "s", problems.size());
        }
        for (const std::string& problem : problems) {
            // Loud, by name, with the candidates that were tried. A reaction that resolves to
            // nothing is a feature that does nothing and says nothing, and this project has
            // shipped five of those.
            log::warn("{}", problem);
        }
        entityWorld_.recordProblems(problems);
    }
}

// ADR-833 (Phase D §25): the words a node contributes to the world's semantics. What the author
// wrote, then what the node demonstrably is -- a generated procedural is named for its generator
// ("mushroom"), which is a fact of the data rather than a guess from the node's name (§66). A
// terrain is "terrain" already, by `setTerrainLandmarks`.
std::vector<std::string> semanticTagsOf(const CompositionNode& node) {
    std::vector<std::string> out = node.tags;
    if (node.kind == NodeKind::Procedural) {
        const std::string& generator = node.procedural.source.generated.generator;
        if (!generator.empty() && std::find(out.begin(), out.end(), generator) == out.end()) {
            out.push_back(generator);
        }
    }
    return out;
}

std::vector<entity::InterestPoint> Composition::glowInterestPoints() const {
    // §6 lists glowing plants first among the things a character should find interesting, and this
    // world has tens of thousands of them. The lighting pass already reduced each patch to one soft
    // emitter (ADR-053), and a patch is exactly the right granularity: a character walks to a
    // glowing hollow, not to an individual mushroom.
    std::vector<entity::InterestPoint> out;
    for (const auto& nodePtr : nodes_) {
        if (nodePtr->kind != NodeKind::Terrain || nodePtr->glow.empty()) {
            continue;
        }
        for (const world::GlowCluster& cluster : nodePtr->glow) {
            entity::InterestPoint point;
            point.position = cluster.position;
            point.kind = entity::InterestKind::Glow;
            point.weight = cluster.power;
            out.push_back(point);
        }
    }
    if (out.empty()) {
        return out;
    }
    // The brightest, and only a handful of them. A weighted pick over nine thousand near-identical
    // candidates is a uniform pick with extra steps, and it would drown every other kind of
    // interest in the registry.
    constexpr std::size_t kMaxGlow = 96;
    std::sort(out.begin(), out.end(), [](const entity::InterestPoint& a, const entity::InterestPoint& b) {
        if (a.weight != b.weight) {
            return a.weight > b.weight;
        }
        // A deterministic tie-break, so two builds of the same world offer the same places.
        if (a.position.x != b.position.x) {
            return a.position.x < b.position.x;
        }
        return a.position.z < b.position.z;
    });
    if (out.size() > kMaxGlow) {
        out.resize(kMaxGlow);
    }
    // Normalised, so "how bright" stays a preference between glowing places and does not make one
    // patch a thousand times likelier than every landmark in the world.
    const float peak = std::max(out.front().weight, 1e-6f);
    for (entity::InterestPoint& point : out) {
        point.weight = 0.35f + 0.65f * (point.weight / peak);
    }
    return out;
}

entity::Navigator Composition::buildNavigator() const {
    for (const auto& nodePtr : nodes_) {
        if (nodePtr->kind != NodeKind::Terrain) {
            continue;
        }
        world::ClearanceField field;
        field.map = &nodePtr->worldMap;
        field.ecology = &nodePtr->ecology;
        // ADR-349, and the second half of it: the obstacle field is not the only place a hero is a
        // solid. `TerrainQuery::at` asks `ClearanceField::heroPenetration` and answers `InsideHero`
        // inside `radius + cameraRadius` of any hero, so a starred character was a 1.5 m no-stand
        // zone centred on its own feet and *every* query at its own position said "not navigable".
        // A **walker's** clearance field therefore excludes the heroes that entities drive. The
        // camera's does not and must not: a camera flying through a character is a real artefact,
        // and this field is built here, for this navigator, and is not the one the camera reads.
        walkerHeroes_.clear();
        walkerHeroes_.reserve(heroes_.size());
        for (const world::HeroPoint& hero : heroes_) {
            const bool driven = std::any_of(
                entityDescs_.begin(), entityDescs_.end(),
                [&](const entity::EntityDesc& e) { return e.driven() == hero.name; });
            if (!driven) {
                walkerHeroes_.push_back(hero);
            }
        }
        field.heroes = walkerHeroes_;
        // A walker is not a camera: it stands on the ground rather than clearing it, and its
        // personal space is its own width rather than a near plane.
        field.cameraRadius = 0.6f;
        field.groundClearance = 0.0f;
        entity::Navigator nav(&nodePtr->worldMap, field);
        // Before the grid is built, because the wade band decides what the grid calls walkable.
        // Setting it afterwards would bake a graph that stops at the waterline and then hand it to
        // a walker that does not, which is the two halves of the same question disagreeing.
        // ADR-199: and the body's own width, for the same reason. The grid already inflates every
        // solid by a body radius before deciding which cells are blocked -- it just used the
        // *world's* default of 0.45 m, a person. Glowmere's inhabitants are six metres tall with a
        // 2.4 m radius, so every path was planned through gaps they do not fit in and the per-frame
        // penetration resolve then fought the walk: `sage` spent one unbroken stretch of 62 seconds
        // playing a walk cycle and going nowhere.
        if (navWadeDepth_ > 0.0f || navBodyRadius_ > 0.0f) {
            entity::NavSettings settings = nav.settings();
            if (navWadeDepth_ > 0.0f) {
                settings.wadeDepth = navWadeDepth_;
            }
            if (navBodyRadius_ > 0.0f) {
                settings.bodyRadius = navBodyRadius_;
            }
            nav.setSettings(settings);
        }
        nav.setObstacles(obstacles_, obstacles_ != nullptr ? &obstacleBridge_ : nullptr);
        // The navigation graph (ADR-093, §2). Built here rather than lazily, so its cost lands at
        // scene load where it can be seen and measured, and every walker in the world shares one.
        if (navCellSize_ > 0.0f) {
            navGrid_.give(nav, navCellSize_);
        }
        return nav;
    }
    return {};
}

GroundSample Composition::TerrainGroundQuery::sampleAt(const glm::vec3& worldPoint) const {
    GroundSample out;
    // CP-D r2 (feet): on a tiles ground the feet plant on the tile tops as drawn (ADR-1955's TileGround, the same
    // surface the bodies stand on): the foot layers' "ground" drive lifts a pose's foot out of a tile. A tile's top is
    // flat, so the normal is up.
    if (owner_.tileGround_.valid()) {
        const float top = owner_.tileGround_.at(worldPoint.x, worldPoint.z, owner_.currentTime_).height;
        out.point = glm::vec3(worldPoint.x, top, worldPoint.z);
        out.normal = glm::vec3(0.0f, 1.0f, 0.0f);
        out.distance = worldPoint.y - top;
        out.category = GroundCategory::Terrain;
        out.valid = true;
        return out;
    }
    const world::TerrainQuery terrain = owner_.terrainQuery();
    if (!terrain.valid()) {
        return out; // no terrain in this scene: no answer, which is not the same as flat ground
    }
    const world::TerrainPoint point = terrain.at(glm::vec2(worldPoint.x, worldPoint.z));
    // **`TerrainReject` answers a different question from this one.** Its values -- `TooSteep`,
    // `Submerged`, `NoHeadroom`, `InsideHero`, `Obstructed` -- are about whether a character may
    // WALK here. Every one of those places still has a surface with a height, and a foot standing
    // on a steep bank, in shallow water or under a canopy is standing on something.
    //
    // Treating a reject as "no ground" was measured doing exactly the wrong thing: an alien's right
    // foot fell back to the body's plane precisely where the terrain was steep enough to be worth
    // sampling. Only `OutOfBounds` is genuinely no answer.
    if (point.reject == world::TerrainReject::OutOfBounds) {
        return out;
    }
    out.point = glm::vec3(worldPoint.x, point.height, worldPoint.z);
    out.normal = point.normal;
    out.distance = worldPoint.y - point.height;
    out.category = point.water ? GroundCategory::Water : GroundCategory::Terrain;
    out.valid = true;
    return out;
}

Transform Composition::composed(const Transform& outer, const Transform& inner) { return compose(outer, inner); }

const IGroundQuery& Composition::groundQuery() const {
    return groundQuery_ != nullptr ? *groundQuery_ : terrainGround_;
}

world::TerrainQuery Composition::terrainQuery() const {
    for (const auto& nodePtr : nodes_) {
        if (nodePtr->kind != NodeKind::Terrain) {
            continue;
        }
        world::TerrainQuery query = world::terrainQuery(nodePtr->worldMap, &nodePtr->ecology, heroes_);
        if (obstacles_ != nullptr) {
            query.obstacles = &obstacleBridge_;
        }
        return query;
    }
    // A scene with no terrain is a legitimate scene: the query answers the y = 0 plane and says it
    // is not valid, which is what lets a caller run against it rather than special-casing it.
    return {};
}

std::uint32_t Composition::worldSeed() const {
    for (const auto& nodePtr : nodes_) {
        if (nodePtr->kind == NodeKind::Terrain) {
            return nodePtr->worldMap.seed;
        }
    }
    return 1u;
}

void Composition::AnimationSink::setLocomotion(const entity::LocomotionState& state) {
    // ADR-300, first, because it is the half that applies to a body with no clips at all: a craft
    // with an authored aim layer still has somewhere to put a look, and the early return below is
    // about the *state machine* having nothing to play rather than about the body having nothing to
    // do.
    driveLayers(state);
    if (CompositionNode* node = owner_.findNode(node_)) {
        requestClip(*node, state);
    }
}

void Composition::AnimationSink::requestClip(CompositionNode& node, const entity::LocomotionState& state) {
    // An action's activity first, the gait's second (ADR-096). Both are *activity names* that the
    // entity's own `clips` map turns into whatever the asset shipped -- neither the action nor the
    // gait ever names a clip, which is what lets one routine drive an alien, a deer and a robot.
    const std::string& want =
        state.action.empty() ? entity_.clipFor(state.activity) : entity_.clipFor(state.action);
    if (want.empty()) {
        return; // this entity declared no clips: it drives a craft or a prop, not a character
    }
    // ADR-820: a performance's clip cue owns the state machine for its span. Pushing the gait's
    // clip here and letting the sequencer overwrite it later in the frame re-pushed the node's
    // animation every frame; yielding leaves exactly one writer.
    if (state.clipOwned) {
        return;
    }
    // ADR-827, the owner's ruling (2026-09-25): an autonomous body plays its clips as they measure
    // (ADR-821) -- one that does not close plays once and holds its last frame. `react` on `Crazy`
    // ends in its crouch instead of starting the fit again; `Landing` ends standing. Every clip whose
    // end joins its start loops exactly as before. Unmeasured (no rig table): the state's default.
    std::optional<bool> loop;
    const RigId first = node.rigs.empty() ? kInvalidRig : node.rigs.front();
    if (const ClipSemanticsTable* table = first < owner_.scene_.rigs.size() ? owner_.scene_.rigs[first].semantics()
                                                                            : nullptr) {
        if (const ClipSemantics* clip = table->find(want)) {
            loop = clip->loops;
        }
    }
    // Unconditional every frame: the player treats a request for the state it is already in as a
    // no-op rather than a restart, so "what should be playing now" is the only thing a behaviour
    // has to know. The timeline second rather than a wall clock is what keeps an offline render
    // reproducible (ADR-086).
    // ADR-2000: on a behaviour's own clip clock the state is (re)started at its origin and rate -- idempotent, so it
    // lands once per change of the clock, not every frame.
    owner_.setNodeAnimation(node, want, state.time, state.blend, state.playbackRate, /*rebase=*/state.clipClock,
                            loop, std::nullopt);
}

// ADR-300. The other four fields.
//
// `reaction`, `lookTarget` and `hasLookTarget` have been written into `LocomotionState` every frame
// since it existed and read by nobody, which ADR-225 says is not a seam but a decoration. This is
// the read. It is a separate method from `setLocomotion` because it does a categorically different
// thing: `setLocomotion` asks the state machine for a clip, and this writes a weight and a direction
// onto the layers sitting on top of whatever clip the machine picked.
//
// **The frame (ADR-274).** `lookTarget` is a world point; a layer's target is entity-local, because
// a posed rig has no world position -- it stands in as many places as there are bodies carrying it.
// The conversion is here, in the one object that knows which node this entity drives, and it goes
// through the node's own **world** transform rather than through `state.yaw`: the node carries the
// parent chain, the behaviours' bank and nod, and -- the part ADR-274 §5 found by paying for it --
// the **scale**. Glowmere draws its aliens at 3.344x to 3.610x, and a joint offset is in the
// asset's own units, so a look-at that forgot the scale would put the head 28% of the way out from
// the body and aim from there.
//
// **Which position (ADR-260).** It reads the *drawn* transform: the node parameters' finals, which
// `applyOffsets` wrote earlier in this same `EntityWorld::update` -- so there is no frame of lag
// here, unlike attachments. It writes `SkinnedRig::layers`, which is pose intent and nothing else.
// Phase B. Build this body's provider chain against the rig it actually has.
//
// The entries come from the entity's own `clips` map and `GaitSettings` -- the two places a scene
// already authors "which clip is this body's walk" and "how fast was it authored for". Deriving
// them anywhere else would be a third answer to a question with two (ADR-260), and inventing an
// authored speed would be inventing the number ADR-540 measured as underivable.
void Composition::AnimationSink::buildChain(const SkinnedRig& rig) {
    clipProvider_.clearEntries();
    clipProvider_.setClips(&rig.clips.get());
    chain_.clear();

    const auto entryFor = [&](entity::Activity activity, float authored) {
        const std::string& want = entity_.clipFor(activity);
        if (want.empty()) {
            return;
        }
        const int index = findClip(rig.clips, want);
        if (index < 0) {
            return;
        }
        entity::ClipEntry entry;
        entry.clip = static_cast<std::uint32_t>(index);
        entry.mode = entity::MovementMode::Ground;
        entry.authoredSpeed = authored;
        entry.loop = true;
        clipProvider_.addEntry(std::move(entry));
    };
    entryFor(entity::Activity::Idle, 0.0f);
    entryFor(entity::Activity::Walk, entity_.desc().gait.walkSpeed);
    entryFor(entity::Activity::Run, entity_.desc().gait.runSpeed);

    // ADR-623: the matcher goes in front when this body opted in and its database could be built.
    // When the database could not be built, the chain is the clip provider alone and the log says
    // so: falling back is the designed behaviour, and doing it silently is not.
    matchAsset_.reset();
    matchSlot_ = nullptr;
    matchProvider_.setDatabase(nullptr);
    matchProvider_.setClips(nullptr);
    if (entity_.desc().motionMatching.enabled) {
        if (!entity_.desc().motionMatching.databaseResolved.empty()) {
            matchSlot_ = owner_.motionSlotFor(entity_.desc().motionMatching); // ADR-825
        }
        matchAsset_ = owner_.matchAssetFor(rig, entity_.desc().motionMatching, entity_.desc().name);
        if (matchAsset_ != nullptr) {
            matchProvider_.setDatabase(&matchAsset_->db);
            matchProvider_.setClips(&matchAsset_->pack.animation);
            matchProvider_.setExpectedSkeleton(skeletonDigest(rig.skeleton));
            // The node's own scale, taken from its world transform's first basis column. Uniform
            // scale is assumed, as it is everywhere a Glowmere body is drawn.
            float scale = 1.0f;
            if (const CompositionNode* node = owner_.findNode(node_); node != nullptr) {
                scale = glm::length(glm::vec3(owner_.nodeWorldTransform(*node).matrix()[0]));
            }
            matchProvider_.setWorldScale(scale);
            // §45: the search penalties, when the scene set them.
            const entity::MotionMatchingDesc& mm = entity_.desc().motionMatching;
            entity::MatchSettings settings = matchProvider_.settings();
            if (mm.weightsVersion != 0u && mm.continuityWeight >= 0.0f) {
                settings.weights.continuity = mm.continuityWeight;
            }
            if (mm.weightsVersion != 0u && mm.transitionWeight >= 0.0f) {
                settings.weights.transition = mm.transitionWeight;
            }
            if (mm.weightsVersion != 0u && mm.styleWeight >= 0.0f) {
                settings.styleWeight = mm.styleWeight;
            }
            if (mm.weightsVersion != 0u && mm.switchMargin >= 0.0f) {
                settings.switchMargin = mm.switchMargin;
            }
            matchProvider_.setSettings(settings);
            // §44: the character's style. Not part of the database key: the database is the same
            // whichever style its reader prefers.
            std::vector<entity::MatchMotionProvider::StyleRule> rules;
            for (const auto& [style, prefixes] : mm.styles) {
                rules.push_back({style, prefixes});
            }
            matchProvider_.setStyle(mm.style, std::move(rules));
            chain_.add(&matchProvider_);
        }
    }

    // **The fallback chain, with its one implementation.** Phase C's matcher and Phase E's neural
    // provider are added in front of this; the clip provider stays at the back, because ADR-541
    // corollary 1 says every character can run in Clip mode and Clip mode is the fallback for
    // every failure.
    chain_.add(&clipProvider_);
    chainBuilt_ = true;
    // §50/§64: a body whose base pose stops coming from its clips is a large enough change that
    // it says so once, with the entries it resolved. A chain built with zero entries is the
    // silent-no-op this whole stage exists to prevent, so that case is a warning.
    if (clipProvider_.entries().empty()) {
        log::warn("entity '{}': procedural motion is on but no clip entry resolved; the body will "
                  "fall back to its clip player",
                  entity_.desc().name);
    } else {
        log::info("entity '{}': procedural motion on, {} clip entry(s), chain of {}",
                  entity_.desc().name, clipProvider_.entries().size(), chain_.size());
    }
}

void Composition::AnimationSink::prepareChain() {
    if (!entity_.desc().proceduralMotion) {
        return;
    }
    const CompositionNode* node = owner_.findNode(node_);
    if (node == nullptr || node->rigs.empty()) {
        return;
    }
    const RigId id = node->rigs.front();
    if (id >= owner_.scene_.rigs.size() || !owner_.scene_.rigs[id].skeleton.valid()) {
        return;
    }
    // ADR-825: a baked database that has arrived (or been hot-swapped) since the chain was built.
    if (chainBuilt_ && matchSlot_ != nullptr && matchSlot_->current() != matchAsset_) {
        chainBuilt_ = false;
    }
    if (!chainBuilt_ || chainRig_ != id) {
        buildChain(owner_.scene_.rigs[id]);
        chainRig_ = id;
    }
}

MotionDatabaseSlot* Composition::motionSlotFor(const entity::MotionMatchingDesc& m) {
    const std::string key = m.packResolved + "|" + m.databaseResolved;
    auto it = motionSlots_.find(key);
    if (it == motionSlots_.end()) {
        it = motionSlots_.emplace(key, std::make_unique<MotionDatabaseSlot>()).first;
        it->second->requestLoad(m.packResolved, m.databaseResolved);
        // CA-009: a timeout must not pass silently. Past it the body plays its clips until the
        // database arrives, so the frames depend on how long the load took -- the thing blocking
        // loads exist to prevent. There is no channel for a render to refuse on yet, so say it loudly.
        constexpr auto kBlockingLoadTimeout = std::chrono::seconds(120);
        if (blockingMotionLoads_ && !it->second->waitIdle(kBlockingLoadTimeout)) {
            log::error("motion database '{}' (pack '{}') did not finish loading within {} s; characters "
                       "that use it play their clips until it arrives, so this render's motion depends "
                       "on load time",
                       m.databaseResolved, m.packResolved, kBlockingLoadTimeout.count());
        }
    }
    return it->second.get();
}

std::vector<std::pair<std::string, MotionLoadStatus>> Composition::motionLoadStatus() const {
    std::vector<std::pair<std::string, MotionLoadStatus>> out;
    for (const auto& [key, slot] : motionSlots_) {
        out.emplace_back(key, slot->status());
    }
    return out;
}

std::shared_ptr<const MotionAsset> Composition::matchAssetFor(const SkinnedRig& rig,
                                                              const entity::MotionMatchingDesc& m,
                                                              const std::string& who) {
    // ADR-825: a baked database is loaded, not built. What the slot has published now -- null
    // while it loads, or when it failed (the slot keeps the reason, and the body stays on its
    // clip provider) -- and the sink rebuilds its chain when that changes.
    if (!m.databaseResolved.empty()) {
        MotionDatabaseSlot* slot = motionSlotFor(m);
        std::shared_ptr<const MotionAsset> asset = slot->current();
        if (asset != nullptr && asset->pack.skeletonDigest != skeletonDigest(rig.skeleton)) {
            log::warn("entity '{}': baked database '{}' was built for another skeleton; the body stays "
                      "on its clip provider", who, m.database);
            return nullptr;
        }
        return asset;
    }
    // The key is everything the database is a function of: the skeleton, and the config.
    std::string key = skeletonDigest(rig.skeleton) + "|p" + m.packResolved + "|j";
    for (const std::string& j : m.joints) {
        key += ":" + j;
    }
    key += "|c";
    for (const std::string& c : m.contacts) {
        key += ":" + c;
    }
    key += "|k";
    for (const std::string& c : m.clips) {
        key += ":" + c;
    }
    key += fmt::format("|w{}:{}:{}:{}:{}:{}:{}:{}", m.weightsVersion, m.jointPositionWeight, m.jointVelocityWeight,
                       m.trajectoryPositionWeight, m.trajectoryFacingWeight, m.rootVelocityWeight, m.phaseWeight,
                       m.contactWeight);
    key += "|t";
    for (const float t : m.trajectory) {
        key += fmt::format(":{:.6f}", t);
    }
    if (auto it = matchAssets_.find(key); it != matchAssets_.end()) {
        return it->second;
    }
    // Built at load from the rig this scene already has. **In memory, for this process only**: it
    // is never written or shipped, so its provenance says what it is rather than claiming a
    // licence for the asset it was derived from.
    Provenance provenance;
    provenance.source = "scene rig (runtime matching)";
    provenance.license = "LicenseRef-scene-asset";
    provenance.notes = "built at load from the scene's own rig for ADR-623 motion matching; "
                       "held in memory and never written";
    provenance.processing = {"ADR-623 runtime build"};
    PackBuildOptions packOptions;
    for (const std::string& c : m.contacts.empty() ? m.joints : m.contacts) {
        packOptions.contactJoints.push_back(ContactJoint{c, ContactKind::Foot});
    }
    packOptions.toolVersion = "avgen-runtime-match";
    // §64/§92: a pack named by the scene replaces the rig's own clips. It has to be built for this
    // skeleton (ADR-650's digest); a pack for another rig would pose one character with another's
    // joints, so it is refused here and the body stays on its clip provider.
    Result<MotionPack> pack = m.packResolved.empty()
                                  ? buildMotionPack(who, rig.skeleton, rig.clips, provenance, packOptions)
                                  : readMotionPack(m.packResolved);
    if (pack && !m.packResolved.empty() && pack->skeletonDigest != skeletonDigest(rig.skeleton)) {
        pack = fail("pack '{}' was built for another skeleton", m.packResolved);
    }
    // §14: only the clips the scene admits. Filtered before the database is built, so a refused
    // clip costs nothing at search time and can never be chosen.
    if (pack && !m.clips.empty()) {
        MotionPack kept = *pack;
        kept.clips.clear();
        kept.animation.clear();
        for (std::size_t c = 0; c < pack->clips.size() && c < pack->animation.size(); ++c) {
            for (const std::string& prefix : m.clips) {
                if (pack->clips[c].name.rfind(prefix, 0) == 0) {
                    kept.clips.push_back(pack->clips[c]);
                    kept.animation.push_back(pack->animation[c]);
                    break;
                }
            }
        }
        if (kept.clips.empty()) {
            pack = fail("no clip matches motionMatching.clips");
        } else {
            pack = std::move(kept);
        }
    }
    std::shared_ptr<const MotionAsset> out;
    if (!pack) {
        log::warn("entity '{}': motion matching is on but its pack did not build ({}); the body "
                  "falls back to its clip provider",
                  who, pack.error().message);
    } else {
        MotionDatabaseOptions dbOptions;
        dbOptions.config.joints = m.joints;
        dbOptions.config.contactJoints = m.contacts;
        dbOptions.config.trajectoryTimes = m.trajectory;
        if (m.weightsVersion != 0u) {
            // §45: the scene's weights, applied at search time (the database stores unweighted
            // features, so a weight change needs no rebuild of the features themselves).
            dbOptions.config.jointPositionWeight = m.jointPositionWeight;
            dbOptions.config.jointVelocityWeight = m.jointVelocityWeight;
            dbOptions.config.trajectoryPositionWeight = m.trajectoryPositionWeight;
            dbOptions.config.trajectoryFacingWeight = m.trajectoryFacingWeight;
            dbOptions.config.rootVelocityWeight = m.rootVelocityWeight;
            dbOptions.config.phaseWeight = m.phaseWeight;
            dbOptions.config.contactWeight = m.contactWeight;
        }
        auto db = buildMotionDatabase(*pack, dbOptions);
        if (!db) {
            log::warn("entity '{}': motion matching is on but its database did not build ({}); the "
                      "body falls back to its clip provider",
                      who, db.error().message);
        } else {
            auto asset = std::make_shared<MotionAsset>();
            asset->pack = std::move(*pack);
            asset->db = std::move(*db);
            log::info("entity '{}': motion matching on, {} samples x {} dimensions over {} clips",
                      who, asset->db.sampleCount(), asset->db.dimension, asset->db.clipNames.size());
            out = std::move(asset);
        }
    }
    // A failure is cached too, so a body that cannot match does not rebuild every frame.
    matchAssets_[key] = out;
    return out;
}

// ---- cinematic awareness (Phase D §36, ADR-834) ------------------------------------------------

Composition::CinematicSignals Composition::cinematicSignals(std::string_view entity) const {
    for (const CinematicSlot& slot : cinematic_) {
        if (slot.name == entity) {
            return slot.value;
        }
    }
    return CinematicSignals{};
}

void Composition::publishFieldProbes(signals::SignalBus& bus) {
    if (probeBus_ != &bus) {
        probeSignals_.clear();
        probeBus_ = &bus;
    }
    for (const spatial::ResonanceProbe& p : spatial::resonanceProbes(scene_.fields, currentTime_)) {
        signals::SignalId id{};
        bool found = false;
        for (const auto& [name, sid] : probeSignals_) {
            if (name == p.signal) {
                id = sid;
                found = true;
            }
        }
        if (!found) {
            id = bus.declare(p.signal, 0.0f, 4.0f);
            probeSignals_.emplace_back(p.signal, id);
        }
        bus.set(id, p.value);
    }
}

void Composition::publishCinematicSignals(signals::SignalBus& bus) {
    const auto& entities = entityWorld_.entities();
    // (Re)declared when the cast or the bus changes; otherwise the ids are cached and a frame
    // allocates nothing here.
    bool same = cinematicBus_ == &bus && cinematic_.size() == entities.size();
    for (std::size_t i = 0; same && i < entities.size(); ++i) {
        same = cinematic_[i].name == entities[i]->name();
    }
    if (!same) {
        cinematic_.clear();
        cinematic_.reserve(entities.size());
        for (const auto& e : entities) {
            CinematicSlot slot;
            slot.name = e->name();
            const std::string base = "character." + slot.name + ".";
            slot.visibilitySignal = base + "visibility";
            slot.ids = {bus.declare(base + "isHero"), bus.declare(base + "inShot"),
                        bus.declare(base + "distanceToCamera", 0.0f, 10000.0f), bus.declare(base + "visibility"),
                        bus.declare(base + "screenImportance")};
            cinematic_.push_back(std::move(slot));
        }
        cinematicBus_ = &bus;
    }
    if (cinematic_.empty()) {
        return;
    }

    const Camera& camera = scene_.camera;
    const float aspect = viewportWidth_ > 0 && viewportHeight_ > 0
                             ? static_cast<float>(viewportWidth_) / static_cast<float>(viewportHeight_)
                             : 16.0f / 9.0f;
    const glm::mat4 viewProjection = camera.projection(aspect) * camera.view();
    const float tanHalf = std::tan(camera.effectiveFovY() * 0.5f);

    // The subject of the active camera, by node: a follow or an aim names it.
    std::string_view subjectFollow;
    std::string_view subjectAim;
    const ActiveCameraState active = activeCamera();
    if (const CameraRig* rig = cameraDirection_.find(active.camera)) {
        subjectFollow = rig->followNode;
        subjectAim = rig->aimNode;
    }

    // The camera's view is blocked by the ground and by heroes -- the same exact obstructions the
    // camera's own sightline correction uses (ADR-349's camera field, heroes included).
    world::ClearanceField field;
    for (const auto& nodePtr : nodes_) {
        if (nodePtr->kind == NodeKind::Terrain) {
            field.map = &nodePtr->worldMap;
            field.ecology = &nodePtr->ecology;
            break;
        }
    }
    field.heroes = heroes_;

    for (std::size_t i = 0; i < entities.size(); ++i) {
        const entity::Entity& e = *entities[i];
        CinematicSlot& slot = cinematic_[i];
        CinematicSignals out;
        const std::string& nodeName = e.desc().node.empty() ? e.name() : e.desc().node;
        const glm::vec3 base = e.visualPosition();
        // The body's height, measured once from its node's meshes: a body does not change size.
        if (slot.height <= 0.0f) {
            const WorldBounds b = nodeBounds(nodeName);
            slot.height = b.valid ? std::max(b.size().y, 0.5f) : 1.8f;
        }
        const glm::vec3 centre = base + glm::vec3(0.0f, slot.height * 0.5f, 0.0f);
        out.distanceToCamera = glm::length(base - camera.position);
        out.isHero = !nodeName.empty() && (nodeName == subjectFollow || nodeName == subjectAim);
        const glm::vec4 clip = viewProjection * glm::vec4(centre, 1.0f);
        if (clip.w > 1e-4f) {
            const glm::vec2 ndc(clip.x / clip.w, clip.y / clip.w);
            out.inShot = std::abs(ndc.x) <= 1.0f && std::abs(ndc.y) <= 1.0f;
            if (out.inShot) {
                const float depth = clip.w;
                const float fraction = std::clamp(slot.height / (2.0f * depth * std::max(tanHalf, 1e-4f)), 0.0f, 1.0f);
                const float centrality = 1.0f - std::clamp(glm::length(ndc) / 1.41421356f, 0.0f, 1.0f);
                out.screenImportance = std::clamp(fraction * (0.5f + (0.5f * centrality)), 0.0f, 1.0f);
                // Diagnostic only (QA pass W1, docs/qa-pass/perf.md): `AVGEN_DIAG_NO_SIGHTLINE=1`
                // publishes visibility 1 without marching, so the sightline's share of a frame can
                // be measured in the same build. Unset -- always, outside a measurement -- nothing
                // changes. Read once, like `AVGEN_HEIGHT_CACHE`.
                static const bool skipSightline = [] {
                    const char* v = std::getenv("AVGEN_DIAG_NO_SIGHTLINE");
                    return v != nullptr && v[0] == '1';
                }();
                // ADR-951: the sightline is the only expensive signal here -- nine rays marched every
                // 2 m, so its cost grows with the distance to every character in frame, and on
                // Glowmere Valley 3's wides it was most of the frame (docs/qa-pass/perf.md). It is
                // computed only once something has asked the bus for this character's
                // `visibility`. Nothing in a shipped project does (ADR-834, "Not done"); a route, a
                // reaction or the route panel that names it makes it computed from then on. An
                // unsought visibility reads 0.
                const bool sought = bus.sought(slot.visibilitySignal);
                if (field.map != nullptr && sought && !skipSightline) {
                    world::SubjectCapsule subject;
                    subject.position = base;
                    subject.height = slot.height;
                    subject.radius = std::max(slot.height * 0.2f, 0.2f);
                    subject.name = nodeName;
                    out.visibility = world::heroSightline(field, camera.position, subject, 2.0f).visible;
                    ++probe2::frame().sightlines;                                  // diagnostic
                    probe2::frame().sightlineMetres += glm::length(base - camera.position); // diagnostic
                } else if (field.map == nullptr || skipSightline) {
                    out.visibility = 1.0f;
                }
            }
        }
        slot.value = out;
        bus.set(slot.ids[0], out.isHero ? 1.0f : 0.0f);
        bus.set(slot.ids[1], out.inShot ? 1.0f : 0.0f);
        bus.set(slot.ids[2], out.distanceToCamera);
        bus.set(slot.ids[3], out.visibility);
        bus.set(slot.ids[4], out.screenImportance);
    }
}

Composition::MotionDebug Composition::motionDebug(std::string_view node) const {
    MotionDebug out;
    for (const auto& sink : animationSinks_) {
        if (sink->nodeName() != node) {
            continue;
        }
        const entity::Entity* live = entityWorld_.find(sink->entityName());
        out.found = true;
        out.posedByProvider = sink->posedByProvider();
        if (const entity::MatchMotionProvider* m = sink->matcher(); m != nullptr) {
            out.matching = true;
            out.databaseSamples = m->database() != nullptr ? m->database()->sampleCount() : 0;
        }
        if (const CompositionNode* n = findNode(std::string(node));
            n != nullptr && !n->rigs.empty() && n->rigs.front() < scene_.rigs.size()) {
            const SkinnedRig& rig = scene_.rigs[n->rigs.front()];
            out.externalPoseFrames = rig.externalPoseFrames;
            // §50. Read from the stack as the frame left it, never re-derived: a diagnostic that
            // recomputes what it is diagnosing agrees with itself (ADR-182).
            const PoseLayerStack& stack = rig.layers;
            const std::vector<LayerResolution>& results = stack.results();
            const std::vector<IkStatus>& statuses = stack.ikStatuses();
            out.layers.reserve(stack.layers().size());
            for (std::size_t i = 0; i < stack.layers().size(); ++i) {
                const PoseLayer& layer = stack.layers()[i];
                MotionDebug::LayerRow row;
                row.name = layer.name;
                row.kind = layer.kind;
                row.requestedWeight = layer.weight;
                row.realizedWeight = layer.effectiveWeight();
                row.resolution = i < results.size() ? results[i] : LayerResolution::Inactive;
                row.ik = i < statuses.size() ? statuses[i] : IkStatus::Solved;
                row.hasTarget = layer.hasTarget;
                row.hasGround = layer.hasGround;
                out.layers.push_back(std::move(row));
            }
            out.bodyCompensation = stack.bodyCompensation().translation;
            out.unreachableAfterCompensation = stack.bodyCompensation().unreachableAfter;
        }
        const MotionContext& ctx = sink->motion();
        out.mode = ctx.mode;
        out.motionPhase = ctx.motionPhase;
        out.groundSpeed = ctx.groundSpeed;
        out.turnRate = ctx.turnRate;
        out.hasGroundPlane = ctx.hasGroundPlane;
        out.hasLookTarget = ctx.hasLookTarget;
        out.status = sink->chainResult().result.status;
        if (live != nullptr) {
            out.optedIn = live->desc().proceduralMotion;
            out.provider = live->motionMemory().provider;
            out.fellThrough = live->motionChainResult().fellThrough;
            out.generation = live->motionMemory().generation;
            out.localTime = live->motionMemory().localTime;
        }
        return out;
    }
    return out;
}

const MotionContext* Composition::motionContext(std::string_view node) const {
    for (const auto& sink : animationSinks_) {
        if (sink->nodeName() == node) {
            return &sink->motion();
        }
    }
    return nullptr;
}

// Phase B §46: how long a look layer takes to arrive. A head turn, not a reach -- 0.25s is a
// glance; the slice sets its reach layer to 0.45s because the hand has 0.8m to travel and 0.25s
// would put it at 3.2 m/s.
namespace { constexpr float kLookBlendSeconds = 0.25f; }

namespace {
// §14/§15. Which contact span a foot layer's foot is in at `time`, and how far through it, from the contact
// tracks of the clip the player is on.
void readFootContact(const SkinnedRig& rig, PoseLayer& layer, double time) {
    layer.inContact = false;
    const int stateIndex = rig.player.currentStateIndex();
    if (stateIndex < 0 || static_cast<std::size_t>(stateIndex) >= rig.player.states().size()) {
        return;
    }
    const std::uint32_t clipIndex = rig.player.states()[static_cast<std::size_t>(stateIndex)].clip;
    if (clipIndex >= rig.clipContacts.size() || clipIndex >= rig.clips.size()) {
        return;
    }
    // Matched by the tip joint's NAME, not by layer order: the contact tracks are indexed by the node's
    // `contacts` list and the layers by the node's `layers` list, and nothing makes those parallel. An
    // off-by-one between two lists that merely look parallel is exactly the bug ADR-551 records.
    for (const ContactTrack& track : rig.clipContacts[clipIndex]) {
        if (track.joint != layer.chainTip) {
            continue;
        }
        const float local = rig.player.stateTime(rig.clips, time);
        for (const ContactSpan& span : track.spans) {
            const bool inside = span.wraps() ? (local >= span.start || local <= span.end)
                                             : (local >= span.start && local <= span.end);
            if (!inside) {
                continue;
            }
            layer.inContact = true;
            layer.contactElapsed = span.wraps() && local <= span.end ? (span.clipLength - span.start) + local
                                                                     : local - span.start;
            layer.contactRemaining = std::max(span.duration() - layer.contactElapsed, 0.0f);
            // ADR-987: which span, for a stance lock to know its stance from the next one.
            layer.contactSpan = static_cast<int>(&span - track.spans.data());
            return;
        }
        return;
    }
}
} // namespace

bool Composition::AnimationSink::placeFirstStep(CompositionNode& node) {
    const bool wanted = entity_.desc().gait.firstStep;
    bool any = false;
    for (const RigId id : node.rigs) {
        if (id >= owner_.scene_.rigs.size()) {
            continue;
        }
        SkinnedRig& rig = owner_.scene_.rigs[id];
        if (!wanted) {
            rig.firstStep.reset();
            continue;
        }
        if (!rig.valid()) {
            continue;
        }
        if (rig.firstStep == nullptr) {
            const std::array<std::string, 2> walks{entity_.clipFor(entity::Activity::Walk), entity_.clipFor(entity::Activity::Run)};
            rig.firstStep = std::make_shared<const FirstStep>(
                findFirstStep(rig.skeleton, rig.clips, rig.player.states(), contact::footJoints(rig.skeleton), walks));
        }
        if (rig.firstStep->usable()) {
            rig.firstStepWorld = owner_.nodeWorldTransform(node).matrix();
            any = true;
        }
    }
    return any;
}

void Composition::AnimationSink::driveLayers(const entity::LocomotionState& state) {
    CompositionNode* node = owner_.findNode(node_);
    if (node == nullptr || node->rigs.empty()) {
        return;
    }
    placeFirstStep(*node);

    // ---- Phase B: the base pose, when this body opted in ----------------------------------------
    //
    // **The split that makes this legal.** `Entity::advanceMotion` has already moved the provider
    // memory this frame, on whichever path published the seam -- so on a scrub it was advanced once
    // per replay step and holds the value a play would have reached. All that is left here is to
    // *draw* it, which is a pure function of that memory and the skeleton, and cheap enough to do
    // once per frame rather than 5,400 times per seek.
    //
    // A pose that fails to arrive leaves `hasExternalPose` false, and `SkinnedRig::evaluate` falls
    // back to the clip player. Not hidden: `posedByProvider()` and `chainResult()` report it, and
    // the lab test asserts on them.
    posedByProvider_ = false;
    if (entity_.desc().proceduralMotion) {
        const RigId id = node->rigs.front();
        if (id < owner_.scene_.rigs.size()) {
            SkinnedRig& rig = owner_.scene_.rigs[id];
            if (rig.skeleton.valid()) {
                if (!chainBuilt_ || chainRig_ != id) {
                    buildChain(rig);
                    chainRig_ = id;
                }
                chainResult_.result =
                    chain_.pose(entity_.motionMemory(), rig.skeleton, rig.externalPose);
                if (chainResult_.result.ok() &&
                    rig.externalPose.size() == rig.skeleton.joints.size()) {
                    rig.hasExternalPose = true;
                    posedByProvider_ = true;
                }
            }
        }
    }

    bool wanted = false;
    for (const RigId id : node->rigs) {
        if (id < owner_.scene_.rigs.size() && !owner_.scene_.rigs[id].layers.empty()) {
            wanted = true;
            break;
        }
    }
    if (!wanted) {
        return; // no node authored a layer: the conversion below is not worth a matrix inverse
    }
    // ADR-551. Hoisted: the per-foot ground sampling below needs the node's world transform and
    // its inverse whether or not there is a look target, which the original condition did not
    // guarantee.
    const glm::mat4 world = owner_.nodeWorldTransform(*node).matrix();
    const glm::mat4 inverse = glm::inverse(world);
    const IGroundQuery& ground = owner_.groundQuery();
    glm::vec3 localTarget(0.0f);
    bool haveTarget = false;
    glm::vec3 localGround(0.0f);
    glm::vec3 localNormal(0.0f, 1.0f, 0.0f);
    bool haveGround = false;
    if (state.hasLookTarget || state.hasGroundPlane) {
        if (state.hasLookTarget) {
            localTarget = glm::vec3(inverse * glm::vec4(state.lookTarget, 1.0f));
            haveTarget = true;
        }
        if (state.hasGroundPlane) {
            // ADR-359. The point goes through the inverse like any point. The **normal does not**:
            // a normal is a covector, so world-to-local for it is the transpose of the
            // local-to-world basis rather than the inverse of it. The two agree only for a pure
            // rotation, and Glowmere draws these bodies at 3.3x to 3.6x -- an error that is
            // invisible on a uniform scale and a hoof rotated into the hillside the moment a scene
            // squashes one axis. Normalised afterwards, because a scale leaves it unnormalised
            // either way.
            localGround = glm::vec3(inverse * glm::vec4(state.groundPoint, 1.0f));
            const glm::vec3 n = glm::transpose(glm::mat3(world)) * state.groundNormal;
            const float len = glm::length(n);
            localNormal = len > 1e-6f ? n / len : glm::vec3(0.0f, 1.0f, 0.0f);
            haveGround = true;
        }
    }
    const float reaction = std::clamp(state.reaction, 0.0f, 1.0f);

    // Phase B §4. Built here because this is the one function that already depends on both tiers,
    // and built ONCE per frame rather than per layer: the inverse above is a matrix inverse and the
    // conversions below are the same two lines every layer would otherwise repeat.
    //
    // Everything spatial goes to the entity's own frame, for the reason ADR-274 gives -- a posed
    // rig has no world position -- and the normal goes through the transpose rather than the
    // inverse, for the reason ADR-359 gives.
    motion_ = MotionContext{};
    motion_.dt = state.dt;
    motion_.time = state.time;
    motion_.velocity = glm::mat3(inverse) * state.velocity;
    motion_.facing = glm::normalize(glm::mat3(inverse) * state.facing);
    motion_.groundSpeed =
        std::sqrt((state.velocity.x * state.velocity.x) + (state.velocity.z * state.velocity.z));
    motion_.turnRate = state.turnRate;
    motion_.acceleration = glm::mat3(inverse) * state.acceleration;
    switch (state.phase) {
    case entity::LocomotionPhase::Idle: motion_.motionPhase = MotionPhase::Idle; break;
    case entity::LocomotionPhase::Starting: motion_.motionPhase = MotionPhase::Starting; break;
    case entity::LocomotionPhase::Moving: motion_.motionPhase = MotionPhase::Moving; break;
    case entity::LocomotionPhase::Stopping: motion_.motionPhase = MotionPhase::Stopping; break;
    case entity::LocomotionPhase::Turning: motion_.motionPhase = MotionPhase::Turning; break;
    case entity::LocomotionPhase::Strafing: motion_.motionPhase = MotionPhase::Strafing; break;
    }
    motion_.phaseStride = state.phaseStride;
    motion_.strafeAngle = state.strafeAngle;
    // The intent, as the polar pair the mover authored it in: a scalar along a heading. Converted
    // to a vector here so a layer never has to know which of the two forms the seam used.
    motion_.desiredFacing =
        glm::normalize(glm::mat3(inverse) * glm::vec3(std::sin(state.yaw), 0.0f, std::cos(state.yaw)));
    motion_.desiredVelocity = motion_.desiredFacing * state.speed;
    switch (state.activity) {
    case entity::Activity::Idle: motion_.mode = LocomotionMode::Idle; break;
    case entity::Activity::Walk: motion_.mode = LocomotionMode::Walk; break;
    case entity::Activity::Run: motion_.mode = LocomotionMode::Run; break;
    case entity::Activity::Turn: motion_.mode = LocomotionMode::Turn; break;
    default: motion_.mode = LocomotionMode::Other; break;
    }
    motion_.playbackRate = state.playbackRate;
    // What the playing clip was authored for, and how badly the body disagrees with it. Measured
    // across the shipping Glowmere scene, 97 of 100 mismatches are the stride out-running the body
    // and the median is 0.250 -- so this is the number a stride warper exists to drive to 1.
    motion_.authoredSpeed = state.activity == entity::Activity::Run ? entity_.desc().gait.runSpeed
                            : state.activity == entity::Activity::Walk
                                ? entity_.desc().gait.walkSpeed
                                : 0.0f;
    motion_.strideRatio =
        entity::Gait::footSlip(entity_.desc().gait, state.activity, state.speed);
    motion_.ground = &ground;
    // §40. Once per frame, across the body's own footprint, and converted into the rig's frame
    // like everything else here. `restHeight * 0.55` is a body's stance width rather than a
    // number: a footprint measured in metres would be wrong the moment a scene scales a character.
    {
        const glm::vec3 centre = glm::vec3(world[3]);
        const EnvironmentSample env =
            sampleEnvironment(ground, centre, std::max(motion_.restHeight * 0.55f, 0.1f));
        motion_.environment = env;
        motion_.environment.downhill =
            glm::length(env.downhill) > 1e-5f ? glm::normalize(glm::mat3(inverse) * env.downhill)
                                              : glm::vec3(0.0f);
    }
    motion_.worldFromLocal = world;
    motion_.localFromWorld = inverse;
    motion_.groundPoint = localGround;
    motion_.groundNormal = localNormal;
    motion_.hasGroundPlane = haveGround;
    motion_.lookTarget = localTarget;
    motion_.hasLookTarget = haveTarget;
    motion_.reaction = reaction;
    for (const RigId id : node->rigs) {
        if (id < owner_.scene_.rigs.size()) {
            // The body's own scale, so a layer's thresholds can be ratios (ADR-552).
            const Skeleton& sk = owner_.scene_.rigs[id].skeleton;
            if (!sk.joints.empty()) {
                Pose rest;
                std::vector<glm::mat4> restModel;
                setRestPose(sk, rest);
                poseToModel(sk, rest, restModel);
                float lo = restModel.front()[3].y;
                float hi = lo;
                for (const glm::mat4& m : restModel) {
                    lo = std::min(lo, m[3].y);
                    hi = std::max(hi, m[3].y);
                }
                motion_.restHeight = std::max(hi - lo, 1e-4f);
            }
            break;
        }
    }

    // ADR-3236. How high a knee is, in the world: what is above it is not something to stand on.
    const float knee = 0.27f * motion_.restHeight * glm::length(glm::vec3(world[1]));
    // No terrain under the body, or none it answers to: a model may be. Not for one an actor performs, whose feet are
    // the performance's.
    const entity::DirectorMotion& directed = entity_.directorMotion();
    if (!haveGround && !(directed.active && directed.performance)) {
        GroundSample under;
        owner_.standOnModels(glm::vec3(world[3]) + glm::vec3(0.0f, knee, 0.0f), 1.6f * knee, under);
        if (under.valid) {
            localGround = glm::vec3(inverse * glm::vec4(under.point, 1.0f));
            const glm::vec3 n = glm::transpose(glm::mat3(world)) * under.normal;
            localNormal = glm::length(n) > 1e-6f ? glm::normalize(n) : localNormal;
            haveGround = true;
        }
    }

    for (const RigId id : node->rigs) {
        if (id >= owner_.scene_.rigs.size()) {
            continue;
        }
        std::size_t layerIndex = 0;
        for (PoseLayer& layer : owner_.scene_.rigs[id].layers.layers()) {
            // This layer's index, taken BEFORE the increment. Reading `layerIndex` here instead
            // indexes the NEXT layer -- which silently gave the left foot the right foot's chain
            // and read one past the end for the right foot. The bounds check above is belt as well
            // as braces: `chains()` is parallel to `layers()` by construction, and a loop that
            // trusted that without checking is how this went unnoticed.
            const std::size_t thisLayer = layerIndex++;
            // Phase B §7. Every stride layer gets this frame's ratio whatever drives it,
            // including `Manual` -- the ratio is a measurement of the body, not an intent a
            // timeline authors, and a manual stride layer with no ratio would be a layer that
            // silently does nothing. One source for it: `MotionContext::strideRatio`, which is
            // `Gait::footSlip` (ADR-260).
            if (layer.kind == PoseLayerKind::Stride) {
                // Two independent reasons a step should be shorter, multiplied rather than
                // fought over: **how fast the body is travelling against its authored stride**
                // (`strideRatio`, `Gait::footSlip`), and **where it is in the arc of a movement**
                // (`phaseStride`, §8's ramp in and §9's brake out). A start at a quarter speed
                // wants both, and picking one would make the other invisible.
                //
                // ADR-829: and only while the body is STEPPING. `footSlip` already answers 1 for
                // standing, turning and observing, but `phaseStride` -- §8's start ramp -- did not
                // ask: the instant Rook began to move out of a turn-in-place, the ramp's 0.35 was
                // applied to `Idle_turn`, an in-place clip with both feet planted, and changed the
                // pose in one frame. A step can only be shortened while one is being taken.
                const bool stepping =
                    state.activity == entity::Activity::Walk || state.activity == entity::Activity::Run;
                float ratio = stepping ? motion_.strideRatio * motion_.phaseStride : 1.0f;
                // And faded in with the stepping clip itself: the warp is a statement about a step,
                // so it may only be as present in the pose as the stepping clip is. On the frame the
                // gait first asks for a walk the player has not switched yet (the request is pushed
                // when the rigs are posed), so the weight is 0; after that it is the cross-fade's.
                // Without this the warp arrived whole on a pose still made of the turn it was
                // leaving, and each foot moved 0.15 model units in one posed frame.
                if (stepping && ratio != 1.0f) {
                    const SkinnedRig& rig = owner_.scene_.rigs[id];
                    const std::string& clip = entity_.clipFor(state.activity);
                    const float present =
                        rig.player.currentState() == clip ? rig.player.blendWeight(state.time) : 0.0f;
                    ratio = 1.0f + ((ratio - 1.0f) * present);
                }
                layer.strideRatio = ratio;
                layer.bodySlope = motion_.environment.slope;
            }
            if (layer.kind == PoseLayerKind::Secondary) {
                layer.bodySpeed = motion_.groundSpeed;
            }
            if (layer.kind == PoseLayerKind::Lean) {
                layer.bodyAcceleration = motion_.acceleration;
                layer.bodyTurnRate = motion_.turnRate;
                layer.bodySlope = motion_.environment.slope;
                layer.bodyDownhill = motion_.environment.downhill;
            }
            // §49. Every layer on this node gets the node's seed and its own, whatever its drive
            // and whatever the scene authored -- a seed is an identity, not a setting. The
            // secondary layer is the only reader today; giving it to all of them is what makes
            // the next procedural layer deterministic without anyone remembering to wire it.
            //
            // Derived from names rather than from an index, because an index changes when someone
            // reorders the nodes in a scene file, and a render that changes because two characters
            // swapped places in a JSON array is exactly the kind of irreproducibility §49 exists
            // to prevent.
            layer.characterSeed = seedFromName(node_);
            layer.layerSeed = seedFromName(layer.name);

            switch (layer.drive) {
            case PoseLayerDrive::Manual:
                break;
            case PoseLayerDrive::Look:
                // Phase B §46. Not `haveTarget ? 1 : 0` any more. The vertical slice measured what
                // that costs: a layer arriving at full weight in one frame moved what it drives
                // 0.803 m between two frames, thirty-five times the distance the body covered in
                // the same frame, and it did so identically with the motion controller bypassed --
                // which is how it was clear the controller was not the thing at fault.
                //
                // The schedule comes off the seam rather than being accumulated here, because a
                // scrub poses the rig once at frame N with no frame N-1 to have ramped from
                // (ADR-557). `lookTargetSince` is a time; the realized weight is a pure function
                // of it and `now`, so seeking into the middle of a blend gives the middle of the
                // blend. `EntityWorld` may remember -- it re-simulates on a seek -- and this tier
                // may not.
                layer.weight = haveTarget ? 1.0f : 0.0f;
                layer.weightBefore = state.lookTargetBefore ? 1.0f : 0.0f;
                layer.blendElapsed =
                    static_cast<float>(std::max(state.time - state.lookTargetSince, 0.0));
                layer.blendSeconds = kLookBlendSeconds;
                layer.target = localTarget;
                // The target stays live while the weight fades *out*, or the layer reaches weight
                // 0.4 with nothing to aim at and resolves `NoTarget`, which is a snap wearing the
                // costume of a blend.
                layer.hasTarget = haveTarget || layer.effectiveWeight() > 0.0f;
                break;
            case PoseLayerDrive::Reaction:
                layer.weight = reaction;
                break;
            case PoseLayerDrive::Ground: {
                // The weight is the *grounded* bit and not a blend: a body standing on something
                // gets its feet planted, and a body in a tractor beam does not. A scene that wants
                // the correction eased in says so with a fade on the layer it authors, which is a
                // decision about staging rather than one this seam may make for it.
                layer.weight = haveGround ? 1.0f : 0.0f;
                layer.groundPoint = localGround;
                layer.groundNormal = localNormal;
                layer.hasGround = haveGround;
                // ADR-551: the ground under THIS foot, where the terrain can say.
                //
                // The body's plane above is one plane for the whole character, and a foot dropped
                // onto the plane its own body is standing on is reachable by construction -- so
                // foot IK on a single plane can never need the body to move, and never plants on
                // anything but an idealised surface. Measured: three aliens on 0.3499 m of relief
                // across their own footprint, and not one foot clamped or compensated.
                //
                // So each foot layer that can be placed asks the terrain under its own tip.
                // §14/§15. Which contact span this foot is in, and how far through it -- read
                // from the contact track the clip already carries (Phase A) rather than from a
                // detector run again here, because two answers to "is this foot down" is how
                // ADR-260 started.
                if (layer.kind == PoseLayerKind::Foot && layer.footLock > 0.0f) {
                    readFootContact(owner_.scene_.rigs[id], layer, state.time);
                    layer.bodyVelocity = motion_.velocity;
                    layer.modelToWorld = world; // ADR-987: to hold a point of the rig's model space in
                }
                // ADR-987: a stance lock holds its foot at the height the clip gives it and never
                // asks the ground under it, so it is not sampled -- a whole-skeleton pose to model
                // space and a terrain query per foot per frame, for an answer nobody reads.
                const bool stanceLocked = layer.kind == PoseLayerKind::Foot && layer.footLock > 0.0f &&
                                          layer.footLockMode == FootLockMode::Stance;
                if (haveGround && layer.kind == PoseLayerKind::Foot && !stanceLocked &&
                    thisLayer < owner_.scene_.rigs[id].layers.chains().size()) {
                    const glm::ivec3 chain = owner_.scene_.rigs[id].layers.chains()[thisLayer];
                    if (chain.z >= 0) {
                        // The tip's LAST posed position. `EntityWorld::update` runs a whole stage
                        // before the rigs are posed (ADR-274 §5), so this is one frame old -- the
                        // same frame of lag an attachment carries, and for the same reason. A foot
                        // moves a centimetre or two in 16.7 ms and the ground under it does not
                        // move at all, so the staleness costs a centimetre of horizontal sampling
                        // position rather than a centimetre of foot height.
                        const SkinnedRig& rig = owner_.scene_.rigs[id];
                        if (static_cast<std::size_t>(chain.z) < rig.pose.size()) {
                            std::vector<glm::mat4> model;
                            poseToModel(rig.skeleton, rig.pose, model);
                            const glm::vec3 tipLocal(model[static_cast<std::size_t>(chain.z)][3]);
                            const glm::vec3 tipWorld = glm::vec3(world * glm::vec4(tipLocal, 1.0f));
                            GroundSample under = ground.sampleAt(tipWorld);
                            // ADR-3236: and a model it stands on, where that is higher: the first surface below the knee.
                            owner_.standOnModels(tipWorld + glm::vec3(0.0f, knee, 0.0f), 1.6f * knee, under);
                            // An invalid sample is "no answer", not "no ground" -- off the edge of
                            // a height field, or a scene with no terrain at all. The body's plane
                            // remains, which is the behaviour every scene had before this.
                            if (under.valid) {
                                layer.groundPoint = glm::vec3(inverse * glm::vec4(under.point, 1.0f));
                                const glm::vec3 n = glm::transpose(glm::mat3(world)) * under.normal;
                                const float len = glm::length(n);
                                layer.groundNormal = len > 1e-6f ? n / len : localNormal;
                            }
                        }
                    }
                }
                break;
            }
            }
        }
    }
}

// ADR-337. The return half of the animation seam: what the clip this node is playing has carried
// the body by, so the entity can add it to `EntityState::travel` and the simulation can stop
// disagreeing with the drawing about where the body went.
//
// **Not a read of the posed rig**, which is what makes this possible at all. `EntityWorld::update`
// runs inside `Composition::updateBehaviour`, and the rigs are posed later, in
// `Composition::update` -- so an attachment reads the previous frame's pose (ADR-274 §5) and a
// root motion that had to read one would inherit the same 16.7 ms. It does not have to: root
// motion is a function of the *clip*, and the pose is another function of the same clip, so both
// can be taken at the same second from opposite sides of the frame and agree exactly.
//
// **Which position (ADR-260).** It reads neither. It reads the player and the clips, and reports
// a displacement in the rig's model space; the entity composes its yaw and the node's scale on,
// and the entity is what writes `travel`. That split is deliberate: this object can see the node
// and could have done the conversion, and if it had then `MotionAuthority::Simulation` would be
// exercised by a file in `scene/` that ADR-300 spent a unit making structurally unable to have it.
//
// **A node may carry several rigs.** The first one with an opted-in clip answers. Two rigs on one
// node both opting the same clip in would be two bodies' worth of displacement for one body, and
// there is no scene in this repository with more than one rig per character node.
entity::RootMotionSample Composition::AnimationSink::rootMotion(double now) const {
    entity::RootMotionSample out;
    const CompositionNode* node = owner_.findNode(node_);
    if (node == nullptr || node->rigs.empty()) {
        return out;
    }
    for (const RigId id : node->rigs) {
        if (id >= owner_.scene_.rigs.size()) {
            continue;
        }
        const SkinnedRig& rig = owner_.scene_.rigs[id];
        if (rig.rootMotion.empty()) {
            continue; // every rig in this repository but one leaves here
        }
        const RootMotionSample sample = rig.rootMotionAt(now);
        if (!sample.active) {
            continue;
        }
        out.displacement = sample.displacement;
        out.generation = sample.generation;
        out.active = true;
        return out;
    }
    return out;
}

// ADR-274. The first implementation of `entity::ISkeletonQuery` this engine has had, and therefore
// the first frame in which a socket has ever been able to mean a joint.
//
// **Model space, not the palette.** `SkinnedRig::palette` entry k is `model[palette[k]] *
// inverseBind[k]` -- what the GPU multiplies a bind-pose vertex by -- and its translation is not
// where the joint is. Reading a bone position out of it is the plausible-looking mistake ADR-260
// warns about, and it is off by the bind pose, which for a T-posed arm is most of the arm. So this
// re-derives the model-space matrices from `SkinnedRig::pose`, which is the local pose the player
// produced, through the same `poseToModel` that `skinningPalette` runs before it multiplies the
// inverse binds in.
//
// **Entity space, which is what model space is.** glTF bakes the file's chain from its scene root
// into the joints, so these matrices are already in the frame the entity's own transform places --
// and they have to be, because a rig is shared: `updateRigs` poses each rig once however many
// bodies carry it. `Entity::socketTransform` composes the placement on.
bool Composition::AnimationSink::jointTransform(std::string_view joint, scene::Transform& out) const {
    const CompositionNode* node = owner_.findNode(node_);
    if (node == nullptr || node->rigs.empty()) {
        return false;
    }
    for (const RigId id : node->rigs) {
        if (id >= owner_.scene_.rigs.size()) {
            continue;
        }
        const SkinnedRig& rig = owner_.scene_.rigs[id];
        const int index = rig.skeleton.find(joint);
        if (index < 0) {
            continue; // a rig that does not carry this joint is not this socket's rig
        }
        if (rig.pose.size() != rig.skeleton.jointCount()) {
            // Never posed -- a rig culled since the scene was built, or one whose player has not
            // run yet. Reporting false here is what makes `SocketResolution::EntityFrame` honest:
            // the answer is the entity frame and it says so, rather than a rest pose nobody is in.
            return false;
        }
        if (!modelValid_ || modelRig_ != id || modelVersion_ != rig.paletteVersion) {
            poseToModel(rig.skeleton, rig.pose, model_);
            modelRig_ = id;
            modelVersion_ = rig.paletteVersion;
            modelValid_ = true;
        }
        out = Transform::fromMatrix(model_[static_cast<std::size_t>(index)]);
        return true;
    }
    return false;
}

void Composition::cullEntityNodes() {
    if (viewportHeight_ == 0) {
        return;
    }
    const float aspect = static_cast<float>(viewportWidth_) / static_cast<float>(viewportHeight_);
    const world::FrustumPlanes planes = world::frustumPlanes(scene_.camera.projection(aspect) * scene_.camera.view());
    // One description of the box, in `scene::entityCullBounds`. It was written out twice here --
    // once for EntityWorld-driven characters and once for authored mesh nodes -- and two copies of
    // a rule is two places for it to drift. It is also the only way to test the property that
    // matters: a posed skeleton may reach outside its bind-pose bounds, and a composition test
    // cannot reach a rig that does (a T-pose bind is wider than the poses it animates into).
    const auto cullEntity = [&](Entity& entity) {
        if (entity.mesh == kInvalidMesh || entity.mesh >= scene_.meshes.size() || entity.style == MeshStyle::Water) {
            return;
        }
        const CullBounds bounds = entityCullBounds(scene_, entity);
        entity.cameraCulled = !world::aabbVisible(planes, bounds.min, bounds.max);
    };
    // ADR-1082: each entity is culled once. EntityWorld-driven characters go first, over their node
    // ranges, so those ranges stay authoritative (an invalid mesh there is marked visible); every
    // other entity -- authored mesh nodes, static glTF objects -- goes through the same box in the
    // second loop. Before, the second loop re-culled the characters the first had just done, which
    // CPU-skinned every character twice more per frame, and the first found each node's range by a
    // linear scan of the node list per character.
    std::vector<std::uint8_t> done(scene_.entities.size(), 0);
    if (!entityWorld_.entities().empty()) {
        // By name, first node of a name wins -- `findNode`'s rule -- built once per call instead of a
        // scan per character.
        std::unordered_map<std::string_view, std::size_t> nodeIndex;
        nodeIndex.reserve(nodes_.size());
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            nodeIndex.emplace(nodes_[i]->name, i);
        }
        for (const auto& entityPtr : entityWorld_.entities()) {
            const auto at = nodeIndex.find(entityPtr->desc().driven());
            if (at == nodeIndex.end() || at->second >= ranges_.size()) {
                continue;
            }
            const NodeRange& range = ranges_[at->second];
            for (std::size_t k = 0; k < range.entityCount && range.firstEntity + k < scene_.entities.size(); ++k) {
                const std::size_t index = range.firstEntity + k;
                if (done[index] != 0) {
                    continue;
                }
                done[index] = 1;
                Entity& e = scene_.entities[index];
                if (e.mesh == kInvalidMesh || e.mesh >= scene_.meshes.size()) {
                    e.cameraCulled = false;
                    continue;
                }
                const CullBounds bounds = entityCullBounds(scene_, e);
                e.cameraCulled = !world::aabbVisible(planes, bounds.min, bounds.max);
            }
        }
    }
    // EntityWorld-driven characters are handled above so their semantic node ranges remain
    // authoritative. Ordinary authored mesh nodes have no EntityWorld entry, but they still need
    // the same camera visibility contract for characters and static glTF objects.
    for (std::size_t i = 0; i < scene_.entities.size(); ++i) {
        if (done[i] == 0) {
            cullEntity(scene_.entities[i]);
        }
    }
}

Result<void> Composition::setFields(std::vector<entity::FieldDesc> fields) {
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (fields[i].name.empty()) {
            return fail("fields[{}] has no name", i);
        }
        for (std::size_t k = 0; k < i; ++k) {
            if (fields[k].name == fields[i].name) {
                return fail("field '{}' is declared twice", fields[i].name);
            }
        }
    }
    fieldDescs_ = std::move(fields);
    if (params_ != nullptr) {
        installEntities(); // a field binds against the same node table an entity does
    }
    return {};
}

void Composition::updateFields(const FrameTime& time, signals::SignalBus& bus,
                               params::Modulator& modulator) {
    if (params_ == nullptr || entityWorld_.empty()) {
        return;
    }
    entity::FieldUpdate update;
    update.time = time.renderTime;
    update.dt = time.deltaTime;
    update.bus = &bus;
    update.viewPosition = scene_.camera.position;
    update.distanceDetail = scene_.detailLimits.entityDistanceCull; // ADR-186
    update.distanceScale = std::clamp(scene_.detailLimits.distanceScale, 0.05f, 1.0f); // ADR-1094
    update.heroNodes = &heroNodes_;                                                    // ADR-1109
    const std::size_t signalsBefore = bus.size();
    entityWorld_.updateFields(update, *params_);
    if (!fieldRoutesChecked_) {
        fieldRoutesChecked_ = true;
        // A field knob is read before the routes run, deliberately (ADR-097), so a route pointed at
        // one is written and then wiped by the next frame's resetFinals() without ever having been
        // read. That is a reaction that does nothing and says nothing, which is the failure this
        // project has shipped five times -- so it says something.
        const std::string fieldPrefix = entityWorld_.fieldParameterPrefix();
        for (const params::ModRoute& route : modulator.routes()) {
            if (route.target.rfind(fieldPrefix, 0) != 0) {
                continue;
            }
            const std::string message = fmt::format(
                "composition '{}': modulation route '{}' -> '{}' cannot drive a field knob: the "
                "field pass runs before the routes so a field stays a pure function of time "
                "(ADR-097). Keyframe it on the timeline instead.",
                name_, route.source, route.target);
            log::warn("{}", message);
            entityWorld_.recordProblems({message});
        }
    }
    if (bus.size() != signalsBefore) {
        // A field published itself for the first time. Anything routed from `field.<name>.*` was
        // bound at load, when that signal did not exist yet, so it resolved to nothing -- and a
        // route that resolves to nothing and says nothing is the failure this project has shipped
        // five times. One re-bind, here, the same way a new control channel is handled.
        if (auto ok = modulator.bind(bus, *params_); !ok) {
            log::warn("composition '{}': after installing fields: {}", name_, ok.error().message);
        }
    }
    // §19's seam. A field does not add a reaction; it scales the depth of the ones the entity
    // already declared, so the same `audio.bass -> emissiveGain` an author wrote for a static prop
    // becomes spatial without a second reactivity system beside the first one.
    entityWorld_.applySpatialGain(modulator.routes());
}

void Composition::setPerformers(std::vector<Performer> performers) {
    performers_ = std::move(performers);
}

void Composition::setDirectives(std::vector<Directive> directives) {
    std::stable_sort(directives.begin(), directives.end(),
                     [](const Directive& a, const Directive& b) { return a.timeSeconds < b.timeSeconds; });
    directives_ = std::move(directives);
}

void Composition::applyDirectives(double now, double dt) {
    // (now - dt, now]: each second belongs to exactly one step of a forward play or replay. A step
    // with no duration (the first frame; the instant a seek lands on) owns only its own second, and
    // re-applying the same order at the same second leaves the queue exactly as it was.
    for (const Directive& d : directives_) {
        if (d.timeSeconds > now) {
            break;
        }
        const bool due = dt > 0.0 ? d.timeSeconds > now - dt : d.timeSeconds == now;
        if (!due) {
            continue;
        }
        if (d.release) {
            (void)entityWorld_.release(d.entity, d.timeSeconds);
        } else if (d.goal) {
            entity::DirectorGoal g = d.goalSpec;
            g.since = d.timeSeconds;
            g.until = d.goalSpec.until > 0.0 ? d.timeSeconds + d.goalSpec.until : 0.0;
            (void)entityWorld_.setGoal(d.entity, std::move(g));
        } else {
            (void)entityWorld_.direct(d.entity, d.actions, d.timeSeconds);
        }
    }
}

void Composition::setNodeFit(const std::string& nodeName, const PoseFit& fit) {
    if (const CompositionNode* node = findNode(nodeName)) {
        for (const RigId id : node->rigs) {
            if (id < scene_.rigs.size()) {
                scene_.rigs[id].layers.setFit(fit);
            }
        }
    }
}

void Composition::applyPerformers(double now, double dt) {
    for (const Performer& p : performers_) {
        if (!p.pose) {
            continue;
        }
        entity::Entity* e = entityWorld_.find(p.entity);
        if (e == nullptr) {
            continue;
        }
        const PoseFit fit = p.fit ? p.fit(now) : PoseFit{};
        if (p.fit) {
            e->setMotionShare(fit.rest); // ADR-3280: on every step, so that the hand-back fades too
        }
        if (now >= p.from && now < p.to) {
            const PerformerPose pose = p.pose(now);
            entity::DirectorMotion motion;
            if (p.fit) {
                if (!(e->directorMotion().active && e->directorMotion().performance)) {
                    e->holdForPerformance();
                }
                motion.limited = true;
                motion.rotation = glm::vec3(e->heldGroundTilt().x, 0.0f, e->heldGroundTilt().y) * fit.groundLock;
                if (fit.ground > 0.0f && e->standsOnGround()) {
                    GroundSample under = groundQuery().sampleAt(pose.position);
                    const float knee = kneeOf(*e);
                    standOnModels(pose.position + glm::vec3(0.0f, knee, 0.0f), 1.6f * knee, under); // ADR-3236
                    motion.hasGroundPlane = under.valid;
                    motion.groundPoint = under.point;
                    motion.groundNormal = under.normal;
                }
            }
            motion.active = true;
            motion.position = pose.position;
            if (pose.yawRadians) {
                motion.yaw = *pose.yawRadians;
                motion.hasYaw = true;
            }
            // ADR-911 (amended 2026-09-27): the step a performance takes the body without an entry
            // blend PLACES it -- on its mark, wherever the simulation had left it, which on the
            // multicam film was 21.8 m up a hillside -- and says so, so a camera following the body
            // starts again from the mark rather than filtering its way down to it. "Takes" is the
            // first step that finds the body not already performing: a second pass at the same
            // instant (the frame a seek lands on) finds it performing and places nothing twice.
            if (!(p.entrySeconds > 0.0f) && !(e->directorMotion().active && e->directorMotion().performance)) {
                e->markPlaced();
            }
            // ADR-820: an entry blend, from where the simulation had the body on the span's first
            // step to the authored performance. Captured into entity state (so a checkpoint carries
            // it) the first time a step lands inside the span; smoothstep, so the hand-over starts
            // and ends without a velocity step.
            if (p.entrySeconds > 0.0f) {
                entity::PerformanceEntry entry = e->performanceEntry();
                if (!entry.active) {
                    entry.active = true;
                    entry.position = e->state().position();
                    entry.yaw = e->state().yaw;
                    e->setPerformanceEntry(entry);
                }
                const float x = std::clamp(static_cast<float>((now - p.from) / p.entrySeconds), 0.0f, 1.0f);
                const float w = x * x * (3.0f - 2.0f * x);
                if (w < 1.0f) {
                    motion.position = glm::mix(entry.position, pose.position, w);
                    const float target = motion.hasYaw ? motion.yaw : entry.yaw;
                    const float delta = std::remainder(target - entry.yaw, 2.0f * std::numbers::pi_v<float>);
                    motion.yaw = entry.yaw + delta * w;
                    motion.hasYaw = true;
                }
            }
            motion.speed = pose.speed;
            motion.hasSpeed = true;
            motion.performance = true;
            motion.clipOwned = pose.clipOwned;
            motion.timeScale = pose.timeScale;
            e->setDirectorMotion(motion);
        } else if (now >= p.to && now - dt < p.to) {
            // The step the span ends on hands the body back -- where the performance left it, since
            // `travel` still says so -- and nothing else. A pure function of (now, dt), so a replay
            // that steps across the end releases on the same step a play does.
            e->setDirectorMotion(entity::DirectorMotion{});
            e->setPerformanceEntry(entity::PerformanceEntry{});
        }
    }
}

void Composition::updateBehaviour(const FrameTime& time, const signals::SignalBus& bus) {
    // ADR-2225 (115): the navigated crowd is a pure function of the timeline second, so it runs here
    // on every path -- play, seek landing, render -- and reads no bus, no entity and no view mode.
    driveNavigatedCrowd(time.renderTime);
    for (SkinnedRig& rig : scene_.rigs) {
        rig.layers.setFit({}); // ADR-3280
    }
    if (entityWorld_.empty() || params_ == nullptr) {
        return;
    }
    // The director decides first (ADR-209). It reads the action events the *previous* entity update
    // produced and writes the overrides and the director motions this one will execute, so the
    // whole thing is a pure function of the frame sequence and an order somebody chose rather than
    // an order that fell out of where the call happened to be.
    if (!stagingDesc_.empty()) {
        stage::StageContext stageCtx;
        stageCtx.time = time.renderTime;
        stageCtx.dt = time.deltaTime;
        stageCtx.world = &entityWorld_;
        stageCtx.params = params_;
        stageCtx.bus = &bus;
        // The flattened scene, so a step may ask where a node is *drawn* rather than only where the
        // entity arithmetic says it is. One frame old by construction -- see `visualPlacement`.
        stageCtx.visuals = this;
        // ADR-800: a frame at the instant a seek has just landed on is that instant again, not the
        // next one. The seek's replay already ran the director there -- `loadProject` seeks to zero
        // and its first frame is at zero; a render seeks to its start and its first frame is at
        // the start -- and a second pass at the same instant is one more decision than a play
        // makes. On the Glowmere film it entered the saucer's second beat at t = 0 instead of
        // t = 1/60, and every beat after it stayed a frame early: 0.34 m of saucer at 150 s. The
        // director writes parameter *bases*, so skipping it loses nothing the finals reset.
        const bool repeat = time.renderTime == seekLandedSeconds_;
        if (!repeat) {
            seekLandedSeconds_ = -1.0; // the playhead has left the instant; a later return is a new frame
            staging_.update(stageCtx);
            raiseDirectorBeats(time.renderTime);
        } else {
            staging_.holdBack(*params_); // ADR-3237
        }
    }
    applyPerformers(time.renderTime, time.deltaTime); // ADR-758: after the director, before the step
    applyDirectives(time.renderTime, time.deltaTime); // ADR-824: the same point, on both paths
    // ADR-245: what the camera director can see of the world's events, read straight after the
    // staging tick so a scenario that began this frame can claim this frame's cut.
    observeCameraEvents(time.renderTime);
    entity::EntityUpdate update;
    update.time = time.renderTime;
    update.dt = time.deltaTime;
    update.frameIndex = time.frameIndex;
    update.bus = &bus;
    update.viewPosition = scene_.camera.position;
    update.distanceDetail = scene_.detailLimits.entityDistanceCull; // ADR-186
    update.distanceScale = std::clamp(scene_.detailLimits.distanceScale, 0.05f, 1.0f); // ADR-1094
    update.heroNodes = &heroNodes_;                                                    // ADR-1109
    for (const auto& sink : animationSinks_) {
        sink->prepareChain();
    }
    refreshTileGround(time.renderTime); // ADR-1955: the ground as it will be drawn, before the bodies stand on it
    entityWorld_.update(update, *params_);
}

void Composition::raiseDirectorBeats(double time) {
    // Phase D §26/§38: a director beat is a world event -- "abduction/beam" -- raised at the
    // scenario actor's body, so a character can hear the saucer start to beam and react to it
    // the way it reacts to anything else, and no character code knows a scenario exists. The
    // authored beats stay the director's; this only tells the world they happened.
    //
    // Not reproduced by a scrub: a seek resets the director (ADR-209) and restarts its run,
    // so a beat heard on a play is not heard on a replay, exactly as the scenario itself is not.
    for (const stage::StageEvent& event : staging_.events()) {
        if (event.kind != stage::StageEventKind::Beat) {
            continue;
        }
        entity::WorldEvent w;
        w.type = entityWorld_.eventType(event.scenario + "/" + event.beat);
        w.time = time;
        for (const stage::ScenarioDesc& scenario : stagingDesc_.scenarios) {
            if (scenario.name != event.scenario) {
                continue;
            }
            for (const stage::ActorDesc& actor : stagingDesc_.actors) {
                if (actor.name == scenario.actor) {
                    const auto& all = entityWorld_.entities();
                    for (std::size_t e = 0; e < all.size(); ++e) {
                        if (all[e]->name() == actor.driven()) {
                            w.position = all[e]->state().position();
                            w.source = e;
                        }
                    }
                }
            }
        }
        for (const entity::EntityWorld::EventProfile& profile : entityWorld_.eventProfiles()) {
            if (profile.name == entityWorld_.eventName(w.type)) {
                w.radius = profile.radius;
                w.magnitude = profile.magnitude;
            }
        }
        entityWorld_.emitEvent(w);
    }
}

// ---- ADR-671: a scrub that replays the director -----------------------------------------------

void Composition::ReplayPlacement::capture() {
    const Composition& c = comp_;
    const std::size_t count = std::min(c.nodes_.size(), c.ranges_.size());
    placed_.resize(count);
    valid_.assign(count, 0u);
    // The root fold `applyParameters` puts every node through, with the same arithmetic.
    const float rootScale = (c.rootScale_ != nullptr ? c.rootScale_->value() : 1.0f) +
                            (c.rootImpulse_ != nullptr ? c.rootImpulse_->value() : 0.0f);
    Transform root;
    root.rotation = glm::angleAxis(c.rootAngle_, glm::vec3(0.0f, 1.0f, 0.0f));
    root.scale = glm::vec3(rootScale);
    root.position = c.center_ - root.rotation * (c.center_ * rootScale);
    for (std::size_t i = 0; i < count; ++i) {
        const CompositionNode& node = *c.nodes_[i];
        const NodeRange& range = c.ranges_[i];
        const Transform full = compose(root, c.nodeWorldTransform(node));
        stage::VisualPlacement& out = placed_[i];
        out.origin = full.position;
        out.centre = out.origin;
        if (node.kind == NodeKind::Particles && range.particleIndex >= 0) {
            ParticleSystem ps = node.particleRest;
            applyParticleParameters(node.particleParams, node.particleRest, ps);
            out.centre = transformPoint(full, ps.position);
            valid_[i] = 1u;
            continue;
        }
        bool any = false;
        glm::vec3 lo(0.0f);
        glm::vec3 hi(0.0f);
        for (std::size_t k = 0; k < range.entityCount && k < range.restTransforms.size() &&
                                range.firstEntity + k < c.scene_.entities.size();
             ++k) {
            const Entity& entity = c.scene_.entities[range.firstEntity + k];
            if (entity.mesh >= c.scene_.meshes.size()) {
                continue;
            }
            const Transform world = compose(full, range.restTransforms[k]);
            const auto& [bmin, bmax] = c.scene_.meshBounds(entity.mesh);
            for (int corner = 0; corner < 8; ++corner) {
                const glm::vec3 p((corner & 1) ? bmax.x : bmin.x, (corner & 2) ? bmax.y : bmin.y,
                                  (corner & 4) ? bmax.z : bmin.z);
                const glm::vec3 w = transformPoint(world, p);
                if (!any) {
                    lo = w;
                    hi = w;
                    any = true;
                } else {
                    lo = glm::min(lo, w);
                    hi = glm::max(hi, w);
                }
            }
        }
        if (any) {
            out.centre = (lo + hi) * 0.5f;
        }
        valid_[i] = 1u;
    }
}

bool Composition::ReplayPlacement::visualPlacement(std::string_view node,
                                                   stage::VisualPlacement& out) const {
    for (std::size_t i = 0; i < placed_.size() && i < comp_.nodes_.size(); ++i) {
        if (comp_.nodes_[i]->name == node) {
            if (i >= valid_.size() || valid_[i] == 0u) {
                return false; // nothing "flattened" yet: the play's frame zero answers false too
            }
            out = placed_[i];
            return true;
        }
    }
    return false;
}

// ---- ADR-3230: a seek that replays what the clips were asked ------------------------------------
//
// A pose is a function of the clip player's clock, and the clock is history: a walk began when the body
// began to walk, and its rate has followed the body's speed since. The replay rebuilt the bodies and left
// every player as the frame before the seek had it, so the landing frame asked for a clip that started
// there and then, and a scrub drew legs from somewhere else in the stride.
//
// So every replayed step asks what a frame asks: the bodies, then the sequence's cues, then the players.
// That is a few comparisons a body. Posing is the dear part and is done only where a pose is itself
// history:
//   * a foot put on the ground samples the ground under where the foot was the frame before, and a rig
//     posed at a rate keeps the pose of its last grid instant -- both a few frames deep, so the last
//     `tail()` steps pose those rigs;
//   * a foot held for a whole stance remembers where it landed. That is posed on the step the stance
//     begins, and on no other until the next one.
class Composition::PoseReplay {
public:
    struct Memory {
        struct Rig {
            AnimationPlayer::Clock clock;
            std::vector<PoseLayer::StanceMemory> stances; // the locking layers', in order
            std::optional<FirstStepMemory> firstStep;     // ADR-3253: where the feet stood when the walk began
            double posedAt = -1.0;
        };
        struct Node {
            NodeAnimationRequest request;
            std::vector<Rig> rigs;
        };
        std::vector<Node> nodes;
        [[nodiscard]] std::size_t bytes() const {
            std::size_t n = sizeof(Memory) + nodes.size() * sizeof(Node);
            for (const Node& node : nodes) {
                for (const Rig& rig : node.rigs) {
                    n += sizeof(Rig) + rig.stances.size() * sizeof(PoseLayer::StanceMemory);
                }
            }
            return n;
        }
    };

    PoseReplay(Composition& comp, double target, double step)
        : comp_(comp), moving_(target > 0.0) {
        for (const auto& sink : comp.animationSinks_) {
            add(comp.findNode(sink->nodeName()), sink.get());
        }
        for (const std::string& name : comp.clipCues_.nodes) {
            add(comp.findNode(name), nullptr);
        }
        for (const Slot& slot : slots_) {
            for (const RigSlot& r : slot.rigs) {
                if (r.lagging) {
                    // The foot under the last pose is right to a millimetre after two; the rest is for a leg
                    // at full reach, whose foot also moves with the ground it was given. That error shrinks by
                    // a factor a step. At 32 steps a few poses in a thousand still differ by millionths, at 64 none did
                    // (180 seconds of a 23-character piece). Twice the steps nearly doubles a short scrub, so only a
                    // render, which seeks once, takes them.
                    tail_ = std::max<std::uint64_t>(tail_, comp.seekForRender_ ? 64 : 32);
                }
                if (r.stance) {
                    tail_ = std::max<std::uint64_t>(tail_, 1); // the landing pose itself, solved in its stance
                }
                if (comp.scene_.rigs[r.id].updateHz > 0.0f) {
                    const double frames = 1.0 / (static_cast<double>(comp.scene_.rigs[r.id].updateHz) * step);
                    tail_ = std::max(tail_, static_cast<std::uint64_t>(std::ceil(frames)) + 1);
                }
            }
        }
    }

    [[nodiscard]] bool empty() const { return slots_.empty(); }
    [[nodiscard]] std::uint64_t tail() const { return tail_; }

    // Back to where a play from zero begins: what the file asked for, and nothing asked since. A seek to
    // zero stops here -- its landing frame is the play's first frame, which does the asking itself.
    void reset() {
        for (Slot& slot : slots_) {
            CompositionNode& node = *slot.node;
            if (node.animationAuthored) {
                node.animation.state = node.animationAuthored->state;
                node.animation.blend = node.animationAuthored->blend;
                node.animation.speed = node.animationAuthored->speed;
            }
            node.animationApplied.clear();
            node.animationAppliedAt = 0.0;
            node.animationBlendFrom = std::numeric_limits<double>::quiet_NaN();
            node.animationPushed = false;
            node.animationRebase = false;
            node.animationLoop.reset();
            for (const RigSlot& r : slot.rigs) {
                SkinnedRig& rig = comp_.scene_.rigs[r.id];
                rig.player.resetClock();
                rig.firstStepMemory = {};
                if (!moving_) {
                    continue;
                }
                rig.paletteTime = -1.0;
                rig.posedByReplay = false;
                for (PoseLayer& layer : rig.layers.layers()) {
                    layer.stance = PoseLayer::StanceMemory{};
                }
            }
        }
    }

    void step(double now, std::uint64_t stepsLeft, params::ParameterSet& params, bool offsetsApplied) {
        if (!moving_) {
            return;
        }
        // Decided before anything is asked: a frame drives its layers from the players as the last frame left them.
        bool any = false;
        for (Slot& slot : slots_) {
            for (RigSlot& r : slot.rigs) {
                r.pose = wantsPose(slot, r, now, stepsLeft);
                any = any || r.pose;
            }
        }
        const bool writeOffsets = any && !offsetsApplied;
        if (writeOffsets) {
            comp_.entityWorld_.applyAllOffsets(); // the drawn transforms the layers place feet with
        }
        for (Slot& slot : slots_) {
            if (slot.sink == nullptr || !slot.sink->entity().active()) {
                continue; // a cue's node, or a body a set piece has taken: a frame asks it for nothing
            }
            const entity::LocomotionState& state = slot.sink->entity().locomotion();
            if (std::any_of(slot.rigs.begin(), slot.rigs.end(), [](const RigSlot& r) { return r.pose; })) {
                slot.sink->driveLayers(state);
            }
            slot.sink->requestClip(*slot.node, state);
        }
        for (Slot& slot : slots_) {
            for (const RigSlot& r : slot.rigs) {
                comp_.scene_.rigs[r.id].layers.setFit({}); // ADR-3280: as a frame does, before its cues
            }
        }
        if (comp_.clipCues_.apply) {
            comp_.clipCues_.apply(now);
        }
        for (Slot& slot : slots_) {
            comp_.pushAnimation(*slot.node, now, /*warn=*/false);
            for (RigSlot& r : slot.rigs) {
                if (!r.pose) {
                    continue;
                }
                SkinnedRig& rig = comp_.scene_.rigs[r.id];
                rig.evaluate(now, rig.rateFor(0.0f));
                rig.posedByReplay = true;
            }
        }
        // ADR-3253: where the feet stand on the step a walk begins, and on the one that lifts the planted foot, which nothing after
        // them can say.
        bool placed = writeOffsets;
        for (Slot& slot : slots_) {
            for (RigSlot& r : slot.rigs) {
                SkinnedRig& rig = comp_.scene_.rigs[r.id];
                if (slot.sink == nullptr || !rig.enabled || !rig.firstStepRemembers(now, rig.rateFor(0.0f)) || !slot.sink->entity().active()) {
                    continue;
                }
                if (!offsetsApplied && !placed) {
                    comp_.entityWorld_.applyAllOffsets();
                    placed = true;
                }
                slot.sink->placeFirstStep(*slot.node);
                rig.rememberFirstStep(now, rig.rateFor(0.0f));
            }
        }
        if (placed) {
            params.resetFinals();
        }
    }

    [[nodiscard]] Memory capture() const {
        Memory out;
        out.nodes.reserve(slots_.size());
        for (const Slot& slot : slots_) {
            Memory::Node& node = out.nodes.emplace_back();
            const CompositionNode& from = *slot.node;
            node.request = {from.animation.state,    from.animation.blend,  from.animation.speed,
                            from.animationApplied,   from.animationAppliedAt, from.animationBlendFrom,
                            from.animationPushed,    from.animationRebase,  from.animationLoop};
            for (const RigSlot& r : slot.rigs) {
                const SkinnedRig& rig = comp_.scene_.rigs[r.id];
                Memory::Rig& kept = node.rigs.emplace_back();
                kept.clock = rig.player.clock();
                kept.posedAt = r.posedAt;
                if (rig.firstStepMemory.on) {
                    kept.firstStep = rig.firstStepMemory;
                }
                for (const PoseLayer& layer : rig.layers.layers()) {
                    if (layer.locksStance()) {
                        kept.stances.push_back(layer.stance);
                    }
                }
            }
        }
        return out;
    }

    void restore(const Memory& memory) {
        for (std::size_t i = 0; i < slots_.size() && i < memory.nodes.size(); ++i) {
            CompositionNode& to = *slots_[i].node;
            const NodeAnimationRequest& q = memory.nodes[i].request;
            to.animation.state = q.state;
            to.animation.blend = q.blend;
            to.animation.speed = q.speed;
            to.animationApplied = q.applied;
            to.animationAppliedAt = q.appliedAt;
            to.animationBlendFrom = q.blendFrom;
            to.animationPushed = q.pushed;
            to.animationRebase = q.rebase;
            to.animationLoop = q.loop;
            for (std::size_t k = 0; k < slots_[i].rigs.size() && k < memory.nodes[i].rigs.size(); ++k) {
                RigSlot& r = slots_[i].rigs[k];
                SkinnedRig& rig = comp_.scene_.rigs[r.id];
                const Memory::Rig& kept = memory.nodes[i].rigs[k];
                rig.player.setClock(kept.clock);
                r.posedAt = kept.posedAt;
                rig.firstStepMemory = kept.firstStep.value_or(FirstStepMemory{});
                std::size_t n = 0;
                for (PoseLayer& layer : rig.layers.layers()) {
                    if (layer.locksStance() && n < kept.stances.size()) {
                        layer.stance = kept.stances[n++];
                    }
                }
            }
        }
    }

    // The host's part of the checkpoints' key: which nodes and rigs this carries, and the cues.
    [[nodiscard]] std::uint64_t key(std::uint64_t base) const {
        if (slots_.empty()) {
            return base;
        }
        std::uint64_t h = comp_.clipCues_.key;
        const auto mix = [&h](std::uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
        for (const Slot& slot : slots_) {
            mix(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(slot.node)));
            mix(slot.sink != nullptr ? slot.sink->chainKey() : 0);
            for (const RigSlot& r : slot.rigs) {
                mix(r.id);
                mix((r.stance ? 1u : 0u) | (r.lagging ? 2u : 0u) | (comp_.scene_.rigs[r.id].firstStep != nullptr ? 4u : 0u));
            }
        }
        return base ^ (h + 0x9e3779b97f4a7c15ull + (base << 6) + (base >> 2));
    }

private:
    struct RigSlot {
        RigId id = kInvalidRig;
        bool stance = false;    // a foot layer holds its foot for a whole stance
        bool lagging = false;   // a foot layer reads the ground under the last pose
        bool pose = false;      // this step
        double posedAt = -1.0;  // the grid instant this rig's feet were last looked at
    };
    struct Slot {
        CompositionNode* node = nullptr;
        AnimationSink* sink = nullptr;
        std::vector<RigSlot> rigs;
    };

    void add(CompositionNode* node, AnimationSink* sink) {
        if (node == nullptr || node->rigs.empty() ||
            std::any_of(slots_.begin(), slots_.end(), [&](const Slot& s) { return s.node == node; })) {
            return;
        }
        Slot slot;
        slot.node = node;
        slot.sink = sink;
        if (sink != nullptr) {
            sink->placeFirstStep(*node);
        }
        for (const RigId id : node->rigs) {
            if (id >= comp_.scene_.rigs.size()) {
                continue;
            }
            RigSlot r;
            r.id = id;
            if (sink != nullptr) {
                for (const PoseLayer& layer : comp_.scene_.rigs[id].layers.layers()) {
                    if (layer.kind != PoseLayerKind::Foot || layer.drive != PoseLayerDrive::Ground) {
                        continue;
                    }
                    r.stance = r.stance || layer.locksStance();
                    r.lagging = r.lagging || !layer.locksStance();
                }
            }
            slot.rigs.push_back(r);
        }
        slots_.push_back(std::move(slot));
    }

    bool wantsPose(const Slot& slot, RigSlot& r, double now, std::uint64_t stepsLeft) {
        SkinnedRig& rig = comp_.scene_.rigs[r.id];
        if (!rig.enabled || !rig.valid() || (slot.sink != nullptr && !slot.sink->entity().active())) {
            return false;
        }
        if ((r.lagging || r.stance || rig.updateHz > 0.0f) &&
            (stepsLeft < tail_ || (comp_.contactMeasuring_ && (r.lagging || r.stance)))) {
            r.posedAt = SkinnedRig::sampleTime(now, rig.rateFor(0.0f));
            return true;
        }
        if (!r.stance) {
            return false;
        }
        if (r.lagging) {
            return true; // its body may be moved by the other feet, so a stance begins from every one of them
        }
        const double t = SkinnedRig::sampleTime(now, rig.rateFor(0.0f));
        if (t == r.posedAt) {
            return false; // a frame would not pose it either
        }
        r.posedAt = t;
        const entity::LocomotionState& state = slot.sink->entity().locomotion();
        if (!state.hasGroundPlane) {
            return false; // the layers are off, and what they remember waits
        }
        bool begins = false;
        for (PoseLayer& layer : rig.layers.layers()) {
            if (layer.locksStance()) {
                readFootContact(rig, layer, state.time);
                begins = begins || (layer.inContact && !layer.continuesStance(t));
            }
        }
        if (begins) {
            return true;
        }
        for (PoseLayer& layer : rig.layers.layers()) {
            if (!layer.locksStance()) {
                continue;
            }
            if (layer.inContact) {
                layer.rememberStance(t); // where it is held does not change until the stance does
            } else {
                layer.stance.holding = false;
            }
        }
        return false;
    }

    Composition& comp_;
    std::vector<Slot> slots_;
    std::uint64_t tail_ = 0;
    bool moving_ = false; // the target is past zero
};

namespace {

// ADR-700: the composition's half of a checkpoint. Everything the replay hooks read across steps:
// the director, whole, with the bases it had written, and the one-step-old placement it asks.
struct DirectorCheckpoint final : entity::HostCheckpoint {
    stage::Staging::Checkpoint staging;
    std::vector<stage::VisualPlacement> placed;
    std::vector<std::uint8_t> valid;
    world::HistoryBank::Snapshot history; // ADR-703: empty when nothing subscribes to HIST
    std::shared_ptr<const entity::HostCheckpoint> signals; // ADR-870: null when the replay has no bus
    std::vector<params::ProcessorChain::State> reactions;  // ADR-870: the reaction routes' envelopes
    std::vector<TileEvent> landings;                       // ADR-1954: the tiles ground's springs so far
    Composition::PoseReplay::Memory poses;                 // ADR-3230: what the clips were asked
    std::shared_ptr<const contact::Recorder::Snapshot> contacts; // ADR-3231: null when none are recorded
    std::size_t measured = 0;
    [[nodiscard]] std::size_t bytes() const override { return measured; }
};

// ADR-703: the host half of a checkpoint for a scene with no director -- the transform history and
// nothing else, since without a director the replay has no other host state.
// ADR-870: and the replayed signal pipeline's state, when there is one.
struct HistoryCheckpoint final : entity::HostCheckpoint {
    world::HistoryBank::Snapshot history;
    std::shared_ptr<const entity::HostCheckpoint> signals;
    std::vector<params::ProcessorChain::State> reactions;
    std::vector<TileEvent> landings; // ADR-1954: the tiles ground's springs so far
    Composition::PoseReplay::Memory poses; // ADR-3230: what the clips were asked
    std::shared_ptr<const contact::Recorder::Snapshot> contacts; // ADR-3231: null when none are recorded
    [[nodiscard]] std::size_t bytes() const override {
        return history.bytes() + sizeof(HistoryCheckpoint) + (signals != nullptr ? signals->bytes() : 0) +
               reactions.size() * sizeof(params::ProcessorChain::State) + landings.size() * sizeof(TileEvent) +
               poses.bytes() + (contacts != nullptr ? contacts->bytes() : 0);
    }
};

// The checkpoint key with HIST's inputs folded in: which nodes are recorded, how deep, and the
// automation the replay re-applies. A new subscriber has no history in any checkpoint taken before
// it, so the set must drop.
std::uint64_t withHistoryKey(std::uint64_t key, const world::HistoryBank* bank) {
    if (bank == nullptr || bank->empty()) {
        return key; // exactly the key a scene with no HIST had
    }
    return key ^ (bank->key() + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2));
}

// ADR-870: an entity's `reactions` are modulation routes (ADR-088), and a play applies them to the
// finals before the director and the bodies read them -- the saucer's height rides `audio.bass`,
// and the aliens that watch it see it there. A replay with a bus applies them too; these are they.
bool isReaction(const params::ModRoute& route) { return route.fromEntity; }

// Their envelopes are history, so they ride in the checkpoint, in route order.
std::vector<params::ProcessorChain::State> reactionStates(const params::Modulator& modulator) {
    std::vector<params::ProcessorChain::State> out;
    for (const params::ModRoute& route : modulator.routes()) {
        if (isReaction(route)) {
            out.push_back(route.state);
        }
    }
    return out;
}

void restoreReactionStates(params::Modulator& modulator, const std::vector<params::ProcessorChain::State>& states) {
    std::size_t i = 0;
    for (params::ModRoute& route : modulator.routes()) {
        if (isReaction(route) && i < states.size()) {
            route.state = states[i++];
        }
    }
}

// The replayed signals' inputs and the reaction routes' definitions, folded in the same way. No
// source leaves the key exactly as it was, so a scene with no audio keeps the checkpoints it had.
std::uint64_t withSignalKey(std::uint64_t key, const entity::ReplaySignalSource* signals,
                            const params::Modulator* reactions) {
    if (signals == nullptr) {
        return key;
    }
    std::uint64_t h = signals->inputKey();
    const auto mix = [&h](std::uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
    const auto bits = [](float f) {
        std::uint32_t u = 0;
        std::memcpy(&u, &f, sizeof u);
        return static_cast<std::uint64_t>(u);
    };
    if (reactions != nullptr) {
        mix(bits(reactions->masterGain));
        for (const params::ModRoute& r : reactions->routes()) {
            if (!isReaction(r)) {
                continue;
            }
            mix(std::hash<std::string>{}(r.source));
            mix(std::hash<std::string>{}(r.target));
            mix(static_cast<std::uint64_t>(r.component + 1));
            mix(bits(r.amount));
            mix(static_cast<std::uint64_t>(r.op));
            mix(static_cast<std::uint64_t>(r.polarity));
            mix(r.enabled ? 1u : 0u);
            mix(bits(r.spatialGain));
            // ADR-900: the depth changes what a reaction writes, and the delay is chain state.
            mix(std::hash<std::string>{}(r.depthSource));
            mix(bits(r.depthMin));
            mix(bits(r.depthMax));
            const params::ProcessorChain& c = r.chain;
            for (const float f : {c.delayMs, c.gain, c.offset, c.curveAmount, c.clampMin, c.clampMax, c.thresholdLevel,
                                  c.attackMs, c.decayMs, c.envelopeHoldMs, c.envelopeFallPerSecond, c.remapInMin,
                                  c.remapInMax, c.remapOutMin, c.remapOutMax, c.envelopeRefractoryMs,
                                  c.envelopeRearm, c.trendSeconds, c.trendFastMs, c.trendFloor}) {
                mix(bits(f));
            }
            mix(static_cast<std::uint64_t>(c.curve));
            mix(static_cast<std::uint64_t>(c.threshold));
            mix(static_cast<std::uint64_t>(c.envelope));
            mix((c.clampEnabled ? 1u : 0u) | (c.remapEnabled ? 2u : 0u) | (c.integrate ? 4u : 0u));
            mix(bits(c.springHz)); // ADR-1041
            mix(bits(c.springDamping));
            mix(bits(c.normalizeSeconds)); // ADR-1182
            mix(bits(c.normalizeFloor));
            mix(bits(c.normalizeSmoothMs));
        }
    }
    return key ^ (h + 0x7f4a7c159e3779b9ull + (key << 6) + (key >> 2));
}

} // namespace

std::uint64_t Composition::replayInputKey() const {
    // What the director's replay reads that is not a parameter base (the bases are hashed by the
    // entity world): the staging description and registration, and the root fold and centre
    // `ReplayPlacement` composes every node through. A structural edit of the scene re-flattens,
    // and a flatten re-installs the navigator, which moves the entity world's own epoch.
    std::uint64_t h = 0x9e3779b97f4a7c15ull;
    const auto mix = [&h](std::uint64_t v) {
        h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    };
    const auto bits = [](float f) {
        std::uint32_t u = 0;
        std::memcpy(&u, &f, sizeof u);
        return static_cast<std::uint64_t>(u);
    };
    mix(staging_.epoch());
    mix(stagingDesc_.empty() ? 0u : 1u);
    mix(tileMotion_ != nullptr ? tileMotion_->key : 0u); // ADR-1998: the music the ground moves to
    for (const Performer& p : performers_) { // ADR-758: a changed performance is a different replay
        mix(p.signature);
    }
    for (const Directive& d : directives_) { // ADR-824: likewise a changed schedule of orders
        mix(d.signature);
    }
    for (const auto& [key, slot] : motionSlots_) { // ADR-825: a newly published database is new input
        mix(slot->status().publishes);
        mix(slot->current() != nullptr ? 1u : 0u);
    }
    mix(bits(rootAngle_));
    mix(bits(center_.x));
    mix(bits(center_.y));
    mix(bits(center_.z));
    mix(nodes_.size());
    mix(ranges_.size());
    mix(scene_.meshes.size());
    mix(scene_.entities.size());
    return h;
}

void Composition::seekWithDirector(double seconds, params::ParameterSet& params,
                                   entity::SeekBudget budget, double step,
                                   entity::ReplaySignalSource* signals) {
    ensureBuilt(); // an edit since the last frame: what is replayed is the scene as it now is (ADR-3251)
    // ADR-2225 (115): the one seek entry point seeks the navigated crowd too, to the same second, on the crowd's own
    // fixed 1/60 grid whatever step the entity replay uses (ADR-2239: `step` is the play's frame grid). It keeps its own checkpoints (it reads no entity, no bus and no route); the day
    // it reads an entity, or an entity reads it, it joins the hooks below -- the mixed-scene test in
    // tests/unit/test_crowd_world.cpp ("crowd lab 804") is what holds the two seeks equal until then.
    if (contacts_ != nullptr || contactsStale_) {
        prepareContacts(); // a crowd's footfalls ask what they are on
    }
    syncCrowdInputs();
    syncCrowdFeet();
    crowd_.advanceTo(seconds);
    // ADR-3230: as a played frame does before its bodies step. A seek in a fresh process replayed every step with
    // no providers, and landed on a body that had only just begun to move.
    for (const auto& sink : animationSinks_) {
        sink->prepareChain();
    }
    // ADR-3260: what floats is where it was at the second being replayed, not where the last frame left it.
    struct Replaying {
        std::optional<Replayed>& at;
        ~Replaying() { at.reset(); }
    } const replaying{replayed_};
    const world::HistoryAutomation* const automation = historyBank_ != nullptr ? historyBank_->automation() : nullptr;
    const auto replay = [&](double now) { replayed_ = Replayed{now, automation}; };
    staging_.reset(&entityWorld_, &params);
    seekPlacementLive_ = false;
    // ADR-870: the replay's bus. Reset to a play's frame-zero state here -- a replay from zero starts
    // there, and a checkpoint restore overwrites it -- and rebuilt at the top of every step.
    const signals::SignalBus* const bus = signals != nullptr ? &signals->bus() : nullptr;
    if (signals != nullptr) {
        signals->reset();
    }
    // ADR-870: the entity reaction routes, replayed on that bus. Their envelopes start where the
    // host's seek left them -- `Engine::seekSeconds` resets the modulator's state first -- and end
    // where the replay leaves them, which is where the next played frame continues from.
    params::Modulator* const reactions = bus != nullptr ? modulator_ : nullptr;
    const auto applyReactions = [&](double dt) {
        if (reactions != nullptr) {
            reactions->applyRoutesWhere(*bus, params, dt, &isReaction);
        }
    };
    // ADR-703: HIST is replayed with the simulation. Cleared first -- a replay from zero starts with
    // no history, and a restore overwrites it -- then recorded after every replayed step and carried
    // in every checkpoint. With nothing subscribed none of this runs and the hooks are unchanged.
    world::HistoryBank* const history = historyBank_ != nullptr && !historyBank_->empty() ? historyBank_ : nullptr;
    if (history != nullptr) {
        history->clear();
    }
    // ADR-3230: the clips are replayed with the bodies that ask for them.
    PoseReplay poses(*this, seconds, step);
    poses.reset();
    // ADR-3231: and what touches what, from the same bodies and clips, last on each step.
    if (contacts_ != nullptr || contactsStale_) {
        prepareContacts();
    }
    if (contacts_ != nullptr) {
        contacts_->reset();
    }
    const auto contactsNow = [&]() -> std::shared_ptr<const contact::Recorder::Snapshot> {
        return contacts_ != nullptr ? std::make_shared<const contact::Recorder::Snapshot>(contacts_->snapshot()) : nullptr;
    };
    const auto withContactKey = [&](std::uint64_t key) {
        return contacts_ != nullptr
                   ? key ^ ((contactKey_ ^ (automation != nullptr ? automation->key() : 0)) + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2))
                   : key;
    };
    if (stagingDesc_.empty()) {
        entity::EntityWorld::SeekHooks hooks;
        hooks.inputKey = withContactKey(poses.key(withSignalKey(withHistoryKey(replayInputKey(), history), signals, reactions)));
        if (!poses.empty() || contacts_ != nullptr) {
            hooks.poseTail = poses.tail();
            hooks.pose = [&](double now, std::uint64_t stepsLeft) {
                replay(now);
                floatContacts();
                poses.step(now, stepsLeft, params, /*offsetsApplied=*/false);
                if (contacts_ != nullptr && seconds > 0.0) { // at 0 no clip has been asked for: the first frame records it
                    params.resetFinals();
                    entityWorld_.applyAllOffsets(); // where the bodies are drawn
                    recordContacts(now, automation);
                    params.resetFinals();
                }
            };
        }
        if (!performers_.empty() || !directives_.empty() || signals != nullptr) {
            // ADR-758/824: the director-less replay still has the direction a sequence brings.
            // ADR-870: and the frame's bus, built first, as `Engine::update` builds it first, and
            // the reactions on finals rebuilt from the bases, as its routes are. The order is a
            // play frame's: bus, routes, then the direction `updateBehaviour` applies (performers,
            // then scheduled orders), then the entity step.
            hooks.before = [&, signals](double now, double dt) {
                if (signals != nullptr) {
                    signals->build(now, dt);
                    params.resetFinals();
                    applyReactions(dt);
                }
                applyPerformers(now, dt);
                applyDirectives(now, dt);
            };
        }
        if (history != nullptr) {
            hooks.after = [&](double now, double) {
                // The drawn transform a play's flattening would have used: finals rebuilt from the
                // bases, every body's offsets written on, recorded, and the finals put back as the
                // director-less replay keeps them (reset, never written) so the step after reads
                // exactly what it read before HIST existed.
                replay(now);
                params.resetFinals();
                entityWorld_.applyAllOffsets();
                recordHistory(*history, now, history->automation());
                params.resetFinals();
            };
        }
        if (history != nullptr || signals != nullptr || tileGround_.valid() || !poses.empty() || contacts_ != nullptr) {
            hooks.capture = [&]() -> std::shared_ptr<const entity::HostCheckpoint> {
                auto c = std::make_shared<HistoryCheckpoint>();
                c->landings = tileGround_.landings();
                c->poses = poses.capture();
                c->contacts = contactsNow();
                if (history != nullptr) {
                    c->history = history->snapshot();
                }
                if (signals != nullptr) {
                    c->signals = signals->capture();
                }
                if (reactions != nullptr) {
                    c->reactions = reactionStates(*reactions);
                }
                return c;
            };
            hooks.restore = [&](const entity::HostCheckpoint& host) {
                const auto& c = static_cast<const HistoryCheckpoint&>(host);
                poses.restore(c.poses);
                if (contacts_ != nullptr && c.contacts != nullptr) {
                    contacts_->restore(*c.contacts);
                }
                tileGround_.restoreLandings(c.landings);
                if (history != nullptr) {
                    history->restore(c.history);
                }
                if (signals != nullptr && c.signals != nullptr) {
                    signals->restore(*c.signals);
                }
                if (reactions != nullptr) {
                    restoreReactionStates(*reactions, c.reactions);
                }
            };
        }
        tileGround_.forgetAfter(seconds); // ADR-1954: the landings that had not happened yet
        refreshTileGround(seconds);
        entityWorld_.seek(seconds, &params, bus, step, budget, &hooks);
        return;
    }
    ReplayPlacement placement(*this);
    placement.capture();
    placement.invalidate(); // the play's first frame has no flattening to ask
    entity::EntityWorld::SeekHooks hooks;
    hooks.before = [&](double now, double dt) {
        // A play frame's top: the frame's signals (ADR-870, when the host's pipeline is
        // deterministic), finals rebuilt from bases, then the director (ADR-209), then the
        // entities. Modulation routes are still not replayed: the finals stay unmodulated, and the
        // director and the bodies read the bus directly.
        if (signals != nullptr) {
            signals->build(now, dt);
        }
        params.resetFinals();
        applyReactions(dt); // ADR-870: the entity reactions, where a play's routes land
        stage::StageContext ctx;
        ctx.time = now;
        ctx.dt = dt;
        ctx.world = &entityWorld_;
        ctx.params = &params;
        ctx.visuals = &placement;
        ctx.bus = bus;
        staging_.update(ctx);
        raiseDirectorBeats(now);
        applyPerformers(now, dt); // ADR-758: the same point of the step a play applies them at
        applyDirectives(now, dt); // ADR-824
    };
    hooks.after = [&](double now, double) {
        replay(now);
        // The offsets a play's entity pass writes, and the "flattening" the next step's director
        // will ask about.
        entityWorld_.applyAllOffsets();
        placement.capture();
        // ADR-703: the same finals the placement just read, so HIST records what a play draws.
        if (history != nullptr) {
            recordHistory(*history, now, history->automation());
        }
    };
    hooks.capture = [&]() -> std::shared_ptr<const entity::HostCheckpoint> {
        auto c = std::make_shared<DirectorCheckpoint>();
        const std::uint64_t before = core::allocCounters().bytes;
        c->staging = staging_.checkpoint(params);
        c->placed = placement.placed();
        c->valid = placement.valid();
        c->landings = tileGround_.landings();
        c->poses = poses.capture();
        c->contacts = contactsNow();
        if (history != nullptr) {
            c->history = history->snapshot();
        }
        if (signals != nullptr) {
            c->signals = signals->capture();
        }
        if (reactions != nullptr) {
            c->reactions = reactionStates(*reactions);
        }
        c->measured = static_cast<std::size_t>(core::allocCounters().bytes - before) + sizeof(DirectorCheckpoint);
        return c;
    };
    hooks.restore = [&](const entity::HostCheckpoint& host) {
        const auto& c = static_cast<const DirectorCheckpoint&>(host);
        poses.restore(c.poses);
        if (contacts_ != nullptr && c.contacts != nullptr) {
            contacts_->restore(*c.contacts);
        }
        staging_.restore(c.staging, params);
        tileGround_.restoreLandings(c.landings);
        placement.set(c.placed, c.valid);
        if (history != nullptr) {
            history->restore(c.history);
        }
        if (signals != nullptr && c.signals != nullptr) {
            signals->restore(*c.signals);
        }
        if (reactions != nullptr) {
            restoreReactionStates(*reactions, c.reactions);
        }
    };
    hooks.inputKey = withContactKey(poses.key(withSignalKey(withHistoryKey(replayInputKey(), history), signals, reactions)));
    if (!poses.empty() || contacts_ != nullptr) {
        hooks.poseTail = poses.tail();
        // After `after`, which wrote the bodies' offsets.
        hooks.pose = [&](double now, std::uint64_t stepsLeft) {
            replay(now);
            floatContacts();
            poses.step(now, stepsLeft, params, /*offsetsApplied=*/true);
            if (seconds > 0.0) { // at 0 no clip has been asked for: the first frame records it
                recordContacts(now, automation);
            }
        };
    }
    tileGround_.forgetAfter(seconds); // ADR-1954: the landings that had not happened yet
    refreshTileGround(seconds);
    entityWorld_.seek(seconds, &params, bus, step, budget, &hooks);
    seekPlaced_ = placement.placed();
    seekPlacedValid_ = placement.valid();
    seekPlacementLive_ = true;
    seekLandedSeconds_ = seconds;
}

namespace {
// ADR-3150: `colour` with `height`'s grey (its R) as its alpha, at the larger of the two sizes (each resampled bilinearly,
// wrapping: both are tiles), so neither map loses detail to the other. One composite per (colour, height, their
// versions) for the life of the process.
std::shared_ptr<const TextureData> withHeightAlpha(const std::string& key, const assets::ImageAsset& colour,
                                                   const assets::ImageAsset& height) {
    static std::mutex mutex;
    static std::map<std::string, std::shared_ptr<const TextureData>> cache;
    const std::string stamp = fmt::format("{}|{}|{}", key, colour.version, height.version);
    {
        std::lock_guard lock(mutex);
        if (const auto it = cache.find(stamp); it != cache.end()) {
            return it->second;
        }
    }
    const TextureData& c = colour.image;
    const TextureData& h = height.image;
    // One channel of an image at a wrapped texel: 0..1.
    const auto texel = [](const TextureData& t, std::int64_t x, std::int64_t y, int channel) -> float {
        const auto w = static_cast<std::int64_t>(t.width);
        const auto hh = static_cast<std::int64_t>(t.height);
        const std::size_t i = static_cast<std::size_t>(((y % hh) + hh) % hh) * t.width + static_cast<std::size_t>(((x % w) + w) % w);
        if (t.isHdr()) {
            float v = 0.0f;
            std::memcpy(&v, t.data.data() + i * 16 + static_cast<std::size_t>(channel) * 4, sizeof(float));
            return std::clamp(v, 0.0f, 1.0f);
        }
        return static_cast<float>(t.data[i * 4 + static_cast<std::size_t>(channel)]) / 255.0f;
    };
    // Bilinear at the centre of output texel (x, y) of a `w` x `hh` grid.
    const auto sample = [&texel](const TextureData& t, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t hh,
                                 int channel) {
        const float fx = (static_cast<float>(x) + 0.5f) * static_cast<float>(t.width) / static_cast<float>(w) - 0.5f;
        const float fy = (static_cast<float>(y) + 0.5f) * static_cast<float>(t.height) / static_cast<float>(hh) - 0.5f;
        const auto x0 = static_cast<std::int64_t>(std::floor(fx));
        const auto y0 = static_cast<std::int64_t>(std::floor(fy));
        const float tx = fx - static_cast<float>(x0);
        const float ty = fy - static_cast<float>(y0);
        const float top = texel(t, x0, y0, channel) * (1.0f - tx) + texel(t, x0 + 1, y0, channel) * tx;
        const float bottom = texel(t, x0, y0 + 1, channel) * (1.0f - tx) + texel(t, x0 + 1, y0 + 1, channel) * tx;
        return top * (1.0f - ty) + bottom * ty;
    };
    const auto byte = [](float v) { return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    auto out = std::make_shared<TextureData>();
    out->name = c.name;
    out->source = c.source;
    out->format = c.format;
    out->width = std::max(c.width, h.width);
    out->height = std::max(c.height, h.height);
    out->data.resize(static_cast<std::size_t>(out->width) * out->height * 4);
    const bool sameSize = out->width == c.width && out->height == c.height;
    for (std::uint32_t y = 0; y < out->height; ++y) {
        for (std::uint32_t x = 0; x < out->width; ++x) {
            const std::size_t o = (static_cast<std::size_t>(y) * out->width + x) * 4;
            for (int ch = 0; ch < 3; ++ch) {
                out->data[o + static_cast<std::size_t>(ch)] =
                    sameSize ? c.data[o + static_cast<std::size_t>(ch)] : byte(sample(c, x, y, out->width, out->height, ch));
            }
            out->data[o + 3] = byte(sample(h, x, y, out->width, out->height, 0));
        }
    }
    std::shared_ptr<const TextureData> result = out;
    std::lock_guard lock(mutex);
    if (cache.size() >= 32) {
        cache.clear(); // a project re-baking its maps all evening does not hold every version
    }
    cache[stamp] = result;
    return result;
}
} // namespace

// ADR-1642: Scene::programTextures from every program the scene carries (its own and its nested compositions'), each
// image decoded once through the registry's cache. A program added without a file (the editor, the AI) resolves its
// paths against the project here. An image that does not load is said once and its ops read colour 1 / a flat normal.
void Composition::collectProgramTextures() {
    std::vector<ProgramTexture> table;
    std::uint64_t digest = 0xC0FFEE1642ull;
    for (MaterialProgram& program : scene_.materialPrograms) {
        for (MaterialTexture& texture : program.textures) {
            if (texture.resolvedPath.empty()) {
                texture.resolvedPath = registry_.resolve(texture.path).lexically_normal();
            }
            const std::string key = materialTextureKey(texture);
            if (std::any_of(table.begin(), table.end(), [&key](const ProgramTexture& t) { return t.key == key; })) {
                continue;
            }
            auto image = registry_.loadImage(texture.resolvedPath, texture.srgb);
            if (!image) {
                if (programTextureWarned_.insert(key).second) {
                    log::warn("material program '{}': texture '{}' ({}) did not load: {} -- its texture ops read colour "
                              "1 and a flat normal (ADR-1642)",
                              program.name, texture.name, texture.resolvedPath.string(), image.error().message);
                }
                continue;
            }
            const std::shared_ptr<const assets::ImageAsset> asset = *image;
            std::shared_ptr<const TextureData> data(asset, &asset->image);
            if (!texture.alphaPath.empty()) { // ADR-3150: a height map rides in this colour map's alpha
                if (texture.resolvedAlphaPath.empty()) {
                    texture.resolvedAlphaPath = registry_.resolve(texture.alphaPath).lexically_normal();
                }
                auto height = registry_.loadImage(texture.resolvedAlphaPath, false);
                if (!height || asset->image.isHdr() || asset->image.width == 0 || (*height)->image.width == 0) {
                    if (programTextureWarned_.insert(key).second) {
                        log::warn("material program '{}': height map '{}' did not load{}{} -- the ground is drawn without "
                                  "its relief",
                                  program.name, texture.resolvedAlphaPath.string(), height ? "" : ": ",
                                  height ? std::string{} : height.error().message);
                    }
                } else {
                    data = withHeightAlpha(key, *asset, **height);
                    digest = (digest ^ (*height)->version) * 0x100000001B3ull;
                }
            }
            table.push_back(ProgramTexture{key, texture.srgb, std::move(data)});
            for (const char c : key) {
                digest = (digest ^ static_cast<std::uint8_t>(c)) * 0x100000001B3ull;
            }
            digest = (digest ^ asset->version) * 0x100000001B3ull;
        }
    }
    scene_.programTextures = std::move(table);
    scene_.programTextureVersion = digest;
}

Result<void> Composition::addMaterialProgram(MaterialProgram program) {
    if (auto v = program.validate(); !v) {
        return std::unexpected(v.error());
    }
    for (MaterialTexture& texture : program.textures) { // ADR-1642: one with no file of its own resolves in the project
        if (texture.resolvedPath.empty()) {
            texture.resolvedPath = registry_.resolve(texture.path).lexically_normal();
        }
    }
    for (const auto& existing : materialPrograms_) {
        if (existing.name == program.name) {
            return fail("material program '{}' already exists", program.name);
        }
    }
    if (params_ != nullptr) {
        materialParams_.push_back(
            registerMaterialProgramParameters(*params_, program, "material/" + sanitise(prefix_) + program.name + "/"));
    }
    materialPrograms_.push_back(std::move(program));
    dirty_ = true;
    return {};
}

void Composition::eraseMaterialProgram(const std::string& name) {
    const auto it = std::find_if(materialPrograms_.begin(), materialPrograms_.end(),
                                 [&](const MaterialProgram& mp) { return mp.name == name; });
    if (it == materialPrograms_.end()) {
        return;
    }
    const auto index = static_cast<std::size_t>(std::distance(materialPrograms_.begin(), it));
    if (params_ != nullptr && index < materialParams_.size()) {
        unregisterMaterialProgramParameters(*params_, materialParams_[index]);
        materialParams_.erase(materialParams_.begin() + static_cast<std::ptrdiff_t>(index));
    }
    materialPrograms_.erase(it);
    dirty_ = true;
}

bool Composition::takeInPlace(const nlohmann::json& from, const nlohmann::json& to) {
    if (!to.is_object() || !to.contains("environment") || !to.at("environment").is_object()) {
        return false;
    }
    const json& colour = to.at("environment").value("background", json());
    if (!colour.is_array() || colour.size() != 3 ||
        !std::all_of(colour.begin(), colour.end(), [](const json& c) { return c.is_number(); })) {
        return false;
    }
    json rest = from;
    rest["environment"]["background"] = colour;
    if (rest != to) {
        return false;
    }
    scene_.environment.backgroundColor = {colour[0].get<float>(), colour[1].get<float>(), colour[2].get<float>()};
    return true;
}

std::string Composition::groundProgramName(const std::string& terrain) { return terrainGroundProgramName(terrain); }

std::optional<std::string> Composition::tintWithoutEffect(const std::string& name) const {
    const CompositionNode* node = findNode(name);
    if (node == nullptr || node->kind != NodeKind::Terrain) {
        return std::nullopt;
    }
    // The generated ground (from maps or biome colours) always writes the base colour; an authored program may not.
    bool programColours = node->terrainMaterial.program.empty() &&
                          (!node->materialTextures.empty() || !node->worldMap.biomes.empty());
    for (const MaterialProgram& p : materialPrograms_) {
        programColours = programColours || (p.name == node->terrainMaterial.program && p.baseColorRegister >= 0);
    }
    if (!programColours) {
        return std::nullopt;
    }
    return fmt::format("the tint of '{}' has no effect: this terrain's ground takes its colour from a material program "
                       "(its ground and rock maps, its biome colours or an authored program). Change those to change "
                       "its colour.",
                       name);
}

void Composition::removeGroundProgram(const std::string& terrain) { eraseMaterialProgram(terrainGroundProgramName(terrain)); }

std::string Composition::uniqueName(const std::string& base) const {
    auto taken = [&](const std::string& candidate) {
        return std::any_of(nodes_.begin(), nodes_.end(),
                           [&](const std::unique_ptr<CompositionNode>& n) { return n->name == candidate; });
    };
    if (!taken(base)) {
        return base;
    }
    for (int i = 2;; ++i) {
        const std::string candidate = base + std::to_string(i);
        if (!taken(candidate)) {
            return candidate;
        }
    }
}

Result<std::unique_ptr<Composition>> Composition::loadChild(const std::filesystem::path& asset) const {
    if (asset.empty()) {
        return fail("scene node needs an asset path");
    }
    const std::filesystem::path resolved = registry_.resolve(asset);
    if (resolved == sourcePath_ ||
        std::find(ancestors_.begin(), ancestors_.end(), resolved) != ancestors_.end()) {
        return fail("scene file includes itself: '{}'", resolved.string());
    }
    if (depth_ + 1 > kMaxNestingDepth) {
        return fail("scene '{}' nests deeper than {} levels", resolved.string(), kMaxNestingDepth);
    }
    std::vector<std::filesystem::path> chain = ancestors_;
    if (!sourcePath_.empty()) {
        chain.push_back(sourcePath_);
    }
    return loadNested(resolved, registry_, depth_ + 1, std::move(chain));
}

bool Composition::wouldCycle(const std::string& node, const std::string& parent) const {
    // Walk up from `parent`; reaching `node` (or looping longer than the node count) is a cycle.
    std::string current = parent;
    for (std::size_t guard = 0; !current.empty() && guard <= nodes_.size(); ++guard) {
        if (current == node) {
            return true;
        }
        const CompositionNode* p = findNode(current);
        if (p == nullptr) {
            return false; // unresolved parent: a root
        }
        current = p->parent;
    }
    return !current.empty();
}

const CompositionNode* Composition::nodeForEntity(std::size_t entityIndex) const {
    // Ranges are parallel to nodes_ and a node's entities are contiguous, so this is a scan over
    // nodes rather than over entities: tens of comparisons, on a click.
    for (std::size_t i = 0; i < ranges_.size() && i < nodes_.size(); ++i) {
        const NodeRange& range = ranges_[i];
        if (range.entityCount == 0) {
            continue;
        }
        if (entityIndex >= range.firstEntity && entityIndex < range.firstEntity + range.entityCount) {
            return nodes_[i].get();
        }
    }
    return nullptr;
}

const CompositionNode* Composition::nodeForProcedural(std::size_t proceduralIndex) const {
    // Same shape as nodeForEntity: ranges_ is parallel to nodes_, so this is a scan over nodes.
    for (std::size_t i = 0; i < ranges_.size() && i < nodes_.size(); ++i) {
        const NodeRange& range = ranges_[i];
        if (range.proceduralIndex < 0) {
            continue;
        }
        const auto first = static_cast<std::size_t>(range.proceduralIndex);
        // The node's own procedural, plus the one-per-extra-material run that follows it.
        if (proceduralIndex >= first && proceduralIndex <= first + range.proceduralSubCount) {
            return nodes_[i].get();
        }
    }
    // A terrain's scatter layers, which carry no `proceduralIndex` of their own because they are
    // emitted in a run rather than one per node. Checked second so an authored procedural that
    // happens to share an index range with nothing still wins on the first pass.
    for (std::size_t i = 0; i < ranges_.size() && i < nodes_.size(); ++i) {
        const NodeRange& range = ranges_[i];
        if (range.ecologyCount == 0) {
            continue;
        }
        if (proceduralIndex >= range.ecologyFirst &&
            proceduralIndex < range.ecologyFirst + range.ecologyCount) {
            return nodes_[i].get();
        }
    }
    return nullptr;
}

Result<void> Composition::setParent(const std::string& name, const std::string& parent) {
    CompositionNode* node = findNode(name);
    if (node == nullptr) {
        return fail("node '{}' not found", name);
    }
    if (!parent.empty()) {
        if (parent == name || wouldCycle(name, parent)) {
            return fail("node '{}': parent '{}' would form a cycle", name, parent);
        }
        if (findNode(parent) == nullptr) {
            log::warn("composition '{}': node '{}' parent '{}' not found (treated as root)", name_, name, parent);
        }
    }
    node->parent = parent;
    dirty_ = true;
    return {};
}

// ---- ADR-703: HIST ---------------------------------------------------------------------------------

Transform Composition::rootFold() const {
    // The root fold `applyParameters` and `ReplayPlacement::capture` put every node through, with
    // the same arithmetic, so a played sample and a replayed one are the same number.
    const float rootScale = (rootScale_ != nullptr ? rootScale_->value() : 1.0f) +
                            (rootImpulse_ != nullptr ? rootImpulse_->value() : 0.0f);
    Transform root;
    root.rotation = glm::angleAxis(rootAngle_, glm::vec3(0.0f, 1.0f, 0.0f));
    root.scale = glm::vec3(rootScale);
    root.position = center_ - root.rotation * (center_ * rootScale);
    return root;
}

std::uint32_t Composition::placementOf(const CompositionNode& node) const {
    // Every body that moves the node: the one that drives it, and the ones that drive its parents,
    // since a child is put wherever its parent is put. A sum, because only a change is read and
    // every count only rises; the chain walked is `nodeWorldTransform`'s. A body never placed --
    // nearly all of them -- costs one comparison and no name.
    std::uint32_t sum = 0;
    for (const auto& e : entityWorld_.entities()) {
        if (e->placements() == 0) {
            continue;
        }
        const std::string& driven = e->desc().node.empty() ? e->name() : e->desc().node;
        const CompositionNode* current = &node;
        for (std::size_t guard = 0; current != nullptr && guard <= nodes_.size(); ++guard) {
            if (current->name == driven) {
                sum += e->placements();
                break;
            }
            if (current->parent.empty()) {
                break;
            }
            const CompositionNode* parent = findNode(current->parent);
            current = parent == &node ? nullptr : parent; // a cycle, edited in place: stop
        }
    }
    return sum;
}

void Composition::recordHistory(world::HistoryBank& bank, double seconds,
                                const world::HistoryAutomation* automation) const {
    const Transform root = rootFold();
    for (std::size_t ring = 0; ring < bank.ringCount(); ++ring) {
        // The node's index, cached in the bank and checked by name: a replay is thirteen thousand
        // steps and a name search of every node at each is not free.
        std::size_t& slot = bank.hostSlot(ring);
        if (slot >= nodes_.size() || nodes_[slot]->name != bank.ringNode(ring)) {
            slot = nodes_.size();
            for (std::size_t i = 0; i < nodes_.size(); ++i) {
                if (nodes_[i]->name == bank.ringNode(ring)) {
                    slot = i;
                    break;
                }
            }
        }
        if (slot >= nodes_.size()) {
            continue; // subscribed but not in this scene: an orphaned owner records nothing
        }
        const CompositionNode& node = *nodes_[slot];
        const Transform local = automation != nullptr ? automatedWorldTransform(node, *automation, seconds)
                                                      : nodeWorldTransform(node);
        const Transform full = compose(root, local);
        bank.record(ring, seconds, full.position, full.rotation, full.scale, placementOf(node));
    }
}

// ---- ADR-911: the camera's subjects in HIST -----------------------------------------------------------

void Composition::appendCameraHistoryNeeds(std::vector<world::HistorySubscription>& out) const {
    for (const CameraRig& rig : cameraDirection_.cameras) {
        if (rig.id == kMainCamera || !rig.readsSubjectHistory()) {
            continue;
        }
        const auto seconds = static_cast<float>(rig.subjectHistorySeconds());
        if (!rig.followNode.empty()) {
            out.push_back(world::HistorySubscription{rig.followNode, seconds});
        }
        // The aim reads the reference at t, never at t - lag: it needs the kernel's reach only. The
        // bank merges the two when the nodes are one, keeping the deeper.
        if (!rig.aimNode.empty() && (rig.followSmoothSeconds > 0.0 || rig.followVerticalSmoothSeconds > 0.0)) {
            CameraRig aimOnly = rig;
            aimOnly.followLagSeconds = 0.0;
            out.push_back(world::HistorySubscription{rig.aimNode, static_cast<float>(aimOnly.subjectHistorySeconds())});
        }
    }
}

world::HistorySample Composition::subjectHead(const CompositionNode& node) const {
    const Transform full = compose(rootFold(), nodeWorldTransform(node));
    world::HistorySample head;
    head.t = currentTime_;
    head.position = full.position;
    head.rotation = full.rotation;
    head.scale = full.scale;
    head.placement = placementOf(node); // how far back the trail may read (ADR-911, 2026-09-27)
    return head;
}

std::size_t Composition::subjectRing(const std::string& node, bool needed) const {
    if (historyBank_ == nullptr) {
        if (needed && std::ranges::find(cameraHistoryMissing_, node) == cameraHistoryMissing_.end()) {
            cameraHistoryMissing_.push_back(node);
            log::warn("camera: a rig smooths or lags '{}' but this composition has no transform history "
                      "(HIST) attached, so it follows the raw node",
                      node);
        }
        return 0;
    }
    const std::size_t ring = historyBank_->find(node);
    if (ring >= historyBank_->ringCount() && needed &&
        std::ranges::find(cameraHistoryMissing_, node) == cameraHistoryMissing_.end()) {
        cameraHistoryMissing_.push_back(node);
        log::warn("camera: a rig smooths or lags '{}' but HIST records no history for it (the host did "
                  "not subscribe `appendCameraHistoryNeeds`), so it follows the raw node",
                  node);
    }
    return ring;
}

void Composition::holdRigsForCut() {
    for (SkinnedRig& rig : scene_.rigs) {
        rig.hold();
    }
}

void Composition::markCameraCut() {
    if (cameraCutThisFrame_) {
        return; // the frame is a cut already, and its rigs are held
    }
    cameraCutThisFrame_ = true;
    ++cameraCutSerial_;
    scene_.camera.cutSerial = cameraCutSerial_;
    holdRigsForCut();
}

Transform Composition::automatedWorldTransform(const CompositionNode& node, const world::HistoryAutomation& automation,
                                               double seconds) const {
    const auto localOf = [&](const CompositionNode& n) {
        const glm::vec3 bob = n.bob.empty() ? glm::vec3(0.0f) : cloudBobAt(n.bob, seconds, &automation); // ADR-3260
        Transform t = nodeFloatedTransform(n, bob);
        const auto at = [&](const auto* param, glm::vec3& value) {
            glm::vec3 to = param != nullptr ? param->value() : value;
            if (param == nullptr || !automation.transformAt(*param, seconds, to)) {
                return false; // as it is, with all that is added to it
            }
            value = to;
            return true;
        };
        glm::vec3 degrees(0.0f);
        if (at(n.positionParam, t.position) && !n.bob.empty()) {
            t.position += bob;
        }
        (void)at(n.scaleParam, t.scale);
        if (at(n.rotationParam, degrees)) {
            t.rotation = quatFromEulerDegrees(degrees);
        }
        if (const Carry* const carry = carryOf(n.name, seconds)) { // ADR-3254
            Place place = leftAt(*carry, seconds);
            if (seconds < carry->to) {
                if (const CompositionNode* const body = findNode(carry->who.node)) {
                    if (const std::optional<Place> hand = handAt(carry->who, carry->clip, seconds, automatedWorldTransform(*body, automation, seconds))) {
                        place = {hand->position + hand->rotation * carry->grip.position, hand->rotation * carry->grip.rotation};
                    }
                }
            }
            const CompositionNode* const parent = n.parent.empty() ? nullptr : findNode(n.parent);
            t = putAt(t, place, parent != nullptr ? automatedWorldTransform(*parent, automation, seconds) : Transform{});
        }
        return t;
    };
    Transform world = localOf(node);
    const CompositionNode* current = &node;
    for (std::size_t guard = 0; !current->parent.empty() && guard < nodes_.size(); ++guard) {
        const CompositionNode* parent = findNode(current->parent);
        if (parent == nullptr || parent == &node) {
            break;
        }
        world = compose(localOf(*parent), world);
        current = parent;
    }
    return world;
}

Composition::LightPlace Composition::authoredLightPlace(std::size_t index) const {
    LightPlace place;
    const AuthoredLight& a = authoredLights_[index];
    const bool applied = index < authoredLightParams_.size() && authoredLightParams_[index].position != nullptr;
    place.local = applied ? authoredLightParams_[index].position->value() : a.light.position;
    place.position = place.local;
    if (a.node.empty()) {
        return place;
    }
    for (std::size_t n = 0; n < nodes_.size(); ++n) {
        if (nodes_[n]->name != a.node) {
            continue;
        }
        // as the frame was last flattened; before the first flatten, from the parent chain
        place.frame = n < ranges_.size() && ranges_[n].worldValid ? ranges_[n].world : nodeWorldTransform(*nodes_[n]);
        place.position = transformPoint(place.frame, place.local);
        break;
    }
    return place;
}

Transform Composition::nodeWorldTransform(const CompositionNode& node) const {
    Transform world = nodeTransform(node);
    const CompositionNode* current = &node;
    for (std::size_t guard = 0; !current->parent.empty() && guard < nodes_.size(); ++guard) {
        const CompositionNode* parent = findNode(current->parent);
        if (parent == nullptr || parent == &node) {
            break; // unresolved parent (root) or a cycle (edited in place): stop here
        }
        world = compose(nodeTransform(*parent), world);
        current = parent;
    }
    return world;
}

// Wave 2 (XFORM, transform_frame.hpp): the offset rule. The parent-space translation is added to the
// node's own position; the local part (rotation and scale about the pivots, already a TRS) is
// applied inside the node's own transform.
Transform Composition::nodeDrawnTransform(const CompositionNode& node) const {
    Transform t = nodeTransform(node);
    if (effectOffsets_ == nullptr || effectOffsets_->count == 0) {
        return t;
    }
    const world::TransformOffset* offset = effectOffsets_->find(node.name);
    if (offset == nullptr) {
        return t;
    }
    t.position += offset->translation;
    Transform local;
    local.position = offset->localPosition;
    local.rotation = offset->localRotation;
    local.scale = offset->localScale;
    return compose(t, local);
}

Transform Composition::nodeDrawnWorldTransform(const CompositionNode& node) const {
    // The gate: with no live offset this IS `nodeWorldTransform`, the same calls in the same order,
    // so a scene with no XFORM instance flattens to the same bits it always did.
    if (effectOffsets_ == nullptr || effectOffsets_->count == 0) {
        return nodeWorldTransform(node);
    }
    Transform world = nodeDrawnTransform(node);
    const CompositionNode* current = &node;
    for (std::size_t guard = 0; !current->parent.empty() && guard < nodes_.size(); ++guard) {
        const CompositionNode* parent = findNode(current->parent);
        if (parent == nullptr || parent == &node) {
            break;
        }
        world = compose(nodeDrawnTransform(*parent), world);
        current = parent;
    }
    return world;
}

CompositionNode cloneNodeSpec(const CompositionNode& node) {
    CompositionNode copy;
    copy.name = node.name;
    copy.kind = node.kind;
    copy.asset = node.asset;
    copy.parent = node.parent;
    copy.transform = node.transform;
    copy.visible = node.visible;
    copy.locked = node.locked;
    copy.emissiveBoost = node.emissiveBoost;
    copy.roughnessScale = node.roughnessScale;
    copy.opacityScale = node.opacityScale; // ADR-2040
    copy.particles = node.particles;
    copy.procedural = node.procedural;
    copy.proceduralMaterialAuthored = node.proceduralMaterialAuthored;
    copy.field = node.field;
    copy.spline = node.spline;
    copy.sdf = node.sdf;
    copy.worldMap = node.worldMap;
    copy.terrain = node.terrain;
    copy.terrainMaterial = node.terrainMaterial;
    copy.ecology = node.ecology;
    copy.animation = node.animation;
    // Added after a duplicate came back missing them. The header above says this list is the list a
    // new authored field has to be added to, and five had not been: a duplicated City node lost its
    // settings and its tiling manifest and silently rebuilt itself from defaults, a duplicated
    // terrain lost how fast its water ran, a duplicated floating layer stopped floating, and a node
    // whose scene file wrote a `material` block came back claiming it had not.
    copy.waterFlow = node.waterFlow;
    copy.materialAuthored = node.materialAuthored;
    copy.city = node.city;
    copy.cityLibrary = node.cityLibrary;
    copy.floats = node.floats;
    copy.castsShadow = node.castsShadow; // ADR-1547 (it was missing here too)
    copy.program = node.program;         // ADR-1572
    copy.waterMaterials = node.waterMaterials;         // ADR-2020
    copy.waterMaterialsJson = node.waterMaterialsJson;
    copy.materialTextures = node.materialTextures;
    // The live transform, not the one the node was born with: duplicating something you have just
    // moved has to duplicate it where it is now. The parameter is the value the flattened scene
    // uses, so it is the one that is true.
    if (node.positionParam != nullptr) {
        copy.transform.position = node.positionParam->base();
    }
    if (node.rotationParam != nullptr) {
        copy.transform.rotation = quatFromEulerDegrees(node.rotationParam->base());
    }
    if (node.scaleParam != nullptr) {
        copy.transform.scale = node.scaleParam->base();
    }
    return copy;
}

// The corners themselves, rather than the axis-aligned box `nodeBounds` folds them into.
//
// Two different questions, and the difference is a metre on a cow. "Does this fit inside a circle of
// radius R" asked of the box is asked of something up to its own diagonal larger than the body: a
// 3.6x farm animal is long and thin, and a yaw that is not a multiple of ninety degrees makes its
// box very much wider than it is. The corners are the same eight points `nodeBounds` transforms --
// this is that loop, stopping one step earlier.
std::vector<glm::vec3> Composition::nodeCorners(const std::string& name) {
    std::vector<glm::vec3> out;
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const std::unique_ptr<CompositionNode>& n) { return n->name == name; });
    if (it == nodes_.end()) {
        return out;
    }
    ensureBuilt();
    const auto index = static_cast<std::size_t>(std::distance(nodes_.begin(), it));
    if (index >= ranges_.size()) {
        return out;
    }
    const NodeRange& range = ranges_[index];
    for (std::size_t e = range.firstEntity;
         e < range.firstEntity + range.entityCount && e < scene_.entities.size(); ++e) {
        const Entity& entity = scene_.entities[e];
        if (entity.mesh >= scene_.meshes.size()) {
            continue;
        }
        const auto& [lo, hi] = scene_.meshBounds(entity.mesh);
        for (int corner = 0; corner < 8; ++corner) {
            const glm::vec3 p((corner & 1) ? hi.x : lo.x, (corner & 2) ? hi.y : lo.y,
                              (corner & 4) ? hi.z : lo.z);
            out.push_back(transformPoint(entity.transform, p));
        }
    }
    return out;
}

std::vector<glm::vec3> Composition::nodeVertices(const std::string& name, std::size_t maxPoints) {
    std::vector<glm::vec3> out;
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const std::unique_ptr<CompositionNode>& n) { return n->name == name; });
    if (it == nodes_.end()) {
        return out;
    }
    ensureBuilt();
    const auto index = static_cast<std::size_t>(std::distance(nodes_.begin(), it));
    if (index >= ranges_.size()) {
        return out;
    }
    const NodeRange& range = ranges_[index];
    std::size_t total = 0;
    for (std::size_t e = range.firstEntity; e < range.firstEntity + range.entityCount && e < scene_.entities.size(); ++e) {
        if (scene_.entities[e].mesh < scene_.meshes.size()) {
            total += scene_.meshes[scene_.entities[e].mesh].vertices.size();
        }
    }
    const std::size_t stride = std::max<std::size_t>(1, maxPoints == 0 ? 1 : (total + maxPoints - 1) / maxPoints);
    out.reserve(std::min(total, maxPoints) + 16);
    for (std::size_t e = range.firstEntity; e < range.firstEntity + range.entityCount && e < scene_.entities.size(); ++e) {
        const Entity& entity = scene_.entities[e];
        if (entity.mesh >= scene_.meshes.size()) {
            continue;
        }
        const auto& vertices = scene_.meshes[entity.mesh].vertices;
        for (std::size_t v = 0; v < vertices.size(); v += stride) {
            out.push_back(transformPoint(entity.transform, vertices[v].position));
        }
    }
    return out;
}

bool Composition::visualPlacement(std::string_view node, stage::VisualPlacement& out) const {
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const std::unique_ptr<CompositionNode>& n) { return n->name == node; });
    if (it == nodes_.end()) {
        return false; // the only false: there is no such node, and a caller must not use `out`
    }
    // The origin never needs the flattening. `nodeWorldTransform` walks the parent chain and reads
    // the parameter finals, which is exactly what the flattening will do with it -- so this half of
    // the answer is right on the first frame and on every frame, and a `Drawn` anchor on a parented
    // node degrades to "the node's own world origin" instead of to the entity's anchor, which for
    // anything parented is a point in the wrong space entirely (the tractor beam's would be the
    // world origin, two hundred metres from the saucer).
    const auto index = static_cast<std::size_t>(std::distance(nodes_.begin(), it));
    // The first frame after a seek: the flattening is from before the jump, and the replay's last
    // step is what a play would have flattened (ADR-700; see `seekPlaced_`).
    if (seekPlacementLive_ && !dirty_) {
        if (index < seekPlaced_.size() && index < seekPlacedValid_.size() && seekPlacedValid_[index] != 0u) {
            out = seekPlaced_[index];
            return true;
        }
        out.origin = glm::vec3(0.0f);
        out.centre = out.origin;
        return false;
    }
    // Everything below comes out of the last flattening and nothing out of the parameters, for the
    // reason written on `NodeRange::world`: the finals are reset at the top of the frame and the
    // director runs before the entity pass writes them back, so a parameter read here is the
    // authored number rather than the drawn one. One frame old and self-consistent beats current
    // and mixed.
    if (dirty_ || index >= ranges_.size() || !ranges_[index].worldValid) {
        // Nothing has been flattened, so there is no drawn position to report -- and this must be
        // **false**, not a best guess. `nodeWorldTransform` here would read the parameter finals,
        // which at director time have been reset to their authored bases, and hand back the
        // position the *file* was written with. Measured: `test_abduction_poc`'s frame loop omits
        // `Composition::update`, so with a best guess the lift flew a sheep 152 m across the valley
        // to the saucer's authored spot, and did it plausibly enough that only a wander test noticed.
        // A diagnostic that cannot say "I have no answer" is the failure this whole ADR is about.
        out.origin = glm::vec3(0.0f);
        out.centre = out.origin;
        return false;
    }

    const NodeRange& range = ranges_[index];
    out.origin = range.world.position;
    out.centre = out.origin;
    // A particle node: the emitter's own world point, which `applyParameters` already produced by
    // putting the system's node-local `position` through the node's world matrix.
    if (range.particleIndex >= 0 &&
        static_cast<std::size_t>(range.particleIndex) < scene_.particles.size()) {
        out.centre = scene_.particles[static_cast<std::size_t>(range.particleIndex)].position;
        return true;
    }
    // Otherwise the box the node's meshes occupy, from the *cached* mesh bounds through each scene
    // entity's world transform -- eight corners per mesh, which is the same arithmetic
    // `nodeCorners` does and the same arithmetic the renderer's own culling does.
    bool any = false;
    glm::vec3 lo(0.0f);
    glm::vec3 hi(0.0f);
    for (std::size_t e = range.firstEntity;
         e < range.firstEntity + range.entityCount && e < scene_.entities.size(); ++e) {
        const Entity& entity = scene_.entities[e];
        if (entity.mesh >= scene_.meshes.size()) {
            continue;
        }
        const auto& [bmin, bmax] = scene_.meshBounds(entity.mesh);
        for (int corner = 0; corner < 8; ++corner) {
            const glm::vec3 p((corner & 1) ? bmax.x : bmin.x, (corner & 2) ? bmax.y : bmin.y,
                              (corner & 4) ? bmax.z : bmin.z);
            const glm::vec3 w = transformPoint(entity.transform, p);
            if (!any) {
                lo = w;
                hi = w;
                any = true;
            } else {
                lo = glm::min(lo, w);
                hi = glm::max(hi, w);
            }
        }
    }
    if (any) {
        out.centre = (lo + hi) * 0.5f;
    }
    return true;
}

bool Composition::nodeView(std::string_view node, world::NodeView& out) const {
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const std::unique_ptr<CompositionNode>& n) { return n->name == node; });
    if (it == nodes_.end()) {
        return false;
    }
    const auto index = static_cast<std::size_t>(std::distance(nodes_.begin(), it));
    if (dirty_ || index >= ranges_.size() || !ranges_[index].worldValid) {
        return false; // nothing flattened: no drawn answer (see `visualPlacement`)
    }
    const NodeRange& range = ranges_[index];
    out = world::NodeView{};
    out.world = range.world.matrix();
    out.visible = range.visible;
    out.firstEntity = static_cast<std::uint32_t>(range.firstEntity);
    out.entityCount = static_cast<std::uint32_t>(range.entityCount);
    for (std::size_t e = range.firstEntity;
         e < range.firstEntity + range.entityCount && e < scene_.entities.size(); ++e) {
        const Entity& entity = scene_.entities[e];
        if (entity.mesh >= scene_.meshes.size()) {
            continue;
        }
        const auto& [bmin, bmax] = scene_.meshBounds(entity.mesh);
        for (int corner = 0; corner < 8; ++corner) {
            const glm::vec3 p((corner & 1) ? bmax.x : bmin.x, (corner & 2) ? bmax.y : bmin.y,
                              (corner & 4) ? bmax.z : bmin.z);
            const glm::vec3 w = transformPoint(entity.transform, p);
            if (!out.hasBounds) {
                out.boundsMin = w;
                out.boundsMax = w;
                out.hasBounds = true;
            } else {
                out.boundsMin = glm::min(out.boundsMin, w);
                out.boundsMax = glm::max(out.boundsMax, w);
            }
        }
    }
    // A procedural node (a scatter layer, or one placed asset such as Glowmere's `visitor` saucer)
    // draws through its own cloud rather than through entities, so the loop above saw nothing and an
    // effect attached to it had no bounds to fit or to exclude. The procedural's memoised TIGHT pair,
    // exactly as `nodeBounds` reads it (ADR-703: found by Space Warp bending its own saucer).
    // ADR-703 (FXL): the procedural range, so a lane effect can address the draws that are this
    // node -- the asset and each of its other material parts (`proceduralSubCount` follow it).
    if (range.proceduralIndex >= 0 && static_cast<std::size_t>(range.proceduralIndex) < scene_.procedurals.size()) {
        out.firstProcedural = static_cast<std::uint32_t>(range.proceduralIndex);
        out.proceduralCount = static_cast<std::uint32_t>(std::min<std::size_t>(
            range.proceduralSubCount + 1, scene_.procedurals.size() - out.firstProcedural));
    }
    if (!out.hasBounds && range.proceduralIndex >= 0) {
        const auto first = static_cast<std::size_t>(range.proceduralIndex);
        for (std::size_t p = first; p <= first + range.proceduralSubCount && p < scene_.procedurals.size(); ++p) {
            const ProceduralGeometry& pg = scene_.procedurals[p];
            if (!glm::all(glm::lessThanEqual(pg.tightMin, pg.tightMax)) || pg.tightMin == pg.tightMax) {
                continue;
            }
            out.boundsMin = out.hasBounds ? glm::min(out.boundsMin, pg.tightMin) : pg.tightMin;
            out.boundsMax = out.hasBounds ? glm::max(out.boundsMax, pg.tightMax) : pg.tightMax;
            out.hasBounds = true;
        }
    }
    return true;
}

WorldBounds Composition::nodeBounds(const std::string& name) {
    WorldBounds out;
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const std::unique_ptr<CompositionNode>& n) { return n->name == name; });
    if (it == nodes_.end()) {
        return out;
    }
    ensureBuilt(); // ranges_ indexes scene_.entities, and a dirty scene has neither
    const std::size_t index = static_cast<std::size_t>(std::distance(nodes_.begin(), it));
    if (index < ranges_.size()) {
        const NodeRange& range = ranges_[index];
        for (std::size_t e = range.firstEntity; e < range.firstEntity + range.entityCount && e < scene_.entities.size(); ++e) {
            const Entity& entity = scene_.entities[e];
            if (entity.mesh >= scene_.meshes.size()) {
                continue;
            }
            // The *cached* bounds, not MeshData::bounds(). That one scans every vertex, and this is
            // called for every node on every frame the brush is showing a ghost -- which on a
            // painted meadow is a few hundred thousand vertex reads per frame for an answer the
            // scene already memoised against its own mesh version.
            const auto& [lo, hi] = scene_.meshBounds(entity.mesh);
            // Eight corners through the entity's own transform: transforming min and max alone is
            // wrong the moment anything is rotated, and everything a brush places is rotated.
            for (int corner = 0; corner < 8; ++corner) {
                const glm::vec3 p((corner & 1) ? hi.x : lo.x, (corner & 2) ? hi.y : lo.y,
                                  (corner & 4) ? hi.z : lo.z);
                out.include(transformPoint(entity.transform, p));
            }
        }
        // A procedural object (a scatter layer, a generated plant) draws through its own cloud
        // rather than through entities. Its instances are not enumerated here; the node's own
        // world position stands in, which is enough to find and grab it.
        if (!out.valid && range.proceduralIndex >= 0) {
            // The instances' own extent, which the procedural already memoised at rebuild time --
            // `boundsMin`/`boundsMax`, computed from the placed instance positions and the source's
            // radius, in the same world the rest of this function reports.
            //
            // This used to stand the node's origin in for them, with a one-metre box around it, on
            // the grounds that it was "enough to find and grab it". It is enough to *select*, and it
            // is not enough to *place a gizmo*: generated geometry is built in a local frame with
            // the node at its base, so the handles appeared metres away from the thing they move --
            // selecting a tree's foliage put the gizmo on the ground below it.
            //
            // Reading the cached pair rather than enumerating instances keeps this cheap enough for
            // the brush, which calls it for every node on every frame it shows a ghost.
            const auto first = static_cast<std::size_t>(range.proceduralIndex);
            for (std::size_t p = first; p <= first + range.proceduralSubCount && p < scene_.procedurals.size();
                 ++p) {
                const ProceduralGeometry& pg = scene_.procedurals[p];
                // The *tight* pair, not the cull pair. `boundsMin/Max` puts a sphere of the
                // source's diagonal around every instance so a cull test can never drop something
                // visible; used here it draws an eight-metre cube around a stem.
                if (glm::all(glm::lessThanEqual(pg.tightMin, pg.tightMax)) && pg.tightMin != pg.tightMax) {
                    out.include(pg.tightMin);
                    out.include(pg.tightMax);
                }
            }
        }
        if (!out.valid && range.proceduralIndex >= 0) {
            // Nothing placed, or a procedural whose bounds are degenerate. A box rather than a
            // point: a zero-volume AABB is one no ray ever enters, so a single `include` would
            // leave the object visible in a box selection and impossible to click.
            const glm::vec3 p = nodeWorldTransform(**it).position;
            out.include(p - glm::vec3(0.5f));
            out.include(p + glm::vec3(0.5f));
        }
    }
    // A group owns no geometry: it is the union of what hangs off it, recursively.
    if ((*it)->kind == NodeKind::Group) {
        for (const auto& other : nodes_) {
            if (other->parent == name) {
                out.include(nodeBounds(other->name));
            }
        }
        if (!out.valid) {
            // An empty group still has to be findable, or a group whose contents were all deleted
            // becomes an object that exists, saves, loads and cannot be selected or removed.
            const glm::vec3 p = nodeWorldTransform(**it).position;
            out.include(p - glm::vec3(0.5f));
            out.include(p + glm::vec3(0.5f));
        }
    }
    return out;
}

namespace {
// One part of a scattered model: its own material, unless the scene set one for the node (`authored`, the node's) or for
// that part by name.
Material resolvePartMaterial(const CompositionNode& node, const Material& authored, const AssetPart& part) {
    Material resolved = part.material;
    resolved.program = authored.program;
    if (node.proceduralMaterialAuthored) {
        // Textures come from the asset, factors from the author. That split is
        // what lets one curated library become several biomes: the mesh and its
        // maps stay put while base colour, emission and roughness are retuned
        // per scene. An author who wants the asset's own colour simply omits
        // the material block. An authored block speaks for every part -- the
        // author wrote one material and gets one set of factors.
        resolved.baseColor = authored.baseColor;
        resolved.opacity = authored.opacity;
        resolved.emissiveColor = authored.emissiveColor;
        resolved.emissiveIntensity = authored.emissiveIntensity;
        resolved.roughness = authored.roughness;
        resolved.metallic = authored.metallic;
        // ADR-1283: the author's switches too, where the author turned them on. Before this
        // a mesh whose GLB carried any material silently dropped an authored cutout
        // (alphaMode/alphaCutoff), its base-colour texture, doubleSided and unlit: a leaf card
        // drew as an opaque rectangle and a frond as a one-sided sheet.
        resolved.doubleSided = resolved.doubleSided || authored.doubleSided;
        resolved.unlit = resolved.unlit || authored.unlit;
        if (authored.alphaMode != AlphaMode::Opaque) {
            resolved.alphaMode = authored.alphaMode;
            resolved.alphaCutoff = authored.alphaCutoff;
        }
        if (authored.baseColorTexture.valid()) {
            resolved.baseColorTexture = authored.baseColorTexture;
        }
        // ADR-1603: and the author's optics -- refraction, thin film, anisotropy -- which a GLB cannot
        // carry; dropping them here made a refractive crystal mesh draw opaque.
        if (authored.refraction.authored()) { // ADR-1996: at any opacity (it may be keyed below 1)
            resolved.refraction = authored.refraction;
        }
        if (authored.thinFilm.enabled()) {
            resolved.thinFilm = authored.thinFilm;
        }
        if (authored.anisotropy.enabled()) {
            resolved.anisotropy = authored.anisotropy;
        }
    }
    // ADR-2101: the scene's per-part override, by the glTF material's name
    for (const auto& [name, override] : node.procedural.partMaterials) {
        if (name != part.name) {
            continue;
        }
        if (!override.program.empty()) {
            resolved.program = override.program;
        }
        if (override.emissiveColor) {
            resolved.emissiveColor = *override.emissiveColor;
        }
        if (override.emissiveIntensity) {
            resolved.emissiveIntensity = *override.emissiveIntensity;
        }
        if (override.baseColor) { // ADR-2102
            resolved.baseColor = *override.baseColor;
        }
    }
    return resolved;
}

} // namespace

Result<CompositionNode*> Composition::addNode(CompositionNode node) {
    const std::string base = node.name.empty() ? std::string(nodeKindName(node.kind)) : sanitise(node.name);
    node.name = uniqueName(base);
    if (!node.parent.empty()) {
        if (node.parent == node.name || wouldCycle(node.name, node.parent)) {
            return fail("node '{}': parent '{}' would form a cycle", node.name, node.parent);
        }
        if (findNode(node.parent) == nullptr) {
            log::warn("composition '{}': node '{}' parent '{}' not found (treated as root)", name_, node.name,
                      node.parent);
        }
    }
    node.sceneAsset.reset();
    node.child.reset();
    node.positionParam = nullptr;
    node.journeyDistanceParam = nullptr;
    node.tintParam = nullptr;
    node.rotationParam = nullptr;
    node.scaleParam = nullptr;
    node.visibleParam = nullptr;
    node.emissiveParam = nullptr;
    node.roughnessParam = nullptr;
    node.morphParams.clear();
    node.opacityParam = nullptr;
    node.particleParams = {};

    switch (node.kind) {
    case NodeKind::Gltf: {
        if (node.asset.empty()) {
            return fail("node '{}': gltf node needs an asset path", node.name);
        }
        auto asset = registry_.loadScene(node.asset);
        if (!asset) {
            return std::unexpected(asset.error());
        }
        node.sceneAsset = std::move(*asset);
        // ADR-2020: a `waterMaterials` name that matches nothing in the asset is said here, once per load, with
        // the names that would have matched -- in the log and, through waterMaterialProblems(), in the project's
        // warnings. A misspelt lake otherwise renders exactly as if the key were absent.
        node.waterMaterialProblems.clear();
        // A `materialTextures` name that matches nothing in the asset is said the same way.
        node.materialTextureProblems.clear();
        if (!node.materialTextures.empty()) {
            std::vector<std::string> names;
            for (const Entity& e : node.sceneAsset->scene.entities) {
                if (!e.materialName.empty() && std::ranges::find(names, e.materialName) == names.end()) {
                    names.push_back(e.materialName);
                }
            }
            std::string list;
            for (const std::string& name : names) {
                list += (list.empty() ? "" : ", ") + name;
            }
            for (const CompositionNode::MaterialTextures& m : node.materialTextures) {
                if (std::ranges::find(names, m.material) == names.end()) {
                    std::string message =
                        fmt::format("gltf node '{}': materialTextures '{}' matches no material; available: {}", node.name,
                                    m.material, list.empty() ? "none (the asset names no materials)" : list);
                    log::warn("{}", message);
                    node.materialTextureProblems.push_back(std::move(message));
                }
            }
        }
        node.waterMaterialsLogged = false;
        if (!node.waterMaterials.empty()) {
            std::vector<std::string> available;
            for (const Entity& e : node.sceneAsset->scene.entities) {
                if (!e.materialName.empty() && std::ranges::find(available, e.materialName) == available.end()) {
                    available.push_back(e.materialName);
                }
            }
            std::string list;
            for (const std::string& name : available) {
                list += (list.empty() ? "" : ", ") + name;
            }
            for (const CompositionNode::WaterMaterial& m : node.waterMaterials) {
                if (std::ranges::find(available, m.material) != available.end()) {
                    continue;
                }
                std::string message =
                    fmt::format("gltf node '{}': waterMaterials '{}' matches no material; available: {}", node.name,
                                m.material, list.empty() ? "none (the asset names no materials)" : list);
                log::warn("{}", message);
                node.waterMaterialProblems.push_back(std::move(message));
            }
        }
        break;
    }
    case NodeKind::Scene: {
        auto child = loadChild(node.asset);
        if (!child) {
            return std::unexpected(child.error());
        }
        node.child = std::move(*child);
        break;
    }
    case NodeKind::Particles:
        node.particles.name = node.name;
        node.particleRest = node.particles;
        break;
    case NodeKind::Procedural:
        node.procedural.name = node.name;
        if (auto v = node.procedural.validate(); !v) {
            return std::unexpected(v.error());
        }
        node.proceduralRest = node.procedural;
        break;
    case NodeKind::Field:
        node.field.name = node.name;
        if (auto v = node.field.validate(); !v) {
            return std::unexpected(v.error());
        }
        node.fieldRest = node.field;
        break;
    case NodeKind::Spline:
        node.spline.name = node.name;
        if (auto v = node.spline.validate(); !v) {
            return std::unexpected(v.error());
        }
        node.splineRest = node.spline;
        break;
    case NodeKind::Sdf:
        node.sdf.name = node.name;
        if (auto v = node.sdf.validate(); !v) {
            return std::unexpected(v.error());
        }
        node.sdfRest = node.sdf;
        break;
    case NodeKind::Terrain:
        node.worldMap.name = node.worldMap.name.empty() ? node.name : node.worldMap.name;
        node.worldMap.prepare();
        if (auto v = node.worldMap.validate(); !v) {
            return std::unexpected(v.error());
        }
        if (auto v = node.terrain.validate(); !v) {
            return std::unexpected(v.error());
        }
        // A density naming a biome that does not exist places nothing, silently: a layer that was
        // authored, parsed, built and grew no plants is the worst outcome available, so it is an
        // error at load rather than an empty forest at render.
        if (auto v = node.ecology.validate(node.worldMap.biomes); !v) {
            return std::unexpected(v.error());
        }
        break;
    case NodeKind::Orb:
    case NodeKind::Grid:
    case NodeKind::Group:
    case NodeKind::City: // its blocks are generated at rebuild; nothing to validate here
        break;
    }

    nodes_.push_back(std::make_unique<CompositionNode>(std::move(node)));
    CompositionNode* added = nodes_.back().get();
    dirty_ = true;
    if (attached()) {
        // The parameters start from the material that will be drawn. A node read with its scene is built first; this one
        // is not, and would start from the engine's default and draw in it.
        if (added->kind == NodeKind::Procedural && added->procedural.source.kind == PrimitiveKind::Mesh &&
            !added->procedural.source.asset.empty()) {
            if (const auto model = registry_.loadScene(added->procedural.source.asset)) {
                const std::vector<AssetPart> parts = assetMaterialParts(**model);
                if (parts[0].hasMaterial) {
                    added->proceduralRest.material = resolvePartMaterial(*added, added->procedural.material, parts[0]);
                }
                added->proceduralSubRest.assign(parts.size() - 1, added->proceduralRest); // one set of controls a part
            }
        }
        registerNodeParameters(*added);
    }
    return added;
}

bool Composition::removeNode(const std::string& name) {
    return detachNode(name) != nullptr;
}

std::unique_ptr<CompositionNode> Composition::detachNode(const std::string& name) {
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const std::unique_ptr<CompositionNode>& n) { return n->name == name; });
    if (it == nodes_.end()) {
        return nullptr;
    }
    unregisterNodeParameters(**it);
    // The entity layer caches RAW POINTERS to a node's transform parameters (`positionParam_` and
    // its two siblings), and the line above has just destroyed them. Nothing else re-binds:
    // `Engine::rebind()` re-binds the modulator and the timeline and not the entity world, and
    // `installEntities()` is a rebuild-time call that a delete does not reach. So an entity driving
    // a deleted node kept a dangling pointer, and the next `updateBehaviour` wrote through it.
    //
    // Reported as "deleting objects crashes the app", and it is a heap-use-after-free: ASan names
    // `EntityWorld::update` reading a `Parameter<vec3>` freed by `ParameterSet::remove`. It survived
    // release builds because the freed block usually still held plausible floats -- the two crash
    // reports it did produce landed in unrelated AppKit timer code, which is what corruption looks
    // like from the outside.
    //
    // `bind()` resolves each pointer by *name* through the parameter set, so a path that has just
    // been removed resolves to nullptr and the entity is correctly left driving nothing.
    if (params_ != nullptr) {
        entityWorld_.bind(*params_, prefix_ + "entity/");
    }
    const std::string grandParent = (*it)->parent;
    std::unique_ptr<CompositionNode> taken = std::move(*it);
    nodes_.erase(it);
    for (auto& other : nodes_) {
        if (other->parent == name) {
            other->parent = grandParent; // children keep their local transforms under the grandparent
        }
    }
    dirty_ = true;
    return taken;
}

Result<std::unique_ptr<CompositionNode>> Composition::readNode(const nlohmann::json& document) const {
    json alone = document;
    alone.erase("parent");
    const std::string name = alone.value("name", std::string{});
    auto comp = fromJson(json{{"format", kFormatName}, {"version", kFormatVersion}, {"nodes", json::array({std::move(alone)})}},
                         registry_);
    if (!comp) {
        return std::unexpected(comp.error());
    }
    if ((*comp)->nodes_.size() != 1 || (*comp)->nodes_.front()->name != name) {
        return fail("node '{}' could not be read back", name);
    }
    return std::move((*comp)->nodes_.front());
}

std::size_t Composition::nodePlace(const std::string& name) const {
    return static_cast<std::size_t>(
        std::find_if(nodes_.begin(), nodes_.end(), [&](const auto& n) { return n->name == name; }) - nodes_.begin());
}

void Composition::setNodePlace(const std::string& name, std::size_t place) {
    const auto from = static_cast<std::ptrdiff_t>(nodePlace(name));
    if (from == std::ssize(nodes_)) {
        return;
    }
    const auto to = std::min(static_cast<std::ptrdiff_t>(place), std::ssize(nodes_) - 1);
    if (from > to) {
        std::rotate(nodes_.begin() + to, nodes_.begin() + from, nodes_.begin() + from + 1);
    } else if (from < to) {
        std::rotate(nodes_.begin() + from, nodes_.begin() + from + 1, nodes_.begin() + to + 1);
    } else {
        return;
    }
    dirty_ = true;
}

void Composition::nodesReturned(std::span<const std::string> names) {
    if (params_ == nullptr) {
        return;
    }
    refreshCrowdParameters();
    bool driven = false;
    for (const entity::EntityDesc& desc : entityDescs_) {
        if (std::find(names.begin(), names.end(), desc.driven()) == names.end()) {
            continue;
        }
        driven = true;
        if (const auto* known = entityWorld_.binding(desc.driven()); known == nullptr || !known->exists) {
            installEntities(); // they were installed while it was away
            return;
        }
    }
    if (driven) {
        entityWorld_.bind(*params_, prefix_ + "entity/"); // by name, as when it left
    }
}

CompositionNode* Composition::findNode(const std::string& name) {
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const std::unique_ptr<CompositionNode>& n) { return n->name == name; });
    return it == nodes_.end() ? nullptr : it->get();
}

void Composition::clearSurfaceShaders() {
    for (Entity& e : scene_.entities) {
        e.surfaceShader = 0;
    }
}

void Composition::setSurfaceShader(const std::string& node, const std::string& material, std::uint32_t shader) {
    ensureBuilt();
    const auto it = std::find_if(nodes_.begin(), nodes_.end(), [&](const std::unique_ptr<CompositionNode>& n) { return n->name == node; });
    const auto index = static_cast<std::size_t>(std::distance(nodes_.begin(), it));
    if (it == nodes_.end() || index >= ranges_.size()) {
        return;
    }
    const NodeRange& range = ranges_[index];
    for (std::size_t e = range.firstEntity; e < range.firstEntity + range.entityCount && e < scene_.entities.size(); ++e) {
        Entity& entity = scene_.entities[e];
        if (entity.rig == kInvalidRig && (material.empty() || entity.materialName == material)) {
            entity.surfaceShader = shader;
        }
    }
}

Composition::SurfaceParts Composition::surfaceParts(const std::string& node, const std::string& material) {
    ensureBuilt();
    SurfaceParts out;
    const auto it = std::find_if(nodes_.begin(), nodes_.end(), [&](const std::unique_ptr<CompositionNode>& n) { return n->name == node; });
    const auto index = static_cast<std::size_t>(std::distance(nodes_.begin(), it));
    if (it == nodes_.end() || index >= ranges_.size()) {
        return out;
    }
    const NodeRange& range = ranges_[index];
    for (std::size_t e = range.firstEntity; e < range.firstEntity + range.entityCount && e < scene_.entities.size(); ++e) {
        const Entity& entity = scene_.entities[e];
        if (entity.rig != kInvalidRig) {
            ++out.skinned;
            continue;
        }
        ++out.still;
        out.matching += material.empty() || entity.materialName == material ? 1 : 0;
        if (!entity.materialName.empty() && std::ranges::find(out.materials, entity.materialName) == out.materials.end()) {
            out.materials.push_back(entity.materialName);
        }
    }
    return out;
}

std::vector<std::string> Composition::waterMaterialProblems() const {
    std::vector<std::string> out;
    for (const auto& node : nodes_) {
        out.insert(out.end(), node->waterMaterialProblems.begin(), node->waterMaterialProblems.end());
        out.insert(out.end(), node->materialTextureProblems.begin(), node->materialTextureProblems.end());
    }
    return out;
}

const CompositionNode* Composition::findNode(const std::string& name) const {
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const std::unique_ptr<CompositionNode>& n) { return n->name == name; });
    return it == nodes_.end() ? nullptr : it->get();
}

// ---- parameters --------------------------------------------------------------------------------

void MaterialPartParameters::apply(Material& material) const {
    if (tint != nullptr) material.baseColor *= tint->value();
    if (emissiveColor != nullptr) {
        const glm::vec3 c = emissiveColor->value();
        if (c.r + c.g + c.b > 0.0f) {
            material.emissiveColor = c;
            // A part given a colour owns its emission outright: strength 1, then emissiveGain
            // from there. Anything else makes a part's brightness depend on the shared material's,
            // and the point of a part is to be driven separately from its neighbours -- a lamp on
            // the bass and a lens on the treble cannot share one intensity. The parts an author
            // leaves black keep the shared intensity, which is what makes a single route onto
            // `material/emissive` still read as "the whole object glowing".
            material.emissiveIntensity = 1.0f;
        }
    }
    // `emissiveGain` is not applied here since ADR-903: it is the part's emission lane, after the
    // material program (see `partEmissiveGain`), because a multiplier on `emissiveIntensity` is
    // discarded by a program that writes emission (ADR-179).
    if (roughnessScale != nullptr) material.roughness = std::clamp(material.roughness * roughnessScale->value(), 0.0f, 1.0f);
    if (opacityScale != nullptr) material.opacity = std::clamp(material.opacity * opacityScale->value(), 0.0f, 1.0f);
}

namespace {
// ADR-903: part `index`'s `emissiveGain` (procedural/<node>/parts/<index>/emissiveGain), or 1 for a
// node whose parts carry no parameters. It multiplies the part's emission lane with the node's boost.
float partEmissiveGain(const CompositionNode& node, std::size_t index) {
    if (index < node.materialPartParams.size() && node.materialPartParams[index].emissiveGain != nullptr) {
        return node.materialPartParams[index].emissiveGain->value();
    }
    return 1.0f;
}
} // namespace

float Composition::fitDistance() const {
    return radius_ / std::tan(kFitFovRadians * 0.5f) * 1.15f;
}

void Composition::attach(params::ParameterSet& params, params::Modulator& modulator,
                         const std::string& prefix) {
    // What the set held before this composition touched it. The difference at the end of `attach`
    // is exactly what this composition registered, and that is what `unregisterParameters` removes
    // -- see `registeredPaths_`.
    std::unordered_set<std::string> before;
    before.reserve(params.size() * 2);
    for (const params::IParameter* q : params.ordered()) {
        before.insert(q->path());
    }

    params_ = &params;
    modulator_ = &modulator;
    graphModulator_ = &modulator;
    prefix_ = prefix;
    if (dirty_) {
        rebuild(); // camera defaults are fitted to the flattened bounds
    }
    const bool root = prefix_.empty();
    const float fit = fitDistance();
    cameraDistance_ = &params.add(floatDesc(prefix_ + "camera/distance", cameraDistanceSetting_.value_or(fit),
                                            0.01f, 1000.0f, fit * 0.3f, fit * 3.0f));
    cameraHeight_ = &params.add(
        floatDesc(prefix_ + "camera/height", cameraHeightSetting_.value_or(center_.y + radius_ * 0.35f),
                  -1000.0f, 1000.0f, center_.y - radius_, center_.y + radius_ * 2.0f));
    cameraOrbitSpeed_ = &params.add(
        floatDesc(prefix_ + "camera/orbitSpeed", cameraOrbitSpeedSetting_, -3.0f, 3.0f, -1.0f, 1.0f));
    cameraFov_ =
        &params.add(floatDesc(prefix_ + "camera/fov", cameraFovSetting_, 5.0f, 120.0f, 20.0f, 90.0f));
    // ADR-1058: the near plane. 0 = automatic (a share of the world's size; at most 5 cm for a journey,
    // whose camera walks through rooms). The SDF march starts at the near plane, so a near plane larger
    // than the camera's clearance cuts the nearest wall open.
    cameraNear_ = &params.add(floatDesc(prefix_ + "camera/near", cameraNearSetting_, 0.0f, 10.0f, 0.0f, 0.5f));
    // ADR-1280: the far plane. 0 = automatic (50 x the world's radius). A world with a moon 9 km out has a radius
    // near 30 km, so the automatic far plane is 1,400 km, and with a macro shot's few-centimetre near plane the depth
    // range is too deep for the depth buffer: the sky and everything far draw black. A shot sets what it can see.
    cameraFar_ = &params.add(floatDesc(prefix_ + "camera/far", cameraFarSetting_, 0.0f, 1.0e6f, 0.0f, 50000.0f));
    // ADR-1075: a roll about the line of sight, in degrees (positive rolls the camera clockwise, so the horizon
    // tilts anticlockwise in the picture). The world
    // and its lights stay put; only the camera's up turns.
    cameraRoll_ = &params.add(floatDesc(prefix_ + "camera/roll", 0.0f, -720.0f, 720.0f, -180.0f, 180.0f));
    cameraMode_ = &params.add(params::ParamDesc<int>{.path = prefix_ + "camera/mode",
                                                     .defaultValue = cameraModeSetting_,
                                                     .hardMin = 0,
                                                     .hardMax = 3,
                                                     .softMin = 0,
                                                     .softMax = 3,
                                                     .label = "camera/mode (0 orbit, 1 free, 2 spline, 3 journey)"});
    const float reachCam = 10.0f * std::max(radius_, 1.0f);
    cameraPosition_ = &params.add(vec3Desc(prefix_ + "camera/position", cameraPositionSetting_, -1e4f, 1e4f, -reachCam, reachCam));
    cameraTarget_ = &params.add(vec3Desc(prefix_ + "camera/target", cameraTargetSetting_, -1e4f, 1e4f, -reachCam, reachCam));
    // ADR-1123: the orbit's pivot, so a state, a route or a knob can choose what the orbit circles and looks at.
    cameraOrbitPivot_ = &params.add(
        vec3Desc(prefix_ + "camera/orbitPivot", cameraOrbitPivotSetting_, -1e4f, 1e4f, -reachCam, reachCam));
    cameraOrbitPivotWeight_ = &params.add(
        floatDesc(prefix_ + "camera/orbitPivotWeight", cameraOrbitPivotWeightSetting_, 0.0f, 1.0f, 0.0f, 1.0f));
    cameraSplineT_ = &params.add(floatDesc(prefix_ + "camera/splineT", 0.0f, -10.0f, 10.0f, 0.0f, 1.0f));
    cameraLookAhead_ = &params.add(floatDesc(prefix_ + "camera/lookAhead", 2.0f, -100.0f, 100.0f, 0.0f, 10.0f));
    cameraSplineOffset_ = &params.add(vec3Desc(prefix_ + "camera/splineOffset", glm::vec3(0.0f), -1e3f, 1e3f, -5.0f, 5.0f));
    // ADR-1166: a spline camera banks into its turns: degrees of roll per radian the path's heading turns over the
    // look-ahead. 0 (the default) keeps the world's up, as before.
    cameraSplineBank_ = &params.add(floatDesc(prefix_ + "camera/splineBank", 0.0f, -90.0f, 90.0f, 0.0f, 40.0f));
    // ADR-1541: how far a spline camera's up follows the spline's own frame (its rotation-minimising normal plus the
    // points' authored roll) instead of the world's up. 0 (the default) keeps the world's up, as before.
    cameraSplineUp_ = &params.add(floatDesc(prefix_ + "camera/splineUp", 0.0f, 0.0f, 1.0f, 0.0f, 1.0f));
    // Camera shake (ADR-098). Ordinary parameters, so a beat drives the amplitude through an
    // ordinary modulation route and a sequence keys it like anything else; `start` carries the
    // second the impulse began so the decay is `now - start` rather than an accumulated timer.
    cameraShakeAmplitude_ =
        &params.add(floatDesc(prefix_ + "camera/shake/amplitude", 0.0f, 0.0f, 100.0f, 0.0f, 1.0f));
    cameraShakeFrequency_ =
        &params.add(floatDesc(prefix_ + "camera/shake/frequency", 9.0f, 0.01f, 200.0f, 0.5f, 30.0f));
    cameraShakeDecay_ =
        &params.add(floatDesc(prefix_ + "camera/shake/decay", 0.0f, 0.0f, 120.0f, 0.0f, 4.0f));
    cameraShakeRotation_ =
        &params.add(floatDesc(prefix_ + "camera/shake/rotation", 0.0f, 0.0f, 45.0f, 0.0f, 3.0f));
    cameraShakeStart_ =
        &params.add(floatDesc(prefix_ + "camera/shake/start", 0.0f, -1e6f, 1e6f, 0.0f, 600.0f));
    // ADR-1048: camera breathing. Zero offsets by default (and an amount of 1), so a scene that never
    // routes them renders exactly as before.
    {
        const std::string b = prefix_ + "camera/breath/";
        cameraBreath_[0] = &params.add(floatDesc(b + "amount", 1.0f, -10.0f, 10.0f, 0.0f, 2.0f));
        cameraBreath_[1] = &params.add(floatDesc(b + "forward", 0.0f, -100.0f, 100.0f, -0.5f, 0.5f));
        cameraBreath_[2] = &params.add(floatDesc(b + "lift", 0.0f, -100.0f, 100.0f, -0.5f, 0.5f));
        cameraBreath_[3] = &params.add(floatDesc(b + "side", 0.0f, -100.0f, 100.0f, -0.5f, 0.5f));
        cameraBreath_[4] = &params.add(floatDesc(b + "yaw", 0.0f, -90.0f, 90.0f, -5.0f, 5.0f));
        cameraBreath_[5] = &params.add(floatDesc(b + "pitch", 0.0f, -90.0f, 90.0f, -5.0f, 5.0f));
        cameraBreath_[6] = &params.add(floatDesc(b + "fov", 0.0f, -90.0f, 90.0f, -10.0f, 10.0f));
    }
    // ADR-1042: the journey's controls, only for a scene that has a journey (so no other scene gains
    // ten idle parameters). All ordinary parameters: the timeline keys them, routes add to them.
    if (journey_) {
        const std::string j = prefix_ + "camera/journey/";
        journeyDistance_ = &params.add(floatDesc(j + "distance", 0.0f, -1e6f, 1e6f, 0.0f, 500.0f));
        journeyLookAhead_ = &params.add(floatDesc(j + "lookAhead", 4.0f, 0.05f, 200.0f, 0.5f, 20.0f));
        journeyHeight_ = &params.add(floatDesc(j + "height", 1.6f, -100.0f, 100.0f, 0.0f, 4.0f));
        journeyYaw_ = &params.add(floatDesc(j + "yaw", 0.0f, -720.0f, 720.0f, -180.0f, 180.0f));
        journeyPitch_ = &params.add(floatDesc(j + "pitch", 0.0f, -85.0f, 85.0f, -60.0f, 60.0f));
        journeyBob_ = &params.add(floatDesc(j + "bob", 0.0f, 0.0f, 2.0f, 0.0f, 0.1f));
        journeyStride_ = &params.add(floatDesc(j + "stride", 1.4f, 0.05f, 20.0f, 0.5f, 3.0f));
        journeySway_ = &params.add(floatDesc(j + "sway", 0.0f, 0.0f, 90.0f, 0.0f, 15.0f));
        journeySwayRate_ = &params.add(floatDesc(j + "swayRate", 0.07f, 0.0f, 10.0f, 0.0f, 1.0f));
        journeyRadius_ = &params.add(floatDesc(j + "radius", journey_->chapter(0).world.radius, 0.0f, 10.0f, 0.0f, 1.0f));
        journeyLookAt_ = &params.add(vec3Desc(j + "lookAt", glm::vec3(0.0f), -1e5f, 1e5f, -100.0f, 100.0f));
        journeyLookAtWeight_ = &params.add(floatDesc(j + "lookAtWeight", 0.0f, 0.0f, 1.0f, 0.0f, 1.0f));
    }
    registerCameraChannels(params, reachCam);
    materialParams_.clear();
    for (const MaterialProgram& mp : materialPrograms_) {
        materialParams_.push_back(
            registerMaterialProgramParameters(params, mp, "material/" + sanitise(prefix_) + mp.name + "/"));
    }
    envIntensity_ =
        &params.add(floatDesc(prefix_ + "env/intensity", envIntensitySetting_, 0.0f, 20.0f, 0.0f, 4.0f));
    envRotation_ = &params.add(
        floatDesc(prefix_ + "env/rotation", envRotationSetting_, -6.2832f, 6.2832f, -3.1416f, 3.1416f));
    // Procedural sky (ADR-036). It is only consulted when the scene has no HDR environment map, so
    // leaving `enabled` on by default gives every existing scene image-based lighting for free.
    {
        const SkySettings& sky = skySetting_;
        skyEnabled_ = &params.add(boolDesc(prefix_ + "env/sky/enabled", sky.enabled));
        skyBackground_ = &params.add(boolDesc(prefix_ + "env/sky/background", sky.showBackground));
        auto colour = [](std::string path, glm::vec3 def) {
            params::ParamDesc<glm::vec3> d = vec3Desc(std::move(path), def, 0.0f, 32.0f, 0.0f, 2.0f);
            d.isColor = true;
            return d;
        };
        skyZenith_ = &params.add(colour(prefix_ + "env/sky/zenithColor", sky.zenithColor));
        skyHorizon_ = &params.add(colour(prefix_ + "env/sky/horizonColor", sky.horizonColor));
        skyGround_ = &params.add(colour(prefix_ + "env/sky/groundColor", sky.groundColor));
        skySunColor_ = &params.add(colour(prefix_ + "env/sky/sunColor", sky.sunColor));

        // ---- ADR-350: the day/night cycle, made reachable -------------------------------------
        //
        // All of this existed and none of it was a parameter. The cycle ran, and `cycleSeconds`,
        // `dayPhase`, the sun angles and every colour were editable only by hand-editing the scene
        // JSON -- no UI, no modulation, no keyframing, no scrub. ADR-225: a setting the application
        // does not keep is not a setting.
        {
            scene::DayNightSettings& dn = dayNight_;
            dn.applyDefaults(); // so the stops below have real values to become the defaults of
            DayNightParams& p = dayNightParams_;
            const std::string base = prefix_ + "env/dayNight/";
            p.enabled = &params.add(boolDesc(base + "enabled", dn.enabled));
            p.paused = &params.add(boolDesc(base + "paused", dn.paused));
            // Normalised 0..1 so that scrubbing it is obvious: 0 midnight, 0.25 sunrise, 0.5 noon,
            // 0.75 sunset. This is the one an author reaches for first.
            p.dayPhase = &params.add(floatDesc(base + "dayPhase", dn.manualPhase, 0.0f, 1.0f, 0.0f, 1.0f));
            p.cycleSeconds =
                &params.add(floatDesc(base + "cycleSeconds", dn.cycleSeconds, 1.0f, 86400.0f, 30.0f, 1200.0f));
            p.phaseOffset =
                &params.add(floatDesc(base + "phaseOffset", dn.phaseOffset, -1.0f, 1.0f, 0.0f, 1.0f));
            // Degrees, not radians. `sunPeakElevation` at 0.78 rad means nothing on a slider;
            // 45 degrees means something immediately. The settings stay in radians -- this is a
            // presentation choice at the panel, converted on the way in and out.
            constexpr float kRadToDeg = 57.2957795f;
            p.sunPeakElevation = &params.add(floatDesc(base + "sun/peakElevationDeg",
                                                       dn.sunPeakElevation * kRadToDeg, 0.0f, 90.0f, 5.0f, 85.0f));
            p.sunAzimuthAtDawn = &params.add(floatDesc(base + "sun/azimuthAtDawnDeg",
                                                       dn.sunAzimuthAtDawn * kRadToDeg, -360.0f, 360.0f, -180.0f, 180.0f));
            p.sunAzimuthSweep = &params.add(floatDesc(base + "sun/azimuthSweepDeg",
                                                      dn.sunAzimuthSweep * kRadToDeg, -360.0f, 360.0f, 0.0f, 360.0f));
            // ADR-1961: the sun moved off its arc, keyable on the timeline (added to the per-state curves).
            p.sunAzimuthBias = &params.add(floatDesc(base + "sun/azimuthOffsetDeg",
                                                     dn.sunAzimuthBias * kRadToDeg, -360.0f, 360.0f, -180.0f, 180.0f));
            p.sunElevationBias = &params.add(floatDesc(base + "sun/elevationOffsetDeg",
                                                       dn.sunElevationBias * kRadToDeg, -90.0f, 90.0f, -45.0f, 45.0f));
            // The `*Scale` multipliers over the authored curves. These already existed as fields
            // and were simply unreachable, which is the whole of this defect in one line.
            p.sunIntensityScale =
                &params.add(floatDesc(base + "sun/intensityScale", dn.sunIntensityScale, 0.0f, 8.0f, 0.0f, 3.0f));
            p.moonIntensityScale =
                &params.add(floatDesc(base + "moon/intensityScale", dn.moonIntensityScale, 0.0f, 8.0f, 0.0f, 3.0f));
            p.starBrightnessScale = &params.add(
                floatDesc(base + "stars/brightnessScale", dn.starBrightnessScale, 0.0f, 8.0f, 0.0f, 3.0f));
            p.hdriIntensityScale = &params.add(
                floatDesc(base + "hdri/intensityScale", dn.hdriIntensityScale, 0.0f, 8.0f, 0.0f, 3.0f));
            p.glowInfluence =
                &params.add(floatDesc(base + "glow/influence", dn.glowInfluence, 0.0f, 2.0f, 0.0f, 1.0f));
            p.fogHorizonBlend =
                &params.add(floatDesc(base + "fog/horizonBlend", dn.fogHorizonBlend, 0.0f, 1.0f, 0.0f, 1.0f));
        }
        // ---- ADR-1953: the moving ground, as parameters (only when the scene authors it) ----
        if (tileDynamicsAuthored_) {
            const TileDynamics& d = volumeSetting_.tileDynamics;
            TileDynamicsParams& p = tileDynamicsParams_;
            const std::string base = prefix_ + "env/tiles/";
            p.amplitude = &params.add(floatDesc(base + "amplitude", d.amplitude, -20.0f, 20.0f, 0.0f, 2.0f));
            for (std::size_t i = 0; i < std::min(d.waves.size(), kMaxTileWaves); ++i) {
                const TileWave& w = d.waves[i];
                const std::string wb = base + "wave" + std::to_string(i + 1) + "/";
                p.waveAmplitude[i] = &params.add(floatDesc(wb + "amplitude", w.amplitude, -50.0f, 50.0f, 0.0f, 4.0f));
                p.waveSpeed[i] = &params.add(floatDesc(wb + "speed", w.speed, -500.0f, 500.0f, -40.0f, 40.0f));
                p.waveWavelength[i] =
                    &params.add(floatDesc(wb + "wavelength", w.wavelength, 0.5f, 5000.0f, 2.0f, 400.0f));
                p.waveDirection[i] = &params.add(floatDesc(wb + "direction", w.direction, -720.0f, 720.0f, 0.0f, 360.0f));
                p.waveCrest[i] = &params.add(floatDesc(wb + "crest", w.crest, 0.0f, 8.0f, 0.0f, 2.0f));
                p.waveOnLand[i] = &params.add(floatDesc(wb + "onLand", w.onLand, 0.0f, 4.0f, 0.0f, 1.0f)); // CP-D r2 (B)
            }
            p.breathingAmplitude =
                &params.add(floatDesc(base + "breathing/amplitude", d.breathingAmplitude, -4.0f, 4.0f, 0.0f, 0.5f));
            p.breathingPeriod =
                &params.add(floatDesc(base + "breathing/period", d.breathingPeriod, 0.1f, 600.0f, 2.0f, 60.0f));
            p.rollingX = &params.add(floatDesc(base + "rolling/x", d.rolling.x, -500.0f, 500.0f, -10.0f, 10.0f));
            p.rollingZ = &params.add(floatDesc(base + "rolling/z", d.rolling.y, -500.0f, 500.0f, -10.0f, 10.0f));
            p.ringAmplitude =
                &params.add(floatDesc(base + "rings/amplitude", d.rings.amplitude, -50.0f, 50.0f, 0.0f, 4.0f));
            p.ringSpeed = &params.add(floatDesc(base + "rings/speed", d.rings.speed, 0.0f, 1000.0f, 0.0f, 120.0f));
            p.ringDecay = &params.add(floatDesc(base + "rings/decay", d.rings.decay, 0.05f, 60.0f, 0.2f, 8.0f));
            p.ringTrigger = &params.add(floatDesc(base + "rings/trigger", 0.0f, 0.0f, 1.0f, 0.0f, 1.0f));
            p.ringStrength = &params.add(floatDesc(base + "rings/strength", 1.0f, 0.0f, 20.0f, 0.0f, 2.0f));
            p.ringX = &params.add(floatDesc(base + "rings/x", 0.0f, -1e6f, 1e6f, -500.0f, 500.0f));
            p.ringZ = &params.add(floatDesc(base + "rings/z", 0.0f, -1e6f, 1e6f, -500.0f, 500.0f));
            p.ringAhead = &params.add(floatDesc(base + "rings/ahead", 0.0f, 0.0f, 10000.0f, 0.0f, 400.0f));
            p.contourInterval =
                &params.add(floatDesc(base + "contour/interval", d.contourInterval, 0.0f, 1000.0f, 0.0f, 20.0f));
            p.contourOffset =
                &params.add(floatDesc(base + "contour/offset", d.contourOffset, -1000.0f, 1000.0f, -10.0f, 10.0f));
            p.contourFade = &params.add(floatDesc(base + "contour/fade", d.contourFade, 0.0f, 0.5f, 0.0f, 0.5f)); // ADR-1995
            // ADR-1963: the tile programs' emission gains (the `tileGlow` material input), 1 = as authored
            const char* glowNames[4] = {"path", "contour", "crest", "pads"};
            for (int i = 0; i < 4; ++i) {
                p.glow[static_cast<std::size_t>(i)] =
                    &params.add(floatDesc(base + "glow/" + glowNames[i], d.glow[i], 0.0f, 64.0f, 0.0f, 4.0f));
            }
            // ADR-1960: the landing glow's gain and colour (keyable per arc state like any parameter)
            p.landingGain = &params.add(floatDesc(base + "glow/landing", d.landingGain, 0.0f, 256.0f, 0.0f, 16.0f));
            {
                params::ParamDesc<glm::vec3> c = vec3Desc(base + "glow/landingColor", d.landingColor, 0.0f, 32.0f, 0.0f, 2.0f);
                c.isColor = true;
                p.landingColor = &params.add(c);
            }
        }
        // ADR-350, the rest of the sweep: four more environment settings that the scene file could
        // set and nothing else could reach. `skybox` and `proceduralSkyBackground` in particular
        // decide what is drawn behind the world, which is not a thing to have to edit JSON for.
        showSkybox_ = &params.add(boolDesc(prefix_ + "env/skybox", showSkyboxSetting_));
        proceduralSkyBackground_ =
            &params.add(boolDesc(prefix_ + "env/proceduralSkyBackground", proceduralSkyBackgroundSetting_));
        lightFromEnvironment_ =
            &params.add(boolDesc(prefix_ + "env/lightFromEnvironment", lightFromEnvironmentSetting_));
        skyBloom_ = &params.add(floatDesc(prefix_ + "env/skyBloom", skyBloomSetting_, 0.0f, 1.0f, 0.0f, 1.0f));
        // ADR-2103: the visible sky's brightness and tint (the background pass only; `env/intensity` is the lighting),
        // so a route or a timeline track can breathe a nebula or move its hue.
        skyVisibleIntensity_ =
            &params.add(floatDesc(prefix_ + "env/skyIntensity", skyIntensitySetting_, 0.0f, 20.0f, 0.0f, 4.0f));
        {
            params::ParamDesc<glm::vec3> tint = vec3Desc(prefix_ + "env/skyTint", skyTintSetting_, 0.0f, 16.0f, 0.0f, 2.0f);
            tint.isColor = true;
            skyTint_ = &params.add(std::move(tint));
        }
        skyHaze_ = &params.add(floatDesc(prefix_ + "env/sky/haze", sky.hazeWidth, 0.001f, 4.0f, 0.02f, 1.0f));
        skySunIntensity_ = &params.add(
            floatDesc(prefix_ + "env/sky/sunIntensity", sky.sunIntensity, 0.0f, 200.0f, 0.0f, 40.0f));
        skySunSize_ = &params.add(
            floatDesc(prefix_ + "env/sky/sunSize", sky.sunAngularRadius, 0.001f, 1.5f, 0.005f, 0.3f));
        skySunGlow_ = &params.add(
            floatDesc(prefix_ + "env/sky/sunGlow", sky.sunGlowWidth, 0.001f, 3.0f, 0.02f, 1.0f));
        skyIntensity_ = &params.add(
            floatDesc(prefix_ + "env/sky/intensity", sky.intensity, 0.0f, 20.0f, 0.0f, 4.0f));
    }
    brightness_ = &params.add(floatDesc(prefix_ + "scene/brightness", 1.0f, 0.0f, 8.0f, 0.0f, 3.0f));
    stylized_ = &params.add(boolDesc(prefix_ + "scene/stylized", stylizedSetting_));
    keyLight_ = &params.add(floatDesc(prefix_ + "scene/keyLight", 1.0f, 0.0f, 10.0f, 0.0f, 3.0f));
    // ADR-905: the light a glowing ecology casts on what grows around it (ADR-053), as a parameter.
    // The file's `ecologyLight` is its default; the per-frame pass reads the final, so a route or a
    // key moves the light the mushrooms throw with the mushrooms. 0 makes no lights at all.
    {
        params::ParamDesc<float> d = floatDesc(prefix_ + "scene/ecologyLight", ecologyLightGain_, 0.0f, 50.0f, 0.0f, 4.0f);
        d.label = "light cast by glowing plants and fungi"; // what it looks like: pools on the ground
        ecologyLight_ = &params.add(std::move(d));
    }
    // ADR-945: the pools themselves, named for what they look like. Their Parameters-panel section
    // is "glow-pools" under "scene", beside the brightness above; the World panel shows them in the
    // Environment inspector with every other `scene/` parameter.
    {
        params::ParamDesc<float> d =
            floatDesc(prefix_ + "scene/glow-pools/reach", ecologyPoolReach_, 0.25f, 80.0f, 1.0f, 30.0f);
        d.label = "how far each glow pool spreads on the ground (m)";
        ecologyPoolReachParam_ = &params.add(std::move(d));
    }
    {
        params::ParamDesc<float> d =
            floatDesc(prefix_ + "scene/glow-pools/faintest", ecologyPoolFaintest_, 0.0f, 20.0f, 0.0f, 1.0f);
        d.label = "faintest glow that casts a pool (dimmer plants cast none)";
        ecologyPoolFaintestParam_ = &params.add(std::move(d));
    }
    {
        params::ParamDesc<float> d =
            floatDesc(prefix_ + "scene/glow-pools/distance", ecologyLightRange_, 1.0f, 2000.0f, 20.0f, 600.0f);
        d.label = "farthest glow pool from the camera (m)";
        ecologyPoolDistanceParam_ = &params.add(std::move(d));
    }
    // ADR-055/ADR-360. `WindParams::active()` is `enabled && speed > 0`, and until ADR-360 only
    // `speed` was reachable -- the comment that used to sit here said "speed 0 is a genuine no-op:
    // active() is false", reading the gate as speed alone, which is how a field nobody could switch
    // on shipped. Both halves are parameters now. Speed 0 is still a genuine no-op, and so is
    // enabled false, which is the default for every scene that does not say otherwise, so
    // registering these moves no existing picture.
    // ADR-387: the vortex's parameters are gone from here. They were `scene/vortex/*` on the
    // environment -- a singleton, registered whether or not a scene had one, and reachable only
    // through the Tree panel. They are now `atmos/<name>/*` on an authored effect instance, which
    // is where the aurora and the comet already live, and they arrive with instances, an enable,
    // serialisation, the World Effects panel and modulation that this block had to hand-build.
    windEnabled_ = &params.add(boolDesc(prefix_ + "scene/wind/enabled", windSetting_.enabled));
    // ADR-377: the hard maximum is 1.6 and not 4.0, and that is a measurement rather than a
    // preference. The mesh deformation's usable range on a 138 m tree is bounded by LEAF SIZE: the
    // lean's amplitude times the gentle gradient of its own height/radius weights becomes metres
    // across a single leaf card, and the card smears. The twelve-shot review caught it at 3.4 and a
    // sweep puts the onset around 1.8; the soft range already stopped the slider at 1.5, so this
    // closes the other door -- a modulation route clamps to the hard range, and 4.0 let one drive
    // the canopy apart. Raising it needs a per-leaf frame the GLB does not carry, not a bigger
    // number here.
    windSpeed_ = &params.add(floatDesc(prefix_ + "scene/windSpeed", windSetting_.speed, 0.0f, 1.6f, 0.0f, 1.5f));
    windDirection_ = &params.add(
        floatDesc(prefix_ + "scene/windDirection", windSetting_.direction, -6.2832f, 6.2832f, -3.1416f, 3.1416f));
    // Gusts: fronts that travel downwind. Sharpness 1 is a smooth swell, 8 is distinct fronts with
    // calm between them.
    windGustAmount_ = &params.add(
        floatDesc(prefix_ + "scene/wind/gustAmount", windSetting_.gustAmount, 0.0f, 4.0f, 0.0f, 1.5f));
    windGustScale_ = &params.add(
        floatDesc(prefix_ + "scene/wind/gustScale", windSetting_.gustScale, 0.5f, 500.0f, 5.0f, 120.0f));
    windGustSpeed_ = &params.add(
        floatDesc(prefix_ + "scene/wind/gustSpeed", windSetting_.gustSpeed, 0.0f, 80.0f, 0.0f, 25.0f));
    windGustSharpness_ = &params.add(
        floatDesc(prefix_ + "scene/wind/gustSharpness", windSetting_.gustSharpness, 0.25f, 16.0f, 1.0f, 8.0f));
    // Turbulence turns the local direction rather than scaling it.
    windTurbulence_ = &params.add(
        floatDesc(prefix_ + "scene/wind/turbulence", windSetting_.turbulence, 0.0f, 3.1416f, 0.0f, 1.2f));
    windTurbulenceScale_ = &params.add(
        floatDesc(prefix_ + "scene/wind/turbulenceScale", windSetting_.turbulenceScale, 0.5f, 400.0f, 2.0f, 60.0f));
    windTurbulenceSpeed_ = &params.add(
        floatDesc(prefix_ + "scene/wind/turbulenceSpeed", windSetting_.turbulenceSpeed, 0.0f, 40.0f, 0.0f, 8.0f));
    // Regional variation: which part of the map is windier at all.
    windRegionScale_ = &params.add(
        floatDesc(prefix_ + "scene/wind/regionScale", windSetting_.regionScale, 1.0f, 2000.0f, 10.0f, 300.0f));
    windRegionAmount_ = &params.add(
        floatDesc(prefix_ + "scene/wind/regionAmount", windSetting_.regionAmount, 0.0f, 1.0f, 0.0f, 0.8f));
    windRegionDrift_ = &params.add(
        floatDesc(prefix_ + "scene/wind/regionDrift", windSetting_.regionDrift, 0.0f, 4.0f, 0.0f, 0.5f));
    // The fast rattle. Only its spatial scale is a property of the air; the rate a plant rings at
    // is the plant's own resonance (`MotionResponse::flutterOmega`).
    windFlutterScale_ = &params.add(
        floatDesc(prefix_ + "scene/wind/flutterScale", windSetting_.flutterScale, 0.05f, 200.0f, 0.5f, 20.0f));
    // Volumetric atmosphere (ADR-032). volumeDensity 0 keeps the pass off, so these are free
    // until someone turns them up; every one is an ordinary parameter, so audio, the timeline,
    // presets, OSC/MIDI and macros drive fog through the usual routes.
    volumeDensity_ = &params.add(
        floatDesc(prefix_ + "scene/volumeDensity", volumeSetting_.volumeDensity, 0.0f, 2.0f, 0.0f, 0.2f));
    // ADR-2210: volumetric lighting. The switch, how far the froxel grid carries the air, and how bright the
    // light it scatters is. The air itself is the environment's own (scene/volume*, scene/fog*; ADR-2211).
    volumetricEnabled_ = &params.add(
        boolDesc(prefix_ + "scene/volumetric/enabled", volumeSetting_.volumetricLight.enabled));
    volumetricDistance_ = &params.add(floatDesc(prefix_ + "scene/volumetric/distance",
                                                volumeSetting_.volumetricLight.distance,
                                                scene::kVolumetricLightMinDistance,
                                                scene::kVolumetricLightMaxDistance, 10.0f, 1000.0f));
    volumetricIntensity_ = &params.add(floatDesc(prefix_ + "scene/volumetric/intensity",
                                                 volumeSetting_.volumetricLight.intensity, 0.0f, 100.0f, 0.0f, 4.0f));
    // ADR-2580: a local volume bounds the air. The shape (none, box, ellipsoid) is scene data; where it sits and how
    // big it is are parameters, so a pocket of haze can move and breathe.
    volumetricRegionCenter_ = &params.add(vec3Desc(prefix_ + "scene/volumetric/region/center",
                                                   volumeSetting_.volumetricLight.region.center, -1e5f, 1e5f, -100.0f,
                                                   100.0f));
    volumetricRegionSize_ = &params.add(vec3Desc(prefix_ + "scene/volumetric/region/halfExtent",
                                                 volumeSetting_.volumetricLight.region.halfExtent,
                                                 scene::kVolumetricRegionMinHalfExtent, 1e5f, 0.5f, 100.0f));
    volumetricRegionEdge_ = &params.add(floatDesc(prefix_ + "scene/volumetric/region/edge",
                                                  volumeSetting_.volumetricLight.region.edge, 0.0f, 1e4f, 0.0f, 20.0f));
    // ADR-2581: the air respects cloud depth (off by default: it changes pixels wherever cloud is in view)
    volumetricCloudDepth_ = &params.add(
        boolDesc(prefix_ + "scene/volumetric/cloudDepth", volumeSetting_.volumetricLight.cloudDepth));
    fogHeight_ = &params.add(floatDesc(prefix_ + "scene/fogHeight", volumeSetting_.fogHeight, -1e4f, 1e4f,
                                       -20.0f, 40.0f));
    fogHeightFalloff_ = &params.add(floatDesc(prefix_ + "scene/fogHeightFalloff", volumeSetting_.fogHeightFalloff,
                                              0.0f, 10.0f, 0.0f, 1.0f));
    // ADR-568 (§7). Both hard-clamped to 0..1: `upper` is a fraction of the layer's density and
    // `curve` a blend weight, and a modulation route driving either outside that range would be
    // asking for a profile that is not a profile -- negative density, or an extrapolation past the
    // compact family into one whose integral this does not compute.
    fogUpperDensity_ = &params.add(floatDesc(prefix_ + "scene/fogUpperDensity", volumeSetting_.fogUpperDensity,
                                             0.0f, 1.0f, 0.0f, 1.0f));
    fogHeightCurve_ = &params.add(floatDesc(prefix_ + "scene/fogHeightCurve", volumeSetting_.fogHeightCurve,
                                            0.0f, 1.0f, 0.0f, 1.0f));
    // ADR-715 (ADR-575 §18): the layer follows the terrain. Hard-clamped to 0..1 for the reason
    // `upper` and `curve` are: 0 is the flat plane and 1 is "measured from the ground under the
    // sample", and outside that the layer would be steeper than the terrain or tilted against it.
    fogGroundFollow_ = &params.add(floatDesc(prefix_ + "scene/fogGroundFollow", volumeSetting_.fogGroundFollow,
                                             0.0f, 1.0f, 0.0f, 1.0f));
    // ADR-717: the layer pools in the basins -- its top measured from the low-passed ground. 0 is
    // ADR-715's layer, 1 is the basin alone; hard-clamped because past 1 the top would be pushed
    // BELOW the basin in valleys, which is the opposite of pooling.
    fogPooling_ = &params.add(floatDesc(prefix_ + "scene/fogPooling", volumeSetting_.fogPooling, 0.0f, 1.0f, 0.0f,
                                        1.0f));
    // ADR-1908: the surface fog's extinction by colour (0 0 0 = the grey fog, unchanged)
    fogSpectral_ = &params.add(vec3Desc(prefix_ + "scene/fogSpectral", volumeSetting_.fogSpectral, 0.0f, 20.0f, 0.0f, 4.0f));
    // ADR-1910: the water column's surface (world y) and its absorption of light per metre, by channel (0 = off)
    waterSurface_ = &params.add(floatDesc(prefix_ + "scene/waterSurface", volumeSetting_.waterSurface, -100000.0f,
                                          100000.0f, -1000.0f, 1000.0f));
    waterDownwelling_ = &params.add(vec3Desc(prefix_ + "scene/waterDownwelling", volumeSetting_.waterDownwelling, 0.0f,
                                             2.0f, 0.0f, 0.2f));
    // ADR-705 (§7's Horizon Density): the air grows denser with distance from the eye, read by the
    // march, the surface pass and the particle estimate from this one number. An ordinary
    // parameter, so audio, the timeline and presets drive it like any other. Soft range 0..2 is
    // where it reads as distance; the hard 8 is `kHorizonDensityMax`.
    horizonDensity_ = &params.add(floatDesc(prefix_ + "scene/horizonDensity", volumeSetting_.horizonDensity, 0.0f,
                                            scene::kHorizonDensityMax, 0.0f, 2.0f));
    // ADR-1151: the reflection-only bands' knobs, registered only when the scene authored the block.
    bandParams_ = scene::registerReflectionBandParameters(params, prefix_ + "scene/", volumeSetting_.bands, nullptr);
    volumeScattering_ = &params.add(floatDesc(prefix_ + "scene/volumeScattering", volumeSetting_.volumeScattering,
                                              0.0f, 20.0f, 0.0f, 4.0f));
    volumeAbsorption_ = &params.add(floatDesc(prefix_ + "scene/volumeAbsorption", volumeSetting_.volumeAbsorption,
                                              0.0f, 20.0f, 0.0f, 4.0f));
    volumeAnisotropy_ = &params.add(floatDesc(prefix_ + "scene/volumeAnisotropy", volumeSetting_.volumeAnisotropy,
                                              -0.95f, 0.95f, -0.9f, 0.9f));
    volumeNoise_ = &params.add(
        floatDesc(prefix_ + "scene/volumeNoise", volumeSetting_.volumeNoiseAmount, 0.0f, 4.0f, 0.0f, 1.0f));
    volumeNoiseScale_ = &params.add(floatDesc(prefix_ + "scene/volumeNoiseScale", volumeSetting_.volumeNoiseScale,
                                              0.0f, 10.0f, 0.0f, 1.0f));
    volumeNoiseSpeed_ = &params.add(floatDesc(prefix_ + "scene/volumeNoiseSpeed", volumeSetting_.volumeNoiseSpeed,
                                              -10.0f, 10.0f, -2.0f, 2.0f));
    volumeEmission_ = &params.add(
        floatDesc(prefix_ + "scene/volumeEmission", volumeSetting_.volumeEmission, 0.0f, 20.0f, 0.0f, 4.0f));
    volumeSteps_ = &params.add(params::ParamDesc<int>{.path = prefix_ + "scene/volumeSteps",
                                                      .defaultValue = volumeSetting_.volumeSteps,
                                                      .hardMin = 4,
                                                      .hardMax = 256,
                                                      .softMin = 8,
                                                      .softMax = 96,
                                                      .label = "scene/volumeSteps"});
    // ADR-570 (§20/§22). The hard maximum is 16 rather than the march's 256: this runs INSIDE the
    // march, once per light that lights the air, so its cost is multiplicative and a slider that
    // can reach 256 is a slider that can stall a frame by a factor of a hundred. The soft range
    // stops at 8, which ADR-570's measurement says is past the point where more steps change the
    // picture.
    volumeShadowSteps_ = &params.add(params::ParamDesc<int>{.path = prefix_ + "scene/volumeShadowSteps",
                                                            .defaultValue = volumeSetting_.volumeShadowSteps,
                                                            .hardMin = 0,
                                                            .hardMax = 16,
                                                            .softMin = 0,
                                                            .softMax = 8,
                                                            .label = "scene/volumeShadowSteps"});
    volumeShadowStrength_ = &params.add(floatDesc(prefix_ + "scene/volumeShadowStrength",
                                                  volumeSetting_.volumeShadowStrength, 0.0f, 8.0f, 0.0f, 2.0f));
    // ADR-573, the fog brief's §27: "where practical, local lights should interact with the fog ...
    // this could be a major visual upgrade for Glowmere and Tree of Life." The interaction has
    // existed since ADR-053 and reaches the shader through `glow.y`. What did not exist was any
    // way to ask for it: no parameter, so no panel row, no automation, no modulation route. Twelve
    // shipped scenes set it -- every Glowmere scene among them -- and every one of them had to be
    // hand-edited to do it.
    volumeLocalLights_ = &params.add(floatDesc(prefix_ + "scene/volumeLocalLights",
                                               volumeSetting_.volumeLocalLights, 0.0f, 8.0f, 0.0f, 2.0f));
    // ADR-573: the same, for how far the march goes. Thirty-two shipped scenes set it and none of
    // them could have done so from the editor. The hard maximum is generous because a scene whose
    // subject is kilometres of air legitimately wants one; the soft range is where a frame budget
    // survives. The hard minimum is 0, not a centimetre: ADR-705 made 0 mean "no march, the surface
    // pass carries the whole ray", and a floor of 0.01 turned every such scene loaded through its
    // parameter into a fullscreen march that stops after one centimetre -- the cost the gate in
    // `VolumeRenderer::enabled` exists to avoid.
    volumeMaxDistance_ = &params.add(floatDesc(prefix_ + "scene/volumeMaxDistance",
                                               volumeSetting_.volumeMaxDistance, 0.0f, 20000.0f,
                                               10.0f, 4000.0f));
    // ADR-574: ADR-058's coupling -- how much of the volumetric's mist layer the SURFACE fog
    // integrates. It had no parameter, on a recorded reason that turned out to be false about the
    // four lines it sits on (see the comment at the assignment below). The feature is live: the
    // shader reads it, the renderer uploads it, two GPU cases exercise it at 0 and 1, and nine
    // shipped scenes set it -- all of them by hand, because there was no row to move.
    fogHeightAmount_ = &params.add(floatDesc(prefix_ + "scene/fogHeightAmount",
                                             volumeSetting_.fogHeightAmount, 0.0f, 1.0f, 0.0f, 1.0f));
    // ADR-461. The soft range is the whole of 0..1 because the whole of it is usable and the
    // interesting end is the low one -- a slider whose useful region is in its first hair is the
    // `scene/windSpeed` defect this project has already fixed once.
    volumeJitter_ = &params.add(
        floatDesc(prefix_ + "scene/volumeJitter", volumeSetting_.volumeJitter, 0.0f, 1.0f, 0.0f, 1.0f));
    {
        auto fogDesc = vec3Desc(prefix_ + "scene/fogColor", fogColorSet_ ? fogColorSetting_ : scene_.environment.backgroundColor,
                                0.0f, 1.0f, 0.0f, 1.0f);
        fogDesc.isColor = true;
        fogColor_ = &params.add(fogDesc);
    }
    {
        // ADR-918: the fog's colour taken from the sky behind it, aurora included. Beside the
        // colour it replaces, and labelled for what it looks like rather than how it is computed.
        auto desc = floatDesc(prefix_ + "scene/fogSky", volumeSetting_.fogSky, 0.0f, 1.0f, 0.0f, 1.0f);
        desc.label = "fogSky (distance fades into the sky behind it, aurora included; 0 = the fog colour)";
        fogSky_ = &params.add(desc);
    }
    {
        // ADR-918: where the fog has become the sky's colour. Its own row, beside the amount, so the
        // near air keeping the fog colour is a thing a person can see and move.
        auto desc = floatDesc(prefix_ + "scene/fogSkyDistance", volumeSetting_.fogSkyDistance, 0.0f, 20000.0f,
                              0.0f, 1000.0f);
        desc.label = "fogSkyDistance (metres at which the fog is all sky colour; nearer air keeps the fog "
                     "colour; 0 = automatic, where the fog is 95% thick)";
        fogSkyDistance_ = &params.add(desc);
    }
    {
        // The painterly hemisphere (ADR-058). These were copied from the scene file rather than
        // registered, on the grounds that nothing animates them. That was true and is no longer
        // sufficient: they are the two values that decide how dark a stylized world is, so a
        // generated world's art direction has to be able to set them, and anything an art direction
        // sets should be as editable, saveable and routable as everything else it sets. The
        // defaults are the same values the scene struct carries, so a scene that says nothing is
        // unchanged.
        auto skyDesc = vec3Desc(prefix_ + "scene/styledSkyAmbient", volumeSetting_.styledSkyAmbient,
                                0.0f, 4.0f, 0.0f, 1.0f);
        skyDesc.isColor = true;
        styledSkyAmbient_ = &params.add(skyDesc);
        auto groundDesc = vec3Desc(prefix_ + "scene/styledGroundAmbient",
                                   volumeSetting_.styledGroundAmbient, 0.0f, 4.0f, 0.0f, 1.0f);
        groundDesc.isColor = true;
        styledGroundAmbient_ = &params.add(groundDesc);
    }
    // ADR-112's range is automatic unless the scene says otherwise. Registered unconditionally and
    // defaulted to the scene's own value, so a scene that never sets it gets 0 -- automatic -- and
    // the knob exists to be turned rather than to be discovered by editing a file.
    shadowRange_ = &params.add(
        floatDesc(prefix_ + "scene/shadowRange", volumeSetting_.shadowRange, 0.0f, 20000.0f, 0.0f, 1000.0f));
    gridIntensity_ = &params.add(floatDesc(prefix_ + "scene/gridIntensity", 0.6f, 0.0f, 4.0f, 0.0f, 2.0f));
    rootScale_ = &params.add(floatDesc(prefix_ + "root/scale", 1.0f, 0.05f, 8.0f, 0.2f, 3.0f));
    // Nested compositions do not spin on their own by default; the enclosing root does.
    rootRotationSpeed_ = &params.add(
        floatDesc(prefix_ + "root/rotationSpeed", 0.0f, -20.0f, 20.0f, -3.0f, 3.0f)); // worlds do not spin by default
    rootImpulse_ = &params.add(floatDesc(prefix_ + "root/impulse", 0.0f, 0.0f, 4.0f, 0.0f, 1.0f));
    if (lightRig_ && lightRigParams_.all.empty()) {
        lightRigParams_ = registerLightRigParameters(params, *lightRig_, prefix_);
    }
    registerAuthoredLightParameters(params);
    for (auto& node : nodes_) {
        registerNodeParameters(*node);
    }
    registerCrowdParameters(params); // ADR-2117
    // ADR-1122: each simulated grid's behaviour (its layout stays in the file).
    gridParams_.clear();
    for (const spatial::GridField& g : grids_) {
        gridParams_.push_back(registerGridParameters(params, g, "grid/" + sanitise(prefix_) + g.name + "/"));
    }
    // ADR-1200: the ecosystem's layers.
    ecosystemParams_ = registerEcosystemParameters(params, ecosystem_, "ecosystem/" + sanitise(prefix_));
    // ADR-1221: the Astral Forge's controls.
    astralParams_.reset();
    if (astral_.enabled) {
        astralParams_ = registerAstralParameters(params, astral_, "astral/" + sanitise(prefix_));
    }
    // ADR-1850: the Strange Attractor's controls.
    attractorParams_.reset();
    if (attractorWorld_.enabled) {
        attractorParams_ = registerAttractorWorldParameters(params, attractorWorld_, "attractorWorld/" + sanitise(prefix_));
    }
    // ADR-1873: the corruption's.
    corruptionParams_.reset();
    if (!corruption_.targets.empty()) {
        corruptionParams_ = registerCorruptionParameters(params, corruption_, "corruption/" + sanitise(prefix_));
    }
    // ADR-1862: the mesh wire's.
    meshWireParams_.reset();
    if (!meshWire_.targets.empty()) {
        meshWireParams_ = registerMeshWireParameters(params, meshWire_, "meshWire/" + sanitise(prefix_));
    }
    // ADR-2100: the clouds'.
    cloudParams_.reset();
    if (clouds_.active()) {
        cloudParams_ = registerCloudParameters(params, clouds_, "clouds/" + sanitise(prefix_));
    }
    if (root) {
        addDefaultRoutes(modulator);
    } else {
        dirty_ = true; // nested particle systems were renamed for their parameter paths
    }
    // Last, because an entity binds against the parameters every node above has just registered
    // and against the material part names the rebuild resolved.
    installEntities();
    // ADR-1879: a portal's destination world, under its own prefix
    linkPortalRoot(); // ADR-1885
    {
        // under the destination file's last word ("strange-attractor-moon" -> "moon/")
        const auto attachWorld = [&](const PortalBlock& block, Composition& world) {
            std::string stem = std::filesystem::path(block.world).filename().string();
            stem = stem.substr(0, stem.find('.'));
            if (const auto dash = stem.rfind('-'); dash != std::string::npos) stem = stem.substr(dash + 1);
            world.attach(params, modulator, prefix_ + (stem.empty() ? std::string("portal") : stem) + "/");
        };
        if (portalWorld_) attachWorld(portal_, *portalWorld_);
        for (std::size_t k = 0; k < legs_.size(); ++k) { // ADR-1895: the legs not active (the active one is above)
            if (static_cast<int>(k) != activeLeg_ && legs_[k].world) attachWorld(legs_[k].portal, *legs_[k].world);
        }
    }

    registeredPaths_.clear();
    for (const params::IParameter* q : params.ordered()) {
        if (!before.contains(q->path())) {
            registeredPaths_.push_back(q->path());
        }
    }
}

// ADR-358: the authored lights' live knobs. Every light gets intensity, colour and an enable;
// an aimed one also gets the two angles and, when it casts, its angular size and shadow strength.
//
// Every default is the light's own authored value, so registering these changes no picture -- the
// parameter set gains knobs whose value is what the file already said. That is what makes this
// safe to do for every scene rather than only for the one that asked: the brief's rule is that a
// behaviour which changes under everyone is not a fix, and a knob that starts where the file left
// it changes nothing until somebody turns it.
void Composition::registerAuthoredLightParameters(params::ParameterSet& params) {
    authoredLightParams_.assign(authoredLights_.size(), AuthoredLightParams{});
    for (std::size_t i = 0; i < authoredLights_.size(); ++i) {
        const PunctualLight& l = authoredLights_[i].light;
        // Keyed on the **id**, not the display name. That is the whole of the rename fix: a route
        // or a track bound to `lights/<id>/intensity` keeps resolving after the light is renamed,
        // because nothing it names has moved. A single place keying on the name again would
        // reintroduce the orphaning silently, which is what the rename regression test is for.
        const std::string base = prefix_ + "lights/" + authoredLightId(authoredLights_[i]) + "/";
        AuthoredLightParams& p = authoredLightParams_[i];
        p.enabled = &params.add(boolDesc(base + "enabled", l.enabled));
        // The soft range tops out at three times the authored value or ten, whichever is more, so
        // a key authored at 2.45 has somewhere to go and a practical at 0.05 is not stuck at the
        // bottom of a slider calibrated for a sun.
        p.intensity = &params.add(floatDesc(base + "intensity", l.intensity, 0.0f,
                                            std::max(l.intensity * 20.0f, 200.0f), 0.0f,
                                            std::max(l.intensity * 3.0f, 10.0f)));
        p.color = &params.add(vec3Desc(base + "color", l.color, 0.0f, 8.0f, 0.0f, 1.0f));
        const bool aimed = l.type == PunctualLight::Type::Directional || l.type == PunctualLight::Type::Spot;
        if (aimed) {
            float azimuth = 0.0f;
            float elevation = 0.0f;
            lightAngles(l.direction, azimuth, elevation);
            p.azimuth = &params.add(floatDesc(base + "azimuth", azimuth, -180.0f, 180.0f, -180.0f, 180.0f));
            p.elevation = &params.add(floatDesc(base + "elevation", elevation, -89.0f, 89.0f, -89.0f, 89.0f));
        }
        p.angularSize = &params.add(floatDesc(base + "angularSize", l.softness, 0.0f, 16.0f, 0.0f, 6.0f));
        p.shadowStrength = &params.add(floatDesc(base + "shadowStrength", l.shadowStrength, 0.0f, 1.0f, 0.0f, 1.0f));

        // Position is registered for every kind including Directional. A directional light's
        // position does not shade anything -- but it is where its gizmo is, and a sun you cannot
        // pick up and put down beside the thing it lights is a sun nobody can aim.
        p.position = &params.add(vec3Desc(base + "position", l.position, -100000.0f, 100000.0f,
                                          -500.0f, 500.0f));
        p.temperature = &params.add(floatDesc(base + "temperature", l.temperature, 1500.0f, 12000.0f,
                                              1500.0f, 12000.0f));
        p.tint = &params.add(floatDesc(base + "tint", l.tint, -1.0f, 1.0f, -1.0f, 1.0f));
        p.castsShadow = &params.add(boolDesc(base + "castsShadow", l.castsShadow));
        p.contactShadow = &params.add(boolDesc(base + "contactShadow", l.contactShadow));
        p.shadowBias = &params.add(floatDesc(base + "shadowBias", l.shadowBias, 0.0f, 1.0f, 0.0f, 0.02f));
        p.volumetric = &params.add(floatDesc(base + "volumetric", l.volumetricStrength, 0.0f, 4.0f, 0.0f, 1.0f));

        // Range means nothing to a directional light -- it is the inverse-square cutoff -- so it is
        // registered only where it does something. ADR-372's lesson is the opposite failure: a
        // control that reaches the GPU and is ignored. A knob that cannot move the picture should
        // not be in the panel at all.
        const bool local = l.type != PunctualLight::Type::Directional;
        if (local) {
            p.range = &params.add(floatDesc(base + "range", l.range, 0.0f, 100000.0f, 0.0f, 200.0f));
        }
        if (l.type == PunctualLight::Type::Spot) {
            // Degrees, matching the file and every other angle a person writes here.
            // Hard max 90, not 180, and the distinction is not cosmetic: a modulation route
            // clamps to the **hard** range, and `packLight` clamps both cone angles to pi/2 before
            // it packs them. A hard range of 180 would therefore have given a route half a
            // travel that cannot move the picture -- ADR-372's defect, arriving through the range
            // rather than through the shader.
            p.innerCone = &params.add(floatDesc(base + "innerCone", glm::degrees(l.innerConeAngle),
                                                0.0f, 90.0f, 0.0f, 90.0f));
            p.outerCone = &params.add(floatDesc(base + "outerCone", glm::degrees(l.outerConeAngle),
                                                0.0f, 90.0f, 0.0f, 90.0f));
        }
        // Only the area kinds have an extent. `emitterArea` is what converts a nits-over-the-emitter
        // intensity into the candela the shader wants, so these three are not cosmetic: changing a
        // Rect's width changes how much light it throws.
        const bool area = l.type == PunctualLight::Type::Rect || l.type == PunctualLight::Type::Disk ||
                          l.type == PunctualLight::Type::Tube || l.type == PunctualLight::Type::Sphere;
        if (area) {
            p.width = &params.add(floatDesc(base + "width", l.width, 0.0f, 1000.0f, 0.0f, 10.0f));
            p.height = &params.add(floatDesc(base + "height", l.height, 0.0f, 1000.0f, 0.0f, 10.0f));
            p.radius = &params.add(floatDesc(base + "radius", l.radius, 0.0f, 1000.0f, 0.0f, 10.0f));
        }
    }
}

void Composition::unregisterAuthoredLightParameters() {
    if (params_ == nullptr) {
        authoredLightParams_.clear();
        return;
    }
    for (const AuthoredLight& a : authoredLights_) {
        const std::string base = prefix_ + "lights/" + authoredLightId(a) + "/";
        // Every leaf any kind of light can register, not only the ones this light has: a light
        // whose *type* changed from Spot to Point would otherwise leave `outerCone` behind in the
        // set for ever, which is the stale-path defect ADR-358 named.
        for (const char* leaf : {"enabled", "intensity", "color", "azimuth", "elevation",
                                 "angularSize", "shadowStrength", "position", "range", "innerCone",
                                 "outerCone", "temperature", "tint", "width", "height", "radius",
                                 "castsShadow", "contactShadow", "shadowBias", "volumetric"}) {
            params_->remove(base + leaf);
        }
    }
    authoredLightParams_.clear();
}

// ADR-360. Hand every mesh inside a wind body the SAME origin and extent, measured from the body's
// combined world bounds rather than authored, so the tree keeps its wind when it is moved or
// rescaled and so no two of its meshes can disagree about where its root is. That sharing is the
// whole reason the deformation is continuous across the five GLBs the Tree of Life is made of; see
// `meshWindOffset` in shaders/common.wgsl.
//
// Bounds come from `Scene::meshBounds`, the caching accessor, never `MeshData::bounds()`: ADR-355
// is three call sites that used the uncached one and rescanned 39.9M vertices about five times a
// frame, for a 350 ms editor frame. This runs at bake, not per frame, and still uses the cache.
// ADR-370: the world-space bounds of everything a node contains, measured from the meshes that were
// actually baked. Shared by the wind body and the canopy emitter, because both are asking the same
// question -- "where is this tree" -- and asking it twice in two ways is how the two drift apart.
//
// `Scene::meshBounds` is the caching accessor; `MeshData::bounds()` scans every vertex and ADR-355
// is what that costs. This runs at bake rather than per frame and still uses the cache.
bool Composition::subtreeWorldBounds(std::size_t node, glm::vec3& lo, glm::vec3& hi,
                                     std::vector<std::size_t>* members) const {
    if (nodes_.size() != ranges_.size()) {
        return false;
    }
    std::unordered_map<std::string, std::size_t> byName;
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        byName.emplace(nodes_[i]->name, i);
    }
    auto inside = [&](std::size_t n) {
        std::size_t cur = n;
        for (std::size_t hops = 0; cur != node && hops <= nodes_.size(); ++hops) {
            const std::string& parent = nodes_[cur]->parent;
            if (parent.empty()) {
                return false;
            }
            const auto it = byName.find(parent);
            if (it == byName.end()) {
                return false;
            }
            cur = it->second;
        }
        return cur == node;
    };
    lo = glm::vec3(std::numeric_limits<float>::max());
    hi = glm::vec3(std::numeric_limits<float>::lowest());
    for (std::size_t n = 0; n < nodes_.size(); ++n) {
        if (!inside(n)) {
            continue;
        }
        if (members != nullptr) {
            members->push_back(n);
        }
        const NodeRange& r = ranges_[n];
        for (std::size_t e = r.firstEntity; e < r.firstEntity + r.entityCount && e < scene_.entities.size(); ++e) {
            const Entity& entity = scene_.entities[e];
            if (entity.mesh == kInvalidMesh) {
                continue;
            }
            const auto& [bmin, bmax] = scene_.meshBounds(entity.mesh);
            const glm::mat4 m = entity.transform.matrix();
            for (int corner = 0; corner < 8; ++corner) {
                const glm::vec3 local((corner & 1) != 0 ? bmax.x : bmin.x, (corner & 2) != 0 ? bmax.y : bmin.y,
                                      (corner & 4) != 0 ? bmax.z : bmin.z);
                const glm::vec3 world = glm::vec3(m * glm::vec4(local, 1.0f));
                lo = glm::min(lo, world);
                hi = glm::max(hi, world);
            }
        }
    }
    return lo.x <= hi.x;
}

// ADR-370: a particle node may say which node's canopy it sheds from, and the emitter box is then
// MEASURED rather than typed. The brief asks for leaves that "originate from the Tree canopy rather
// than from a generic box emitter", and the difference that matters is not the shape of the box --
// it is that a measured box follows the tree when the tree is moved, rescaled or swapped for
// another asset, and a typed one silently stops describing it.
void Composition::applyCanopyEmitters() {
    if (nodes_.size() != ranges_.size()) {
        return;
    }
    std::unordered_map<std::string, std::size_t> byName;
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        byName.emplace(nodes_[i]->name, i);
    }
    // ADR-380: a particle system may say that its attractor IS the vortex, rather than carrying a
    // copy of the vortex's coordinates. The brief's §9 asks for the vortex's relationship to the
    // island to survive the island moving, and §11 makes particles entrained by the vortex the
    // scene's "visual storytelling mechanism" -- neither survives a hand-typed position that stops
    // describing the thing it was copied from. Same argument as the measured canopy emitter above.
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        CompositionNode& node = *nodes_[i];
        if (node.kind != NodeKind::Particles || !node.vortexAttractor) {
            continue;
        }
        // ADR-387: the vortex is an authored effect now, so this looks for the first live one
        // rather than reading a field off the environment. Still no scene knowledge: it binds to
        // whatever vortex the scene contains, and to nothing if it contains none.
        const world::Vortex* found = nullptr;
        for (const world::EffectInstance& e : effects_) {
            if (e.kind == world::EffectKind::Vortex && e.enabled && e.vortex.active()) {
                found = &e.vortex;
                break;
            }
        }
        if (found == nullptr) {
            continue;
        }
        const world::Vortex& vx = *found;
        const std::string full = sanitise(prefix_) + node.name;
        for (ParticleSystem& ps : scene_.particles) {
            if (ps.name != full && ps.name != node.name) {
                continue;
            }
            // The mouth, and a reach that covers it. The particles have to feel the pull well
            // before they arrive or they fall past it rather than spiralling in.
            ps.attractorPosition = vx.field.center;
            ps.attractorRadius = std::max(vx.field.radius * node.vortexReach, 1.0f);
            node.particleRest.attractorPosition = ps.attractorPosition;
            node.particleRest.attractorRadius = ps.attractorRadius;
        }
    }
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        CompositionNode& node = *nodes_[i];
        if (node.kind != NodeKind::Particles || node.canopySource.empty()) {
            continue;
        }
        const auto it = byName.find(node.canopySource);
        if (it == byName.end()) {
            log::warn("particle node '{}': canopySource '{}' names no node in this scene; the "
                      "authored emitter box is used instead",
                      node.name, node.canopySource);
            continue;
        }
        glm::vec3 lo{0.0f};
        glm::vec3 hi{0.0f};
        if (!subtreeWorldBounds(it->second, lo, hi, nullptr)) {
            continue;
        }
        // The canopy is the upper part of the crown, not the whole tree: shedding from the trunk
        // would drop leaves out of the bark. `canopyFrom` is the fraction of the height the crown
        // starts at.
        const float from = std::clamp(node.canopyFrom, 0.0f, 0.95f);
        const float base = lo.y + (hi.y - lo.y) * from;
        const glm::vec3 centre(0.5f * (lo.x + hi.x), 0.5f * (base + hi.y), 0.5f * (lo.z + hi.z));
        const glm::vec3 half(0.5f * (hi.x - lo.x), 0.5f * (hi.y - base), 0.5f * (hi.z - lo.z));
        for (std::size_t p = 0; p < scene_.particles.size(); ++p) {
            if (scene_.particles[p].name != sanitise(prefix_) + node.name &&
                scene_.particles[p].name != node.name) {
                continue;
            }
            scene_.particles[p].position = centre;
            scene_.particles[p].extent = glm::max(half, glm::vec3(0.01f));
            if (node.particleRest.name == scene_.particles[p].name || true) {
                node.particleRest.position = centre;
                node.particleRest.extent = scene_.particles[p].extent;
            }
        }
    }
}

void Composition::applyWindBodies() {
    if (nodes_.size() != ranges_.size()) {
        return; // mid-rebuild; the next bake will do it
    }
    // Which node each node's parent is, by name, so a descendant walk is a loop rather than a tree.
    std::unordered_map<std::string, std::size_t> byName;
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        byName.emplace(nodes_[i]->name, i);
    }
    auto insideBody = [&](std::size_t node, std::size_t body) {
        for (std::size_t hops = 0; node != body && hops <= nodes_.size(); ++hops) {
            const std::string& parent = nodes_[node]->parent;
            if (parent.empty()) {
                return false;
            }
            const auto it = byName.find(parent);
            if (it == byName.end()) {
                return false;
            }
            node = it->second;
        }
        return node == body;
    };

    for (std::size_t body = 0; body < nodes_.size(); ++body) {
        const CompositionNode& owner = *nodes_[body];
        if (!owner.windAuthored) {
            continue;
        }
        (void)0;
        auto pick = [](const params::Parameter<float>* p, float fallback) {
            return p != nullptr ? p->value() : fallback;
        };
        Entity::WindBody w;
        w.strength = pick(owner.windStrengthParam, owner.wind.strength);
        w.trunk = pick(owner.windTrunkParam, owner.wind.trunk);
        w.branch = pick(owner.windBranchParam, owner.wind.branch);
        w.foliage = pick(owner.windFoliageParam, owner.wind.foliage);
        w.flutter = pick(owner.windFlutterParam, owner.wind.flutter);
        w.lag = pick(owner.windLagParam, owner.wind.lag);

        // First pass: the body's world bounds, over every mesh it contains.
        glm::vec3 lo(std::numeric_limits<float>::max());
        glm::vec3 hi(std::numeric_limits<float>::lowest());
        std::vector<std::size_t> members;
        for (std::size_t n = 0; n < nodes_.size(); ++n) {
            if (!insideBody(n, body)) {
                continue;
            }
            members.push_back(n);
            const NodeRange& r = ranges_[n];
            for (std::size_t e = r.firstEntity; e < r.firstEntity + r.entityCount && e < scene_.entities.size();
                 ++e) {
                const Entity& entity = scene_.entities[e];
                if (entity.mesh == kInvalidMesh) {
                    continue;
                }
                const auto& [bmin, bmax] = scene_.meshBounds(entity.mesh);
                const glm::mat4 m = entity.transform.matrix();
                for (int corner = 0; corner < 8; ++corner) {
                    const glm::vec3 local((corner & 1) != 0 ? bmax.x : bmin.x, (corner & 2) != 0 ? bmax.y : bmin.y,
                                          (corner & 4) != 0 ? bmax.z : bmin.z);
                    const glm::vec3 world = glm::vec3(m * glm::vec4(local, 1.0f));
                    lo = glm::min(lo, world);
                    hi = glm::max(hi, world);
                }
            }
        }
        if (lo.x > hi.x) {
            continue; // the body contains no geometry; nothing to stamp
        }
        // The root is the centre of the footprint at the bottom of the body: where a trunk meets
        // the ground, which is the one point the deformation must hold still.
        w.origin = glm::vec3(0.5f * (lo.x + hi.x), lo.y, 0.5f * (lo.z + hi.z));
        w.height = std::max(hi.y - lo.y, 1e-3f);
        w.radius = std::max(std::max(0.5f * (hi.x - lo.x), 0.5f * (hi.z - lo.z)), 1e-3f);

        // ADR-376: the energy rides the same span as the wind, so it is stamped in the same walk.
        Entity::TreeEnergy te;
        {
            auto pk = [](const params::Parameter<float>* p, float fb) { return p != nullptr ? p->value() : fb; };
            const TreeEnergySettings& es = owner.energy;
            te.intensity = pk(owner.energyIntensityParam, es.intensity);
            te.pulseSpeed = pk(owner.energyPulseSpeedParam, es.pulseSpeed);
            te.pulseWidth = pk(owner.energyPulseWidthParam, es.pulseWidth);
            te.propagation = pk(owner.energyPropagationParam, es.propagation);
            te.root = pk(owner.energyRootParam, es.root);
            te.trunk = pk(owner.energyTrunkParam, es.trunk);
            te.branch = pk(owner.energyBranchParam, es.branch);
            te.canopy = pk(owner.energyCanopyParam, es.canopy);
            te.noiseAmount = pk(owner.energyNoiseParam, es.noiseAmount);
            te.noiseScale = es.noiseScale;
            te.noiseSpeed = es.noiseSpeed;
            te.bloom = pk(owner.energyBloomParam, es.bloom);
            te.shimmer = pk(owner.shimmerParam, es.shimmer);
            te.shimmerSpeed = pk(owner.shimmerSpeedParam, es.shimmerSpeed);
            te.shimmerScale = pk(owner.shimmerScaleParam, es.shimmerScale);
            te.shimmerVariation = es.shimmerVariation;
            te.colorNear = owner.energyColorNearParam != nullptr ? owner.energyColorNearParam->value() : es.colorNear;
            te.colorFar = owner.energyColorFarParam != nullptr ? owner.energyColorFarParam->value() : es.colorFar;
        }
        WindBodySpan span;
        span.node = body;
        for (std::size_t n : members) {
            const NodeRange& r = ranges_[n];
            const std::size_t last = std::min(r.firstEntity + r.entityCount, scene_.entities.size());
            if (last <= r.firstEntity) {
                continue;
            }
            span.entities.emplace_back(r.firstEntity, last - r.firstEntity);
            for (std::size_t e = r.firstEntity; e < last; ++e) {
                scene_.entities[e].wind = w;
                scene_.entities[e].energy = te;
            }
        }
        windBodies_.push_back(std::move(span));
    }
}

// The cheap half, run every frame: the amounts, not the bounds.
void Composition::refreshWindBodyAmounts() {
    for (const WindBodySpan& span : windBodies_) {
        if (span.node >= nodes_.size()) {
            continue;
        }
        const CompositionNode& owner = *nodes_[span.node];
        auto pick = [](const params::Parameter<float>* p, float fallback) {
            return p != nullptr ? p->value() : fallback;
        };
        const float strength = pick(owner.windStrengthParam, owner.wind.strength);
        const float trunk = pick(owner.windTrunkParam, owner.wind.trunk);
        const float branch = pick(owner.windBranchParam, owner.wind.branch);
        const float foliage = pick(owner.windFoliageParam, owner.wind.foliage);
        const float flutter = pick(owner.windFlutterParam, owner.wind.flutter);
        const float lag = pick(owner.windLagParam, owner.wind.lag);
        auto pk = [](const params::Parameter<float>* p, float fb) { return p != nullptr ? p->value() : fb; };
        const float eIntensity = pk(owner.energyIntensityParam, owner.energy.intensity);
        const float eShimmer = pk(owner.shimmerParam, owner.energy.shimmer);
        const float ePulseSpeed = pk(owner.energyPulseSpeedParam, owner.energy.pulseSpeed);
        const float ePropagation = pk(owner.energyPropagationParam, owner.energy.propagation);
        const float eBloom = pk(owner.energyBloomParam, owner.energy.bloom);
        for (const auto& [first, count] : span.entities) {
            for (std::size_t e = first; e < first + count && e < scene_.entities.size(); ++e) {
                Entity::WindBody& w = scene_.entities[e].wind;
                w.strength = strength;
                w.trunk = trunk;
                w.branch = branch;
                w.foliage = foliage;
                w.flutter = flutter;
                w.lag = lag;
                Entity::TreeEnergy& te2 = scene_.entities[e].energy;
                te2.intensity = eIntensity;
                te2.shimmer = eShimmer;
                te2.pulseSpeed = ePulseSpeed;
                te2.propagation = ePropagation;
                te2.bloom = eBloom;
            }
        }
    }
}

// A swaying model (CompositionNode::motion): one bend frame for everything the node holds, measured from its combined
// world bounds -- the root at the bottom centre, the height top to bottom -- and stamped on every mesh, so the
// displacement is one function of world position over the whole model. The amounts are refreshed per frame.
void Composition::applySwayBodies() {
    if (nodes_.size() != ranges_.size()) {
        return; // mid-rebuild; the next bake will do it
    }
    for (std::size_t body = 0; body < nodes_.size(); ++body) {
        const CompositionNode& owner = *nodes_[body];
        if (!owner.motionAuthored) {
            continue;
        }
        glm::vec3 lo;
        glm::vec3 hi;
        std::vector<std::size_t> members;
        if (!subtreeWorldBounds(body, lo, hi, &members)) {
            continue; // nothing drawn inside it
        }
        Entity::Sway sway;
        sway.active = true;
        sway.root = glm::vec3(0.5f * (lo.x + hi.x), lo.y, 0.5f * (lo.z + hi.z));
        sway.height = std::max(hi.y - lo.y, 1e-3f);
        // One tree's randoms, from its name: a forest of identical models still leans by different amounts.
        const auto seed = static_cast<std::uint32_t>(std::hash<std::string>{}(owner.name));
        sway.random = glm::vec4(noise::hashIndex(seed, 0, 901), noise::hashIndex(seed, 1, 901),
                                noise::hashIndex(seed, 2, 901), noise::hashIndex(seed, 3, 901));
        sway.motion = owner.motion;
        WindBodySpan span;
        span.node = body;
        for (std::size_t n : members) {
            const NodeRange& r = ranges_[n];
            const std::size_t last = std::min(r.firstEntity + r.entityCount, scene_.entities.size());
            if (last <= r.firstEntity) {
                continue;
            }
            span.entities.emplace_back(r.firstEntity, last - r.firstEntity);
            for (std::size_t e = r.firstEntity; e < last; ++e) {
                scene_.entities[e].sway = sway;
            }
        }
        swayBodies_.push_back(std::move(span));
    }
    refreshSwayAmounts();
}

void Composition::refreshSwayAmounts() {
    const std::span<const ScatterSwayControl> controls = scatterSwayControls();
    for (const WindBodySpan& span : swayBodies_) {
        if (span.node >= nodes_.size()) {
            continue;
        }
        const CompositionNode& owner = *nodes_[span.node];
        wind::VegetationMotion motion = owner.motion;
        for (std::size_t c = 0; c < controls.size() && c < owner.swayParams.size(); ++c) {
            if (owner.swayParams[c] != nullptr) {
                motion.*controls[c].member = owner.swayParams[c]->value();
            }
        }
        for (const auto& [first, count] : span.entities) {
            for (std::size_t e = first; e < first + count && e < scene_.entities.size(); ++e) {
                scene_.entities[e].sway.motion = motion;
            }
        }
    }
}

// The hero trees: a TreeRig over each `limbs` node's own skeleton, built once per bake. The node's rig stops playing
// clips (`enabled` false, so updateRigs leaves it alone) and driveLimbTrees writes its palette instead.
void Composition::applyLimbTrees() {
    if (nodes_.size() != ranges_.size()) {
        return;
    }
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const CompositionNode& node = *nodes_[i];
        if (!node.limbsAuthored) {
            continue;
        }
        const NodeRange& r = ranges_[i];
        std::size_t rig = kInvalidRig;
        glm::mat4 modelToWorld(1.0f);
        for (std::size_t e = r.firstEntity; e < r.firstEntity + r.entityCount && e < scene_.entities.size(); ++e) {
            // ADR-3159: the file's plain node animation is a rig too, but its joints are parts that move rigidly, not
            // limbs: the tree's springs would take over its clips and bend nothing sensible.
            if (scene_.entities[e].rig != kInvalidRig && scene_.entities[e].rig < scene_.rigs.size() &&
                !scene_.rigs[scene_.entities[e].rig].nodeAnimation) {
                rig = scene_.entities[e].rig;
                modelToWorld = scene_.entities[e].transform.matrix();
                break;
            }
        }
        if (rig == kInvalidRig) {
            log::warn("node '{}': limbs: the model has no skinned mesh, so nothing moves (export it with its armature "
                      "and skinning; parts moved by node animation are not limbs)",
                      node.name);
            continue;
        }
        const auto seed = static_cast<std::uint32_t>(std::hash<std::string>{}(node.name));
        auto built = buildImportedTreeRig(scene_.rigs[rig].skeleton, seed);
        if (!built) {
            log::warn("node '{}': limbs: {}", node.name, built.error().message);
            continue;
        }
        LimbTree tree;
        tree.node = i;
        tree.rig = rig;
        tree.treeRig = std::move(*built);
        // The root is the lowest joint of the trunk's first joint's chain: where the field is sampled for the tree.
        const glm::vec3 rootModel = tree.treeRig.restWorld.empty() ? glm::vec3(0.0f) : tree.treeRig.restWorld.front();
        tree.root = glm::vec3(modelToWorld * glm::vec4(rootModel, 1.0f));
        glm::mat3 rot(modelToWorld);
        for (int c = 0; c < 3; ++c) {
            const float len = glm::length(rot[c]);
            rot[c] = len > 1e-6f ? rot[c] / len : glm::vec3(c == 0, c == 1, c == 2);
        }
        tree.worldToModel = glm::inverse(glm::normalize(glm::quat_cast(rot)));
        std::size_t trunk = 0, primary = 0, secondary = 0;
        for (const BranchTier t : tree.treeRig.jointTier) {
            (t == BranchTier::Trunk ? trunk : (t == BranchTier::Primary ? primary : secondary)) += 1;
        }
        log::info("node '{}': limbs: {} joints ({} trunk, {} limb, {} branch) driven by the wind", node.name,
                  tree.treeRig.size(), trunk, primary, secondary);
        scene_.rigs[rig].enabled = false;
        limbTrees_.push_back(std::move(tree));
    }
}

void Composition::poseLimbTree(LimbTree& tree, double t, float strength, float maxBendRadians,
                               std::vector<glm::mat4>& palette) {
    SkinnedRig& rig = scene_.rigs[tree.rig];
    const wind::WindParams& air = scene_.environment.wind;
    if (air.active() && strength > 0.0f && maxBendRadians > 0.0f) {
        const wind::WindUniforms packed = wind::packWind(air);
        const auto inputsAt = [&](double at) {
            const wind::WindSample w = wind::sampleWind(packed, tree.root, static_cast<float>(at));
            TreeMotionInputs in;
            in.windDirection = tree.worldToModel * glm::vec3(w.direction.x, 0.0f, w.direction.y);
            // Scaled so that at unit strength a fresh breeze (field strength ~1) asks a limb joint for about half its
            // bend limit and a gust for the rest: the springs then swing through their range rather than sit pinned at
            // the limit, and the trunk leans a few degrees, not the generated tree's stylised ten.
            constexpr float kDrive = 0.15f;
            in.windSpeed = strength * kDrive * w.strength;
            in.gust = strength * kDrive * w.strength * w.gust;
            in.flutter = strength * kDrive * std::min(w.strength, 1.5f);
            in.impulse = 0.0f;
            return in;
        };
        tree.animator.replay(tree.treeRig, inputsAt, t, kReplayWindowSeconds, kReplayStepSeconds, maxBendRadians);
    } else {
        tree.animator.reset(tree.treeRig);
    }
    tree.animator.pose(tree.treeRig, rig.pose);
    std::vector<glm::mat4> scratch;
    skinningPalette(tree.treeRig.skeleton, rig.pose, scratch, palette);
}

// Every frame, after updateRigs: each hero tree's palette at this frame's time and at the previous frame's (for the
// velocity target), both pure functions of time -- so the frame a seek lands on is the frame a play reaches.
void Composition::driveLimbTrees(const FrameTime& time) {
    for (LimbTree& tree : limbTrees_) {
        if (tree.rig >= scene_.rigs.size() || tree.node >= nodes_.size()) {
            continue;
        }
        const CompositionNode& owner = *nodes_[tree.node];
        const float strength = owner.limbStrengthParam != nullptr ? owner.limbStrengthParam->value() : owner.limbs.strength;
        const float maxBend = glm::radians(owner.limbMaxBendParam != nullptr ? owner.limbMaxBendParam->value()
                                                                             : owner.limbs.maxBend);
        SkinnedRig& rig = scene_.rigs[tree.rig];
        rig.enabled = false;
        const double now = time.renderTime;
        const double before = now - std::max(time.deltaTime, 0.0);
        std::vector<glm::mat4> previous;
        if (time.deltaTime <= 0.0) {
            previous.clear(); // filled with the current palette below
        } else if (tree.lastTime == before && !tree.lastPalette.empty()) {
            previous = tree.lastPalette;
        } else {
            poseLimbTree(tree, before, strength, maxBend, previous);
        }
        std::vector<glm::mat4> current;
        poseLimbTree(tree, now, strength, maxBend, current);
        rig.previousPalette = previous.empty() ? current : std::move(previous);
        rig.palette = current;
        rig.paletteTime = now;
        ++rig.paletteVersion;
        tree.lastTime = now;
        tree.lastPalette = std::move(current);
    }
}

// ADR-375: give a node a wind body, or take it away, from the application.
//
// Until now `windAuthored` could only be set by hand-editing the scene file, so the wind was
// tunable from the UI and not CREATABLE from it -- which is the same defect ADR-360 was written
// about, one step earlier in the workflow. The parameters are structural, so this re-registers
// them and the caller has to rebind the modulator afterwards (`Engine::rebind`), exactly as the
// world-effect panel does for its own structural edits.
Result<void> Composition::setNodeDeformers(const std::string& name, std::vector<Deformer> stack) {
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const auto& n) { return n->name == name; });
    if (it == nodes_.end()) {
        return fail("no node named '{}'", name);
    }
    CompositionNode& node = **it;
    if (node.kind != NodeKind::Procedural) {
        return fail("node '{}' is a {} and only a procedural object has a deformer stack", name,
                    nodeKindName(node.kind));
    }
    if (stack.size() > static_cast<std::size_t>(kMaxDeformers)) {
        return fail("procedural '{}': at most {} deformers (got {})", name, kMaxDeformers, stack.size());
    }
    // Validated through the object's own `validate()` rather than by re-stating its rules here,
    // which is the second list that goes stale. A stack the file format would refuse must not be
    // reachable through a panel either -- ADR-387's parameter path is three things at once, and a
    // structural edit is the fourth.
    {
        ProceduralGeometry probe = node.proceduralRest;
        probe.deformers = stack;
        if (auto v = probe.validate(); !v) {
            return v;
        }
    }

    unregisterNodeParameters(node);
    node.procedural.deformers = stack;
    node.proceduralRest.deformers = std::move(stack);
    registerNodeParameters(node);
    dirty_ = true;
    return {};
}

bool Composition::setNodeWindBody(const std::string& name, bool present) {
    const auto it = std::find_if(nodes_.begin(), nodes_.end(),
                                 [&](const auto& n) { return n->name == name; });
    if (it == nodes_.end() || (*it)->windAuthored == present) {
        return false;
    }
    CompositionNode& node = **it;
    unregisterNodeParameters(node);
    node.windAuthored = present;
    if (present && node.wind.strength <= 0.0f) {
        // A body at strength 0 is the thing ADR-360 shipped by mistake and the owner reported as
        // "it looks unchanged". Somebody who presses "add wind" means it to do something.
        node.wind.strength = 1.0f;
    }
    registerNodeParameters(node);
    return true;
}

void Composition::registerNodeParameters(CompositionNode& node) {
    if (params_ == nullptr) {
        return;
    }
    const std::string base = prefix_ + "nodes/" + node.name + "/";
    const float reach = 10.0f * std::max(radius_, 0.1f);
    node.positionParam =
        &params_->add(vec3Desc(base + "position", node.transform.position, -1e4f, 1e4f, -reach, reach));
    node.rotationParam = &params_->add(
        vec3Desc(base + "rotation", eulerDegrees(node.transform.rotation), -360.0f, 360.0f, -360.0f, 360.0f));
    node.scaleParam =
        &params_->add(vec3Desc(base + "scale", node.transform.scale, 0.001f, 100.0f, 0.01f, 5.0f));
    node.visibleParam = &params_->add(boolDesc(base + "visible", node.visible));
    if (node.tint) { // ADR-1044
        params::ParamDesc<glm::vec3> d = vec3Desc(base + "tint", *node.tint, 0.0f, 8.0f, 0.0f, 1.0f);
        d.isColor = true;
        node.tintParam = &params_->add(std::move(d));
    }
    if (node.journeyAnchor) { // ADR-1042
        node.journeyDistanceParam =
            &params_->add(floatDesc(base + "journey/distance", *node.journeyAnchor, -1e6f, 1e6f, 0.0f, 500.0f));
    }
    {
        // ADR-903: the node's glow, after any material program, on everything it draws.
        params::ParamDesc<float> d = floatDesc(base + "emissiveBoost", node.emissiveBoost, 0.0f, 50.0f, 0.0f, 8.0f);
        d.label = "glow boost";
        node.emissiveParam = &params_->add(std::move(d));
    }
    node.roughnessParam =
        &params_->add(floatDesc(base + "roughnessScale", node.roughnessScale, 0.0f, 2.0f, 0.0f, 2.0f));
    // Morph targets the node sets by name: one parameter each, so a route can move a shape.
    node.morphParams.clear();
    for (const auto& [target, weight] : node.morph) {
        params::ParamDesc<float> d = floatDesc(base + "morph/" + target, weight, -10.0f, 10.0f, 0.0f, 1.0f);
        d.label = target;
        node.morphParams.push_back(&params_->add(std::move(d)));
    }
    // ADR-385: the whole-node fade. Hard range [0,1] so nothing can ramp it past opaque.
    node.opacityParam =
        &params_->add(floatDesc(base + "opacity", node.opacityScale, 0.0f, 1.0f, 0.0f, 1.0f));
    // The lights the node's asset brought with it. A scale and a tint rather than absolute values,
    // because the asset's own numbers are the authored starting point and a scene should not have to
    // restate them to dim one lamp.
    node.lightIntensityParam =
        &params_->add(floatDesc(base + "lightIntensity", 1.0f, 0.0f, 20.0f, 0.0f, 4.0f));
    node.lightColorParam = &params_->add(vec3Desc(base + "lightColor", glm::vec3(1.0f), 0.0f, 4.0f, 0.0f, 1.0f));
    // ADR-360: the wind body, when this node declares one. Registered only on a node that does, so
    // a scene full of rocks does not grow six inert sliders each. Strength 0 is a genuine no-op and
    // is the default, so a node that declares `"wind": {}` still moves nothing until it is turned
    // up -- which is the point: "off" has to be somewhere a user can leave it.
    // ADR-376: the tree's emissive life. Registered when the node declares either the wind body or
    // the energy, because the two are authored together on the same group and somebody who has
    // given a tree wind is the person who will next want it to glow.
    if (node.energyAuthored || node.windAuthored) {
        const std::string e = base + "energy/";
        node.energyIntensityParam = &params_->add(floatDesc(e + "intensity", node.energy.intensity, 0.0f, 20.0f, 0.0f, 4.0f));
        node.energyPulseSpeedParam = &params_->add(floatDesc(e + "pulseSpeed", node.energy.pulseSpeed, 0.0f, 8.0f, 0.0f, 1.0f));
        node.energyPulseWidthParam = &params_->add(floatDesc(e + "pulseWidth", node.energy.pulseWidth, 0.01f, 1.0f, 0.02f, 0.8f));
        node.energyPropagationParam = &params_->add(floatDesc(e + "propagation", node.energy.propagation, -4.0f, 4.0f, 0.0f, 1.0f));
        node.energyRootParam = &params_->add(floatDesc(e + "root", node.energy.root, 0.0f, 4.0f, 0.0f, 2.0f));
        node.energyTrunkParam = &params_->add(floatDesc(e + "trunk", node.energy.trunk, 0.0f, 4.0f, 0.0f, 2.0f));
        node.energyBranchParam = &params_->add(floatDesc(e + "branch", node.energy.branch, 0.0f, 4.0f, 0.0f, 2.0f));
        node.energyCanopyParam = &params_->add(floatDesc(e + "canopy", node.energy.canopy, 0.0f, 4.0f, 0.0f, 2.0f));
        node.energyNoiseParam = &params_->add(floatDesc(e + "noise", node.energy.noiseAmount, 0.0f, 1.0f, 0.0f, 1.0f));
        node.energyBloomParam = &params_->add(floatDesc(e + "bloom", node.energy.bloom, 0.0f, 4.0f, 0.0f, 2.0f));
        node.shimmerParam = &params_->add(floatDesc(e + "shimmer", node.energy.shimmer, 0.0f, 4.0f, 0.0f, 1.0f));
        node.shimmerSpeedParam = &params_->add(floatDesc(e + "shimmerSpeed", node.energy.shimmerSpeed, 0.0f, 2.0f, 0.0f, 0.5f));
        node.shimmerScaleParam = &params_->add(floatDesc(e + "shimmerScale", node.energy.shimmerScale, 0.001f, 1.0f, 0.005f, 0.2f));
        node.energyColorNearParam = &params_->add(vec3Desc(e + "colorNear", node.energy.colorNear, 0.0f, 8.0f, 0.0f, 2.0f));
        node.energyColorFarParam = &params_->add(vec3Desc(e + "colorFar", node.energy.colorFar, 0.0f, 8.0f, 0.0f, 2.0f));
    }
    if (node.windAuthored) {
        const std::string w = base + "wind/";
        node.windStrengthParam = &params_->add(floatDesc(w + "strength", node.wind.strength, 0.0f, 8.0f, 0.0f, 2.0f));
        node.windTrunkParam = &params_->add(floatDesc(w + "trunk", node.wind.trunk, 0.0f, 4.0f, 0.0f, 1.0f));
        node.windBranchParam = &params_->add(floatDesc(w + "branch", node.wind.branch, 0.0f, 4.0f, 0.0f, 2.0f));
        node.windFoliageParam = &params_->add(floatDesc(w + "foliage", node.wind.foliage, 0.0f, 4.0f, 0.0f, 2.0f));
        node.windFlutterParam = &params_->add(floatDesc(w + "flutter", node.wind.flutter, 0.0f, 4.0f, 0.0f, 2.0f));
        node.windLagParam = &params_->add(floatDesc(w + "lag", node.wind.lag, 0.0f, 4.0f, 0.0f, 1.5f));
    }
    node.swayParams = {};
    if (node.motionAuthored) {
        // The scatter layer's nine sway controls, the same leaves and ranges, so a model and a scatter of it
        // are tuned with one vocabulary.
        const std::string w = base + "sway/";
        const std::span<const ScatterSwayControl> sway = scatterSwayControls();
        for (std::size_t c = 0; c < sway.size(); ++c) {
            const ScatterSwayControl& control = sway[c];
            params::ParamDesc<float> d =
                floatDesc(w + control.leaf, std::clamp(node.motion.*control.member, control.hardMin, control.hardMax),
                          control.hardMin, control.hardMax, control.softMin, control.softMax);
            d.label = control.label;
            d.flags.modulatable = control.routable;
            node.swayParams[c] = &params_->add(std::move(d));
        }
    }
    node.limbStrengthParam = nullptr;
    node.limbMaxBendParam = nullptr;
    if (node.limbsAuthored) {
        params::ParamDesc<float> strength =
            floatDesc(base + "limbs/strength", node.limbs.strength, 0.0f, 8.0f, 0.0f, 2.0f);
        strength.label = "limbs catch the wind (0 = still)";
        node.limbStrengthParam = &params_->add(std::move(strength));
        params::ParamDesc<float> bend = floatDesc(base + "limbs/maxBend", node.limbs.maxBend, 0.0f, 30.0f, 0.0f, 10.0f);
        bend.label = "a joint bends at most (degrees)";
        node.limbMaxBendParam = &params_->add(std::move(bend));
    }
    if (node.kind == NodeKind::Particles) {
        // registerParticleParameters has no prefix: fold it into the system name instead
        // ("particles/nodes_a_sparks/..." for node "sparks" inside node "a").
        node.particleRest.name = sanitise(prefix_) + node.name;
        node.particleParams = registerParticleParameters(*params_, node.particleRest);
    }
    if (node.kind == NodeKind::Procedural) {
        node.proceduralParams =
            registerProceduralParameters(*params_, node.proceduralRest, "procedural/" + sanitise(prefix_) + node.name + "/");
        node.materialPartParams.clear();
        if (!node.proceduralSubRest.empty()) {
            for (std::size_t part = 0; part <= node.proceduralSubRest.size(); ++part) {
                const std::string partBase = "procedural/" + sanitise(prefix_) + node.name +
                                             "/parts/" + std::to_string(part) + "/";
                MaterialPartParameters controls;
                controls.tint = &params_->add(vec3Desc(partBase + "tint", glm::vec3(1.0f), 0.0f, 4.0f, 0.0f, 1.0f));
                controls.emissiveGain = &params_->add(floatDesc(partBase + "emissiveGain", 1.0f, 0.0f, 50.0f, 0.0f, 2.0f));
                controls.roughnessScale = &params_->add(floatDesc(partBase + "roughnessScale", 1.0f, 0.0f, 4.0f, 0.0f, 2.0f));
                controls.opacityScale = &params_->add(floatDesc(partBase + "opacityScale", 1.0f, 0.0f, 1.0f, 0.0f, 1.0f));
                params::ParamDesc<glm::vec3> emissive =
                    vec3Desc(partBase + "emissiveColor", glm::vec3(0.0f), 0.0f, 64.0f, 0.0f, 4.0f);
                emissive.isColor = true;
                controls.emissiveColor = &params_->add(std::move(emissive));
                node.materialPartParams.push_back(controls);
            }
        }
    }
    if (node.kind == NodeKind::Field) {
        node.fieldParams = registerFieldParameters(*params_, node.fieldRest, "field/" + sanitise(prefix_) + node.name + "/");
    }
    if (node.kind == NodeKind::Spline) {
        node.splineParams =
            registerSplineParameters(*params_, node.splineRest, "spline/" + sanitise(prefix_) + node.name + "/");
    }
    if (node.kind == NodeKind::Sdf) {
        node.sdfParams = registerSdfParameters(*params_, node.sdfRest, "sdf/" + sanitise(prefix_) + node.name + "/");
    }
    if (node.kind == NodeKind::Terrain) {
        // ADR-905: every scatter layer's emission lane, by the layer's name. The gain and hue act
        // after the material program on every part of the layer, so they reach the mushrooms that
        // `glowmereTissue` lights as surely as a plain emissive layer; the field amount is the
        // depth of the layer's `emissiveField`. Stable names -- a layer added in front of "fungi"
        // does not move what `scatter/fungi/emissionGain` means.
        // Labelled for what a viewer sees rather than what the lane is called: the panel shows
        // "<terrain> / scatter / fungi" as the heading, then "glow", "hue shift" and "light wave".
        node.scatterParams.clear();
        const auto labelled = [](params::ParamDesc<float> d, const char* label) {
            d.label = label;
            return d;
        };
        for (const world::ScatterLayer& layer : node.ecology.layers) {
            const std::string s = base + "scatter/" + layer.name + "/";
            CompositionNode::ScatterLayerParameters p;
            p.emissionGain = &params_->add(
                labelled(floatDesc(s + "emissionGain", layer.emissionGain, 0.0f, 50.0f, 0.0f, 4.0f), "glow"));
            // Turns of hue. The soft range is half a turn each way; the hard range lets a key spin it.
            p.hueOffset = &params_->add(
                labelled(floatDesc(s + "hueOffset", layer.hueOffset, -4.0f, 4.0f, -0.5f, 0.5f), "hue shift"));
            // The depth of the layer's `emissiveField`: how strongly a travelling ring (or any field)
            // lights the layer as it passes.
            p.emissiveFieldAmount = &params_->add(labelled(
                floatDesc(s + "emissiveFieldAmount", layer.emissiveFieldAmount, 0.0f, 100.0f, 0.0f, 8.0f),
                "light wave"));
            // ADR-938: how the layer sways -- every member of its wind response, on every layer, so a
            // plant that barely moves (GV3's fan plants, 0.9 cm in a gust at the source's stiffness)
            // can be loosened where an artist sees it rather than in the scene file. Per frame:
            // `motion` is not in the layer's structural hash, so a change replants nothing.
            const std::string w = s + "sway/";
            const std::span<const ScatterSwayControl> sway = scatterSwayControls();
            for (std::size_t c = 0; c < sway.size(); ++c) {
                const ScatterSwayControl& control = sway[c];
                params::ParamDesc<float> d =
                    labelled(floatDesc(w + control.leaf,
                                       std::clamp(layer.motion.*control.member, control.hardMin, control.hardMax),
                                       control.hardMin, control.hardMax, control.softMin, control.softMax),
                             control.label);
                d.flags.modulatable = control.routable;
                p.sway[c] = &params_->add(std::move(d));
            }
            node.scatterParams.push_back(p);
        }
    }
    if (node.kind == NodeKind::Terrain) {
        // Four knobs, all of them for looking at the thing rather than art-directing it: turn LOD
        // off to see whether a shading artefact is a level boundary, turn culling off to see what
        // culling was removing, and pull the two distances to find where the budget goes.
        node.terrainLodParam = &params_->add(boolDesc(base + "terrainLod", true));
        node.terrainCullParam = &params_->add(boolDesc(base + "terrainCull", true));
        node.terrainLodDistanceParam = &params_->add(
            floatDesc(base + "terrainLodDistance", node.terrain.lodDistance, 4.0f, 4000.0f, 20.0f, 400.0f));
        node.terrainViewDistanceParam = &params_->add(
            floatDesc(base + "terrainViewDistance", node.terrain.viewDistance, 8.0f, 20000.0f, 50.0f, 2000.0f));
        // ADR-099 §15: the water's modulation surface. Ordinary parameters, so `routes` in a
        // project reaches them through the ProcessorChain every other reactive property uses --
        // attack, decay, curve, threshold, depth -- rather than through a second mapping layer, and
        // so the editor gets sliders for them for nothing. Tasteful is the artist's business: what
        // this decides is only that these six things are the ones worth moving.
        const world::WaterSettings& w = node.terrain.water;
        node.waterGlowParam = &params_->add(floatDesc(base + "water/glow", w.glow, 0.0f, 100.0f, 0.0f, 4.0f));
        node.waterSparkleParam =
            &params_->add(floatDesc(base + "water/sparkle", w.sparkle, 0.0f, 100.0f, 0.0f, 4.0f));
        node.waterRippleParam =
            &params_->add(floatDesc(base + "water/ripple", w.ripple, 0.0f, 20.0f, 0.0f, 3.0f));
        node.waterFlowSpeedParam =
            &params_->add(floatDesc(base + "water/flowSpeed", w.rippleSpeed, 0.0f, 100.0f, 0.0f, 4.0f));
        node.waterSwellParam = &params_->add(floatDesc(base + "water/swell", w.swell, 0.0f, 100.0f, 0.0f, 1.5f));
        node.waterFoamParam = &params_->add(floatDesc(base + "water/foam", w.foam, 0.0f, 10.0f, 0.0f, 2.0f));
        // ADR-985: the whitewater a steep reach carries (flat water has none whatever it is).
        node.waterCascadeParam =
            &params_->add(floatDesc(base + "water/cascade", w.cascade, 0.0f, 10.0f, 0.0f, 2.0f));
        node.waterGlowColorParam =
            &params_->add(vec3Desc(base + "water/glowColor", w.glowColor, 0.0f, 20.0f, 0.0f, 1.0f));
        // ADR-350: the nine the water-world spec names, which were all unreachable. `clarity` and
        // `absorption` are the same idea from two ends -- metres of water the bed stays visible
        // through -- so this exposes clarity and lets the spec's "Absorption" be its reciprocal
        // rather than shipping two controls that fight.
        node.waterClarityParam =
            &params_->add(floatDesc(base + "water/clarity", w.clarity, 0.01f, 200.0f, 0.2f, 20.0f));
        node.waterMaxOpacityParam =
            &params_->add(floatDesc(base + "water/maxOpacity", w.maxOpacity, 0.0f, 1.0f, 0.5f, 1.0f));
        node.waterFresnelParam =
            &params_->add(floatDesc(base + "water/fresnel", w.fresnel, 0.0f, 1.0f, 0.0f, 0.5f));
        node.waterReflectionParam =
            &params_->add(floatDesc(base + "water/reflection", w.reflection, 0.0f, 32.0f, 0.0f, 8.0f));
        node.waterRoughnessParam =
            &params_->add(floatDesc(base + "water/roughness", w.roughness, 0.0f, 1.0f, 0.0f, 0.4f));
        node.waterRefractionParam =
            &params_->add(floatDesc(base + "water/refraction", w.refraction, 0.0f, 4.0f, 0.0f, 1.0f));
        node.waterRippleScaleParam =
            &params_->add(floatDesc(base + "water/rippleScale", w.rippleScale, 0.001f, 4.0f, 0.005f, 1.0f));
        node.waterShallowDepthParam =
            &params_->add(floatDesc(base + "water/shallowDepth", w.shallow, 0.01f, 200.0f, 0.2f, 20.0f));
        node.waterShallowColorParam =
            &params_->add(vec3Desc(base + "water/shallowColor", w.shallowColor, 0.0f, 8.0f, 0.0f, 1.0f));
        node.waterDeepColorParam =
            &params_->add(vec3Desc(base + "water/deepColor", w.deepColor, 0.0f, 8.0f, 0.0f, 1.0f));
        // ADR-1643: the flow streaks' brightness and colours, the four a scene's palette and music move.
        node.waterStreaksParam =
            &params_->add(floatDesc(base + "water/streaks/amount", w.flowStreaks, 0.0f, 20.0f, 0.0f, 4.0f));
        node.waterStreakColor1Param =
            &params_->add(vec3Desc(base + "water/streaks/color1", w.streakColor1, 0.0f, 20.0f, 0.0f, 1.0f));
        node.waterStreakColor2Param =
            &params_->add(vec3Desc(base + "water/streaks/color2", w.streakColor2, 0.0f, 20.0f, 0.0f, 1.0f));
        node.waterStreakColor3Param =
            &params_->add(vec3Desc(base + "water/streaks/color3", w.streakColor3, 0.0f, 20.0f, 0.0f, 1.0f));
        // ADR-1650: the sky mirror's amount (the drawn sky -- the aurora -- in the river).
        node.waterSkyMirrorParam =
            &params_->add(floatDesc(base + "water/skyMirror", w.skyMirror, 0.0f, 1.0f, 0.0f, 1.0f));
        // ADR-916: the tears, every one of them a control, under their own heading -- the Parameters
        // panel shows "<terrain>/water/tears", the World panel's Inspector "tears/..." under "water" --
        // each labelled for what it does to the picture.
        //
        // The amount, shear and coverage are routable. Past its first quarter the amount only adds
        // slope along the seams, so a fast route (audio.bass, say) flashes them and moves nothing
        // (below it the shear grows in with it); the shear and the coverage move the ripples inside a
        // seam as they change, so they want slow chains (a second or more). The other seven refuse
        // routes: WaterSettings says why.
        {
            const std::string t = base + "water/tears/";
            const auto control = [](auto desc, const char* label, bool routable) {
                desc.label = label;
                desc.flags.modulatable = routable;
                return desc;
            };
            CompositionNode::WaterTearParameters& p = node.waterTearParams;
            p.amount = &params_->add(control(floatDesc(t + "amount", w.tears, 0.0f, 20.0f, 0.0f, 2.0f), "amount", true));
            p.shear = &params_->add(control(floatDesc(t + "shear", w.tearShear, 0.0f, 8.0f, 0.0f, 8.0f), "shear (m)", true));
            p.coverage = &params_->add(
                control(floatDesc(t + "coverage", w.tearCoverage, 0.0f, 1.0f, 0.0f, 1.0f), "coverage", true));
            p.cell = &params_->add(
                control(floatDesc(t + "cell", w.tearCell, 0.05f, 50.0f, 0.3f, 6.0f), "step size (m)", false));
            p.spacing = &params_->add(
                control(floatDesc(t + "spacing", w.tearSpacing, 0.1f, 2000.0f, 2.0f, 120.0f), "spacing (m)", false));
            p.stretch = &params_->add(
                control(floatDesc(t + "stretch", w.tearStretch, 0.25f, 20.0f, 0.5f, 8.0f), "stretch", false));
            p.followWind =
                &params_->add(control(boolDesc(t + "followWind", w.tearFollowsWind), "follow the wind", false));
            p.direction = &params_->add(control(floatDesc(t + "direction", w.tearAngle, -6.2832f, 6.2832f, -3.1416f, 3.1416f),
                                                "direction (radians, if not following the wind)", false));
            p.drift = &params_->add(
                control(floatDesc(t + "drift", w.tearDrift, -20.0f, 20.0f, -2.0f, 2.0f), "drift (m per second)", false));
            p.wind = &params_->add(
                control(floatDesc(t + "wind", w.tearWind, 0.0f, 1.0f, 0.0f, 1.0f), "wind (gusts tighten the seams)", false));
        }
    }
    if (node.kind == NodeKind::Scene && node.child) {
        node.child->attach(*params_, *modulator_, base);
    }
    countPlaceEdits(node);
}

namespace {

// Every cached water parameter pointer of a terrain node, in one place, for the two paths that have to
// drop them all: an unregister and a detach. They were two hand-kept lists of seven, and both missed
// ADR-350's ten -- `detach` then left ten pointers into a set the composition had left, which the next
// `updateWaterSurfaces` read.
void nullWaterParameters(CompositionNode& node) {
    node.waterGlowParam = nullptr;
    node.waterSparkleParam = nullptr;
    node.waterRippleParam = nullptr;
    node.waterFlowSpeedParam = nullptr;
    node.waterSwellParam = nullptr;
    node.waterFoamParam = nullptr;
    node.waterCascadeParam = nullptr;
    node.waterGlowColorParam = nullptr;
    node.waterClarityParam = nullptr;
    node.waterMaxOpacityParam = nullptr;
    node.waterFresnelParam = nullptr;
    node.waterReflectionParam = nullptr;
    node.waterRoughnessParam = nullptr;
    node.waterRefractionParam = nullptr;
    node.waterRippleScaleParam = nullptr;
    node.waterShallowDepthParam = nullptr;
    node.waterShallowColorParam = nullptr;
    node.waterDeepColorParam = nullptr;
    node.waterStreaksParam = nullptr; // ADR-1643
    node.waterStreakColor1Param = nullptr;
    node.waterStreakColor2Param = nullptr;
    node.waterStreakColor3Param = nullptr;
    node.waterSkyMirrorParam = nullptr; // ADR-1650
    node.waterTearParams = {};
}

// ADR-938: the species' wind response as nine controls, leaves named as the scene file's `motion` keys.
// The ranges hold every layer GV2 and GV3 author (tip masses from grass's 0.06 to deadwood's 60) inside
// the hard range; the soft ranges are what a slider offers for a plant.
constexpr ScatterSwayControl kScatterSway[] = {
    {"windSensitivity", "catches the wind (0 = stands still)", &wind::VegetationMotion::windSensitivity,
     0.0f, 10.0f, 0.0f, 2.0f, true},
    {"tipAmplitude", "sway at the tip (x its height)", &wind::VegetationMotion::tipAmplitude, 0.0f, 2.0f, 0.0f,
     0.6f, true},
    {"gustResponse", "takes the gusts (x)", &wind::VegetationMotion::gustResponse, 0.0f, 10.0f, 0.0f, 3.0f, true},
    {"stiffness", "stiffness (bends less, rings faster)", &wind::VegetationMotion::stiffness, 0.001f, 200.0f,
     0.2f, 20.0f, false},
    {"mass", "weight at the tip (rings slower)", &wind::VegetationMotion::mass, 0.0001f, 200.0f, 0.01f, 10.0f,
     false},
    {"damping", "settles (low keeps ringing, 1 stops at once)", &wind::VegetationMotion::damping, 0.02f, 4.0f,
     0.05f, 1.5f, true},
    {"bendLimit", "bends at most (x its height)", &wind::VegetationMotion::bendLimit, 0.0f, 2.0f, 0.0f, 1.0f,
     true},
    {"bendCurve", "bends along (1 = the whole stem, 3 = the tip)", &wind::VegetationMotion::bendCurve, 0.05f,
     8.0f, 1.0f, 4.0f, true},
    {"amplitudeVariance", "difference between plants (+- of its sway)",
     &wind::VegetationMotion::amplitudeVariance, 0.0f, 1.0f, 0.0f, 1.0f, true},
    {"givesWay", "gives way to what passes (0 = stands firm)", &wind::VegetationMotion::givesWay, 0.0f, 4.0f, 0.0f,
     1.5f, true},
};
static_assert(std::size(kScatterSway) ==
              std::tuple_size_v<decltype(CompositionNode::ScatterLayerParameters::sway)>);

} // namespace

std::span<const ScatterSwayControl> scatterSwayControls() {
    return kScatterSway;
}

void Composition::unregisterNodeParameters(CompositionNode& node) {
    if (params_ != nullptr) {
        const std::string base = prefix_ + "nodes/" + node.name + "/";
        for (const char* suffix :
             {"position", "rotation", "scale", "visible", "emissiveBoost", "roughnessScale",
              "opacity",
              // Registered by `registerNodeParameters` for every node and absent here, so a node
              // carrying a light left these two behind when it was deleted. Same failure as the
              // particle visitor above: an exact list (ADR-207 is right that it must be exact) that
              // nothing keeps in step with the registrar.
              "lightIntensity", "lightColor",
              // Registered only for a node with a tint (ADR-903) or a journey anchor (ADR-1042), and never removed:
              // the same omission, found by comparing this table with registerNodeParameters.
              "tint", "journey/distance"}) {
            params_->remove(base + suffix);
        }
        for (const auto& entry : node.morph) {
            params_->remove(base + "morph/" + entry.first);
        }
        node.morphParams.clear();
        // ADR-375: the wind body's leaves, by their exact paths. A suffix table and never a prefix
        // sweep -- ADR-207 is explicit that an exact list is what stops an unregister taking
        // something that happens to share a prefix.
        if (node.windAuthored) {
            for (const char* suffix :
                 {"wind/strength", "wind/trunk", "wind/branch", "wind/foliage", "wind/flutter",
                  "wind/lag"}) {
                params_->remove(base + suffix);
            }
        }
        if (node.motionAuthored) {
            for (const ScatterSwayControl& control : scatterSwayControls()) {
                params_->remove(base + "sway/" + control.leaf);
            }
        }
        node.swayParams = {};
        if (node.limbsAuthored) {
            params_->remove(base + "limbs/strength");
            params_->remove(base + "limbs/maxBend");
        }
        node.limbStrengthParam = nullptr;
        node.limbMaxBendParam = nullptr;
        if (node.energyAuthored || node.windAuthored) {
            for (const char* suffix :
                 {"energy/intensity", "energy/pulseSpeed", "energy/pulseWidth", "energy/propagation",
                  "energy/root", "energy/trunk", "energy/branch", "energy/canopy", "energy/noise",
                  "energy/bloom", "energy/shimmer", "energy/shimmerSpeed", "energy/shimmerScale",
                  "energy/colorNear", "energy/colorFar"}) {
                params_->remove(base + suffix);
            }
            node.energyIntensityParam = nullptr;
            node.shimmerParam = nullptr;
            node.windStrengthParam = nullptr;
            node.windTrunkParam = nullptr;
            node.windBranchParam = nullptr;
            node.windFoliageParam = nullptr;
            node.windFlutterParam = nullptr;
            node.windLagParam = nullptr;
        }
        // ADR-905: the scatter layers' lanes, by the exact paths they were registered at -- and
        // ADR-938's sway controls with them.
        for (const CompositionNode::ScatterLayerParameters& p : node.scatterParams) {
            std::vector<const params::IParameter*> owned{p.emissionGain, p.hueOffset, p.emissiveFieldAmount};
            owned.insert(owned.end(), p.sway.begin(), p.sway.end());
            for (const params::IParameter* parameter : owned) {
                if (parameter != nullptr) {
                    const std::string path = parameter->path(); // copied: remove() destroys the owner
                    params_->remove(path);
                }
            }
        }
        node.scatterParams.clear();
        if (node.kind == NodeKind::Terrain) {
            // ADR-350's ten were registered and never on this list, so a removed terrain node left
            // them behind and a node re-added under the same name was handed the dead one's values
            // (`ParameterSet::add` returns an existing path as it is). test_water_parameters.cpp
            // sweeps every `water/` path rather than naming these, so the next one is caught too.
            for (const char* suffix :
                 {"terrainLod", "terrainCull", "terrainLodDistance", "terrainViewDistance",
                  "water/glow", "water/sparkle", "water/ripple", "water/flowSpeed", "water/swell",
                  "water/foam", "water/cascade", "water/glowColor", "water/clarity", "water/maxOpacity",
                  "water/fresnel",
                  "water/reflection", "water/roughness", "water/refraction", "water/rippleScale",
                  "water/shallowDepth", "water/shallowColor", "water/deepColor", "water/streaks/amount",
                  "water/streaks/color1", "water/streaks/color2", "water/streaks/color3", "water/skyMirror",
                  "water/tears/amount",
                  "water/tears/shear", "water/tears/coverage", "water/tears/cell", "water/tears/spacing",
                  "water/tears/stretch", "water/tears/followWind", "water/tears/direction",
                  "water/tears/drift", "water/tears/wind"}) {
                params_->remove(base + suffix);
            }
            node.terrainLodParam = nullptr;
            node.terrainCullParam = nullptr;
            node.terrainLodDistanceParam = nullptr;
            node.terrainViewDistanceParam = nullptr;
            nullWaterParameters(node);
        }
        forEachParticleParam(node.particleParams, [&](auto* p) {
            if (p != nullptr) {
                params_->remove(p->path());
            }
        });
        if (node.kind == NodeKind::Procedural) {
            unregisterProceduralParameters(*params_, node.proceduralParams);
            for (const auto& part : node.materialPartParams) {
                for (const params::IParameter* parameter : std::array<const params::IParameter*, 5>{
                         part.tint, part.emissiveGain,
                         part.roughnessScale, part.opacityScale, part.emissiveColor}) {
                    if (parameter != nullptr) params_->remove(parameter->path());
                }
            }
            node.materialPartParams.clear();
        }
        if (node.kind == NodeKind::Field) {
            unregisterFieldParameters(*params_, node.fieldParams);
        }
        if (node.kind == NodeKind::Spline) {
            unregisterSplineParameters(*params_, node.splineParams);
        }
        if (node.kind == NodeKind::Sdf) {
            unregisterSdfParameters(*params_, node.sdfParams);
        }
        if (node.child) {
            node.child->unregisterParameters();
        }
    }
    node.proceduralParams = {};
    node.fieldParams = {};
    node.splineParams = {};
    node.sdfParams = {};
    node.positionParam = nullptr;
    node.journeyDistanceParam = nullptr;
    node.tintParam = nullptr;
    node.rotationParam = nullptr;
    node.scaleParam = nullptr;
    node.visibleParam = nullptr;
    node.emissiveParam = nullptr;
    node.roughnessParam = nullptr;
    node.morphParams.clear();
    node.opacityParam = nullptr;
    node.particleParams = {};
}

void Composition::unregisterParameters() {
    if (params_ != nullptr) {
        // Exactly what `attach` recorded registering. This was a list of twenty-seven path
        // strings, kept by hand beside a registrar that adds them one at a time, and it had fallen
        // sixty-four behind -- see `registeredPaths_`.
        // The unregisters that read through cached parameter pointers go FIRST. The sweep of
        // `registeredPaths_` below frees every parameter `attach` made -- particle, material-part
        // and light parameters among them -- and a node's unregister afterwards read `p->path()`
        // through a pointer to one it had just freed: the heap-use-after-free ASan found on CI in
        // `removeNode` of a nested scene (test_composition.cpp's nested-removal sweep).
        if (!lightRigParams_.all.empty()) {
            unregisterLightRigParameters(*params_, lightRigParams_);
            lightRigParams_ = {};
        }
        unregisterAuthoredLightParameters();
        for (const auto& mp : materialParams_) {
            unregisterMaterialProgramParameters(*params_, mp);
        }
        materialParams_.clear();
        for (auto& node : nodes_) {
            unregisterNodeParameters(*node);
        }
        // Then exactly what `attach` recorded registering, which catches whatever the hand-kept
        // lists above still miss. This was a list of twenty-seven path strings, kept by hand
        // beside a registrar that adds them one at a time, and it had fallen sixty-four behind --
        // see `registeredPaths_`. Removing a path already gone is a no-op.
        for (const std::string& path : registeredPaths_) {
            params_->remove(path);
        }
        registeredPaths_.clear();
    }
    detach();
}

void Composition::detach() {
    if (params_ != nullptr) {
        entityWorld_.unregisterParameters(*params_);
    }
    for (auto& node : nodes_) {
        node->positionParam = nullptr;
        node->journeyDistanceParam = nullptr;
        node->tintParam = nullptr;
        node->rotationParam = nullptr;
        node->scaleParam = nullptr;
        node->visibleParam = nullptr;
        node->emissiveParam = nullptr;
        node->roughnessParam = nullptr;
        node->morphParams.clear();
        node->opacityParam = nullptr;
        node->lightIntensityParam = nullptr;
        node->lightColorParam = nullptr;
        node->windStrengthParam = nullptr;
        node->windTrunkParam = nullptr;
        node->windBranchParam = nullptr;
        node->windFoliageParam = nullptr;
        node->windFlutterParam = nullptr;
        node->windLagParam = nullptr;
        node->terrainLodParam = nullptr;
        node->terrainCullParam = nullptr;
        node->terrainLodDistanceParam = nullptr;
        node->terrainViewDistanceParam = nullptr;
        nullWaterParameters(*node);
        node->particleParams = {};
        node->materialPartParams.clear(); // see the note at the end of this function
        node->scatterParams.clear();      // ADR-905, and for the same reason
        if (node->child) {
            node->child->detach();
        }
    }
    gridParams_.clear(); // ADR-1122 (the parameters themselves go with `registeredPaths_`)
    astralParams_.reset(); // ADR-1221, likewise
    attractorParams_.reset(); // ADR-1850, likewise
    cloudParams_.reset();     // ADR-2100, likewise
    cameraDistance_ = nullptr;
    cameraHeight_ = nullptr;
    cameraOrbitSpeed_ = nullptr;
    cameraOrbitPivot_ = nullptr;
    cameraOrbitPivotWeight_ = nullptr;
    cameraSplineT_ = nullptr;
    cameraLookAhead_ = nullptr;
    cameraSplineBank_ = nullptr;
    cameraSplineUp_ = nullptr;
    cameraSplineOffset_ = nullptr;
    materialParams_.clear();
    cameraFov_ = nullptr;
    cameraNear_ = nullptr;
    cameraFar_ = nullptr;
    cameraRoll_ = nullptr;
    cameraMode_ = nullptr;
    cameraPosition_ = nullptr;
    cameraTarget_ = nullptr;
    cameraShakeAmplitude_ = nullptr;
    cameraShakeFrequency_ = nullptr;
    cameraShakeDecay_ = nullptr;
    cameraShakeRotation_ = nullptr;
    cameraShakeStart_ = nullptr;
    cameraBreath_.fill(nullptr);
    cameraChannels_.clear();
    envIntensity_ = nullptr;
    envRotation_ = nullptr;
    skyEnabled_ = nullptr;
    skyBackground_ = nullptr;
    skyZenith_ = nullptr;
    skyHorizon_ = nullptr;
    skyGround_ = nullptr;
    skySunColor_ = nullptr;
    skyHaze_ = nullptr;
    skySunIntensity_ = nullptr;
    skySunSize_ = nullptr;
    skySunGlow_ = nullptr;
    skyIntensity_ = nullptr;
    stylized_ = nullptr;
    brightness_ = nullptr;
    fogColor_ = nullptr;
    styledSkyAmbient_ = nullptr;
    styledGroundAmbient_ = nullptr;
    volumeDensity_ = nullptr;
    volumetricEnabled_ = nullptr; // ADR-2210
    volumetricDistance_ = nullptr;
    volumetricIntensity_ = nullptr;
    volumetricRegionCenter_ = nullptr; // ADR-2580
    volumetricRegionSize_ = nullptr;
    volumetricRegionEdge_ = nullptr;
    volumetricCloudDepth_ = nullptr; // ADR-2581
    fogHeight_ = nullptr;
    fogHeightFalloff_ = nullptr;
    fogUpperDensity_ = nullptr;
    fogHeightCurve_ = nullptr;
    fogGroundFollow_ = nullptr;
    fogPooling_ = nullptr;
    fogSpectral_ = nullptr;
    waterSurface_ = nullptr;
    waterDownwelling_ = nullptr;
    horizonDensity_ = nullptr;
    bandParams_ = {}; // ADR-1151
    windEnabled_ = nullptr;
    windSpeed_ = nullptr;
    windDirection_ = nullptr;
    windGustAmount_ = nullptr;
    windGustScale_ = nullptr;
    windGustSpeed_ = nullptr;
    windGustSharpness_ = nullptr;
    windTurbulence_ = nullptr;
    windTurbulenceScale_ = nullptr;
    windTurbulenceSpeed_ = nullptr;
    windRegionScale_ = nullptr;
    windRegionAmount_ = nullptr;
    windRegionDrift_ = nullptr;
    windFlutterScale_ = nullptr;
    volumeScattering_ = nullptr;
    volumeAbsorption_ = nullptr;
    volumeAnisotropy_ = nullptr;
    volumeNoise_ = nullptr;
    volumeNoiseScale_ = nullptr;
    volumeNoiseSpeed_ = nullptr;
    volumeEmission_ = nullptr;
    volumeSteps_ = nullptr;
    volumeShadowSteps_ = nullptr;
    volumeShadowStrength_ = nullptr;
    volumeLocalLights_ = nullptr;
    volumeMaxDistance_ = nullptr;
    fogHeightAmount_ = nullptr;
    fogSky_ = nullptr;
    fogSkyDistance_ = nullptr;
    volumeJitter_ = nullptr;
    keyLight_ = nullptr;
    ecologyLight_ = nullptr;
    ecologyPoolReachParam_ = nullptr;
    ecologyPoolFaintestParam_ = nullptr;
    ecologyPoolDistanceParam_ = nullptr;
    gridIntensity_ = nullptr;
    rootScale_ = nullptr;
    rootRotationSpeed_ = nullptr;
    rootImpulse_ = nullptr;

    // QA pass 2026-09-22: the five below, the whole `dayNightParams_` group, the authored-light
    // params and each node's material-part params were **missing from this list**, so they went on
    // pointing into a `ParameterSet` that `detach` had just released. `applyParameters` reads
    // `dayNightParams_.enabled` unconditionally, so `detach(); params.clear(); update();` -- the
    // exact sequence `test_composition.cpp`'s "detach leaves no dangling use" section performs --
    // was a heap-use-after-free. It never failed a run: freed memory reads as whatever is there,
    // so the suite was green in release for as long as this existed. AddressSanitizer found it the
    // first time the ASan build was repaired enough to link the test binary.
    //
    // `attach` re-registers every one of these, so clearing them here costs nothing: the five
    // scalars and the day/night group at its `env/*` block, `registerAuthoredLightParameters` and
    // `registerNodeParameters` for the other two.
    showSkybox_ = nullptr;
    proceduralSkyBackground_ = nullptr;
    lightFromEnvironment_ = nullptr;
    skyBloom_ = nullptr;
    skyVisibleIntensity_ = nullptr;
    skyTint_ = nullptr;
    shadowRange_ = nullptr;
    dayNightParams_ = {};
    authoredLightParams_.clear();

    params_ = nullptr;
    modulator_ = nullptr;
}

void Composition::addDefaultRoutes(params::Modulator& modulator) {
    using namespace params;
    if (!hasRouteTo(modulator, "root/scale")) {
        ModRoute r{.source = "audio.bass", .target = "root/scale", .amount = 0.35f};
        r.chain.curve = CurveType::Power;
        r.chain.curveAmount = 0.8f;
        r.chain.attackMs = 15.0f;
        r.chain.decayMs = 180.0f;
        modulator.addRoute(r);
    }
    if (!hasRouteTo(modulator, "root/rotationSpeed")) {
        ModRoute r{.source = "audio.mid", .target = "root/rotationSpeed", .amount = 1.5f};
        r.chain.attackMs = 50.0f;
        r.chain.decayMs = 400.0f;
        modulator.addRoute(r);
    }
    if (!hasRouteTo(modulator, "scene/brightness")) {
        ModRoute r{.source = "audio.rms", .target = "scene/brightness", .amount = 0.5f};
        r.chain.attackMs = 30.0f;
        r.chain.decayMs = 500.0f;
        modulator.addRoute(r);
    }
    if (!hasRouteTo(modulator, "root/impulse")) {
        ModRoute r{.source = "audio.onset", .target = "root/impulse", .amount = 0.25f};
        r.chain.envelope = EnvelopeMode::PeakHold;
        r.chain.envelopeHoldMs = 30.0f;
        r.chain.envelopeFallPerSecond = 4.0f;
        modulator.addRoute(r);
    }
}

// ---- flattening --------------------------------------------------------------------------------

// ADR-2112: a formation's offset at this second, by name (zero for a name the clouds do not have). The lift is the
// live one (this frame's or the last's: the routes move it over seconds), the bob a function of the second.
glm::vec3 Composition::cloudBobAt(const std::string& name, double seconds, const world::HistoryAutomation* automation) const {
    for (std::size_t i = 0; i < clouds_.bobs.size(); ++i) {
        if (clouds_.bobs[i].name != name) continue;
        CloudBob b = clouds_.bobs[i];
        if (cloudParams_ && cloudParams_->lifts + i < cloudParams_->all.size()) {
            const params::IParameter& lift = *cloudParams_->all[cloudParams_->lifts + i];
            glm::vec3 value(lift.baseComponent(0));
            if (automation != nullptr && automation->transformOfBase(lift, seconds, value)) {
                b.lift = value.x;
            } else {
                b.lift = lift.baseComponent(0);
            }
        }
        return cloudBobOffset(b, seconds);
    }
    return glm::vec3(0.0f);
}

glm::vec3 Composition::cloudBobFor(const std::string& name) const {
    if (bobsRest_) {
        return glm::vec3(0.0f);
    }
    if (replayed_) {
        return cloudBobAt(name, replayed_->second, replayed_->automation);
    }
    for (std::size_t i = 0; i < clouds_.bobs.size(); ++i) {
        if (clouds_.bobs[i].name != name) continue;
        CloudBob b = clouds_.bobs[i];
        if (i < scene_.clouds.bobs.size() && scene_.clouds.bobs[i].name == name) b.lift = scene_.clouds.bobs[i].lift;
        return cloudBobOffset(b, currentTime_);
    }
    return glm::vec3(0.0f);
}

// ADR-2113: the wisps' wake points: the nodes the block names (a trailing '*' a prefix), the 16 nearest the camera,
// with their velocity from the last frame (zero after a seek or a jump in time).
void Composition::updateCloudWakes() {
    CloudWisps& w = scene_.clouds.wisps;
    w.wakePoints.clear();
    w.wakeVelocities.clear();
    if (!w.enabled || w.wakes.empty()) return;
    const auto matches = [&](const std::string& n) {
        for (const std::string& pat : w.wakes) {
            if (!pat.empty() && pat.back() == '*') {
                if (n.compare(0, pat.size() - 1, pat, 0, pat.size() - 1) == 0) return true;
            } else if (n == pat) {
                return true;
            }
        }
        return false;
    };
    const Transform root = rootFold();
    struct Wake {
        float d2;
        glm::vec3 p;
        glm::vec3 v;
    };
    std::vector<Wake> found;
    for (const auto& np : nodes_) {
        const CompositionNode& n = *np;
        if (!matches(n.name) || !nodeVisible(n)) continue;
        const glm::vec3 p = compose(root, nodeWorldTransform(n)).position;
        glm::vec3 v(0.0f);
        auto it = wakePrev_.find(n.name);
        if (it != wakePrev_.end()) {
            const double dt = currentTime_ - it->second.second;
            if (dt > 1e-4 && dt < 0.25) v = (p - it->second.first) / static_cast<float>(dt);
        }
        wakePrev_[n.name] = {p, currentTime_};
        const glm::vec3 d = p - scene_.camera.position;
        found.push_back({glm::dot(d, d), p, v});
    }
    std::sort(found.begin(), found.end(), [](const Wake& a, const Wake& b) { return a.d2 < b.d2; });
    for (std::size_t k = 0; k < found.size() && k < kMaxCloudWakes; ++k) {
        w.wakePoints.emplace_back(found[k].p, 0.0f);
        w.wakeVelocities.emplace_back(found[k].v, 0.0f);
    }
}

Transform Composition::nodeTransform(const CompositionNode& node) const {
    const Transform t = nodeUncarriedTransform(node);
    for (const auto& [name, place] : carriedNow_) { // ADR-3254
        if (name == node.name) {
            const CompositionNode* const parent = node.parent.empty() ? nullptr : findNode(node.parent);
            return putAt(t, place, parent != nullptr ? nodeWorldTransform(*parent) : Transform{});
        }
    }
    return t;
}

Transform Composition::nodeUncarriedTransform(const CompositionNode& node) const {
    return nodeFloatedTransform(node, node.bob.empty() ? glm::vec3(0.0f) : cloudBobFor(node.bob)); // ADR-2112
}

Transform Composition::nodeFloatedTransform(const CompositionNode& node, const glm::vec3& bob) const {
    Transform t = node.transform;
    if (node.positionParam != nullptr) {
        t.position = node.positionParam->value();
    }
    if (node.rotationParam != nullptr) {
        t.rotation = quatFromEulerDegrees(node.rotationParam->value());
    }
    if (node.scaleParam != nullptr) {
        t.scale = node.scaleParam->value();
    }
    if (!node.bob.empty()) {
        t.position += bob;
    }
    if (node.journeyAnchor && journey_) {
        // ADR-1042: on the journey, wrapped with the camera (one reference for the whole frame), facing
        // along the path's horizontal heading; the node's own position is an offset in that frame.
        const double distance = node.journeyDistanceParam != nullptr ? node.journeyDistanceParam->value()
                                                                     : static_cast<double>(*node.journeyAnchor);
        const JourneySample at = journey_->anchor(distance, journeyCameraDistance());
        glm::vec2 heading(at.tangent.x, at.tangent.z);
        heading = glm::length(heading) > 1e-6f ? glm::normalize(heading) : glm::vec2(0.0f, 1.0f);
        const glm::vec3 forward(heading.x, 0.0f, heading.y);
        const glm::vec3 right = glm::cross(forward, glm::vec3(0.0f, 1.0f, 0.0f));
        const glm::quat face = glm::angleAxis(std::atan2(heading.x, heading.y), glm::vec3(0.0f, 1.0f, 0.0f));
        t.position = at.position + right * t.position.x + glm::vec3(0.0f, t.position.y, 0.0f) + forward * t.position.z;
        t.rotation = face * t.rotation;
    }
    return t;
}

// The same transform read from the parameter **bases** instead of their finals: where the file puts
// this node, rather than where this instant's modulation has it.
//
// The two are the same number for most of a node's life and they are not the same *fact*, and
// ADR-264 is what the difference cost. An entity's anchor is "where the scene put it: the point
// motion is relative to", and `applyOffsets` writes `travel + motion` onto the position parameter's
// final -- which is rebuilt from the **base** at the top of every frame. So the drawn position is
// `base + travel + motion` and `Entity::state().position()` is `anchor + travel`: for those to
// describe the same body, `anchor` has to be the base. Taking it from the final made it whatever
// modulation happened to have done at the instant the bindings were last built, which for a project
// load is the value the *scene* carried, one pass before the project overwrote the base with its
// own. Measured in Glowmere: 28.661 m, for the whole run, in silence.
Transform Composition::nodeBaseTransform(const CompositionNode& node) const {
    Transform t = node.transform;
    if (node.positionParam != nullptr) {
        t.position = node.positionParam->base();
    }
    if (node.rotationParam != nullptr) {
        t.rotation = quatFromEulerDegrees(node.rotationParam->base());
    }
    if (node.scaleParam != nullptr) {
        t.scale = node.scaleParam->base();
    }
    return t;
}

Transform Composition::nodeWorldBaseTransform(const CompositionNode& node) const {
    Transform world = nodeBaseTransform(node);
    const CompositionNode* current = &node;
    for (std::size_t guard = 0; !current->parent.empty() && guard < nodes_.size(); ++guard) {
        const CompositionNode* parent = findNode(current->parent);
        if (parent == nullptr || parent == &node) {
            break;
        }
        world = compose(nodeBaseTransform(*parent), world);
        current = parent;
    }
    return world;
}

std::optional<ParticleSystem> Composition::particleSystemAtFinals(std::size_t index) const {
    const std::size_t count = std::min(nodes_.size(), ranges_.size());
    for (std::size_t i = 0; i < count; ++i) {
        const CompositionNode& node = *nodes_[i];
        const NodeRange& range = ranges_[i];
        if (node.kind != NodeKind::Particles || range.particleIndex < 0 ||
            static_cast<std::size_t>(range.particleIndex) != index) {
            continue;
        }
        ParticleSystem ps = node.particleRest;
        applyParticleParameters(node.particleParams, node.particleRest, ps);
        ps.enabled = ps.enabled && nodeVisible(node); // as the flatten does (applyParameters)
        return ps;
    }
    return std::nullopt;
}

bool Composition::everyParticleIsANode() const {
    std::size_t nodesWithSystems = 0;
    const std::size_t count = std::min(nodes_.size(), ranges_.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (nodes_[i]->kind == NodeKind::Particles && ranges_[i].particleIndex >= 0) {
            ++nodesWithSystems;
        }
    }
    return nodesWithSystems == scene_.particles.size();
}

bool Composition::nodeVisible(const CompositionNode& node) const {
    const CompositionNode* n = &node;
    // Bounded by the node count: a hand-edited file can describe a parent cycle, and a flatten that
    // never returns is worse than one that draws a broken scene.
    for (std::size_t guard = 0; n != nullptr && guard <= nodes_.size(); ++guard) {
        const bool own = n->visibleParam != nullptr ? n->visibleParam->value() : n->visible;
        if (!own) {
            return false;
        }
        // ADR-1042: a node another journey chapter owns is hidden while the camera is elsewhere.
        if (journey_ && journey_->size() > 1 && !journey_->nodeActive(n->name, journeyCameraDistance())) {
            return false;
        }
        if (n->parent.empty()) {
            break;
        }
        n = findNode(n->parent);
    }
    return true;
}

float Composition::nodeEmissiveBoost(const CompositionNode& node) const {
    float boost = node.emissiveParam != nullptr ? node.emissiveParam->value() : node.emissiveBoost;
    // ADR-343: the cycle scales the nodes the scene named as stars and as Glowmere layers.
    // Multiplying the boost rather than replacing it is what keeps the authored per-layer
    // intensities independently controllable, which the brief asks for explicitly.
    if (dayNight_.enabled) {
        const auto named = [&node](const std::vector<std::string>& names) {
            return std::find(names.begin(), names.end(), node.name) != names.end();
        };
        if (named(dayNight_.starNodes)) {
            boost *= dayNightState_.starBrightness;
        } else if (named(dayNight_.glowNodes)) {
            boost *= dayNightState_.glowScale;
        }
    }
    return boost;
}

void Composition::ensureBuilt() {
    if (dirty_) {
        rebuild();
    }
}

// ADR-351: this asset's LOD chains, built once and cached. The returned chains' `base` is the
// asset's own mesh index; the caller adds the offset the asset landed at in this scene.
//
// The chain builder is pure and deterministic, so the cache is keyed on everything that can change
// its answer: the resolved path, the registry's version for that path (a reload bumps it), and the
// ladder. Nothing else reaches it.
std::shared_ptr<const std::vector<MeshLodChain>>
Composition::lodChainsFor(const assets::SceneAsset& asset, const NodeLod& lod, const std::string& owner) {
    assets::LodChainSettings settings = assets::foliageLodSettings();
    if (!lod.ratios.empty()) {
        settings.ratios = lod.ratios;
    }
    if (!lod.thinning) {
        settings.thinning.fallback = 0.0f;
    }
    std::string ladder;
    for (const float ratio : settings.ratios) {
        ladder += fmt::format("{:.4f},", ratio);
    }
    ladder += lod.thinning ? "thin" : "nothin";

    LodCacheKey key{asset.path.string(), asset.version, ladder};
    if (const auto found = lodCache_.find(key); found != lodCache_.end()) {
        return found->second;
    }
    if (auto problem = settings.validate(); !problem) {
        log::warn("node '{}': lod ladder rejected ({}); no LOD built", owner, problem.error().message);
        auto empty = std::make_shared<const std::vector<MeshLodChain>>();
        lodCache_.emplace(key, empty);
        return empty;
    }

    const auto started = std::chrono::steady_clock::now();
    auto chains = std::make_shared<std::vector<MeshLodChain>>();
    std::uint64_t sourceTriangles = 0;
    std::uint64_t rungTriangles = 0;
    for (std::size_t i = 0; i < asset.scene.meshes.size(); ++i) {
        const MeshData& mesh = asset.scene.meshes[i];
        // A skinned mesh is left alone. Every level is a re-indexed, re-ordered vertex buffer and
        // MeshData::skin is parallel to the one it came from, so a rung of a skinned mesh would
        // pose from the wrong joints -- which is §7 of the brief, enforced rather than promised.
        if (mesh.skinned()) {
            continue;
        }
        auto built = assets::buildLodChain(mesh, settings);
        if (!built) {
            log::warn("node '{}': mesh {} of '{}': {}", owner, i, asset.path.filename().string(),
                      built.error().message);
            continue;
        }
        MeshLodChain out;
        out.base = static_cast<MeshId>(i);
        out.sourceTriangles = built->sourceTriangles;
        out.sourceShells = built->sourceShells;
        out.sourceSurfaceArea = meshMetrics(mesh).surfaceArea;
        out.hysteresis = lod.hysteresis;
        out.maxScreenError = lod.maxScreenError;
        sourceTriangles += built->sourceTriangles;
        // levels[0] is the source and is deliberately not carried: scene.meshes[base] is LOD0 and
        // there must be exactly one copy of it.
        for (std::size_t level = 1; level < built->levels.size(); ++level) {
            const assets::LodLevel& src = built->levels[level];
            MeshLodLevel out_level;
            out_level.targetRatio = src.targetRatio;
            out_level.achievedRatio = src.achievedRatio;
            out_level.error = src.error;
            out_level.sloppy = src.sloppy;
            out_level.thinned = src.thinned;
            out_level.triangles = static_cast<std::uint32_t>(src.mesh.indices.size() / 3);
            out_level.surfaceArea = meshMetrics(src.mesh).surfaceArea;
            out_level.mesh = src.mesh;
            out.levels.push_back(std::move(out_level));
        }
        if (!out.levels.empty()) {
            rungTriangles += out.levels.back().triangles;
            chains->push_back(std::move(out));
        }
    }
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    // The achieved ratio of the coarsest rung, over the whole asset, is the one number that says
    // whether the ladder did anything -- a chain that reports five levels and reaches 0.98 at the
    // bottom of them is the failure this log line exists to make visible.
    log::info("node '{}': LOD for '{}': {} chain(s) over {} triangles, coarsest rung {:.3f} of the "
              "source, built in {:.0f} ms",
              owner, asset.path.filename().string(), chains->size(), sourceTriangles,
              sourceTriangles == 0 ? 0.0
                                   : static_cast<double>(rungTriangles) / static_cast<double>(sourceTriangles),
              ms);
    std::shared_ptr<const std::vector<MeshLodChain>> shared = std::move(chains);
    lodCache_.emplace(key, shared);
    return shared;
}

Importance Composition::importanceOfNode(const CompositionNode& node) const {
    if (node.importance) {
        return *node.importance;
    }
    const bool hero = std::any_of(heroes_.begin(), heroes_.end(), [&](const world::HeroPoint& h) { return h.name == node.name; });
    return hero ? Importance::Hero : Importance::Normal;
}

void Composition::rebuild() {
    contactsStale_ = true;
    contactsSettled_ = false;
    ++flattens_;
    // Captured before anything clears the table, because `Scene::addTexture` moves the counter on
    // its own and the decision below is about the whole of this rebuild, not about the last writer.
    const std::uint64_t textureVersionBefore = scene_.textureVersion;
    // A flatten is the single most expensive thing the editor does on the main thread, it is
    // triggered by structural edits an artist makes constantly, and until ADR-092 nothing said what
    // it cost. One line per rebuild, so "why did that stutter" has an answer in the log of the run
    // it happened in rather than in a profiler nobody was running.
    const auto rebuildStart = std::chrono::steady_clock::now();
    // The obstacle set describes the world this rebuild is about to produce, so it starts empty
    // here rather than being patched: a stale solid is a character walking round nothing, and a
    // missing one is a character walking through a tree.
    obstacles_ = std::make_shared<spatial::ObstacleField>();
    scene_.meshes.clear();
    scene_.textures.clear();
    scene_.entities.clear();
    // ADR-086: rebuilt from the nodes' assets below; ADR-3248: and each goes on from where it was
    std::vector<SkinnedRig> rigsBefore = std::exchange(scene_.rigs, {});
    std::uint64_t newestPalette = 0;
    for (const SkinnedRig& rig : rigsBefore) {
        newestPalette = std::max(newestPalette, rig.paletteVersion);
    }
    const std::vector<std::shared_ptr<const RigAnalysis>> analysesBefore = std::exchange(rigAnalyses_, {});
    scene_.particles.clear();
    scene_.procedurals.clear();
    scene_.fields.fields.clear();
    scene_.fields.grids.clear();
    // Simulated grids (ADR-032) are scene-level, not nodes: they have no transform of their own
    // (their bounds are world space) and are referenced by name from Grid fields.
    for (const spatial::GridField& src : grids_) {
        spatial::GridField g = src;
        g.name = sanitise(prefix_) + src.name;
        if (!g.injectField.empty()) {
            g.injectField = sanitise(prefix_) + src.injectField;
        }
        if (!g.velocityField.empty()) {
            g.velocityField = sanitise(prefix_) + src.velocityField;
        }
        scene_.fields.grids.push_back(std::move(g));
    }
    scene_.splines.splines.clear();
    scene_.sdfs.clear();
    // ADR-1109: the hero nodes, sorted, for the entity bands' exemption from the live draw-distance lever.
    heroNodes_.clear();
    for (const auto& nodePtr : nodes_) {
        if (importanceOfNode(*nodePtr) == Importance::Hero) {
            heroNodes_.push_back(nodePtr->name);
        }
    }
    std::sort(heroNodes_.begin(), heroNodes_.end());
    // Terrain grounds first: the generated ground material has to exist before the programs are
    // copied into the scene, or the terrain names a program that is not there until the next
    // rebuild -- which, for a scene that rebuilds once, is never. Generating it here rather than
    // in the node loop is the whole of that fix.
    for (const auto& nodePtr : nodes_) {
        const CompositionNode& node = *nodePtr;
        // The generated ground program is a *fallback*: it is built only for a terrain that names
        // no program of its own, and the chunks take it only on the same condition. So a terrain
        // that authors both a material program and a ground glow gets the program and silently
        // loses the glow -- `groundGlow`, `groundGlowScale`, `groundGlowCoverage`,
        // `groundGlowColor` and `groundMottle` all live in the generated program, which for this
        // terrain is never built and would not be evaluated if it were.
        //
        // Found by measurement rather than by reading: setting `groundGlow` to 5.0 on Glowmere's
        // valley produced a byte-identical frame, as did turning `groundMottle` off. Five authored
        // settings that parse, validate, and reach nothing.
        //
        // A diagnostic rather than a mechanism, which is what ADR-160 and ADR-161 both concluded
        // about this exact shape: name the two things that disagree, rather than inventing a
        // composition rule between an authored program and a generated one.
        if (node.kind == NodeKind::Terrain && !node.terrainMaterial.program.empty() &&
            node.terrain.groundGlow > 0.0f && !node.terrainGroundWarned) {
            nodePtr->terrainGroundWarned = true;
            log::warn("terrain '{}': groundGlow {:.3g} is carried by the generated ground material, "
                      "and this terrain draws with the authored program '{}' instead -- so the glow, "
                      "its scale, its coverage, its colour and groundMottle all do nothing. Clear "
                      "the program to use the generated material, or author the glow into '{}'.",
                      node.name, node.terrain.groundGlow, node.terrainMaterial.program,
                      node.terrainMaterial.program);
        }
        const bool texturedGround = node.kind == NodeKind::Terrain && !node.materialTextures.empty();
        if (texturedGround && !node.terrainMaterial.program.empty() && !node.terrainGroundWarned) {
            nodePtr->terrainGroundWarned = true;
            log::warn("terrain '{}': its ground and rock maps (materialTextures) do nothing while it draws with the authored "
                      "program '{}'; clear the program to use them",
                      node.name, node.terrainMaterial.program);
        }
        if (node.kind != NodeKind::Terrain || !node.terrainMaterial.program.empty() ||
            (node.worldMap.biomes.empty() && !texturedGround)) {
            continue;
        }
        const auto install = [&](const std::string& name, MaterialProgram mp) {
            if (auto v = mp.validate(); !v) {
                log::warn("terrain '{}': generated material '{}': {}", node.name, name, v.error().message);
                return;
            }
            const auto existing = std::find_if(materialPrograms_.begin(), materialPrograms_.end(),
                                               [&](const MaterialProgram& p) { return p.name == name; });
            if (existing != materialPrograms_.end()) {
                *existing = std::move(mp); // a retuned palette repaints on the next rebuild
            } else {
                materialPrograms_.push_back(std::move(mp));
            }
        };
        if (texturedGround) {
            const auto layerOf = [](const CompositionNode::MaterialTextures& m) {
                world::TerrainMapLayer layer;
                layer.baseColor = m.baseColor;
                layer.normal = m.normal;
                layer.orm = m.orm;
                layer.normalDirectX = m.normalDirectX;
                layer.height = m.height; // ADR-3150
                layer.heightDepth = m.heightDepth >= 0.0f ? m.heightDepth : kDefaultHeightDepth;
                if (m.tileMetres > 0.0f) {
                    layer.tileMetres = m.tileMetres;
                }
                if (m.antiTiling >= 0.0f) {
                    layer.antiTiling = m.antiTiling;
                }
                return layer;
            };
            world::TerrainMapLayer groundLayer;
            world::TerrainMapLayer rockLayer;
            bool haveRock = false;
            world::TerrainRockBlend blend;
            for (const CompositionNode::MaterialTextures& m : node.materialTextures) {
                if (m.material == "ground") {
                    groundLayer = layerOf(m);
                } else if (m.material == "rock") {
                    rockLayer = layerOf(m);
                    haveRock = !m.empty();
                    if (m.slope.x >= 0.0f) {
                        blend.slope = m.slope;
                    }
                    if (m.cover >= 0.0f) { // ADR-3150
                        blend.cover = m.cover;
                    }
                    if (m.blendSoftness >= 0.0f) {
                        blend.softness = m.blendSoftness;
                    }
                }
            }
            if (node.terrain.groundGlow > 0.0f && !node.terrainGroundWarned) {
                nodePtr->terrainGroundWarned = true;
                log::warn("terrain '{}': its ground is drawn from its ground and rock maps, so groundGlow, its colour and "
                          "groundMottle do nothing",
                          node.name);
            }
            MaterialProgram textured = world::terrainTexturedMaterialProgram(
                terrainGroundProgramName(node.name), groundLayer, haveRock ? &rockLayer : nullptr, blend);
            // Resolved here, in the program the composition keeps: the per-frame copy of own programs' parameters
            // (applyMaterialProgramParameters) rewrites the scene's copy from this one, and a path resolved only
            // there would be lost on the next frame.
            for (MaterialTexture& texture : textured.textures) {
                texture.resolvedPath = registry_.resolve(texture.path).lexically_normal();
                if (!texture.alphaPath.empty()) { // ADR-3150: the height map in its alpha
                    texture.resolvedAlphaPath = registry_.resolve(texture.alphaPath).lexically_normal();
                }
            }
            install(terrainGroundProgramName(node.name), std::move(textured));
            continue;
        }
        install(terrainGroundProgramName(node.name),
                world::terrainMaterialProgram(node.worldMap.biomes, terrainGroundProgramName(node.name),
                                              node.terrain.groundMottle, node.terrain.groundGlow,
                                              node.terrain.groundGlowScale, node.terrain.groundGlowCoverage,
                                              node.terrain.groundGlowColor));
        // ADR-099: water no longer runs a material program -- it has its own pipeline, and the
        // program it used to run could not reach the scene depth its shoreline is made of. The
        // name survives as the key `Scene::waters` is addressed by; installing a program under it
        // would spend one of the eight material-program slots on something nothing evaluates.
    }
    scene_.materialPrograms.clear();
    scene_.waters.clear();
    scene_.terrainGround = world::TerrainGround{};
    ownMaterialCount_ = materialPrograms_.size();
    for (const MaterialProgram& src : materialPrograms_) {
        MaterialProgram mp = src;
        mp.name = sanitise(prefix_) + src.name;
        prefixFieldReferences(mp, sanitise(prefix_));
        scene_.materialPrograms.push_back(std::move(mp));
    }
    scene_.lights.clear();
    scene_.cameras.clear();
    scene_.meshLods.clear();
    ranges_.clear();
    ranges_.reserve(nodes_.size());

    // Each unique asset's meshes and textures are stored once; instances share them by offset.
    // ADR-2110: an asset's mesh offset and its textures' ids in this scene (shared by source file across assets)
    std::map<std::string, std::pair<MeshId, std::vector<TextureId>>> assetOffsets;
    TextureSharing textureSharing;

    // Imported-mesh resolution, shared by procedural nodes and by terrain's scatter layers: load
    // the asset once, share its meshes and textures with anything else that names it, merge it into
    // one mesh for instancing and take its material.
    // Loads an asset and returns one part per material it uses, with the parts' texture references
    // remapped into this scene. Empty when the asset itself failed to load, which is a warning and
    // not an error: the object keeps whatever source it had.
    const auto resolveMeshParts = [&](const std::string& assetPath,
                                      const std::string& owner) -> std::vector<AssetPart> {
        auto loaded = registry_.loadScene(assetPath);
        if (!loaded) {
            log::warn("'{}': mesh asset '{}': {}", owner, assetPath, loaded.error().message);
            return {};
        }
        const assets::SceneAsset& asset = **loaded;
        const std::string key = asset.path.string();
        auto it = assetOffsets.find(key);
        if (it == assetOffsets.end()) {
            const auto meshOffset = static_cast<MeshId>(scene_.meshes.size());
            for (const auto& mesh : asset.scene.meshes) {
                scene_.meshes.push_back(mesh);
            }
            it = assetOffsets.emplace(key, std::make_pair(meshOffset,
                                                          textureSharing.add(scene_.textures, asset.scene.textures)))
                     .first;
        }
        std::vector<AssetPart> parts = assetMaterialParts(asset);
        for (AssetPart& part : parts) {
            remapMaterialTextures(part.material, it->second.second);
        }
        if (parts.size() > 1) {
            log::info("'{}': mesh asset '{}' carries {} materials; one instanced draw each", owner,
                      assetPath, parts.size());
        }
        return parts;
    };

    for (const auto& nodePtr : nodes_) {
        // Non-const because a Gltf node records which rigs the flatten gave it (ADR-086); nothing
        // else in this loop writes to the node.
        CompositionNode& node = *nodePtr;
        NodeRange range;
        range.firstEntity = scene_.entities.size();
        range.firstParticle = scene_.particles.size();
        const std::size_t firstProcedural = scene_.procedurals.size(); // ADR-1097
        const Transform nodeT = nodeWorldTransform(node);
        const bool visible = nodeVisible(node);

        switch (node.kind) {
        case NodeKind::Gltf: {
            if (!node.sceneAsset) {
                break;
            }
            const assets::SceneAsset& asset = *node.sceneAsset;
            const std::string key = asset.path.string();
            auto it = assetOffsets.find(key);
            if (it == assetOffsets.end()) {
                const auto firstMesh = static_cast<MeshId>(scene_.meshes.size());
                for (const auto& mesh : asset.scene.meshes) {
                    scene_.meshes.push_back(mesh);
                }
                it = assetOffsets.emplace(key, std::make_pair(firstMesh, textureSharing.add(scene_.textures,
                                                                                            asset.scene.textures)))
                         .first;
            }
            const MeshId meshOffset = it->second.first;
            const std::vector<TextureId>& textureTable = it->second.second;
            // ADR-351: the coarser rungs, when this node asked for them. Built once per (asset,
            // asset version, ladder) and shared by every node that asks for the same thing.
            //
            // The chain is attached to the *asset's* meshes, which every node on that asset shares,
            // so two nodes on one asset asking for different ladders would be asking one MeshId for
            // two answers. The first one to ask wins and the second is told why, rather than the
            // two silently overwriting each other on alternate flattens.
            if (node.lod.enabled) {
                const auto built = lodChainsFor(asset, node.lod, node.name);
                for (const MeshLodChain& chain : *built) {
                    MeshLodChain moved = chain;
                    moved.base += meshOffset;
                    const auto existing =
                        std::find_if(scene_.meshLods.begin(), scene_.meshLods.end(),
                                     [&](const MeshLodChain& c) { return c.base == moved.base; });
                    if (existing != scene_.meshLods.end()) {
                        if (existing->levels.size() != moved.levels.size()) {
                            log::warn("node '{}': mesh {} already has a {}-rung LOD chain from another "
                                      "node on the same asset; this node's {}-rung ladder is ignored",
                                      node.name, moved.base, existing->levels.size(),
                                      moved.levels.size());
                        }
                        continue;
                    }
                    scene_.meshLods.push_back(std::move(moved));
                }
            }
            // ADR-086: rigs are copied per node instance, not per asset. Two nodes on the same
            // character file are two characters, and they must be able to be doing different
            // things; sharing one pose between them is the bug, not the saving.
            const auto rigOffset = static_cast<RigId>(scene_.rigs.size());
            range.firstRig = scene_.rigs.size();
            bool carriedOn = node.rigs.size() == asset.scene.rigs.size() && !node.rigs.empty();
            for (const SkinnedRig& src : asset.scene.rigs) {
                SkinnedRig rig = src;
                rig.name = node.name + "/" + src.name;
                // All four rungs, not two. `nearDistance` and `farHz` used to keep the rig's
                // compiled-in defaults whatever the scene said, so a node asking for 30 Hz was
                // quietly served 20 past fifteen metres by a ceiling it could not name.
                rig.updateHz = node.animation.updateHz;
                rig.nearDistance = node.animation.nearDistance;
                rig.farHz = node.animation.farHz;
                rig.cullDistance = node.animation.cullDistance;
                // ADR-300. Bound here, against this rig's own skeleton and clips, because that is
                // the only place both the authored names and the asset that has to carry them are
                // in scope. Every problem is logged with the node's name on it: a mask that named a
                // joint the rig does not have used to be indistinguishable from a mask that did
                // nothing because nothing asked it to, which is the same failure as a socket
                // returning `true` on its fallback (ADR-274).
                // ADR-546/547, bound here for the same reason the layers are: the authored names
                // and the asset that has to carry them are only both in scope at this point.
                if (!node.animation.contacts.empty()) {
                    rig.contactJoints.clear();
                    for (const std::string& joint : node.animation.contacts) {
                        if (rig.skeleton.find(joint) < 0) {
                            log::warn("node '{}' rig '{}': contact joint '{}' is not in this rig, so no "
                                      "clip will be analysed for it",
                                      node.name, src.name, joint);
                            continue;
                        }
                        rig.contactJoints.push_back(ContactJoint{joint, ContactKind::Foot});
                    }
                    if (!rig.contactJoints.empty()) {
                        ContactSettings contactSettings;
                        contactSettings.mode = node.animation.contactMode;
                        const std::uint32_t cyclic = rig.analyse(contactSettings, analysesBefore, rigAnalyses_);
                        if (cyclic == 0) {
                            log::warn("node '{}' rig '{}': none of its {} clip(s) came back cyclic, so "
                                      "phase matching has nothing to align to",
                                      node.name, src.name, rig.clips.size());
                        }
                    }
                }
                if (node.animation.matchPhase) {
                    rig.player.setMatchPhase(true);
                }
                rig.player.inertializeHalflife = node.animation.inertialize;
                if (!node.animation.layers.empty() || node.animation.bodyCompensation.enabled) {
                    // ADR-544. Set BEFORE `bind`, because `bind` is what resolves the body joint
                    // against this rig and reports a name it does not carry.
                    rig.layers.setBodyCompensation(node.animation.bodyCompensation);
                    for (const std::string& problem :
                         rig.layers.bind(node.animation.layers, rig.skeleton, rig.clips)) {
                        log::warn("node '{}' rig '{}': {}", node.name, src.name, problem);
                    }
                }
                // ADR-337, bound in the same place and for the same reason: the authored clip
                // name and the asset that has to carry it are only both in scope here.
                if (!node.animation.rootMotion.empty()) {
                    for (const std::string& problem :
                         rig.rootMotion.bind(node.animation.rootMotion, rig.skeleton, rig.clips)) {
                        log::warn("node '{}' rig '{}': {}", node.name, src.name, problem);
                    }
                }
                const std::size_t nth = scene_.rigs.size() - range.firstRig;
                if (nth < node.rigs.size() && node.rigs[nth] < rigsBefore.size() && rig.carryOn(rigsBefore[node.rigs[nth]])) {
                    rig.paletteVersion = ++newestPalette; // another rig may have had this place
                } else {
                    carriedOn = false;
                }
                scene_.rigs.push_back(std::move(rig));
            }
            range.rigCount = scene_.rigs.size() - range.firstRig;
            // Two ladders, and nothing used to say when they disagreed.
            //
            // A character has two distance policies: this one, which decides whether its skeleton is
            // posed, and the entity's behaviour LOD, which decides whether it is simulated at all.
            // They are separately authored and legitimately different -- posing is joints x
            // instances of CPU and simulating is a path query -- but one ordering of them is always
            // wrong. If the rig stops being posed *nearer* than the entity stops walking, the band
            // between them draws a character travelling across the world in a frozen pose. Glowmere
            // shipped exactly that: the wanderer is simulated to 320 m and was posed to 220 m, and
            // the hundred metres in between are where "he slides" and "his animation stops when I
            // zoom out" both come from.
            //
            // A warning rather than a clamp, because which number is wrong is an art decision: the
            // fix may be to pose further, or to stop simulating sooner. Naming both numbers is what
            // lets somebody make it.
            if (range.rigCount > 0 && node.animation.cullDistance > 0.0f) {
                const auto desc = std::find_if(entityDescs_.begin(), entityDescs_.end(),
                                               [&](const entity::EntityDesc& d) { return d.node == node.name; });
                if (desc != entityDescs_.end() && desc->cullDistance > node.animation.cullDistance) {
                    log::warn("'{}': the rig stops being posed at {:.0f} m but the entity keeps "
                              "simulating to {:.0f} m; between them the character travels in a "
                              "frozen pose",
                              node.name, node.animation.cullDistance, desc->cullDistance);
                }
            }
            node.rigs.clear();
            for (std::size_t r = 0; r < range.rigCount; ++r) {
                node.rigs.push_back(rigOffset + static_cast<RigId>(r));
            }
            // Re-apply the node's request to the fresh rigs, at the timeline second it was first
            // made: a rebuild must not restart a walk cycle, so `animationAppliedAt` is kept. One that
            // goes on has had it, and a behaviour may have changed its rate since.
            node.animationPushed = node.animationPushed && carriedOn;
            // ADR-2020: what each of the node's water materials took, for its WaterSurface and its one info line.
            struct WaterTally {
                std::size_t entities = 0;
                std::size_t triangles = 0;
                float yLo = std::numeric_limits<float>::max();
                float yHi = std::numeric_limits<float>::lowest();
            };
            std::vector<WaterTally> waterTally(node.waterMaterials.size());
            std::map<std::pair<MeshId, std::uint64_t>, MeshId> tiledMeshes; // a tiled material's UV-scaled copies
            std::map<MeshId, MeshId> lanedMeshes; // ADR-3199: modelled water with a current, and its copy with lanes
            for (const Entity& src : asset.scene.entities) {
                Entity e = src;
                offsetEntityIds(e, meshOffset, 0);
                remapEntityTextures(e, textureTable); // ADR-2110
                if (e.rig != kInvalidRig) {
                    e.rig += rigOffset;
                }
                e.name = node.name + "/" + src.name;
                e.transform = compose(nodeT, src.transform);
                e.visible = visible && src.visible;
                bool mapsApplied = false;
                if (!node.materialTextures.empty() && !src.materialName.empty()) {
                    const auto mt = std::ranges::find_if(node.materialTextures,
                                                         [&](const CompositionNode::MaterialTextures& m) { return m.material == src.materialName; });
                    if (mt != node.materialTextures.end()) {
                        mapsApplied = true;
                        applyMaterialTextures(registry_, *mt, node.name, scene_, textureSharing, e, tiledMeshes,
                                              node.materialTextureProblems);
                    }
                }
                if (!node.program.empty()) {
                    // ADR-1572: from the flatten on, not only the first per-frame application, so a question asked
                    // of the scene before the first frame (route liveness: which programs a surface names) sees it
                    e.material.program = prefixed(sanitise(prefix_), node.program);
                }
                // ADR-2020: a material the node names in `waterMaterials` is drawn as water, set up exactly as a
                // terrain's water chunk is -- its own style, a fresh material whose `program` is only the name the
                // draw finds its WaterSurface by, double-sided, no shadow. The node's `program` and `roughnessScale`
                // do not reach it. A skinned entity keeps the asset's material: the water pipeline draws a static
                // sheet, and a posed one would be drawn at its bind pose.
                if (!node.waterMaterials.empty() && !src.materialName.empty()) {
                    const auto wm = std::ranges::find_if(
                        node.waterMaterials,
                        [&](const CompositionNode::WaterMaterial& m) { return m.material == src.materialName; });
                    if (wm != node.waterMaterials.end() && wm->settings.enabled) {
                        WaterTally& tally = waterTally[static_cast<std::size_t>(wm - node.waterMaterials.begin())];
                        const MeshData& mesh = scene_.meshes[e.mesh];
                        if (e.rig != kInvalidRig || mesh.skinned()) {
                            if (!node.waterMaterialsLogged) {
                                log::warn("gltf node '{}': water material '{}': entity '{}' is skinned; skipped, it "
                                          "keeps the asset's material",
                                          node.name, wm->material, e.name);
                            }
                        } else {
                            e.style = MeshStyle::Water;
                            e.material = Material{};
                            e.material.baseColor = wm->settings.shallowColor;
                            e.material.roughness = wm->settings.roughness;
                            e.material.metallic = 0.0f;
                            e.material.doubleSided = true;
                            e.material.program =
                                prefixed(sanitise(prefix_), gltfWaterProgramName(node.name, wm->material));
                            e.material.surfaceClass = SurfaceClass::Water; // ADR-256
                            e.castsShadow = false;
                            if (wm->settings.flow > 0.0f) { // ADR-3199: a current needs lanes, which a model has not
                                auto laned = lanedMeshes.find(e.mesh);
                                if (laned == lanedMeshes.end()) {
                                    MeshData copy = mesh; // another node may draw the same model as something else
                                    MeshId id = e.mesh;
                                    if (laneModelledSheet(copy)) {
                                        id = static_cast<MeshId>(scene_.meshes.size());
                                        scene_.meshes.push_back(std::move(copy));
                                    }
                                    laned = lanedMeshes.emplace(e.mesh, id).first;
                                }
                                e.mesh = laned->second;
                            }
                            ++tally.entities;
                            const MeshData& drawn = scene_.meshes[e.mesh];
                            tally.triangles += drawn.indices.size() / 3;
                            if (!node.waterMaterialsLogged) {
                                const glm::mat4 m = e.transform.matrix();
                                for (const Vertex& v : drawn.vertices) {
                                    const float y = (m * glm::vec4(v.position, 1.0f)).y;
                                    tally.yLo = std::min(tally.yLo, y);
                                    tally.yHi = std::max(tally.yHi, y);
                                }
                            }
                        }
                    }
                }
                scene_.entities.push_back(std::move(e));
                range.restTransforms.push_back(src.transform);
                // A material whose maps were replaced rests at the roughness they left (1 under an ORM map), so the
                // node's per-frame roughness scale multiplies that and not the factor the maps replaced.
                range.restRoughness.push_back(mapsApplied ? scene_.entities.back().material.roughness : src.material.roughness);
            }
            for (std::size_t w = 0; w < node.waterMaterials.size(); ++w) {
                const CompositionNode::WaterMaterial& wm = node.waterMaterials[w];
                const WaterTally& tally = waterTally[w];
                if (!wm.settings.enabled || tally.entities == 0) {
                    continue; // an unmatched name was reported when the asset loaded; a skinned-only one above
                }
                WaterSurface surface;
                surface.program = prefixed(sanitise(prefix_), gltfWaterProgramName(node.name, wm.material));
                surface.settings = wm.settings;
                // The vertex's normal is the water's flow lane (water.wgsl: xz the direction, y the speed as a
                // multiple of this). An imported sheet's normal is its surface normal, so a flat lake reads as
                // direction zero (the shader's +X fallback) at a multiple of 1: this is then the lake's whole drift,
                // and the terrain's still-water floor is the honest number for a body with no current. ADR-3182: a
                // sheet with a `flow` runs at it -- a sheet made from a path carries lanes in multiples of it, so
                // its steps and narrows run faster and its banks slower.
                surface.fastestFlow = wm.settings.flow > 0.0f ? wm.settings.flow : 0.05f;
                surface.writesIds = true; // ADR-2021: the lake is an object of the asset; its pixels are its own
                scene_.waters.push_back(std::move(surface));
                if (!node.waterMaterialsLogged) {
                    log::info("gltf node '{}': water material '{}' -> {} entity(ies), {} triangles, bounds y "
                              "[{:.2f}..{:.2f}], cinematic={} (ssr {:g}, skyMirror {:g})",
                              node.name, wm.material, tally.entities, tally.triangles, tally.yLo, tally.yHi,
                              wm.settings.cinematic() ? "yes" : "no", wm.settings.ssr, wm.settings.skyMirror);
                }
            }
            node.waterMaterialsLogged = true;
            range.firstLight = scene_.lights.size();
            for (const PunctualLight& src : asset.scene.lights) {
                PunctualLight light = src;
                light.name = node.name + "/" + src.name;
                light.position = transformPoint(nodeT, src.position);
                light.direction = transformDirection(nodeT, src.direction);
                // The asset's own numbers, kept so the per-frame scale multiplies the authored value
                // rather than compounding on last frame's.
                range.restLightIntensity.push_back(light.intensity);
                range.restLightColor.push_back(light.color);
                scene_.addLight(std::move(light));
            }
            range.lightCount = scene_.lights.size() - range.firstLight;
            break;
        }
        case NodeKind::Orb: {
            const MeshId mesh = scene_.addMesh(makeIcosphere(1.0f, 3));
            Entity& orb = scene_.addEntity(node.name, mesh);
            orb.style = MeshStyle::Lit;
            // The built-in look, and then whatever the node authored over it. The defaults used to
            // be the whole story and a `material` block on an orb did nothing at all.
            orb.material.baseColor = glm::vec3(0.75f, 0.2f, 0.9f);
            orb.material.emissiveColor = glm::vec3(0.9f, 0.45f, 1.0f);
            orb.material.emissiveIntensity = 0.15f;
            orb.material.roughness = 0.35f;
            if (node.materialAuthored) {
                orb.material = node.terrainMaterial;
            }
            orb.transform = nodeT;
            orb.visible = visible;
            range.restTransforms.emplace_back();
            range.restRoughness.push_back(orb.material.roughness);
            break;
        }
        case NodeKind::Group:
            // Nothing. A group is a transform its children read through nodeWorldTransform(), and a
            // transform that draws is not a group -- an artist who has to hide the handle of every
            // group they made has been given a chore rather than a tool. Its selection outline and
            // its gizmo are drawn by the editor, over the frame, where they cannot be rendered into
            // an offline take by accident.
            break;
        case NodeKind::Grid: {
            const MeshId mesh = scene_.addMesh(makePlane(12.0f, 48));
            Entity& grid = scene_.addEntity(node.name, mesh);
            grid.style = MeshStyle::Grid;
            grid.transform = nodeT;
            grid.visible = visible;
            range.restTransforms.emplace_back();
            range.restRoughness.push_back(0.5f);
            break;
        }
        case NodeKind::City: {
            // ADR-100. The node carries `CitySettings`; the plan and the placements are derived
            // here on every rebuild, because a scatter cloud is runtime state and is not serialised.
            // Exactly the arrangement the terrain node uses for its ecology, and for the same
            // reason: the description survives a save, the placements are made again from it.
            CompositionNode& mutableNode = *nodePtr;
            auto plan = world::planCity(node.city);
            if (!plan) {
                log::warn("city '{}': {}", node.name, plan.error().message);
                break;
            }
            const std::filesystem::path manifest =
                node.cityLibrary.empty() ? std::filesystem::path{} : registry_.resolve(node.cityLibrary);
            if (manifest.empty()) {
                log::warn("city '{}': no tiling library named; nothing to place with", node.name);
                break;
            }
            auto library = assets::AssetLibrary::loadFile(manifest);
            if (!library) {
                log::warn("city '{}': {}", node.name, library.error().message);
                break;
            }
            const world::CityLibrary roles = world::CityLibrary::fromTags(*library);
            // The ground, when this scene has one. A city on a terrain sits on it; a city on its own
            // sits at y = 0, which is what an empty project gets and is a usable first frame.
            std::optional<world::TerrainQuery> ground;
            for (const auto& other : nodes_) {
                if (other->kind == NodeKind::Terrain) {
                    ground = world::terrainQuery(other->worldMap, &other->ecology, heroes_);
                    break;
                }
            }
            auto placed = world::placeCity(*plan, roles, *library, ground ? &*ground : nullptr);
            if (!placed) {
                log::warn("city '{}': {}", node.name, placed.error().message);
                break;
            }
            for (const world::CityPlacement& placement : placed->placements) {
                const assets::AssetDescriptor* asset = library->find(placement.asset);
                if (asset == nullptr || placement.cloud == nullptr) {
                    continue;
                }
                // The mesh itself, resolved the way an ecology layer's is. Setting `source.asset`
                // alone names a file and generates nothing: the registry has to load it and the
                // parts have to be attached, which is what this shares with the terrain path.
                const std::string assetPath =
                    (manifest.parent_path() / asset->file).lexically_normal().string();
                const std::vector<AssetPart> parts =
                    resolveMeshParts(assetPath, "city '" + node.name + "'");
                if (parts.empty() || parts[0].mesh == nullptr) {
                    continue;
                }
                ProceduralGeometry pg;
                pg.name = sanitise(prefix_) + node.name + "_" + placement.asset;
                pg.source.kind = PrimitiveKind::Mesh;
                pg.source.asset = assetPath;
                pg.source.assetMesh = parts[0].mesh;
                if (parts[0].hasMaterial) {
                    pg.material = parts[0].material;
                }
                pg.distribution.kind = DistributionKind::Scatter;
                pg.distribution.scatterCloud = placement.cloud;
                pg.distribution.scatterHash =
                    static_cast<std::uint64_t>(node.city.seed) * 0x9E3779B97F4A7C15ull ^
                    std::hash<std::string>{}(placement.asset);
                pg.visible = visible;
                pg.sourceTransform = nodeT;
                // Culling and the LOD ladder on, for the same reason a scatter layer has them: a
                // city is thousands of instances and every one of them off screen is free only if
                // something is asked to check.
                pg.lod.cull = true;
                // An asset with more than one material becomes one object per material over the
                // *same* cloud, which is the arrangement the scatter path already uses. Without it
                // a two-material kerb draws only half of itself.
                std::vector<ProceduralGeometry> subs;
                for (std::size_t part = 1; part < parts.size(); ++part) {
                    if (parts[part].mesh == nullptr) {
                        continue;
                    }
                    ProceduralGeometry sub = pg;
                    sub.name = pg.name + fmt::format("_m{}", part);
                    // ADR-108: one spatial instance set, shared with part 0.
                    sub.partOf = pg.name;
                    sub.source.assetPart = static_cast<int>(part);
                    sub.source.assetMesh = parts[part].mesh;
                    if (parts[part].hasMaterial) {
                        sub.material = parts[part].material;
                    }
                    subs.push_back(std::move(sub));
                }
                scene_.procedurals.push_back(std::move(pg));
                for (ProceduralGeometry& sub : subs) {
                    scene_.procedurals.push_back(std::move(sub));
                }
            }
            mutableNode.cityCells = plan->cells.size();
            log::info("city '{}': {} x {} cells, {} piece(s), {} instance(s){}", node.name,
                      plan->width, plan->depth, placed->placements.size(), placed->instanceCount(),
                      placed->undressed.empty() ? std::string{} : [&placed] {
                          std::string list;
                          for (const std::string& kind : placed->undressed) {
                              list += (list.empty() ? "" : ", ") + kind;
                          }
                          return " -- nothing tagged for: " + list;
                      }());
            break;
        }
        case NodeKind::Terrain: {
            // Scatter layers are ordinary procedural objects whose placements happen to have come
            // from an ecology pass rather than from a formula (ADR-048). Everything downstream --
            // instancing, GPU culling, LOD, variation, the material -- is the machinery an imported
            // mesh already gets, which is the whole reason the ecology emits a cloud instead of a
            // new kind of drawable.
            std::vector<world::GlowCluster> nodeGlow;
            std::unordered_map<std::string, std::shared_ptr<spatial::PointCloud>> habitats;
            // Everything this terrain produces is a pure function of these five -- the water settings
            // among them since ADR-099, because the surface mesh bakes its flow lanes into the
            // vertices, so a flow an author retunes has to move the key. A rebuild caused by
            // anything else -- a node placed, a material program added, an HDR swapped -- reuses
            // what the last one made (ADR-092); a change to any of them moves the key and the
            // terrain is built again, with nothing to remember to invalidate. The ecology light's
            // gain is not one of them since ADR-905: it is a per-frame parameter, and the glow it
            // scales is reduced whether or not it is zero.
            CompositionNode& mutableNode = *nodePtr;
            const std::uint64_t terrainKey =
                node.worldMap.structuralHash() ^ (node.terrain.structuralHash() * 0x9E3779B97F4A7C15ull) ^
                (node.ecology.structuralHash() * 0xC2B2AE3D27D4EB4Full) ^
                (static_cast<std::uint64_t>(ecologyGlowCell_ * 1024.0f) * 0x27D4EB2F165667C5ull) ^
                (node.waterFlow.structuralHash() * 0x85EBCA77C2B2AE63ull);
            // AVGEN_NO_TERRAIN_CACHE=1 turns the reuse off, so the claim "placing a node used to
            // cost a whole terrain" can be measured rather than believed. A benchmark whose
            // baseline has to be reconstructed by reverting a commit is a benchmark nobody re-runs.
            static const bool cacheDisabled = std::getenv("AVGEN_NO_TERRAIN_CACHE") != nullptr;
            const bool reuseTerrain = !cacheDisabled && mutableNode.terrainProducts.usable(terrainKey);
            CompositionNode::TerrainProducts fresh;
            fresh.hash = terrainKey;
            bool reusedProducts = false;
            std::size_t layerIndex = 0;
            range.ecologyFirst = scene_.procedurals.size();
            for (const world::ScatterLayer& layer : node.ecology.layers) {
                std::span<const glm::vec3> anchors;
                if (layer.proximity) {
                    const auto found = habitats.find(layer.proximity->layer);
                    if (found != habitats.end()) {
                        anchors = found->second->positions();
                    }
                }
                std::shared_ptr<spatial::PointCloud> cloud;
                if (reuseTerrain && layerIndex < mutableNode.terrainProducts.clouds.size()) {
                    // A shared_ptr, so reuse is free rather than a copy of a quarter of a million
                    // placements. The cloud is immutable once scattered, and the procedural object
                    // below already holds it by the same pointer.
                    cloud = mutableNode.terrainProducts.clouds[layerIndex];
                } else {
                    cloud = std::make_shared<spatial::PointCloud>(
                        world::scatter(node.worldMap, layer, anchors, node.ecology.clearances));
                }
                ++layerIndex;
                fresh.clouds.push_back(cloud);
                habitats.emplace(layer.name, cloud);
                if (cloud->count() == 0) {
                    log::warn("terrain '{}': scatter '{}' placed nothing", node.name, layer.name);
                    continue;
                }
                // One part per material the asset uses (ADR-044). Each becomes its own procedural
                // object -- same cloud, same seed, same variation, same wind -- so the parts stay
                // registered with each other and each is drawn with its own material.
                const std::vector<AssetPart> parts = resolveMeshParts(layer.asset, node.name);
                const auto [assetLo, assetHi] = partsBounds(parts);
                // Per-instance obstacles (ADR-093, §5). Built here, and only here, because this is
                // the one place that holds the layer, its placements and the asset's own bounds at
                // the same time -- `ClearanceField` can say "trees about fourteen metres tall grow
                // around here" and never "there is a trunk at this spot", which is why a character
                // could walk through one. The policy decides what is scenery: 120,000 grass
                // instances cost one comparison and produce nothing.
                {
                    const glm::vec3 extent = assetHi - assetLo;
                    const float assetHeight = std::max(extent.y, 1e-3f);
                    // Horizontal radius over height, unit-free, so the layer's own normalisation
                    // does not have to be unpicked here.
                    const float aspect = std::max(extent.x, extent.z) * 0.5f / assetHeight;
                    const std::size_t added = entity::obstaclesFromScatter(
                        layer, *cloud, aspect, assetHeight, entity::ObstaclePolicy{}, *obstacles_);
                    if (added > 0) {
                        log::info("terrain '{}': scatter '{}' contributed {} navigation obstacles ({})",
                                  node.name, layer.name, added,
                                  spatial::obstacleTypeName(entity::classifyScatterLayer(layer)));
                    } else if (layer.navigation != world::ScatterNavigation::Auto) {
                        // A declaration that produced nothing is a thing an author asked for and
                        // did not get, and this project has found too many of those by accident
                        // (ADR-196). `passable` producing nothing is the point; `blocks` producing
                        // nothing means the layer placed nothing, and either way it is said out
                        // loud. Only ever reached by a scene that set the key, so every log a
                        // scene written before it existed prints is byte-identical.
                        log::info("terrain '{}': scatter '{}' declared navigation '{}': "
                                  "contributed no navigation obstacles",
                                  node.name, layer.name,
                                  world::scatterNavigationName(layer.navigation));
                    }
                }
                ProceduralGeometry pg;
                pg.name = scatterObjectName(sanitise(prefix_) + node.name, layer.name);
                pg.source.kind = PrimitiveKind::Mesh;
                pg.source.asset = layer.asset;
                pg.source.meshBudget = layer.meshBudget;
                pg.distribution.kind = DistributionKind::Scatter;
                pg.distribution.scatterCloud = cloud;
                pg.distribution.scatterHash = layer.structuralHash() ^ node.worldMap.structuralHash();
                if (layer.proximity) {
                    pg.distribution.scatterHash ^= node.ecology.structuralHash();
                }
                pg.visible = visible;
                pg.castsShadow = layer.castsShadow;
                // The LOD ladder, switched on. It defaults to a single level, which for a scatter
                // means every instance the frustum keeps draws its full-resolution mesh however
                // small it is on screen -- 6,000 surviving instances were submitting twelve million
                // triangles, and the mesh budgets were being applied to a level nothing else used.
                // The thresholds are projected radii in pixels, so they hold at any resolution.
                pg.lod.cull = true;
                pg.lod.maxDistance =
                    layer.viewDistance > 0.0f ? layer.viewDistance : node.terrain.viewDistance;
                pg.lod.lodCount = scene::kMaxLodLevels;
                pg.lod.lodByScreenSize = true;
                pg.lod.lodDistances[0] = 28.0f; // full mesh above 28 px of radius
                pg.lod.lodDistances[1] = 11.0f; // half-resolution below that
                pg.lod.lodDistances[2] = 4.0f;  // a billboard, then a dot
                pg.lod.minScreenRadius = layer.minScreenRadius;
                if (!parts.empty()) {
                    pg.source.assetMesh = parts[0].mesh;
                    pg.source.meshBudget = partBudget(parts, 0, layer.meshBudget);
                    if (parts[0].hasMaterial) {
                        pg.material = parts[0].material;
                    }
                }
                // The layer says how tall the thing should be; the asset says how tall it is. The
                // normalisation goes on sourceTransform, which scales the mesh alone --
                // distributionTransform would scale the placements with it and move a tree scaled
                // x2 twice as far from the origin.
                pg.material.baseColor *= layer.tint;
                pg.material.surfaceClass = scatterSurfaceClass(layer); // ADR-256
                if (layer.emissiveIntensity > 0.0f) {
                    pg.material.emissiveColor = layer.emissiveColor;
                    pg.material.emissiveIntensity = layer.emissiveIntensity;
                }
                // ADR-054: colour that clusters in space, rotated perceptually so a hue change
                // reads as the colour turning rather than the brightness moving.
                pg.materialVariation.hueField = layer.hueField;
                pg.materialVariation.hueFieldScale = layer.hueFieldScale;
                pg.materialVariation.hueShift = layer.hueRandom;
                pg.materialVariation.emissiveRandom = layer.emissiveRandom;
                pg.materialVariation.emissiveSparsity = layer.emissiveSparsity;
                pg.materialVariation.chromaDrift = layer.chromaDrift;
                pg.materialVariation.chromaDriftScale = layer.chromaDriftScale;
                pg.materialVariation.chromaDriftSpeed = layer.chromaDriftSpeed;
                if (!layer.materialProgram.empty()) {
                    // Registered programs carry the composition's prefix (see the copy into
                    // scene_.materialPrograms), so a raw name from the scene file silently matches
                    // nothing and the layer renders with no program at all.
                    pg.material.program = prefixed(sanitise(prefix_), layer.materialProgram);
                }
                pg.materialVariation.perceptualHue = true;
                // ADR-905: the layer's emission lane. Its authored values are the starting point; the
                // per-frame pass writes the parameters' finals over them (applyParameters), and the
                // field name carries the prefix every other reference in this scene does.
                pg.emissionGain = layer.emissionGain;
                pg.emissionHue = layer.hueOffset;
                pg.emissiveField = prefixed(sanitise(prefix_), layer.emissiveField);
                pg.emissiveFieldAmount = layer.emissiveFieldAmount;
                // ADR-055: how this species answers the wind, straight through. Nothing else in the
                // scatter path changes -- Tier 0 is a vertex-stage deformation over instances that
                // already exist, so there is no new buffer, no new pass and no new draw.
                pg.motion = layer.motion;
                if (pg.motion.active()) {
                    const wind::MotionResponse r = wind::motionResponse(windSetting_, pg.motion);
                    // The wind speed is in the line on purpose: it is the proof that an A/B which
                    // edits the scene file actually took, without which a benchmark of "wind off"
                    // is a benchmark of nothing in particular.
                    log::info("terrain '{}': scatter '{}' in wind {:.2f}: steady {:.3f} gust {:.3f} "
                              "flutter {:.3f} of height, ring {:.2f} Hz, lag {:.2f} s, curve {:.1f}",
                              node.name, layer.name, windSetting_.active() ? windSetting_.speed : 0.0f,
                              r.steadyGain, r.gustGain, r.flutterGain, r.flutterOmega / wind::kTau,
                              r.swayDelay, r.bendCurve);
                }
                pg.variation.seed = static_cast<std::uint32_t>(layer.structuralHash());
                // Measured over the whole asset, not over this part: a tree normalised to 14 m
                // must scale its bark and its leaves by the same number or the canopy comes off
                // the trunk.
                if (layer.height > 0.0f && !parts.empty()) {
                    const float authored = assetHi.y - assetLo.y;
                    if (authored > 1e-4f) {
                        pg.sourceTransform.scale = glm::vec3(layer.height / authored);
                    }
                }
                // Reduced whenever the layer emits, whatever `scene/ecologyLight` is: the gain is a
                // parameter (ADR-905) and a route may raise it from zero, which a light that was
                // never built cannot answer. A gain of zero makes no lights (updateEcologyLights).
                if (layer.emissiveIntensity > 0.0f && !reuseTerrain) {
                    auto clusters = world::aggregateGlow(*cloud, layer, ecologyGlowCell_,
                                                         pg.variation.seed);
                    for (world::GlowCluster& cluster : clusters) {
                        cluster.layer = static_cast<std::uint32_t>(layerIndex - 1);
                    }
                    log::info("terrain '{}': scatter '{}' glow reduced to {} emitters", node.name,
                              layer.name, clusters.size());
                    nodeGlow.insert(nodeGlow.end(), clusters.begin(), clusters.end());
                }
                if (!reuseTerrain) {
                    log::info("terrain '{}': scatter '{}' placed {} instances", node.name, layer.name,
                              cloud->count());
                }
                // The asset's other materials, each an object identical to this one but for its
                // mesh, its material and its share of the triangle budget. The layer's tint and
                // emission are applied to each part's *own* colour, which is the whole point: the
                // tint turns the leaves green and the bark brown, not both to whichever won.
                std::vector<ProceduralGeometry> subs;
                for (std::size_t part = 1; part < parts.size(); ++part) {
                    ProceduralGeometry sub = pg;
                    sub.name = pg.name + fmt::format("_m{}", part);
                    // ADR-108: one spatial instance set, shared with part 0.
                    sub.partOf = pg.name;
                    sub.source.assetPart = static_cast<int>(part);
                    sub.source.assetMesh = parts[part].mesh;
                    sub.source.meshBudget = partBudget(parts, part, layer.meshBudget);
                    if (parts[part].hasMaterial) {
                        Material m = parts[part].material;
                        m.program = pg.material.program;
                        m.baseColor *= layer.tint;
                        if (layer.emissiveIntensity > 0.0f) {
                            m.emissiveColor = layer.emissiveColor;
                            m.emissiveIntensity = layer.emissiveIntensity;
                        }
                        sub.material = m;
                    }
                    subs.push_back(std::move(sub));
                }
                shareWindFrame(pg, subs, parts);
                range.ecologyLayers.push_back(
                    {layerIndex - 1, scene_.procedurals.size(), 1 + subs.size()});
                scene_.procedurals.push_back(std::move(pg));
                for (ProceduralGeometry& sub : subs) {
                    scene_.procedurals.push_back(std::move(sub));
                }
            }
            range.ecologyCount = scene_.procedurals.size() - range.ecologyFirst;
            // Heroes are the large authored solids -- the elder, the monument, the arch -- and the
            // only things in this world that already carry a volume worth colliding with.
            //
            // ...except the ones somebody starred, which is how a hero stops being scenery
            // (ADR-349). Every hero an entity drives is handed over as an exclusion, because a
            // body's collision is `Ground`'s crowd field and not a cylinder pinned to where it
            // happened to be standing when the world was built.
            std::vector<std::string_view> movingHeroes;
            movingHeroes.reserve(entityDescs_.size());
            for (const entity::EntityDesc& e : entityDescs_) {
                movingHeroes.emplace_back(e.driven());
            }
            entity::obstaclesFromHeroes(heroes_, *obstacles_, 0.72f, movingHeroes);
            addCrowdWalls(*obstacles_); // ADR-2222 (115): authored walls are solids the grid plans round
            obstacles_->build();
            // Publish it through §3's seam. Until this happens `TerrainQuery::isOccupied` answers a
            // narrower question than its name suggests -- heroes and the world's edge -- and
            // `hasObstacles()` is what tells a caller the difference between "nothing is there" and
            // "nobody asked".
            obstacleBridge_.setField(obstacles_);
            log::info("terrain '{}': {} navigation obstacles ({} blocking) indexed at {:.1f} m cells",
                      node.name, obstacles_->size(), obstacles_->blockingCount(),
                      obstacles_->cellSize());
            // The whole world is built here, once -- and, since ADR-092, once *ever* for a given
            // map and settings rather than once per rebuild. Chunk meshes are static: only which of
            // a chunk's four meshes is drawn, and whether it is drawn at all, changes per frame.
            // The glow is assigned inside the cache-miss branch below, not here: on a cache hit it
            // comes from the memo instead, and moving `nodeGlow` in both places would empty it.

            const auto buildStart = std::chrono::steady_clock::now();
            // ADR-099: the water bodies first -- the surface mesh's flow lanes are baked from
            // them, so they have to exist before a triangle does. Derived from the same map the
            // ground is, so there is one description of where the river goes and one of which way
            // it runs, and terrain is not asked to know the second.
            // ADR-090 §3: the query is what answers "how much water is over the bed here", and the
            // body uses it once -- to measure how far across each reach there actually is water --
            // rather than every floating leaf asking the height field again on every frame.
            //
            // Outside the reuse branch below on purpose: the bodies are what the floaters, the
            // splines and the flow parameters read every frame, so they have to exist on a cache
            // hit as well, and `node.waterFlow` is folded into the terrain key so a flow change
            // rebuilds the mesh that baked it.
            const world::TerrainQuery waterQuery = world::terrainQuery(node.worldMap, &node.ecology, heroes_);
            world::keepWaterBodies(mutableNode.waterBodies, mutableNode.waterBodiesFrom, node.worldMap, node.waterFlow, waterQuery);
            // Where this terrain's meshes start in the scene, so cached ids can be stored relative
            // to it and rebased on the way back in. The absolute ids move whenever anything else in
            // the scene flattens a mesh before this node, which is exactly what placing an asset
            // does.
            const auto meshBase = static_cast<MeshId>(scene_.meshes.size());
            if (reuseTerrain) {
                mutableNode.glow = mutableNode.terrainProducts.glow;
                for (const MeshData& mesh : mutableNode.terrainProducts.meshes) {
                    scene_.addMesh(MeshData(mesh));
                }
                mutableNode.chunks = mutableNode.terrainProducts.chunks;
                for (world::TerrainChunk& chunk : mutableNode.chunks) {
                    for (MeshId& id : chunk.meshes) {
                        if (id != kInvalidMesh && id < mutableNode.terrainProducts.meshes.size()) {
                            id += meshBase;
                        }
                    }
                    if (chunk.water != kInvalidMesh &&
                        chunk.water < mutableNode.terrainProducts.meshes.size()) {
                        chunk.water += meshBase;
                    }
                }
                // And nothing is written back. Copying the cache into `fresh` only to move it
                // straight back is a deep copy of every terrain mesh -- tens of megabytes -- on
                // every rebuild, which is a large fraction of what the cache was built to save.
                reusedProducts = true;
            } else {
                mutableNode.glow = std::move(nodeGlow);
                fresh.glow = mutableNode.glow;
                mutableNode.chunks = world::buildTerrain(
                    node.worldMap, node.terrain, [&](std::size_t, int, MeshData&& mesh) {
                        // Kept as well as installed. A copy of the terrain's meshes is tens of
                        // megabytes and it buys back a third of a second per edit; the alternative
                        // is re-meshing a world every time somebody places a flower.
                        fresh.meshes.push_back(mesh);
                        return scene_.addMesh(std::move(mesh));
                    }, &mutableNode.waterBodies);
                fresh.chunks = mutableNode.chunks;
                // ADR-715: the height bake, on the same miss as the meshes and keyed the same way.
                {
                    const auto bakeStart = std::chrono::steady_clock::now();
                    fresh.height = std::make_shared<const world::TerrainHeightField>(
                        world::bakeTerrainHeight(node.worldMap, terrainKey));
                    const double bakeMs = std::chrono::duration<double, std::milli>(
                                              std::chrono::steady_clock::now() - bakeStart)
                                              .count();
                    log::info("terrain '{}': height baked, {} x {} samples at {:.2f} m in {:.1f} ms", node.name,
                              fresh.height->width, fresh.height->depth, fresh.height->spacing, bakeMs);
                }
                for (world::TerrainChunk& chunk : fresh.chunks) {
                    // `TerrainChunk::meshes` is value-initialised, so the slots above `lodLevels`
                    // hold 0 rather than kInvalidMesh. Subtracting the base from those wraps, and at
                    // a base of exactly 1 the wrapped value *is* kInvalidMesh -- which the restore
                    // would then decline to rebase, turning an unused slot into a poisoned one. The
                    // guard is on being a real id rather than on not being the sentinel.
                    for (MeshId& id : chunk.meshes) {
                        if (id != kInvalidMesh && id >= meshBase) {
                            id -= meshBase;
                        }
                    }
                    if (chunk.water != kInvalidMesh && chunk.water >= meshBase) {
                        chunk.water -= meshBase;
                    }
                }
            }
            if (!reusedProducts) {
                mutableNode.terrainProducts = std::move(fresh);
            }
            // ADR-715: the first terrain in the scene is the ground a ground-following fog reads.
            // One height texture per frame is the binding's budget; a second terrain is said out
            // loud rather than silently ignored.
            if (!scene_.terrainGround.valid()) {
                const glm::quat q = nodeT.rotation;
                const bool rotated = std::abs(std::abs(q.w) - 1.0f) > 1e-6f;
                scene_.terrainGround = world::placeTerrainGround(mutableNode.terrainProducts.height, nodeT.position,
                                                                 nodeT.scale, rotated);
                if (rotated && !mutableNode.terrainHeightWarned) {
                    log::warn("terrain '{}': rotated, so its height is not baked for ground-following fog; "
                              "fogGroundFollow reads a flat plane here (ADR-715)",
                              node.name);
                    mutableNode.terrainHeightWarned = true;
                }
            } else if (!mutableNode.terrainHeightWarned) {
                log::warn("terrain '{}': a second terrain in one scene; ground-following fog follows the first "
                          "only (ADR-715)",
                          node.name);
                mutableNode.terrainHeightWarned = true;
            }
            for (std::size_t c = 0; c < mutableNode.chunks.size(); ++c) {
                const world::TerrainChunk& chunk = mutableNode.chunks[c];
                Entity& e = scene_.addEntity(fmt::format("{}.chunk{}", node.name, c), chunk.meshes[0]);
                e.style = MeshStyle::Lit;
                e.material = node.terrainMaterial;
                // ADR-256: the class, set where it is known for free. The terrain builder is the
                // only thing in the pipeline that knows this mesh is the ground -- downstream it
                // is an entity with a mesh and a material program, and no consumer can recover it.
                e.material.surfaceClass = SurfaceClass::Terrain;
                if (e.material.program.empty() && (!node.worldMap.biomes.empty() || !node.materialTextures.empty())) {
                    e.material.program = prefixed(sanitise(prefix_), terrainGroundProgramName(node.name));
                }
                e.transform = nodeT;
                e.visible = visible;
                range.restTransforms.emplace_back();
                range.restRoughness.push_back(node.terrainMaterial.roughness);
            }
            // Water second, so it draws after the ground it sits in: the surface is translucent at
            // its edge and the bank has to be there behind it.
            for (std::size_t c = 0; c < mutableNode.chunks.size(); ++c) {
                const world::TerrainChunk& chunk = mutableNode.chunks[c];
                if (chunk.water == kInvalidMesh) {
                    continue;
                }
                Entity& e = scene_.addEntity(fmt::format("{}.water{}", node.name, c), chunk.water);
                // ADR-099: its own style, so the renderer draws it through the water pipeline
                // rather than through the shared metallic-roughness path with an alpha on it.
                // `material.program` is no longer a program to run: it is the *name* the draw
                // finds this surface's settings by in Scene::waters.
                e.style = MeshStyle::Water;
                e.material.baseColor = node.terrain.water.shallowColor;
                e.material.roughness = node.terrain.water.roughness;
                e.material.metallic = 0.0f;
                e.material.doubleSided = true; // a surface seen from under it is still a surface
                e.material.program = prefixed(sanitise(prefix_), terrainWaterProgramName(node.name));
                e.material.surfaceClass = SurfaceClass::Water; // ADR-256
                e.castsShadow = false; // a translucent sheet casting a hard shadow on its own bed
                e.transform = nodeT;
                e.visible = visible;
                range.restTransforms.emplace_back();
                range.restRoughness.push_back(node.terrain.water.roughness);
            }
            // ADR-099: every water body's centreline, published as a scene spline named
            // "<node>.<body>". A river is a curve through the world and the engine already has a
            // curve type that particle emitters, path deformers, instance distributions and the
            // camera all read -- so publishing it costs one conversion and means a mist emitter
            // that runs down the river is a scene file away, with no new emitter kind.
            for (const world::WaterBody& body : mutableNode.waterBodies.bodies) {
                if (body.centre().size() < 2) {
                    continue;
                }
                spatial::Spline sp;
                sp.name = prefixed(sanitise(prefix_), fmt::format("{}.{}", node.name, body.name()));
                sp.kind = spatial::SplineKind::Polyline;
                sp.generator = spatial::SplineGenerator::Points;
                sp.points.reserve(body.centre().size());
                for (const glm::vec3& c : body.centre()) {
                    spatial::SplinePoint sp0;
                    sp0.position = transformPoint(nodeT, c);
                    sp.points.push_back(sp0);
                }
                scene_.splines.splines.push_back(std::move(sp));
            }
            if (node.terrain.water.enabled) {
                WaterSurface surface;
                surface.program = prefixed(sanitise(prefix_), terrainWaterProgramName(node.name));
                surface.settings = node.terrain.water;
                surface.fastestFlow = std::max(mutableNode.waterBodies.fastest(), 0.05f);
                mutableNode.waterSurfaceIndex = static_cast<int>(scene_.waters.size());
                scene_.waters.push_back(std::move(surface));
            }
            const auto triangles = [&] {
                std::size_t t = 0;
                for (const world::TerrainChunk& chunk : mutableNode.chunks) {
                    t += scene_.meshes[chunk.meshes[0]].indices.size() / 3;
                }
                return t;
            }();
            const auto buildMs = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - buildStart)
                                     .count();
            const auto wet = static_cast<std::size_t>(std::count_if(
                mutableNode.chunks.begin(), mutableNode.chunks.end(),
                [](const world::TerrainChunk& c) { return c.water != kInvalidMesh; }));
            log::info("terrain '{}': {} chunks ({} with water), {} triangles at LOD 0, {} in {:.0f} ms",
                      node.name, mutableNode.chunks.size(), wet, triangles,
                      reuseTerrain ? "reused" : "built", buildMs);
            // What the water actually came out as. A river whose speed or direction is wrong is
            // invisible in a still frame and obvious in one line of log, and a body that silently
            // failed to derive is exactly the failure this codebase keeps shipping.
            for (const world::WaterBody& body : mutableNode.waterBodies.bodies) {
                const glm::vec2 dir = body.flowAt(glm::vec2(body.centre().front().x,
                                                            body.centre().front().z)).direction;
                log::info("  water '{}': {} {:.0f} m, half width {:.1f} m, descent {:.1f} m, "
                          "{:.2f} m/s, heading ({:.2f}, {:.2f})",
                          body.name(), world::waterKindName(body.course.kind), body.length(),
                          body.halfWidth(), body.course.descent, body.speed, dir.x, dir.y);
            }
            break;
        }
        case NodeKind::Particles: {
            ParticleSystem ps = node.particleRest;
            prefixFieldReferences(ps, sanitise(prefix_));
            ps.position = transformPoint(nodeT, ps.position);
            ps.attractorPosition = transformPoint(nodeT, ps.attractorPosition);
            ps.enabled = ps.enabled && visible;
            range.particleIndex = static_cast<int>(scene_.particles.size());
            scene_.particles.push_back(std::move(ps));
            break;
        }
        case NodeKind::Procedural: {
            // The material starts from what the scene says each time. What is resolved below goes into the rest copy, and
            // that is the first part's: read back as the author's, it gave the leaves' cutout and texture to the bark.
            nodePtr->proceduralRest.material = node.procedural.material;
            ProceduralGeometry pg = node.proceduralRest;
            // ADR-044: a mesh source is an imported asset. Resolving it here rather than in the
            // renderer keeps makeSourceMesh a pure function of the spec, and reuses the same
            // per-asset offsets the glTF nodes use so two objects sharing an asset share its
            // meshes and textures.
            // The resolved mesh and material go into the node's rest copy as well as this
            // frame's: applyProceduralParameters() rebuilds `live` from `rest` every frame, so a
            // material written only here is overwritten before it ever reaches the GPU.
            CompositionNode& mutableNode = *nodePtr;
            mutableNode.proceduralSubRest.clear();
            // Cutout foliage: the base-colour texture whose alpha is the mask. Loaded here for the
            // same reason the mesh is, and written into the node's rest copy as well as this
            // frame's -- `applyProceduralParameters` rebuilds `live` from `rest` every frame, so a
            // texture set only on `pg` is gone before it reaches the GPU.
            if (!pg.baseColorTexturePath.empty() && !pg.material.baseColorTexture.valid()) {
                auto image = registry_.loadImage(pg.baseColorTexturePath, true);
                if (!image) {
                    log::warn("composition '{}': node '{}': base colour texture: {}", name_, node.name,
                              image.error().message);
                } else {
                    const TextureId id = scene_.addTexture((*image)->image);
                    pg.material.baseColorTexture.texture = id;
                    pg.material.baseColorTexture.wrapU = WrapMode::Clamp;
                    pg.material.baseColorTexture.wrapV = WrapMode::Clamp;
                    mutableNode.proceduralRest.material.baseColorTexture = pg.material.baseColorTexture;
                }
            }
            std::vector<ProceduralGeometry> subs;
            if (pg.source.kind == PrimitiveKind::Mesh && !pg.source.asset.empty()) {
                const std::vector<AssetPart> parts =
                    resolveMeshParts(pg.source.asset, "procedural '" + node.name + "'");
                // The asset's own material per part, unless the scene deliberately overrode it. An
                // imported material with no textures is the same "flat grey blob" problem
                // procedural geometry has, so its texture refs are remapped into this scene.
                const Material authored = node.proceduralRest.material; // a copy: the rest copy becomes the first part's
                const auto resolveMaterial = [&](const AssetPart& part) { return resolvePartMaterial(node, authored, part); };
                // The node's `materialTextures` (material.set_textures): the same maps a model node takes, applied to a
                // part's material, so every instance of a scatter shows them. A tiled uvScale swaps the part's mesh.
                // The scatter's own maps, else those of a model node made from the same file (its source model).
                const std::vector<CompositionNode::MaterialTextures>* textures = &node.materialTextures;
                if (textures->empty()) {
                    for (const auto& other : nodes_) {
                        if (other && other->kind == NodeKind::Gltf && !other->materialTextures.empty() &&
                            other->asset.generic_string() == pg.source.asset) {
                            textures = &other->materialTextures;
                            break;
                        }
                    }
                }
                std::map<std::pair<MeshId, std::uint64_t>, MeshId> tiledMeshes; // unused: a scatter's mesh is its own copy
                const auto retexture = [&](const AssetPart& part, Material& material, std::shared_ptr<const MeshData>& mesh) {
                    const auto mt = std::ranges::find_if(*textures, [&](const CompositionNode::MaterialTextures& m) {
                        return m.material == part.name;
                    });
                    if (mt == textures->end()) {
                        return;
                    }
                    Entity carrier;
                    carrier.material = material;
                    carrier.mesh = static_cast<MeshId>(scene_.meshes.size()); // no scene mesh: the tiling is done below
                    applyMaterialTextures(registry_, *mt, node.name, scene_, textureSharing, carrier, tiledMeshes,
                                          mutableNode.materialTextureProblems);
                    material = carrier.material;
                    if (mt->uvScale != glm::vec2(1.0f) && mesh) {
                        auto tiled = std::make_shared<MeshData>(*mesh);
                        for (Vertex& v : tiled->vertices) {
                            v.uv *= mt->uvScale;
                        }
                        mesh = std::move(tiled);
                    }
                };
                mutableNode.materialTextureProblems.clear();
                mutableNode.materialPartNames.clear();
                for (const AssetPart& part : parts) {
                    mutableNode.materialPartNames.push_back(part.name);
                }
                if (parts.size() > 1) {
                    // Say what the parts are called. An author writing a reaction against this
                    // asset has to know what to write, and the alternative to printing it is
                    // reading the glTF by hand or guessing at an index.
                    std::string named;
                    for (std::size_t i = 0; i < parts.size(); ++i) {
                        if (!named.empty()) {
                            named += ", ";
                        }
                        named += fmt::format("{}={}", i, parts[i].name.empty() ? "<unnamed>" : parts[i].name);
                    }
                    log::info("procedural '{}': material parts {}", node.name, named);
                }
                if (!parts.empty()) {
                    pg.source.assetMesh = parts[0].mesh;
                    pg.source.meshBudget = partBudget(parts, 0, pg.source.meshBudget);
                    if (parts[0].hasMaterial) {
                        pg.material = resolveMaterial(parts[0]);
                    }
                    if (!textures->empty()) {
                        retexture(parts[0], pg.material, pg.source.assetMesh);
                    }
                    mutableNode.proceduralRest.source.assetMesh = pg.source.assetMesh;
                    mutableNode.proceduralRest.source.meshBudget = pg.source.meshBudget;
                    if (parts[0].hasMaterial || !textures->empty()) {
                        mutableNode.proceduralRest.material = pg.material;
                    }
                }
                // The asset's other materials. Each is an object identical to part 0 -- the same
                // distribution, seed, variation, deformers and effectors -- differing only in its
                // mesh and its material, so the parts of one asset stay registered with each other
                // by construction rather than by luck.
                for (std::size_t part = 1; part < parts.size(); ++part) {
                    ProceduralGeometry sub = mutableNode.proceduralRest;
                    // ADR-108: one spatial instance set, shared with part 0. Set on the rest copy
                    // as well as this frame's, because rest is the authored baseline every later
                    // frame derives from.
                    sub.partOf = sanitise(prefix_) + node.name;
                    sub.source.assetPart = static_cast<int>(part);
                    sub.source.assetMesh = parts[part].mesh;
                    sub.source.meshBudget = partBudget(parts, part, node.proceduralRest.source.meshBudget);
                    if (parts[part].hasMaterial) {
                        sub.material = resolveMaterial(parts[part]);
                    }
                    if (!textures->empty()) {
                        retexture(parts[part], sub.material, sub.source.assetMesh);
                    }
                    mutableNode.proceduralSubRest.push_back(sub);
                    subs.push_back(std::move(sub));
                }
                // One bend frame for the whole model, on this frame's copies and on the rest copies they derive from.
                shareWindFrame(pg, subs, parts);
                mutableNode.proceduralRest.windFrame = pg.windFrame;
                for (ProceduralGeometry& rest : mutableNode.proceduralSubRest) {
                    rest.windFrame = pg.windFrame;
                }
            }
            pg.name = sanitise(prefix_) + node.name;
            prefixFieldReferences(pg, sanitise(prefix_));
            pg.distributionTransform = Transform::fromMatrix(nodeT.matrix() * pg.distributionTransform.matrix());
            pg.visible = pg.visible && visible;
            range.proceduralIndex = static_cast<int>(scene_.procedurals.size());
            range.proceduralSubCount = subs.size();
            scene_.procedurals.push_back(std::move(pg)); // generated by rebuildProcedurals() after the loop
            for (std::size_t part = 0; part < subs.size(); ++part) {
                ProceduralGeometry& sub = subs[part];
                sub.name = sanitise(prefix_) + node.name + fmt::format("_m{}", part + 1);
                prefixFieldReferences(sub, sanitise(prefix_));
                sub.distributionTransform =
                    Transform::fromMatrix(nodeT.matrix() * sub.distributionTransform.matrix());
                sub.visible = sub.visible && visible;
                scene_.procedurals.push_back(std::move(sub));
            }
            break;
        }
        case NodeKind::Spline: {
            spatial::Spline sp = node.splineRest;
            sp.name = sanitise(prefix_) + node.name;
            foldSplineFrame(sp, nodeT);
            range.splineIndex = static_cast<int>(scene_.splines.splines.size());
            scene_.splines.splines.push_back(std::move(sp));
            break;
        }
        case NodeKind::Sdf: {
            SdfObject so = node.sdfRest;
            so.name = sanitise(prefix_) + node.name;
            prefixFieldReferences(so, sanitise(prefix_));
            so.transform = compose(nodeT, so.transform);
            so.visible = so.visible && visible;
            range.sdfIndex = static_cast<int>(scene_.sdfs.size());
            scene_.sdfs.push_back(std::move(so)); // meshed by rebuildSdfs() after the loop
            break;
        }
        case NodeKind::Field: {
            spatial::FieldSpec f = node.fieldRest;
            f.name = sanitise(prefix_) + node.name;
            prefixFieldReferences(f, sanitise(prefix_));
            foldFieldFrame(f, nodeT);
            f.enabled = f.enabled && visible;
            range.fieldIndex = static_cast<int>(scene_.fields.fields.size());
            scene_.fields.fields.push_back(std::move(f));
            break;
        }
        case NodeKind::Scene: {
            if (!node.child) {
                break;
            }
            node.child->ensureBuilt();
            const Scene& cs = node.child->scene();
            for (const spatial::GridField& g : cs.fields.grids) {
                scene_.fields.grids.push_back(g); // the child already prefixed the names
            }
            const auto meshOffset = static_cast<MeshId>(scene_.meshes.size());
            const auto textureOffset = static_cast<TextureId>(scene_.textures.size());
            for (const auto& mesh : cs.meshes) {
                scene_.meshes.push_back(mesh);
            }
            for (const auto& texture : cs.textures) {
                scene_.textures.push_back(texture);
            }
            for (const Entity& src : cs.entities) {
                Entity e = src;
                offsetEntityIds(e, meshOffset, textureOffset);
                e.name = node.name + "/" + src.name;
                e.transform = compose(nodeT, src.transform);
                e.visible = visible && src.visible;
                scene_.entities.push_back(std::move(e));
                range.restTransforms.push_back(src.transform);
                range.restRoughness.push_back(src.material.roughness);
            }
            for (const PunctualLight& src : cs.lights) {
                PunctualLight light = src;
                light.name = node.name + "/" + src.name;
                light.position = transformPoint(nodeT, src.position);
                light.direction = transformDirection(nodeT, src.direction);
                scene_.addLight(std::move(light));
            }
            const float scale = lengthScale(nodeT);
            const std::string childPrefix = nestedPrefix(node);
            for (const ParticleSystem& src : cs.particles) {
                ParticleSystem ps = src;
                prefixFieldReferences(ps, childPrefix);
                ps.position = transformPoint(nodeT, src.position);
                ps.attractorPosition = transformPoint(nodeT, src.attractorPosition);
                ps.extent = src.extent * scale;
                ps.sizeStart = src.sizeStart * scale;
                ps.sizeEnd = src.sizeEnd * scale;
                ps.enabled = src.enabled && visible;
                scene_.particles.push_back(std::move(ps));
            }
            range.firstProcedural = scene_.procedurals.size();
            range.proceduralCount = cs.procedurals.size();
            for (const ProceduralGeometry& src : cs.procedurals) {
                ProceduralGeometry pg = src;
                pg.name = childPrefix + src.name;
                prefixFieldReferences(pg, childPrefix);
                pg.distributionTransform = Transform::fromMatrix(nodeT.matrix() * src.distributionTransform.matrix());
                pg.visible = pg.visible && visible;
                scene_.procedurals.push_back(std::move(pg));
            }
            range.firstSpline = scene_.splines.splines.size();
            range.splineCount = cs.splines.splines.size();
            for (const spatial::Spline& src : cs.splines.splines) {
                spatial::Spline sp = src;
                sp.name = childPrefix + src.name;
                foldSplineFrame(sp, nodeT);
                scene_.splines.splines.push_back(std::move(sp));
            }
            range.firstSdf = scene_.sdfs.size();
            range.sdfCount = cs.sdfs.size();
            for (const SdfObject& src : cs.sdfs) {
                SdfObject so = src;
                so.name = childPrefix + src.name;
                prefixFieldReferences(so, childPrefix);
                so.transform = compose(nodeT, src.transform);
                so.visible = src.visible && visible;
                scene_.sdfs.push_back(std::move(so));
            }
            range.firstMaterial = scene_.materialPrograms.size();
            range.materialCount = cs.materialPrograms.size();
            for (const MaterialProgram& src : cs.materialPrograms) {
                MaterialProgram mp = src;
                mp.name = childPrefix + src.name;
                prefixFieldReferences(mp, childPrefix);
                scene_.materialPrograms.push_back(std::move(mp));
            }
            range.firstField = scene_.fields.fields.size();
            range.fieldCount = cs.fields.fields.size();
            for (const spatial::FieldSpec& src : cs.fields.fields) {
                spatial::FieldSpec f = src;
                f.name = childPrefix + src.name;
                prefixFieldReferences(f, childPrefix);
                foldFieldFrame(f, nodeT);
                f.enabled = src.enabled && visible;
                scene_.fields.fields.push_back(std::move(f));
            }
            range.childMeshVersion = cs.meshVersion;
            range.childEntityCount = cs.entities.size();
            range.childParticleCount = cs.particles.size();
            break;
        }
        }
        range.entityCount = scene_.entities.size() - range.firstEntity;
        range.particleCount = scene_.particles.size() - range.firstParticle;
        // ADR-1097: everything this node put in the scene carries its importance; a hero's is inferred.
        {
            const Importance importance = importanceOfNode(node);
            const auto slot = static_cast<std::uint8_t>(std::clamp(node.temporalSlot, 0, 16)); // ADR-1934
            for (std::size_t e = range.firstEntity; e < scene_.entities.size(); ++e) {
                scene_.entities[e].importance = importance;
                scene_.entities[e].temporalSlot = slot;
            }
            for (std::size_t p = range.firstParticle; p < scene_.particles.size(); ++p) {
                scene_.particles[p].importance = importance;
            }
            for (std::size_t p = firstProcedural; p < scene_.procedurals.size(); ++p) {
                scene_.procedurals[p].importance = importance;
            }
        }
        ranges_.push_back(std::move(range));
    }

    windBodies_.clear();
    applyWindBodies();
    swayBodies_.clear();
    applySwayBodies();
    limbTrees_.clear();
    applyLimbTrees();
    applyCanopyEmitters();

    // Composition (ADR-038) contributes reserved fields, so density filters and effectors can
    // reference them by name like any other field.
    compositionData_.appendFields(scene_.fields);
    scene_.composition = compositionData_;

    rebuildProcedurals();
    rebuildSdfs();

    // ADR-278: the lights the scene file itself authored, added after the node assets' own lights
    // and before the default key, which is the whole of the precedence. A light naming a node is
    // authored in that node's local frame; its world placement is composed here and refreshed every
    // frame in `applyParameters`, so a lamp on a moving thing moves with it.
    authoredLightFirst_ = scene_.lights.size();
    authoredLightNodeIndex_.assign(authoredLights_.size(), kNoNode);
    for (std::size_t i = 0; i < authoredLights_.size(); ++i) {
        const AuthoredLight& a = authoredLights_[i];
        PunctualLight light = a.light;
        light.name = sanitise(prefix_) + light.name;
        if (!a.node.empty()) {
            const auto it = std::find_if(nodes_.begin(), nodes_.end(), [&](const auto& n) {
                return n->name == a.node;
            });
            if (it == nodes_.end()) {
                // A warning rather than a refusal, on the same terms a node's missing parent gets:
                // the light still exists, where the file placed it, and the name is in the log.
                log::warn("composition '{}': light '{}' names node '{}', which does not exist; the "
                          "light stays where it was authored",
                          name_, a.light.name, a.node);
            } else {
                const std::size_t index = static_cast<std::size_t>(std::distance(nodes_.begin(), it));
                authoredLightNodeIndex_[i] = index;
                const Transform nodeT = nodeWorldTransform(**it);
                light.position = transformPoint(nodeT, a.light.position);
                light.direction = transformDirection(nodeT, a.light.direction);
                light.up = transformDirection(nodeT, a.light.up);
            }
        }
        scene_.addLight(std::move(light));
    }

    // ADR-1857: the Strange Attractor's canyon as engine geometry -- its terrain chunks through the scene pass with
    // the block's material program, its river through the water pipeline, and its sun as the key light.
    attractorSunLight_ = -1;
    attractorChunks_.clear();
    if (attractorWorld_.enabled && attractorWorld_.world && attractorWorld_.world->terrainMesh) {
        const AttractorTerrainMesh& tm = *attractorWorld_.world->terrainMesh;
        const std::string program = sanitise(prefix_) + attractorWorld_.terrainProgram;
        for (std::size_t c = 0; c < tm.chunks.size(); ++c) {
            const AttractorTerrainChunk& ch = tm.chunks[c];
            if (ch.indices.empty()) {
                continue;
            }
            MeshData mesh;
            mesh.name = fmt::format("attractor.terrain{}", c);
            mesh.vertices.resize(ch.positions.size());
            for (std::size_t v = 0; v < ch.positions.size(); ++v) {
                mesh.vertices[v] = Vertex{ch.positions[v], ch.normals[v], ch.uvs[v]};
            }
            mesh.indices = ch.indices;
            const auto id = static_cast<MeshId>(scene_.meshes.size());
            scene_.meshes.push_back(std::move(mesh));
            attractorChunks_.push_back(scene_.entities.size());
            Entity& e = scene_.addEntity(fmt::format("attractor.terrain{}", c), id);
            e.material.baseColor = glm::vec4(0.55f, 0.38f, 0.30f, 1.0f);
            e.material.roughness = 0.92f;
            e.material.metallic = 0.0f;
            e.material.program = program;
            e.castsShadow = true;
        }
        if (!tm.riverIndices.empty()) {
            MeshData river;
            river.name = "attractor.river";
            river.vertices.resize(tm.riverPositions.size());
            for (std::size_t v = 0; v < tm.riverPositions.size(); ++v) {
                river.vertices[v] = Vertex{tm.riverPositions[v], glm::vec3(0, 1, 0), glm::vec2(0.0f)};
            }
            river.indices = tm.riverIndices;
            const auto id = static_cast<MeshId>(scene_.meshes.size());
            scene_.meshes.push_back(std::move(river));
            Entity& e = scene_.addEntity("attractor.river", id);
            e.style = MeshStyle::Water;
            e.material.baseColor = glm::vec4(attractorWorld_.water.shallowColor, 1.0f);
            e.material.roughness = attractorWorld_.water.roughness;
            e.material.metallic = 0.0f;
            e.material.doubleSided = true;
            e.material.program = sanitise(prefix_) + "attractor.river";
            e.material.surfaceClass = SurfaceClass::Water;
            e.castsShadow = false;
            WaterSurface surface;
            surface.program = e.material.program;
            surface.settings = attractorWorld_.water;
            surface.fastestFlow = 1.0f;
            scene_.waters.push_back(std::move(surface));
        }
        PunctualLight sun;
        sun.name = "attractor.sun";
        sun.type = PunctualLight::Type::Directional;
        sun.direction = -attractorSunDirection(*attractorWorld_.world, attractorWorld_.look);
        sun.color = attractorSunColor(attractorWorld_.look);
        sun.intensity = attractorWorld_.sunLux * attractorWorld_.look.sunIntensity;
        sun.castsShadow = true;
        sun.shadowBias = attractorWorld_.look.sunShadowBias >= 0.0f ? attractorWorld_.look.sunShadowBias
                                                                    : attractorWorld_.sunShadowBias; // ADR-1907
        sun.contactShadow = attractorWorld_.look.sunContact > 0.5f;
        sun.castsShadow = attractorWorld_.look.sunCasts > 0.5f;
        attractorSunLight_ = static_cast<int>(scene_.lights.size());
        scene_.addLight(std::move(sun));
    }

    // A rig supplies the lighting; without one, a world with no authored lights still gets a key
    // so it is not lit by ambient alone (ADR-033/034). ADR-278: a scene that authors its own lights
    // reaches here with `scene_.lights` non-empty, so authoring one light is what turns the default
    // off -- which is the behaviour the two lab fixtures believed they already had.
    rigLightCount_ = 0;
    addedKeyLight_ = !lightRig_ && scene_.lights.empty();
    if (addedKeyLight_) {
        scene_.addLight(defaultKeyLight());
    }

    environmentTextureCache_.clear();
    resolveEnvironmentMap();

    // Framing: lit geometry when there is any, otherwise the particle emitters.
    const auto [lo, hi] = scene_.bounds();
    const bool hasLit = std::any_of(scene_.entities.begin(), scene_.entities.end(), [&](const Entity& e) {
        return e.visible && e.style == MeshStyle::Lit && e.mesh < scene_.meshes.size();
    }) || std::any_of(scene_.procedurals.begin(), scene_.procedurals.end(), [](const ProceduralGeometry& pg) {
        return pg.visible && !pg.instances.empty();
    });
    if (hasLit) {
        center_ = (lo + hi) * 0.5f;
        radius_ = std::max(glm::length(hi - lo) * 0.5f, 0.05f);
    } else if (!scene_.particles.empty()) {
        glm::vec3 plo(std::numeric_limits<float>::max());
        glm::vec3 phi(std::numeric_limits<float>::lowest());
        for (const auto& ps : scene_.particles) {
            const float reach = std::max({ps.extent.x, ps.extent.y, ps.extent.z, 0.5f});
            plo = glm::min(plo, ps.position - glm::vec3(reach));
            phi = glm::max(phi, ps.position + glm::vec3(reach));
        }
        center_ = (plo + phi) * 0.5f;
        radius_ = std::max(glm::length(phi - plo) * 0.5f, 0.05f);
    } else {
        center_ = glm::vec3(0.0f);
        radius_ = 1.0f;
    }

    flattenLunar(); // ADR-1882
    // ADR-1873: the corruption's targets, and its echo copies of the target meshes that reach into its field (the same
    // mesh drawn again; the vertex stage and the fragment keep only the slipped blocks).
    corruptionEchoes_.clear();
    corruptionLight_ = -1;
    if (!corruption_.targets.empty() && corruption_.light > 0.0f) {
        PunctualLight l;
        l.name = "corruption.opening";
        l.type = PunctualLight::Type::Point;
        l.position = corruption_.focus;
        l.intensity = 0.0f;
        l.range = 260.0f;
        l.castsShadow = false;
        corruptionLight_ = static_cast<int>(scene_.lights.size());
        scene_.addLight(std::move(l));
    }
    if (!corruption_.targets.empty()) {
        const std::size_t count = scene_.entities.size();
        std::vector<std::size_t> inField; // targets whose mesh reaches into the field
        for (std::size_t i = 0; i < count; ++i) {
            Entity& e = scene_.entities[i];
            e.corruptTarget = corruptionTargets(corruption_, e.name);
            if (!e.corruptTarget || e.mesh == kInvalidMesh) {
                continue;
            }
            glm::vec3 lo(std::numeric_limits<float>::max()), hi(std::numeric_limits<float>::lowest());
            for (const Vertex& v : scene_.meshes[e.mesh].vertices) {
                lo = glm::min(lo, v.position);
                hi = glm::max(hi, v.position);
            }
            // ADR-1895: near any of this world's portal sites (a later leg opens at its own)
            std::vector<glm::vec3> sites{corruption_.focus};
            if (portal_.hasEntry) sites.push_back(portal_.entry);
            for (const LegState& l : legs_) {
                if (l.portal.hasEntry) sites.push_back(l.portal.entry);
            }
            const glm::mat4 toLocal = glm::inverse(e.transform.matrix());
            bool near = false;
            for (const glm::vec3& site : sites) {
                const glm::vec3 localFocus = glm::vec3(toLocal * glm::vec4(site, 1.0f));
                near = near || glm::distance(glm::clamp(localFocus, lo, hi), localFocus) <= corruption_.radius;
            }
            if (!near) {
                continue;
            }
            // the torn rock shows its underside: a target in the field is drawn from both sides (its back faces shade
            // dark in pbr.wgsl rather than letting the sky through)
            e.material.doubleSided = true;
            inField.push_back(i);
        }
        for (int k = 1; k <= std::clamp(corruption_.echoes, 0, kMaxCorruptionEchoes); ++k) {
            for (const std::size_t i : inField) {
                Entity copy = scene_.entities[i];
                copy.name = fmt::format("echo~{}~{}", k, copy.name);
                copy.corruptEcho = static_cast<std::uint8_t>(k);
                copy.visible = false; // until the corruption acts (updateCorruption)
                corruptionEchoes_.push_back(scene_.entities.size());
                scene_.entities.push_back(std::move(copy));
            }
        }
    }
    ++scene_.meshVersion;
    // And the textures, **only if a texture actually changed**. This used to be unconditional, and
    // it is the renderer's signal to destroy and re-create every GPU texture in the scene: 44 of
    // them per flatten on Glowmere, for edits -- starring a hero, moving a brush -- that do not
    // touch an image. The table above is rebuilt from the same cached assets every time, so the
    // usual answer is that nothing changed and the digests agree.
    //
    // Restored rather than left alone when they do agree: `Scene::addTexture` bumps the version
    // itself, and this function calls it for the environment map and for imported materials, so a
    // rebuild that re-adds the same images has already moved the counter by the time we get here.
    // Putting it back is what makes "no texture changed" mean "no re-upload" rather than "one fewer
    // re-upload than before".
    collectProgramTextures(); // ADR-1642
    const auto textureDigestStart = std::chrono::steady_clock::now();
    const std::uint64_t textureDigest = textureTableDigest(scene_.textures);
    const double textureDigestMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - textureDigestStart)
            .count();
    if (textureDigest == textureDigest_ && flattens_ > 1) {
        scene_.textureVersion = textureVersionBefore;
    } else {
        scene_.textureVersion = textureVersionBefore + 1;
    }
    textureDigest_ = textureDigest;
    // The procedural vector has just been rebuilt from the node list, so every index into it is
    // new. Costs measured against the old one describe objects that no longer exist.
    proceduralRebuild_.clear();
    // ADR-193: the walkers' navigator is made of the obstacle field this rebuild just replaced and
    // of a NavGrid baked from it, and `EntityWorld` holds it **by value**. It was installed once,
    // from `installEntities()`, which this function does not call -- so every rebuild left the
    // characters pathing against the previous world while `TerrainQuery`, rebuilt on every call,
    // saw the new one. The bridge above was kept in step; the characters were not.
    //
    // The same sentence this function opens with, applied one layer further out: "a stale solid is
    // a character walking round nothing, and a missing one is a character walking through a tree."
    //
    // Only when there is somebody to walk. Measured on Glowmere at 170 ms against a 1676 ms
    // flatten -- 10% of an operation that is already the expensive one, which is the right price
    // for the entity layer agreeing with the world it is standing in.
    if (!entityWorld_.empty()) {
        entityWorld_.setNavigator(buildNavigator());
    }
    installCrowd(); // ADR-2223 (115): the crowd walks on the world this rebuild produced
    log::info("composition '{}': flattened {} node(s) -> {} entities, {} meshes, {} procedurals in {:.1f} ms"
              " ({} texture(s), digest {:.2f} ms, {})",
              name_, nodes_.size(), scene_.entities.size(), scene_.meshes.size(),
              scene_.procedurals.size(),
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rebuildStart)
                  .count(),
              scene_.textures.size(), textureDigestMs,
              scene_.textureVersion == textureVersionBefore ? "unchanged, no re-upload"
                                                            : "changed, re-uploading");
    // A material program that nothing carries is skipped silently and the surface keeps its authored
    // material, which is indistinguishable from a program that ran and did nothing. Said out loud
    // once per rebuild (ADR-176's dangling-name rule): it costs a string compare per material and it
    // is the difference between finding a typo now and finding it in a render.
    if (const std::vector<std::string> dangling = danglingMaterialPrograms(scene_); !dangling.empty()) {
        std::string names;
        for (const std::string& n : dangling) {
            names += names.empty() ? n : ", " + n;
        }
        log::warn("composition '{}': {} material program(s) named by a surface and not carried by the "
                  "scene: {} -- those surfaces keep their authored material and no program runs",
                  name_, dangling.size(), names);
    }
    dirty_ = false;
}

// ---- per-frame ---------------------------------------------------------------------------------

void Composition::update(const FrameTime& time) {
    // This frame flattens, so from here on `visualPlacement` answers from the flattening again
    // rather than from the last seek's replay (ADR-700).
    seekPlacementLive_ = false;
    if (graphDirty_) {
        if (auto r = evaluateGraph(time.renderTime); !r) {
            log::warn("graph '{}': {}", graph_ ? graph_->name : std::string("?"), r.error().message);
        }
    }
    if (dirty_) {
        rebuild();
    }
    // Children first so their parameters apply before this level reads their scenes; a child
    // whose structure changed (meshes added or removed) forces a re-flatten.
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        CompositionNode& node = *nodes_[i];
        if (node.kind != NodeKind::Scene || !node.child) {
            continue;
        }
        node.child->setContactResponses(false); // the world the bodies are in answers for all of it
        node.child->update(time);
        const Scene& cs = node.child->scene();
        if (i >= ranges_.size() || cs.meshVersion != ranges_[i].childMeshVersion ||
            cs.entities.size() != ranges_[i].childEntityCount ||
            cs.particles.size() != ranges_[i].childParticleCount) {
            dirty_ = true;
        }
    }
    if (dirty_) {
        rebuild();
    }

    currentTime_ = time.renderTime;
    // ADR-1886: this world's look for this second of the journey, before anything reads the parameters
    if (!looks_.empty()) {
        const int look = lookIndexAt(currentTime_);
        if (look != -2 && look != appliedLook_) applyLook(look);
    }
    const auto dt = static_cast<float>(time.deltaTime);
    if (rootRotationSpeed_ != nullptr) {
        rootAngle_ += rootRotationSpeed_->value() * dt;
    }
    if (cameraOrbitSpeed_ != nullptr) {
        cameraAngle_ += cameraOrbitSpeed_->value() * dt;
    }
    placeCarried(currentTime_);  // ADR-3254: before anything asks where a thing is
    cameraCutThisFrame_ = false; // ADR-912: `applyParameters` says whether this frame is a cut
    applyParameters();
    floatContacts(); // ADR-3260: before a foot asks what it is on
    // ADR-346: after `applyParameters`, not before it. The day/night cycle asks for the map swap
    // from inside that call, so resolving first meant the swap landed a frame late -- and in a
    // one-frame headless render it never landed at all, which is how this was found: the night map
    // simply stopped appearing in the log.
    if (environmentDirty_) {
        resolveEnvironmentMap();
    }
    // After the parameters, because a node's position is one of them: a hero follows the object it
    // describes, and where that object is has only just been decided for this frame.
    syncHeroesToNodes();
    // And after *that*, because the aim follows where the hero is now. Putting it inside
    // `applyParameters` would have aimed at last frame's position, which is a lag nobody would ever
    // see and a wrongness anybody could later trip over.
    applyDirectedAim();
    // ADR-099 §13. After the parameters, because a floating layer's node transform is one of them,
    // and before the culling, so a drifting layer's bounds are this frame's rather than last
    // frame's -- a raft that has moved out of frame must be culled on where it is now.
    updateFloaters(time.renderTime);
    updateCharacters(time);
    // ADR-3231: once every body and clip is where this frame has it. The first frame finishes building the scene.
    if (contactsStale_ || !contactsSettled_ || (contacts_ != nullptr && !contacts_->begun()) || placesEdited() || carryTracksEdited()) {
        prepareContacts();
        contactsSettled_ = true;
        if (carriedSerial_ != carriesSerial_ && !carryRetry_) { // ADR-3254: what is carried is known only now; the frame is made again with it
            carryRetry_ = true;
            FrameTime again = time;
            again.deltaTime = 0.0;
            update(again);
            carryRetry_ = false;
            return;
        }
    }
    if (contacts_ != nullptr) {
        recordContacts(time.renderTime, nullptr);
    }
    groundCharactersOnTiles(); // ADR-1991: after the rigs are posed, before anything culls or draws them
    // ADR-912: after the rigs are posed, so a cut's frame draws no joint motion across it either.
    if (cameraCutThisFrame_) {
        holdRigsForCut();
    }
    // ADR-1879: a portal's destination is placed by its source (its own camera logic ran above), before anything culls
    // against the camera; the destination world updates after this one's camera is final
    applyCameraOverride();
    pressPlants(time);        // ADR-3235: the camera is one of what presses
    answerContacts(time);     // ADR-3238
    updateTileDynamics(time); // ADR-1953: after the camera is final (a ring can land ahead of it)
    cullEntityNodes();
    if (legs_.size() > 1) activateLeg(std::min(legForTime(currentTime_), static_cast<int>(legs_.size()) - 1)); // ADR-1895
    updateCorruption();
    updatePortal(time);
    // ADR-1885: on the root, once the journey has returned here, the camera is the return's path (and before that,
    // while another world is the frame, the path carried back through the return portal: the view that portal shows)
    // ADR-1895: over several legs, the latest one crossed whose world returns here
    if (!legs_.empty() && legCrossing(0) < 1e28 && currentTime_ >= legCrossing(0) && legReturns(0)) {
        if (const auto pose = ownCameraAt(currentTime_)) {
            scene_.camera.position = pose->eye;
            scene_.camera.target = pose->target;
            scene_.camera.up = pose->up;
            cullEntityNodes();
        }
        if (legForTime(currentTime_) >= static_cast<int>(legs_.size())) scene_.portal = {}; // every leg is home
    }
    // ADR-1895: the leg the camera is on, now that this frame may have found a crossing; run the frame again on it
    if (legs_.size() > 1 && !legRetry_) {
        const int k = std::min(legForTime(currentTime_), static_cast<int>(legs_.size()) - 1);
        if (k != activeLeg_) {
            legRetry_ = true;
            activateLeg(k);
            update(time);
            legRetry_ = false;
            return;
        }
    }
    // a first frame decides its look before the crossings are known: decide again now, and run the frame again once
    if (!looks_.empty() && !lookRetry_) {
        const int look = lookIndexAt(currentTime_);
        if (look != -2 && look != appliedLook_) {
            lookRetry_ = true;
            update(time);
            lookRetry_ = false;
        }
    }
}

// ADR-086. Two things, in order: push each node's authored animation request into its rigs (only
// when the request changed, so a behaviour driving a player directly is left alone), then pose
// every rig in the scene against this frame's timeline second.
// ADR-1991. The body stands on its tile (ADR-1955); its POSE does not: a landing crouch kneels below the root's plane,
// a foot strides over a neighbour that rings higher. So after the rigs are posed, every skinned character near the
// camera is lifted by the deepest of its low vertices below the top of the tile under that vertex, and only that much
// -- drawn, not simulated, a pure function of the pose and the ground at this instant (seek equals play).
// "Low" vertices: those within 0.45 of the mesh's foot (feet, shins, knees) and those well to the side (the hands,
// which reach the ground in a crouch): about a third of a mesh, skinned on the CPU only for characters within 150 m.
void Composition::groundCharactersOnTiles() {
    lastCharacterLift_ = 0.0f;
    lowestFoot_.clear();
    if (!tileGround_.valid() || scene_.rigs.empty()) {
        return;
    }
    std::unordered_map<RigId, std::vector<std::size_t>> byRig;
    for (std::size_t i = 0; i < scene_.entities.size(); ++i) {
        const Entity& e = scene_.entities[i];
        if (e.rig == kInvalidRig || e.rig >= scene_.rigs.size() || e.mesh >= scene_.meshes.size() ||
            !scene_.meshes[e.mesh].skinned()) {
            continue;
        }
        byRig[e.rig].push_back(i);
    }
    const glm::vec3 eye = scene_.camera.position;
    std::vector<RigId> order;
    order.reserve(byRig.size());
    for (const auto& [rig, list] : byRig) order.push_back(rig);
    std::sort(order.begin(), order.end()); // deterministic
    std::unordered_map<std::uint64_t, float> tops; // tile top by cell, this frame
    for (const RigId rigId : order) {
        const std::vector<std::size_t>& list = byRig[rigId];
        const SkinnedRig& rig = scene_.rigs[rigId];
        if (rig.palette.empty()) continue;
        if (glm::length(scene_.entities[list.front()].transform.position - eye) > 150.0f) continue;
        float lift = 0.0f;
        float lowest = std::numeric_limits<float>::max();
        for (const std::size_t idx : list) {
            const Entity& e = scene_.entities[idx];
            const MeshData& mesh = scene_.meshes[e.mesh];
            LowVertices& low = lowVertices_[e.mesh];
            if (low.vertexCount != mesh.vertices.size()) {
                low.vertexCount = mesh.vertices.size();
                low.indices.clear();
                const auto [lo, hi] = mesh.bounds();
                const float floorY = lo.y + 0.45f;
                const float side = 0.7f * std::max(std::abs(lo.x), std::abs(hi.x));
                for (std::uint32_t v = 0; v < mesh.vertices.size(); ++v) {
                    const glm::vec3 p = mesh.vertices[v].position;
                    if (p.y < floorY || std::abs(p.x) > side) low.indices.push_back(v);
                }
            }
            const glm::mat4 m = e.transform.matrix();
            for (const std::uint32_t v : low.indices) {
                const SkinInfluence& inf = mesh.skin[v];
                glm::vec3 p(0.0f);
                for (int k = 0; k < 4; ++k) {
                    const float w = inf.weights[k];
                    if (w <= 0.0f || inf.joints[k] >= rig.palette.size()) continue;
                    p += glm::vec3(rig.palette[inf.joints[k]] * glm::vec4(mesh.vertices[v].position, 1.0f)) * w;
                }
                const glm::vec3 world = glm::vec3(m * glm::vec4(p, 1.0f));
                const glm::vec2 c = tileGround_.cellCentre(world.x, world.z);
                const auto key = (static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(c.x)) << 32) |
                                 std::bit_cast<std::uint32_t>(c.y);
                auto it = tops.find(key);
                if (it == tops.end()) {
                    it = tops.emplace(key, tileGround_.at(c.x, c.y, currentTime_).height).first;
                }
                lift = std::max(lift, it->second - world.y);
                lowest = std::min(lowest, world.y);
            }
        }
        lowestFoot_[rigId] = lowest + std::max(lift, 0.0f);
        if (lift > 0.0f) {
            for (const std::size_t idx : list) {
                scene_.entities[idx].transform.position.y += lift;
            }
            lastCharacterLift_ = std::max(lastCharacterLift_, lift);
        }
    }
}

// A gltf node's `morph` weights, by target name, onto its rigs: every weight of that name in each rig, the parameter's
// value (so a route moves it). A name no rig of the node has is said once, with the names it does have.
void Composition::applyMorphOverrides() {
    for (const auto& nodePtr : nodes_) {
        CompositionNode& node = *nodePtr;
        if (node.morph.empty() || node.rigs.empty()) {
            continue;
        }
        std::vector<bool> found(node.morph.size(), false);
        for (const RigId id : node.rigs) {
            if (id >= scene_.rigs.size()) {
                continue;
            }
            SkinnedRig& rig = scene_.rigs[id];
            rig.morphOverrides.clear();
            const std::vector<std::string>& names = rig.skeleton.morphNames;
            for (std::size_t k = 0; k < node.morph.size(); ++k) {
                const float value = k < node.morphParams.size() && node.morphParams[k] != nullptr
                                        ? node.morphParams[k]->value()
                                        : node.morph[k].second;
                for (std::size_t w = 0; w < names.size(); ++w) {
                    if (names[w] == node.morph[k].first) {
                        rig.morphOverrides.emplace_back(static_cast<std::uint32_t>(w), value);
                        found[k] = true;
                    }
                }
            }
        }
        if (!node.morphWarned) {
            std::vector<std::string> missing;
            for (std::size_t k = 0; k < node.morph.size(); ++k) {
                if (!found[k]) {
                    missing.push_back(node.morph[k].first);
                }
            }
            if (!missing.empty()) {
                std::vector<std::string> known;
                for (const RigId id : node.rigs) {
                    if (id < scene_.rigs.size()) {
                        for (const std::string& name : scene_.rigs[id].skeleton.morphNames) {
                            if (!name.empty() && std::find(known.begin(), known.end(), name) == known.end()) {
                                known.push_back(name);
                            }
                        }
                    }
                }
                const auto list = [](const std::vector<std::string>& names) {
                    std::string out;
                    for (const std::string& name : names) {
                        out += (out.empty() ? "'" : ", '") + name + "'";
                    }
                    return out.empty() ? std::string("none") : out;
                };
                log::warn("node '{}': morph: the model has no target named {}; it has {}", node.name, list(missing),
                          list(known));
                node.morphWarned = true;
            }
        }
    }
}

void Composition::pushAnimation(CompositionNode& node, double now, bool warn) {
    if (node.rigs.empty() || node.animation.state.empty()) {
        return;
    }
    if (node.animation.state != node.animationApplied) {
        // A new request: it is made now, and it keeps that second for the rest of its life.
        //
        // Except the first one. The state a scene *file* authors has been in effect since the
        // piece began; anchoring it to `now` anchors it to whenever the engine
        // happened to run its first update, which is not a property of the piece at all. The
        // symptom is that a character's idle sits at a different point in its loop depending on
        // where you seeked from: an engine seeked straight to 16.7 s and one that played from
        // 3.3 s to 16.7 s disagreed on 98 joint matrices at the same second (renderer forensics
        // Phase 9.2). A state requested *during* playback -- by a behaviour, a cue, the
        // sequencer -- still starts when it was requested, which is what those mean.
        const bool authoredFromTheStart = node.animationApplied.empty();
        node.animationApplied = node.animation.state;
        // ADR-2116: the opening state's phase is where its clip already was at second 0.
        node.animationAppliedAt =
            authoredFromTheStart
                ? -static_cast<double>(node.animation.phase) /
                      static_cast<double>(node.animation.speed > 0.0f ? node.animation.speed : 1.0f)
                : now;
        node.animationPushed = false;
    }
    if (node.animationPushed) {
        return; // already in the rigs, and a behaviour may have moved them on since
    }
    bool applied = false;
    for (const RigId id : node.rigs) {
        if (id >= scene_.rigs.size()) {
            continue;
        }
        SkinnedRig& rig = scene_.rigs[id];
        const int index = rig.player.stateIndex(node.animation.state);
        if (index < 0) {
            continue;
        }
        const float blend = node.animation.blend >= 0.0f
                                ? node.animation.blend
                                : rig.player.blendTimeFor(rig.player.currentState(), node.animation.state);
        // ADR-547: phase-matched when the target state asks for it and this rig has been
        // analysed. The overload falls back to frame zero on its own when either is missing,
        // so this is the only call site and there is no second code path to keep in step.
        // ADR-2129: the fade starts at the cue's own second, not at its phase origin
        const double fadeFrom =
            std::isnan(node.animationBlendFrom) ? node.animationAppliedAt : node.animationBlendFrom;
        if (rig.player.play(node.animation.state, fadeFrom, blend, rig.phaseMatch())) {
            if (node.animationRebase) {
                // play() returns true without restarting a state it is already in, which is
                // exactly right for a behaviour and exactly wrong for a timeline cue (ADR-089).
                rig.player.restart(node.animationAppliedAt);
            }
            // setSpeed rebases to keep local clip time continuous; called at the phase origin
            // the elapsed time is zero, so the origin survives.
            rig.player.setSpeed(node.animation.speed, node.animationAppliedAt);
            rig.player.setLooping(node.animationLoop); // ADR-821: a cue's once, or the state's own
            applied = true;
        }
    }
    if (!applied && warn) {
        log::warn("node '{}': no animation state named '{}'", node.name, node.animation.state);
    }
    node.animationPushed = true; // whether or not it landed: do not warn again every frame
}

void Composition::updateCharacters(const FrameTime& time) {
    if (scene_.rigs.empty()) {
        rigStats_ = RigStats{};
        return;
    }
    for (const auto& nodePtr : nodes_) {
        pushAnimation(*nodePtr, time.renderTime, /*warn=*/true);
    }
    applyMorphOverrides();
    driveCrowds(); // ADR-2117
    rigStats_ = updateRigs(scene_, time);
    driveLimbTrees(time);
}

// ADR-2117: a crowd's parameters, one set per name the nodes use.
// ---- ADR-2223/2225 (115): the navigated crowd ---------------------------------------------------

void Composition::addCrowdWalls(spatial::ObstacleField& field) const {
    // An authored wall becomes a chain of solids the grid plans round (its links overlap by half, so
    // there is no gap a body can be routed through); avoidance sees the same wall as segments.
    for (const crowd::WallDesc& w : crowdDesc_.walls) {
        const float r = 0.5f * w.thickness;
        for (std::size_t k = 1; k < w.points.size(); ++k) {
            const glm::vec2 a = w.points[k - 1];
            const glm::vec2 b = w.points[k];
            const float len = glm::length(b - a);
            const int links = std::max(1, static_cast<int>(std::ceil(len / r)));
            for (int i = 0; i <= links; ++i) {
                spatial::NavigationObstacle o;
                o.center = a + (b - a) * (static_cast<float>(i) / static_cast<float>(links));
                o.radius = r;
                o.base = w.base;
                o.height = w.height;
                o.type = spatial::ObstacleType::Structure;
                o.traversal = spatial::Traversal::Blocking;
                field.add(o);
            }
        }
    }
}

std::uint64_t Composition::navGeometrySignature() const {
    // 64-bit word hash (the same mixing the navmesh key uses; cheap: tens of MB in milliseconds).
    const auto mixBytes = [](std::uint64_t h, const void* data, std::size_t bytes) {
        const auto* p = static_cast<const unsigned char*>(data);
        std::size_t i = 0;
        for (; i + 8 <= bytes; i += 8) {
            std::uint64_t w;
            std::memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 29;
        }
        for (; i < bytes; ++i) {
            h = (h ^ p[i]) * 1099511628211ull;
        }
        return h;
    };
    std::uint64_t h = 0x452821E638D01377ull;
    // The nodes as written: what is placed where, by which distribution, on which terrain recipe.
    const nlohmann::json all = toJson();
    if (all.contains("nodes")) {
        const std::string nodes = all.at("nodes").dump();
        h = mixBytes(h, nodes.data(), nodes.size());
    }
    // Where every node stands as flattened now (a bobbing formation moves; a parent moves its children).
    for (const auto& nodePtr : nodes_) {
        const glm::mat4 m = nodeWorldTransform(*nodePtr).matrix();
        h = mixBytes(h, &m, sizeof m);
    }
    // The loaded mesh data the procedurals and entities instance (an edited asset file changes it).
    for (const MeshData& m : scene_.meshes) {
        h = mixBytes(h, m.vertices.data(), m.vertices.size() * sizeof(m.vertices[0]));
        h = mixBytes(h, m.indices.data(), m.indices.size() * sizeof(m.indices[0]));
    }
    const std::uint64_t settings = crowdDesc_.surface.navmesh.hash();
    h = mixBytes(h, &settings, sizeof settings);
    // The whole surface block as written, so a key it gains later (walkable regions, exclusions, links) is in
    // the signature the day it exists, without anyone remembering to add it here.
    if (const nlohmann::json block = crowd::crowdToJson(crowdDesc_); block.contains("surface")) {
        const std::string surface = block.at("surface").dump();
        h = mixBytes(h, surface.data(), surface.size());
    }
    return mixBytes(h, &crowdDesc_.surface.bounds, sizeof crowdDesc_.surface.bounds);
}

void Composition::installCrowd() {
    crowdNodes_.clear();
    // ADR-2221: a navigation mesh when the block asks for one -- even with no groups yet, so an author can
    // look at what the crowd would walk on (the `crowd` debug layer draws its polygon edges).
    if (crowdDesc_.surface.backend == "navmesh") {
        navInstall_ = {};
        const auto s0 = std::chrono::steady_clock::now();
        const std::uint64_t signature = navGeometrySignature();
        navInstall_.signatureMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s0).count();
        if (navMesh_ != nullptr && navMeshSignature_ == signature && !navForceBuild_) {
            navInstall_.kept = true; // a flatten that moved nothing walkable keeps the mesh
        } else {
            auto mesh = std::make_shared<nav::NavMesh>();
            std::uint64_t key = 0;
            bool ok = false;
            const auto b0 = std::chrono::steady_clock::now();
            if (!navForceBuild_ && nav::NavMesh::readSignature(signature, key) &&
                mesh->loadByKey(key, crowdDesc_.surface.navmesh)) {
                ok = true; // the cheap path: no gather
                navInstall_.viaSignature = true;
            } else {
                const auto g0 = std::chrono::steady_clock::now();
                nav::NavGeometry geometry = nav::gatherNavGeometry(scene_, crowdDesc_.surface.bounds);
                navInstall_.gatherMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g0).count();
                ok = mesh->build(geometry, crowdDesc_.surface.navmesh, /*useCache=*/!navForceBuild_);
                if (ok) {
                    nav::NavMesh::writeSignature(signature, mesh->stats().key);
                }
            }
            navInstall_.buildOrLoadMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - b0).count() - navInstall_.gatherMs;
            if (ok) {
                navMesh_ = std::move(mesh);
                navMeshSignature_ = signature;
                navDebugPoints_.clear();
                navDebugColors_.clear();
                std::vector<std::uint8_t> boundary;
                navMesh_->edges(navDebugPoints_, boundary);
                for (const std::uint8_t b : boundary) {
                    navDebugColors_.push_back(b != 0 ? glm::vec4(1.0f, 0.55f, 0.1f, 1.0f) : glm::vec4(0.25f, 0.8f, 0.9f, 0.5f));
                }
                for (glm::vec3& p : navDebugPoints_) {
                    p.y += 0.06f;
                }
            }
            const nav::NavMeshStats& st = navMesh_ != nullptr ? navMesh_->stats() : nav::NavMeshStats{};
            log::info("navmesh: {} polygons in {} tiles; signature {:.0f} ms, {} (gather {:.0f} ms, {} {:.0f} ms), {:.1f} MB, key {:016x}",
                      st.polygons, st.tilesBuilt, navInstall_.signatureMs,
                      navInstall_.viaSignature ? "cache by signature" : "gathered", navInstall_.gatherMs,
                      st.fromCache ? "cache load" : "build", navInstall_.buildOrLoadMs,
                      static_cast<double>(st.dataBytes) / 1e6, st.key);
        }
    } else {
        navMesh_.reset();
        navDebugPoints_.clear();
        navDebugColors_.clear();
    }
    if (crowdDesc_.groups.empty()) {
        crowd_.clear();
        crowdSurface_.reset();
        return;
    }
    std::vector<crowd::AgentInit> agents;
    for (const auto& nodePtr : nodes_) {
        const CompositionNode& node = *nodePtr;
        if (node.animation.crowd.empty()) {
            continue;
        }
        const auto g = std::find_if(crowdDesc_.groups.begin(), crowdDesc_.groups.end(),
                                    [&](const crowd::GroupDesc& d) { return d.name == node.animation.crowd; });
        if (g == crowdDesc_.groups.end()) {
            continue; // a listening-only crowd (ADR-2117) with no navigated group of that name
        }
        crowd::AgentInit a;
        a.node = node.name;
        a.group = static_cast<int>(g - crowdDesc_.groups.begin());
        a.position = glm::vec2(node.transform.position.x, node.transform.position.z);
        a.y = node.transform.position.y;
        {
            // The authored facing about +Y, measured as the crowd measures yaw (forward = (sin, cos)).
            const glm::vec3 fwd = node.transform.rotation * glm::vec3(0.0f, 0.0f, 1.0f);
            a.yaw = std::atan2(fwd.x, fwd.z);
        }
        agents.push_back(std::move(a));
        crowdNodes_.push_back(node.name);
    }
    std::unique_ptr<nav::INavSurface> surface = makeNavSurface();
    if (surface == nullptr) {
        surface = std::make_unique<nav::GridNavSurface>(buildNavigator()); // invalid: the crowd walks straight lines
    }
    const nav::INavSurface* use = surface->valid() ? surface.get() : nullptr;
    if (use == nullptr) {
        log::warn("crowd: no navigation surface (a terrain node with a grid, or crowd.surface.backend navmesh over walkable geometry); "
                  "agents avoid one another and the authored walls, and walk straight lines");
    }
    crowd_.configure(crowdDesc_, std::move(agents), use);
    crowdSurface_ = std::move(surface);
    syncCrowdInputs();
    log::info("crowd: {} agent(s) in {} group(s), surface {}, input key {:016x}", crowd_.size(),
              crowdDesc_.groups.size(), use != nullptr ? nav::navBackendName(use->backend()) : "none", crowd_.inputKey());
}

std::unique_ptr<nav::INavSurface> Composition::makeNavSurface() {
    std::unique_ptr<nav::INavSurface> surface;
    if (navMesh_ != nullptr) {
        surface = std::make_unique<nav::NavMeshSurface>(navMesh_);
    } else {
        surface = std::make_unique<nav::GridNavSurface>(buildNavigator());
    }
    return surface->valid() ? std::move(surface) : nullptr;
}

void Composition::setCrowdDesc(crowd::CrowdDesc desc) {
    ensureBuilt();
    crowdDesc_ = std::move(desc);
    installCrowd();
    refreshCrowdParameters();
    syncCrowdInputs();
}

void Composition::rebuildNavigation(bool fresh) {
    ensureBuilt();
    navForceBuild_ = fresh;
    installCrowd();
    navForceBuild_ = false;
    syncCrowdInputs();
}

bool Composition::setNodeCrowd(const std::string& node, const std::string& group) {
    CompositionNode* n = findNode(node);
    if (n == nullptr) {
        return false;
    }
    n->animation.crowd = group;
    return true;
}

// Registers the parameters of a crowd name no node held before, and removes those of one no node holds now; a name that
// stays keeps its parameters (and so its bases, its routes' targets and its timeline tracks).
void Composition::refreshCrowdParameters() {
    if (params_ == nullptr) {
        return;
    }
    std::vector<std::string> wanted;
    for (const auto& np : nodes_) {
        const std::string& name = np->animation.crowd;
        if (!name.empty() && std::find(wanted.begin(), wanted.end(), name) == wanted.end()) {
            wanted.push_back(name);
        }
    }
    std::vector<CrowdParams> kept;
    for (const CrowdParams& c : crowds_) {
        if (std::find(wanted.begin(), wanted.end(), c.name) != wanted.end()) {
            kept.push_back(c);
        } else {
            for (const char* leaf : {"look", "sway", "lag", "lookTarget", "speedScale", "gather", "density"}) {
                params_->remove(prefix_ + "crowds/" + c.name + "/" + leaf);
            }
        }
    }
    for (const std::string& name : wanted) {
        if (std::any_of(kept.begin(), kept.end(), [&](const CrowdParams& c) { return c.name == name; })) {
            continue;
        }
        const std::string base = prefix_ + "crowds/" + name + "/";
        CrowdParams c;
        c.name = name;
        c.look = &params_->add(floatDesc(base + "look", 0.0f, 0.0f, 1.0f, 0.0f, 1.0f));
        c.sway = &params_->add(floatDesc(base + "sway", 0.0f, 0.0f, 1.0f, 0.0f, 1.0f));
        c.lag = &params_->add(floatDesc(base + "lag", 0.0f, -600.0f, 600.0f, 0.0f, 10.0f));
        c.lookTarget = &params_->add(vec3Desc(base + "lookTarget", glm::vec3(0.0f), -1e5f, 1e5f, -1e3f, 1e3f));
        c.speedScale = &params_->add(floatDesc(base + "speedScale", 1.0f, crowd::kSpeedScaleMin, crowd::kSpeedScaleMax,
                                               crowd::kSpeedScaleMin, crowd::kSpeedScaleMax));
        c.gather = &params_->add(floatDesc(base + "gather", 0.0f, 0.0f, 1.0f, 0.0f, 1.0f));
        c.density = &params_->add(floatDesc(base + "density", 1.0f, crowd::kDensityMin, crowd::kDensityMax,
                                            crowd::kDensityMin, crowd::kDensityMax));
        for (const char* leaf : {"look", "sway", "lag", "lookTarget", "speedScale", "gather", "density"}) {
            registeredPaths_.push_back(base + leaf);
        }
        kept.push_back(c);
    }
    crowds_ = std::move(kept);
}

std::vector<params::IParameter*> Composition::crowdSimulationParameters() const {
    std::vector<params::IParameter*> out;
    for (const CrowdParams& c : crowds_) {
        for (params::Parameter<float>* q : {c.speedScale, c.gather, c.density}) {
            if (q != nullptr) {
                out.push_back(q);
            }
        }
    }
    return out;
}

void Composition::setCrowdSeries(std::shared_ptr<const ParamSeries> series) {
    crowdSeries_ = std::move(series);
    syncCrowdInputs();
}

// ADR-2225 amendment: what the crowd's inputs are a function of, and the function. Offline a group's scale at step k is
// its base (or, where the timeline moves it, the series' sample k); live it is this frame's final, there being no seek.
// The key is what the checkpoints are valid under: the bases and the series' own key.
void Composition::syncCrowdInputs() {
    if (crowd_.empty()) {
        return;
    }
    std::uint64_t key = crowdLive_ ? 0x11feull : 0x0ff1ull;
    const auto mix = [&key](std::uint64_t v) { key ^= v + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2); };
    std::vector<CrowdParams> byGroup(crowdDesc_.groups.size());
    for (std::size_t g = 0; g < crowdDesc_.groups.size(); ++g) {
        for (const CrowdParams& c : crowds_) {
            if (c.name == crowdDesc_.groups[g].name) {
                byGroup[g] = c;
            }
        }
        for (const params::Parameter<float>* q : {byGroup[g].speedScale, byGroup[g].gather, byGroup[g].density}) {
            if (q != nullptr) {
                mix(std::bit_cast<std::uint32_t>(q->baseComponent(0)));
            }
        }
    }
    // One value of a parameter at a step: its base, or its series sample offline where the engine made one; the live
    // final live (there is no seek, so no step to be exact about).
    const bool live = crowdLive_;
    const std::shared_ptr<const ParamSeries> series = live ? nullptr : crowdSeries_;
    if (series != nullptr) {
        mix(series->key);
    }
    const auto read = [live, series](const params::Parameter<float>* q, std::int64_t step, float fallback) {
        if (q == nullptr) {
            return fallback;
        }
        if (live) {
            return q->value();
        }
        float v = q->baseComponent(0);
        if (series != nullptr) {
            for (const auto& [p, values] : series->values) {
                if (p == q && !values.empty()) {
                    v = values[std::min(static_cast<std::size_t>(std::max<std::int64_t>(step, 0)), values.size() - 1)];
                }
            }
        }
        return v;
    };
    crowd_.setInputs(
        [byGroup, read](int g, std::int64_t step) {
            const CrowdParams& c = byGroup[static_cast<std::size_t>(g)];
            crowd::GroupInput in;
            in.speedScale = read(c.speedScale, step, in.speedScale);
            in.gather = read(c.gather, step, in.gather);
            in.density = read(c.density, step, in.density);
            return in;
        },
        key);
}

void Composition::driveNavigatedCrowd(double seconds) {
    crowdDebugPoints_.clear();
    crowdDebugColors_.clear();
    if (crowd_.empty() || params_ == nullptr) {
        return;
    }
    syncCrowdInputs();
    if (seconds > currentTime_) { // while nothing plays, an edit need not walk the crowd from the start again
        syncCrowdFeet();
    }
    crowd_.advanceTo(seconds);
    const crowd::CrowdState& st = crowd_.state();
    for (std::size_t i = 0; i < crowd_.size(); ++i) {
        const std::string& name = crowd_.agents()[i].node;
        const crowd::AgentPose pose = crowd_.pose(i, seconds);
        const std::string prefix = prefix_ + "nodes/" + name + "/";
        if (auto* position = params_->findAs<glm::vec3>(prefix + "position")) {
            for (std::size_t c = 0; c < 3; ++c) {
                position->setFinalComponent(c, pose.position[static_cast<glm::length_t>(c)]);
            }
        }
        if (auto* rotation = params_->findAs<glm::vec3>(prefix + "rotation")) {
            float deg = glm::degrees(pose.yaw);
            deg = std::fmod(deg + 540.0f, 360.0f) - 180.0f;
            rotation->setFinalComponent(1, deg);
        }
        if (pose.clip != nullptr) {
            const crowd::GroupDesc& g = crowdDesc_.groups[static_cast<std::size_t>(crowd_.agents()[i].group)];
            setNodeAnimation(name, *pose.clip, pose.clipOrigin, g.gait.blend, pose.clipRate, /*rebase=*/true,
                             /*loop=*/true, pose.activityStart);
        }
        // The debug layer (ADR-2228): the agent's disc coloured by its state, its corridor, its goal.
        static const glm::vec4 kModeColour[] = {
            {0.6f, 0.6f, 0.6f, 1.0f}, // idle
            {0.9f, 0.8f, 0.2f, 1.0f}, // departing
            {0.2f, 0.8f, 1.0f, 1.0f}, // moving
            {0.2f, 1.0f, 0.3f, 1.0f}, // arrived
            {0.6f, 0.4f, 1.0f, 1.0f}, // dwelling
            {1.0f, 0.15f, 0.15f, 1.0f}, // unreachable
        };
        const crowd::AgentMode mode = st.mode[i];
        glm::vec4 colour = kModeColour[static_cast<std::size_t>(mode)];
        if (mode == crowd::AgentMode::Moving && st.slowFor[i] > 2.0f) {
            colour = glm::vec4(1.0f, 0.5f, 0.0f, 1.0f); // wedged
        }
        if (mode == crowd::AgentMode::Moving && st.heldAt[i] >= 0) {
            colour = glm::vec4(1.0f, 0.9f, 0.6f, 1.0f); // ADR-2224: waiting its turn at a portal
        }
        const auto seg = [&](glm::vec3 a, glm::vec3 b, glm::vec4 c) {
            crowdDebugPoints_.push_back(a);
            crowdDebugPoints_.push_back(b);
            crowdDebugColors_.push_back(c);
        };
        const float r = crowdDesc_.groups[static_cast<std::size_t>(crowd_.agents()[i].group)].radius;
        const glm::vec3 base = pose.position + glm::vec3(0.0f, 0.05f, 0.0f);
        constexpr int kSides = 12;
        for (int k = 0; k < kSides; ++k) {
            const float a0 = 6.2831853f * static_cast<float>(k) / kSides;
            const float a1 = 6.2831853f * static_cast<float>(k + 1) / kSides;
            seg(base + r * glm::vec3(std::sin(a0), 0.0f, std::cos(a0)), base + r * glm::vec3(std::sin(a1), 0.0f, std::cos(a1)),
                colour);
        }
        seg(base, base + glm::vec3(std::sin(pose.yaw), 0.0f, std::cos(pose.yaw)) * (r * 2.0f), colour);
        if (mode == crowd::AgentMode::Moving) {
            glm::vec3 prev = base;
            const auto& path = st.path[i];
            for (std::size_t k = st.cursor[i]; k < path.size(); ++k) {
                const glm::vec3 q(path[k].x, base.y, path[k].y);
                seg(prev, q, glm::vec4(0.3f, 0.6f, 1.0f, 0.6f));
                prev = q;
            }
        }
        if (mode != crowd::AgentMode::Idle) {
            const glm::vec3 gp(st.goal[i].x, base.y, st.goal[i].y);
            seg(gp - glm::vec3(0.15f, 0.0f, 0.0f), gp + glm::vec3(0.15f, 0.0f, 0.0f), glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
            seg(gp - glm::vec3(0.0f, 0.0f, 0.15f), gp + glm::vec3(0.0f, 0.0f, 0.15f), glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
    }
    // ADR-2224: each portal, green across the direction it admits (the jamb line, and a tick that way).
    for (std::size_t pi = 0; pi < crowdDesc_.portals.size(); ++pi) {
        const crowd::PortalDesc& p = crowdDesc_.portals[pi];
        const glm::vec2 mid = 0.5f * (p.a + p.b);
        const glm::vec2 t = glm::normalize(p.b - p.a);
        const glm::vec2 dir = glm::vec2(-t.y, t.x) * static_cast<float>(st.portalActive[pi]);
        const glm::vec4 c(0.2f, 1.0f, 0.4f, 1.0f);
        crowdDebugPoints_.emplace_back(p.a.x, 0.08f, p.a.y);
        crowdDebugPoints_.emplace_back(p.b.x, 0.08f, p.b.y);
        crowdDebugColors_.push_back(c);
        crowdDebugPoints_.emplace_back(mid.x, 0.08f, mid.y);
        crowdDebugPoints_.emplace_back(mid.x + dir.x * 1.5f, 0.08f, mid.y + dir.y * 1.5f);
        crowdDebugColors_.push_back(c);
    }
    for (const crowd::OrcaSegment& w : crowd_.walls()) {
        const float y = 0.05f;
        crowdDebugPoints_.emplace_back(w.a.x, y, w.a.y);
        crowdDebugPoints_.emplace_back(w.b.x, y, w.b.y);
        crowdDebugColors_.emplace_back(1.0f, 1.0f, 1.0f, 1.0f);
    }
    // ADR-2225: a formation's anchor (magenta cross, with its heading) and each member's slot (a small cyan cross).
    const crowd::CrowdState& fs = crowd_.state();
    const auto cross = [&](glm::vec2 p, float r, glm::vec4 c) {
        crowdDebugPoints_.emplace_back(p.x - r, 0.08f, p.y);
        crowdDebugPoints_.emplace_back(p.x + r, 0.08f, p.y);
        crowdDebugColors_.push_back(c);
        crowdDebugPoints_.emplace_back(p.x, 0.08f, p.y - r);
        crowdDebugPoints_.emplace_back(p.x, 0.08f, p.y + r);
        crowdDebugColors_.push_back(c);
    };
    for (std::size_t g = 0; g < fs.formEntry.size(); ++g) {
        if (fs.formEntry[g] < 0) {
            continue;
        }
        const glm::vec4 magenta(1.0f, 0.2f, 0.9f, 1.0f);
        cross(fs.formAnchor[g], 0.6f, magenta);
        const glm::vec2 tip = fs.formAnchor[g] + 1.5f * fs.formHeading[g];
        crowdDebugPoints_.emplace_back(fs.formAnchor[g].x, 0.08f, fs.formAnchor[g].y);
        crowdDebugPoints_.emplace_back(tip.x, 0.08f, tip.y);
        crowdDebugColors_.push_back(magenta);
    }
    for (std::size_t i = 0; i < fs.formSlot.size(); ++i) {
        if (fs.formSlot[i] >= 0 && fs.mode[i] != crowd::AgentMode::Arrived) {
            cross(fs.goal[i], 0.2f, glm::vec4(0.2f, 0.9f, 1.0f, 1.0f));
        }
    }
}

void Composition::registerCrowdParameters(params::ParameterSet& params) {
    for (const CrowdParams& c : crowds_) {
        for (const char* leaf : {"look", "sway", "lag", "lookTarget", "speedScale", "gather", "density"}) {
            params.remove(prefix_ + "crowds/" + c.name + "/" + leaf);
        }
    }
    crowds_.clear();
    for (const auto& np : nodes_) {
        const std::string& name = np->animation.crowd;
        if (name.empty() || std::any_of(crowds_.begin(), crowds_.end(), [&](const CrowdParams& c) { return c.name == name; })) {
            continue;
        }
        const std::string base = prefix_ + "crowds/" + name + "/";
        CrowdParams c;
        c.name = name;
        c.look = &params.add(floatDesc(base + "look", 0.0f, 0.0f, 1.0f, 0.0f, 1.0f));
        c.sway = &params.add(floatDesc(base + "sway", 0.0f, 0.0f, 1.0f, 0.0f, 1.0f));
        c.lag = &params.add(floatDesc(base + "lag", 0.0f, -600.0f, 600.0f, 0.0f, 10.0f));
        c.lookTarget = &params.add(vec3Desc(base + "lookTarget", glm::vec3(0.0f), -1e5f, 1e5f, -1e3f, 1e3f));
        c.speedScale = &params.add(floatDesc(base + "speedScale", 1.0f, crowd::kSpeedScaleMin, crowd::kSpeedScaleMax,
                                             crowd::kSpeedScaleMin, crowd::kSpeedScaleMax));
        c.gather = &params.add(floatDesc(base + "gather", 0.0f, 0.0f, 1.0f, 0.0f, 1.0f));
        c.density = &params.add(floatDesc(base + "density", 1.0f, crowd::kDensityMin, crowd::kDensityMax,
                                          crowd::kDensityMin, crowd::kDensityMax));
        crowds_.push_back(c);
    }
}

// ADR-2117: hand each member's rig its crowd's clock lag and its "crowd-look" / "crowd-sway" layers their weights and
// the look target (in the rig's own frame). A pure function of this frame's parameters: nothing is remembered.
void Composition::driveCrowds() {
    if (crowds_.empty()) {
        return;
    }
    for (const auto& np : nodes_) {
        CompositionNode& node = *np;
        if (node.animation.crowd.empty() || node.rigs.empty()) {
            continue;
        }
        const auto it = std::find_if(crowds_.begin(), crowds_.end(),
                                     [&](const CrowdParams& c) { return c.name == node.animation.crowd; });
        if (it == crowds_.end()) {
            continue;
        }
        const float look = std::clamp(it->look->value(), 0.0f, 1.0f) * std::clamp(node.animation.crowdWeight, 0.0f, 1.0f);
        const float sway = std::clamp(it->sway->value(), 0.0f, 1.0f);
        const float lag = it->lag->value();
        glm::vec3 localTarget(0.0f);
        if (look > 0.0f) {
            const glm::mat4 world = nodeWorldTransform(node).matrix();
            localTarget = glm::vec3(glm::inverse(world) * glm::vec4(it->lookTarget->value(), 1.0f));
        }
        for (const RigId id : node.rigs) {
            if (id >= scene_.rigs.size()) {
                continue;
            }
            SkinnedRig& rig = scene_.rigs[id];
            rig.clockLag = static_cast<double>(lag);
            for (PoseLayer& layer : rig.layers.layers()) {
                if (layer.name == "crowd-look") {
                    layer.weight = look;
                    layer.weightBefore = look;
                    layer.blendSeconds = 0.0f;
                    layer.target = localTarget;
                    layer.hasTarget = look > 0.0f;
                } else if (layer.name == "crowd-sway") {
                    layer.weight = sway;
                    layer.weightBefore = sway;
                    layer.blendSeconds = 0.0f;
                }
            }
        }
    }
}

Composition::ClipReadout Composition::clipReadout(const std::string& nodeName, double now) const {
    ClipReadout out;
    const CompositionNode* node = findNode(nodeName);
    if (node == nullptr || node->rigs.empty() || node->rigs.front() >= scene_.rigs.size()) {
        return out;
    }
    const SkinnedRig& rig = scene_.rigs[node->rigs.front()];
    if (!rig.player.active()) {
        return out;
    }
    out.found = true;
    out.state = std::string(rig.player.currentState());
    const int index = rig.player.currentStateIndex();
    const auto& state = rig.player.states()[static_cast<std::size_t>(index)];
    const float clipStart = state.clip < rig.clips.size() ? rig.clips[state.clip].start : 0.0f;
    out.clipSeconds = rig.player.stateTime(rig.clips, now) - clipStart;
    out.speed = rig.player.currentSpeed();
    out.startSeconds = rig.player.currentStart();
    out.loops = rig.player.currentLooping();
    out.finished = rig.player.finished(rig.clips, now);
    out.fadingFrom = std::string(rig.player.fadingState());
    return out;
}

const ClipSemanticsTable* Composition::clipSemanticsFor(const std::string& nodeName) const {
    const CompositionNode* node = findNode(nodeName);
    if (node == nullptr) {
        return nullptr;
    }
    for (const RigId id : node->rigs) {
        if (id < scene_.rigs.size()) {
            return scene_.rigs[id].semantics();
        }
    }
    return nullptr;
}

bool Composition::setNodeAnimation(const std::string& nodeName, const std::string& state, double now,
                                   float blend, float speed, bool rebase, std::optional<bool> loop,
                                   std::optional<double> blendFrom) {
    CompositionNode* node = findNode(nodeName);
    return node != nullptr && setNodeAnimation(*node, state, now, blend, speed, rebase, loop, blendFrom);
}

bool Composition::setNodeAnimation(CompositionNode& target, const std::string& state, double now, float blend,
                                   float speed, bool rebase, std::optional<bool> loop,
                                   std::optional<double> blendFrom) {
    CompositionNode* const node = &target;
    // Idempotent, so a sequencer may call this every frame: the same state at the same phase origin
    // with the same rate is already in force and re-pushing it would restart the cross-fade.
    if (node->animationPushed && node->animation.state == state && node->animationApplied == state &&
        node->animationAppliedAt == now && node->animation.blend == blend &&
        node->animation.speed == speed && node->animationRebase == rebase && node->animationLoop == loop &&
        (blendFrom ? node->animationBlendFrom == *blendFrom : std::isnan(node->animationBlendFrom))) {
        return true;
    }
    if (!node->animationAuthored) {
        node->animationAuthored =
            CompositionNode::AuthoredClip{node->animation.state, node->animation.blend, node->animation.speed};
    }
    node->animationBlendFrom = blendFrom ? *blendFrom : std::numeric_limits<double>::quiet_NaN(); // ADR-2129
    node->animationLoop = loop;
    node->animation.state = state;
    node->animation.blend = blend;
    node->animation.speed = speed;
    node->animationApplied = state;
    node->animationAppliedAt = now;
    node->animationPushed = false;
    node->animationRebase = rebase;
    return true;
}

// ---- multiple cameras (ADR-245) -----------------------------------------------------------------

void Composition::registerCameraChannels(params::ParameterSet& params, float reach) {
    // ADR-245: every authored camera's own channels, under `cameras/<slug>/`. Ordinary parameters,
    // which is the entire animation story: a camera is keyframed by putting timeline keys on these,
    // modulated by routing audio at them, and "static" by leaving them alone. There is no camera
    // animation system because there did not need to be one.
    cameraDirection_.ensureMainCamera();
    cameraChannels_.clear();
    for (const CameraRig& rig : cameraDirection_.cameras) {
        if (rig.id == kMainCamera) {
            continue; // its channels are the `camera/*` handles above
        }
        const std::string p = prefix_ + rig.channelPrefix();
        CameraChannels ch;
        ch.id = rig.id;
        ch.position = &params.add(vec3Desc(p + "position", rig.position, -1e5f, 1e5f, -reach, reach));
        ch.target = &params.add(vec3Desc(p + "target", rig.target, -1e5f, 1e5f, -reach, reach));
        ch.fov = &params.add(floatDesc(p + "fov", rig.fovDegrees, 5.0f, 120.0f, 20.0f, 90.0f));
        ch.focalLength = &params.add(floatDesc(p + "focalLength", rig.focalLength, 0.0f, 800.0f, 0.0f, 200.0f));
        ch.splineT = &params.add(floatDesc(p + "splineT", rig.splineT, -10.0f, 10.0f, 0.0f, 1.0f));
        ch.lookAhead = &params.add(floatDesc(p + "lookAhead", rig.lookAhead, -100.0f, 100.0f, 0.0f, 10.0f));
        ch.splineOffset =
            &params.add(vec3Desc(p + "splineOffset", rig.splineOffset, -1e3f, 1e3f, -5.0f, 5.0f));
        // ADR-760: what makes "chase low, rise over him, pass ahead" one editable camera -- a follow
        // rig whose offset is keyed over the shot -- rather than forty-eight opaque camera keys.
        if (!rig.followNode.empty()) {
            ch.followOffset = &params.add(vec3Desc(p + "followOffset", rig.followOffset, -1e3f, 1e3f, -20.0f, 20.0f));
        }
        if (!rig.aimNode.empty()) {
            ch.aimOffset = &params.add(vec3Desc(p + "aimOffset", rig.aimOffset, -1e3f, 1e3f, -10.0f, 10.0f));
        }
        cameraChannels_.push_back(ch);
    }
}

void Composition::followCameraWarps(const glm::vec3& eye) {
    // ADR-1044: a `warp` with count 1 is a near-field tremble centred on the camera: its `axis` is kept on
    // the eye, in the object's local frame (so it must sit above any screw, in object coordinates).
    for (SdfObject& so : scene_.sdfs) {
        const glm::vec3 local = glm::vec3(glm::inverse(so.transform.matrix()) * glm::vec4(eye, 1.0f));
        const auto visit = [&](spatial::SdfNode& n, const auto& self) -> void {
            if (n.kind == spatial::SdfNodeKind::Warp && n.count == 1) {
                n.axis = local;
            }
            for (spatial::SdfNode& c : n.children) {
                self(c, self);
            }
        };
        visit(so.tree.root, visit);
    }
}

double Composition::journeyCameraDistance() const {
    return journeyDistance_ != nullptr ? static_cast<double>(journeyDistance_->value()) : 0.0;
}

JourneyPose Composition::guardJourneyPose(JourneyPose pose, std::size_t chapter) const {
    if (!journey_ || journey_->chapter(chapter).world.collide.empty()) {
        return pose;
    }
    const float radius = journeyRadius_ != nullptr ? journeyRadius_->value() : journey_->chapter(chapter).world.radius;
    if (radius <= 0.0f) {
        return pose;
    }
    const std::string name = sanitise(prefix_) + journey_->chapter(chapter).world.collide;
    for (const SdfObject& so : scene_.sdfs) {
        if (so.name != name || !so.visible) {
            continue;
        }
        // The eye in the tree's frame; the guard pushes it out along the field's normal, twice (a
        // corner can need a second push), and the aim moves with it so the view direction is kept.
        const glm::mat4 toWorld = so.transform.matrix();
        const glm::mat4 toLocal = glm::inverse(toWorld);
        const float scale = std::max(so.transform.scale.x, 1e-6f);
        glm::vec3 local = glm::vec3(toLocal * glm::vec4(pose.eye, 1.0f));
        const float r = radius / scale;
        // The screw's seam guard (ADR-1040) caps the field at the cell boundary for the march; to the
        // camera it would read as a wall at every seam, so the guard queries the tree without it.
        spatial::SdfTree tree = so.tree;
        const auto unseam = [](spatial::SdfNode& n, const auto& self) -> void {
            if (n.kind == spatial::SdfNodeKind::Screw) {
                n.offset = 0.0f;
            }
            for (spatial::SdfNode& c : n.children) {
                self(c, self);
            }
        };
        unseam(tree.root, unseam);
        for (int pass = 0; pass < 2; ++pass) {
            const float d = tree.evaluate(local, currentTime_, &scene_.fields);
            if (!(d < r)) {
                break;
            }
            const glm::vec3 n = tree.normal(local, currentTime_, 0.01f, &scene_.fields);
            local += n * (r - d);
        }
        const glm::vec3 eye = glm::vec3(toWorld * glm::vec4(local, 1.0f));
        pose.target += eye - pose.eye;
        pose.eye = eye;
        break;
    }
    return pose;
}

glm::vec3 Composition::splineCameraUp() const {
    // ADR-1541: the world's up turned toward the spline's normal at the camera's point by `camera/splineUp`. A pure
    // function of the parameters (no state between frames), so a seek lands where play does.
    const glm::vec3 worldUp(0.0f, 1.0f, 0.0f);
    const float weight = cameraSplineUp_ != nullptr ? std::clamp(cameraSplineUp_->value(), 0.0f, 1.0f) : 0.0f;
    const int cameraMode = cameraMode_ != nullptr ? cameraMode_->value() : cameraModeSetting_;
    if (weight <= 0.0f || cameraMode != 2 || cameraSplineSetting_.empty()) {
        return worldUp;
    }
    const spatial::Spline* spline = scene_.splines.find(prefixed(sanitise(prefix_), cameraSplineSetting_));
    if (spline == nullptr) {
        return worldUp;
    }
    const float length = spline->length();
    const float tRaw = cameraSplineT_ != nullptr ? cameraSplineT_->value() : 0.0f;
    const float t = spline->closed ? tRaw - std::floor(tRaw) : std::clamp(tRaw, 0.0f, 1.0f);
    const glm::vec3 n = spline->sampleByDistance(t * length).normal;
    if (glm::dot(n, n) < 1e-12f) {
        return worldUp;
    }
    const glm::quat full = glm::rotation(worldUp, glm::normalize(n));
    return glm::normalize(glm::slerp(glm::quat(1.0f, 0.0f, 0.0f, 0.0f), full, weight) * worldUp);
}

float Composition::splineBankDegrees() const {
    // ADR-1166: how far the spline's heading turns between the camera and the point it looks at, seen from above
    // (positive = turning left, counter-clockwise), times the bank. The camera leans into the turn: a left turn rolls
    // the up vector left. Clamped to 45 degrees, so a hairpin cannot roll the horizon over.
    const float bank = cameraSplineBank_ != nullptr ? cameraSplineBank_->value() : 0.0f;
    const int cameraMode = cameraMode_ != nullptr ? cameraMode_->value() : cameraModeSetting_;
    if (bank == 0.0f || cameraMode != 2 || cameraSplineSetting_.empty()) {
        return 0.0f;
    }
    const spatial::Spline* spline = scene_.splines.find(prefixed(sanitise(prefix_), cameraSplineSetting_));
    if (spline == nullptr) {
        return 0.0f;
    }
    const float length = spline->length();
    const float tRaw = cameraSplineT_ != nullptr ? cameraSplineT_->value() : 0.0f;
    const float t = spline->closed ? tRaw - std::floor(tRaw) : std::clamp(tRaw, 0.0f, 1.0f);
    const float lookAhead = cameraLookAhead_ != nullptr ? cameraLookAhead_->value() : 2.0f;
    const glm::vec3 a = spline->sampleByDistance(t * length).tangent;
    const glm::vec3 b = spline->sampleByDistance(t * length + lookAhead).tangent;
    const glm::vec2 ha(a.x, a.z);
    const glm::vec2 hb(b.x, b.z);
    if (glm::dot(ha, ha) < 1e-8f || glm::dot(hb, hb) < 1e-8f) {
        return 0.0f;
    }
    // atan2 of the cross and dot of the two headings; with +X right and +Z toward the viewer, a turn from -Z toward
    // -X (left) has a positive (z-x) cross, so negate to read left as positive about +Y.
    const float turn = -std::atan2(ha.x * hb.y - ha.y * hb.x, glm::dot(ha, hb));
    // camera/roll turns the up vector about the line of sight, positive toward the right of frame for a camera looking
    // down -Z; leaning INTO a left turn tilts the up vector left, so a left turn is a negative roll.
    return std::clamp(-bank * turn, -45.0f, 45.0f);
}

CameraPose Composition::evaluateMainCamera() const {
    // Byte for byte the placement this file has always done, moved into a function so the camera
    // director can ask for it like it asks for any other camera's. Orbit lives only here: it
    // integrates `orbitSpeed * dt` into `cameraAngle_`, which makes it the one placement in this
    // engine that depends on how the playhead arrived rather than on where it is. Authored cameras
    // do not get it (scene/camera_rig.hpp).
    CameraPose pose;
    const float fit = fitDistance();
    const float distance =
        cameraDistance_ != nullptr ? cameraDistance_->value() : cameraDistanceSetting_.value_or(fit);
    const float height = cameraHeight_ != nullptr
                             ? cameraHeight_->value()
                             : cameraHeightSetting_.value_or(center_.y + radius_ * 0.35f);
    pose.fovDegrees = cameraFov_ != nullptr ? cameraFov_->value() : cameraFovSetting_;
    const int cameraMode = cameraMode_ != nullptr ? cameraMode_->value() : cameraModeSetting_;
    const spatial::Spline* cameraSpline =
        cameraMode == 2 && !cameraSplineSetting_.empty()
            ? scene_.splines.find(prefixed(sanitise(prefix_), cameraSplineSetting_))
            : nullptr;
    if (cameraMode == 2 && cameraSpline != nullptr) {
        // Spline camera: position at splineT (fraction of the length, wrapped for closed splines),
        // target lookAhead units further along, offset expressed in the local frame.
        const float length = cameraSpline->length();
        const float tRaw = cameraSplineT_ != nullptr ? cameraSplineT_->value() : 0.0f;
        const float t = cameraSpline->closed ? tRaw - std::floor(tRaw) : std::clamp(tRaw, 0.0f, 1.0f);
        const float lookAhead = cameraLookAhead_ != nullptr ? cameraLookAhead_->value() : 2.0f;
        const glm::vec3 offset = cameraSplineOffset_ != nullptr ? cameraSplineOffset_->value() : glm::vec3(0.0f);
        const spatial::SplineSample at = cameraSpline->sampleByDistance(t * length);
        const float aheadDistance = t * length + lookAhead;
        const spatial::SplineSample ahead = cameraSpline->sampleByDistance(aheadDistance);
        // An open spline clamps its samples, so near an end the look-ahead point would stop on the end point and,
        // parked there, coincide with the camera: its aim was then float rounding, a random direction each frame
        // (THE RIFT's flight ran off its path). Past either end the look-ahead continues straight along the tangent.
        glm::vec3 aheadPosition = ahead.position;
        if (!cameraSpline->closed) {
            const float beyond = aheadDistance > length ? aheadDistance - length : std::min(aheadDistance, 0.0f);
            aheadPosition += ahead.tangent * beyond;
        }
        const glm::vec3 frameOffset = at.binormal * offset.x + at.normal * offset.y + at.tangent * offset.z;
        pose.position = at.position + frameOffset;
        pose.target = aheadPosition + at.binormal * offset.x + at.normal * offset.y;
        ensureDistinctAim(pose, at.tangent);
    } else if (cameraMode == 3 && journey_) {
        // ADR-1042: the journey. Parameters when attached, the defaults otherwise.
        const auto val = [](const params::Parameter<float>* p, float d) { return p != nullptr ? p->value() : d; };
        JourneyView view;
        view.distance = static_cast<double>(val(journeyDistance_, 0.0f));
        view.lookAhead = val(journeyLookAhead_, 4.0f);
        view.height = val(journeyHeight_, 1.6f);
        view.yawDegrees = val(journeyYaw_, 0.0f);
        view.pitchDegrees = val(journeyPitch_, 0.0f);
        view.bob = val(journeyBob_, 0.0f);
        view.stride = val(journeyStride_, 1.4f);
        view.swayDegrees = val(journeySway_, 0.0f);
        view.swayRate = val(journeySwayRate_, 0.07f);
        view.time = currentTime_;
        view.lookAt = journeyLookAt_ != nullptr ? journeyLookAt_->value() : glm::vec3(0.0f);
        view.lookAtWeight = val(journeyLookAtWeight_, 0.0f);
        const JourneyPose jp = guardJourneyPose(journey_->pose(view), journey_->chapterAt(view.distance));
        pose.position = jp.eye;
        pose.target = jp.target;
        ensureDistinctAim(pose);
    } else if (cameraMode == 1) {
        // Free camera: explicit position and target (keyable on the timeline, modulatable).
        pose.position = cameraPosition_ != nullptr ? cameraPosition_->value() : cameraPositionSetting_;
        pose.target = cameraTarget_ != nullptr ? cameraTarget_->value() : cameraTargetSetting_;
        ensureDistinctAim(pose);
        if ((frameCounter_++ % 120) == 0) {
            log::debug("free camera pos ({:.1f} {:.1f} {:.1f}) target ({:.1f} {:.1f} {:.1f})", pose.position.x,
                       pose.position.y, pose.position.z, pose.target.x, pose.target.y, pose.target.z);
        }
    } else {
        // ADR-1123: the orbit circles and looks at its pivot, mix(bounds centre, orbitPivot, weight).
        const float w = std::clamp(
            cameraOrbitPivotWeight_ != nullptr ? cameraOrbitPivotWeight_->value() : cameraOrbitPivotWeightSetting_, 0.0f,
            1.0f);
        const glm::vec3 pivot = glm::mix(
            center_, cameraOrbitPivot_ != nullptr ? cameraOrbitPivot_->value() : cameraOrbitPivotSetting_, w);
        pose.position =
            pivot + glm::vec3(std::sin(cameraAngle_) * distance, 0.0f, std::cos(cameraAngle_) * distance);
        pose.position.y = height;
        pose.target = pivot;
        ensureDistinctAim(pose);
    }
    return pose;
}

namespace {

// ADR-911: the terrain a walking subject stands on, for `CameraRig::followGround` -- the navigator's
// ground (`WorldMap::height`), which is what entities are grounded on.
class TerrainFollowGround final : public FollowGround {
public:
    explicit TerrainFollowGround(const world::TerrainQuery& terrain) : terrain_(terrain) {}
    [[nodiscard]] float heightAt(glm::vec2 xz) const override { return terrain_.heightAt(xz); }

private:
    const world::TerrainQuery& terrain_;
};

// The surface the clearance floor stands on: water or ground, whichever is higher.
float clearanceSurfaceAt(const world::TerrainQuery& terrain, glm::vec2 xz) { return terrain.surfaceAt(xz); }

} // namespace

CameraPose Composition::evaluateAuthoredCamera(const CameraRig& rig, const CameraChannels* channels) const {
    CameraPose pose;
    // The parameters when the composition is attached, the authored bases when it is not: the same
    // rule every other property in this file follows, and what lets a test evaluate a camera
    // without standing up a parameter set.
    pose.position = channels != nullptr ? channels->position->value() : rig.position;
    pose.target = channels != nullptr ? channels->target->value() : rig.target;
    pose.fovDegrees = channels != nullptr ? channels->fov->value() : rig.fovDegrees;
    pose.focalLength = channels != nullptr ? channels->focalLength->value() : rig.focalLength;
    if (rig.placement == CameraPlacement::Spline && !rig.spline.empty()) {
        if (const spatial::Spline* spline = scene_.splines.find(prefixed(sanitise(prefix_), rig.spline));
            spline != nullptr) {
            const float length = spline->length();
            const float tRaw = channels != nullptr ? channels->splineT->value() : rig.splineT;
            const float t = spline->closed ? tRaw - std::floor(tRaw) : std::clamp(tRaw, 0.0f, 1.0f);
            const float lookAhead = channels != nullptr ? channels->lookAhead->value() : rig.lookAhead;
            const glm::vec3 offset =
                channels != nullptr ? channels->splineOffset->value() : rig.splineOffset;
            const spatial::SplineSample at = spline->sampleByDistance(t * length);
            const spatial::SplineSample ahead = spline->sampleByDistance(t * length + lookAhead);
            pose.position = at.position + at.binormal * offset.x + at.normal * offset.y + at.tangent * offset.z;
            pose.target = ahead.position + at.binormal * offset.x + at.normal * offset.y;
            ensureDistinctAim(pose, at.tangent);
            return pose;
        }
        // A spline camera whose spline is not in the scene falls back to its free pose rather than
        // to the origin: a camera that silently jumps to (0,0,0) is a bug that looks like a cut.
    }
    // A camera that watches something: resolved against where that node is, which is what lets one
    // camera cover an event that moves. The node not being there leaves the channels in charge
    // rather than sending the camera to the origin.
    //
    // ADR-911: "where that node is" is the rig's subject REFERENCE -- the node's own past (HIST)
    // through the rig's kernel, a pure function of the history, so a scrub lands where a play does.
    // With every knob at 0 it is the node at this instant, exactly as before. The eye reads it at
    // t - lag and the aim at t, and when the two nodes are one node they read one reference: an eye
    // filtered differently from its aim is a nod.
    FollowFilter filter;
    filter.horizontalSeconds = rig.followSmoothSeconds;
    filter.verticalSeconds = rig.followVerticalSmoothSeconds;
    filter.headingSeconds = rig.followLocal ? rig.followHeadingSmoothSeconds : 0.0;
    filter.lead = rig.followLead;
    filter.ground = rig.followGround;
    // The ground is read only by a rig that asks for it: `followGround`, or a clearance floor.
    const world::TerrainQuery terrain =
        (rig.followGround || rig.followClearance > 0.0f) ? terrainQuery() : world::TerrainQuery{};
    const TerrainFollowGround ground(terrain);
    const FollowGround* groundPtr = terrain.valid() && rig.followGround ? &ground : nullptr;
    const bool smooths = rig.followSmoothSeconds > 0.0 || rig.followVerticalSmoothSeconds > 0.0;
    // The follow node's reference at t, when the eye read it there: the aim of a rig that aims at
    // what it follows is the same number, and need not run the kernel twice.
    std::optional<glm::vec3> followReferenceNow;

    if (!rig.followNode.empty()) {
        if (const CompositionNode* node = findNode(rig.followNode); node != nullptr) {
            const bool needsHistory = rig.readsSubjectHistory();
            const SubjectTrail trail(historyBank_, subjectRing(rig.followNode, needsHistory), currentTime_,
                                     subjectHead(*node));
            const FollowReference ref =
                followReference(trail, currentTime_ - std::max(rig.followLagSeconds, 0.0), filter, groundPtr);
            if (!(rig.followLagSeconds > 0.0)) {
                followReferenceNow = ref.position;
            }
            // World axes by default, which is every rig that existed before this; the subject's own
            // frame when asked, which is what makes "behind" mean behind. ADR-911: its HEADING --
            // the yaw alone, kernel-filtered -- not its drawn rotation, which also carries the sway,
            // the nod and the slope tilt, and swung the camera through all three.
            const glm::vec3 authored =
                channels != nullptr && channels->followOffset != nullptr ? channels->followOffset->value() : rig.followOffset;
            const glm::vec3 offset =
                rig.followLocal ? glm::angleAxis(ref.heading, glm::vec3(0.0f, 1.0f, 0.0f)) * authored : authored;
            pose.position = ref.position + offset;

            // The whole of camera collision: keep the eye above the surface. Applied to the filtered
            // eye, after the offset, because it is the camera that hits the hill.
            //
            // `surfaceAt` rather than `heightAt`, so the camera does not dive through a lake on its
            // way round a shoreline -- a shot from under water is a decision, not a side effect of
            // chasing something downhill. ADR-911: a softplus rather than a `max`, so the eye's
            // vertical velocity does not step where the floor takes hold or lets go.
            if (rig.followClearance > 0.0f && terrain.valid()) {
                const float floorY = clearanceSurfaceAt(terrain, glm::vec2(pose.position.x, pose.position.z)) +
                                     rig.followClearance;
                pose.position.y = softFloor(pose.position.y, floorY);
            }
        }
    }
    if (!rig.aimNode.empty()) {
        if (const CompositionNode* node = findNode(rig.aimNode); node != nullptr) {
            glm::vec3 subject = subjectHead(*node).position;
            if (smooths && followReferenceNow && rig.aimNode == rig.followNode) {
                subject = *followReferenceNow;
            } else if (smooths) {
                // The aim reads the same kernel at t. Its heading is never used.
                FollowFilter aim = filter;
                aim.headingSeconds = 0.0;
                const SubjectTrail trail(historyBank_, subjectRing(rig.aimNode, true), currentTime_,
                                         subjectHead(*node));
                subject = followReference(trail, currentTime_, aim, groundPtr).position;
            }
            pose.target = subject + (channels != nullptr && channels->aimOffset != nullptr ? channels->aimOffset->value()
                                                                                             : rig.aimOffset);
        }
    }
    ensureDistinctAim(pose);
    return pose;
}

Result<void> Composition::setCameraDirection(CameraDirection direction) {
    direction.ensureMainCamera();
    if (auto ok = direction.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    cameraDirection_ = std::move(direction);
    // The channels of a camera that has just appeared do not exist yet. Re-registering is the
    // caller's job (Engine::refreshCameraParameters), because the timeline has to re-bind with it
    // and this object cannot do that alone; until then the authored bases are used, which is the
    // same rule an unattached composition follows.
    if (params_ != nullptr) {
        registerCameraChannels(*params_, 10.0f * std::max(radius_, 1.0f));
    }
    return {};
}

bool Composition::cameraIsAnimated(CameraId id, const params::Timeline& timeline) const {
    const CameraRig* rig = cameraDirection_.find(id);
    if (rig == nullptr) {
        return false;
    }
    const std::string p = prefix_ + rig->channelPrefix();
    // "Animated" is not a mode and not a stored flag: it is the question "does the timeline drive
    // any of this camera's channels", asked of the timeline. That is the whole of the difference
    // between a static camera and an animated one, and it means there is no state to keep in step.
    static constexpr const char* kChannels[] = {"position", "target", "fov", "focalLength", "splineT"};
    for (const char* channel : kChannels) {
        if (timeline.isAutomated(p + channel)) {
            return true;
        }
    }
    return false;
}

void Composition::observeCameraEvents(double seconds) {
    // A staging scenario is live state, not a span on the timeline (ADR-210): it is begun by
    // `autoStart` or a signal edge, and nothing anywhere records when it will end. So the director's
    // view of an event is what this composition has *seen*: an entry opens the frame a scenario's
    // role binding appears and closes the frame it lets go. An entry still open has
    // `endSeconds <= startSeconds`, which `resolveActiveCamera` reads as "still running".
    //
    // This is the only part of camera direction that is not a pure function of the playhead, and it
    // is the same compromise ADR-217's hold already makes, for the same reason. A seek clears it.
    for (const CameraRig& rig : cameraDirection_.cameras) {
        if (rig.eventScenario.empty()) {
            continue;
        }
        const std::string_view beat = staging_.beat(rig.eventScenario);
        bool engaged = false;
        if (rig.eventBeats.empty()) {
            // Running *and* holding a subject. `running()` alone goes true on the frame the scenario
            // starts looking for one, which can be seconds before there is anything to show.
            engaged = !staging_.binding(rig.eventScenario, "target").empty();
        } else {
            engaged = std::ranges::any_of(rig.eventBeats,
                                          [&](const std::string& name) { return beat == name; });
        }
        CameraEventSpan* open = nullptr;
        for (CameraEventSpan& span : cameraEvents_) {
            if (span.name == rig.eventScenario && span.endSeconds <= span.startSeconds) {
                open = &span;
                break;
            }
        }
        if (engaged && open == nullptr) {
            cameraEvents_.push_back(CameraEventSpan{rig.eventScenario, seconds, seconds});
        } else if (!engaged && open != nullptr) {
            open->endSeconds = seconds;
        }
    }
    // A span nobody can still be inside is dropped, so a ten-minute piece with sixty abductions does
    // not grow a table the resolver walks every frame.
    std::erase_if(cameraEvents_, [seconds](const CameraEventSpan& span) {
        return span.endSeconds > span.startSeconds && seconds > span.endSeconds + 30.0;
    });
}

// ADR-1953: the rings a route triggers while running. A rising edge of `env/tiles/rings/trigger` through 0.5 drops one at
// `rings/x, z`, or `rings/ahead` metres ahead of the camera along its heading. Each carries its own time, so the ground
// stays a function of the clock: a seek backwards drops the rings that had not happened yet, and one forwards keeps
// what a play would have (a ring a route has not yet fired is not invented). Rings older than six decays are dropped.
void Composition::updateTileDynamics(const FrameTime& time) {
    if (!tileDynamicsAuthored_) {
        return;
    }
    const TileDynamicsParams& p = tileDynamicsParams_;
    const auto now = static_cast<float>(time.renderTime);
    if (tileMotion_ != nullptr && tileMotion_->hasRings && !tileMotionLive_) {
        // ADR-1998: the rings the song drops, where it drops them, whatever the playhead did to get here
        tileMotion_->apply(scene_.environment.tileDynamics, time.renderTime);
        tileLastTime_ = time.renderTime;
        return;
    }
    if (tileLastTime_ >= 0.0 && time.renderTime < tileLastTime_ - 1e-4) {
        std::erase_if(tileLiveEvents_, [now](const TileEvent& e) { return e.time > now; });
        tileTriggerPrevious_ = 0.0f;
    }
    tileLastTime_ = time.renderTime;
    const float trigger = p.ringTrigger != nullptr ? p.ringTrigger->value() : 0.0f;
    if (trigger >= 0.5f && tileTriggerPrevious_ < 0.5f) {
        TileEvent e;
        e.time = now;
        e.strength = p.ringStrength != nullptr ? p.ringStrength->value() : 1.0f;
        const float ahead = p.ringAhead != nullptr ? p.ringAhead->value() : 0.0f;
        if (ahead > 0.0f) {
            glm::vec2 heading(scene_.camera.target.x - scene_.camera.position.x,
                              scene_.camera.target.z - scene_.camera.position.z);
            heading = glm::dot(heading, heading) > 1e-8f ? glm::normalize(heading) : glm::vec2(0.0f, -1.0f);
            e.position = glm::vec2(scene_.camera.position.x, scene_.camera.position.z) + heading * ahead;
        } else {
            e.position = {p.ringX != nullptr ? p.ringX->value() : 0.0f, p.ringZ != nullptr ? p.ringZ->value() : 0.0f};
        }
        tileLiveEvents_.push_back(e);
    }
    tileTriggerPrevious_ = trigger;
    const float horizon = 6.0f * scene_.environment.tileDynamics.rings.decay;
    std::erase_if(tileLiveEvents_, [now, horizon](const TileEvent& e) { return now - e.time > horizon; });
    if (tileLiveEvents_.size() > 4 * kMaxTileEvents) {
        tileLiveEvents_.erase(tileLiveEvents_.begin(),
                              tileLiveEvents_.end() - static_cast<std::ptrdiff_t>(4 * kMaxTileEvents));
    }
    scene_.environment.tileDynamics.live = tileLiveEvents_;
}

TileDynamics Composition::liveTileDynamics() const {
    TileDynamics out = volumeSetting_.tileDynamics;
    if (tileDynamicsAuthored_) {
        const TileDynamicsParams& p = tileDynamicsParams_;
        TileDynamics& d = out;
        const auto f = [](const params::Parameter<float>* q, float fallback) {
            return q != nullptr ? q->value() : fallback;
        };
        d.amplitude = f(p.amplitude, d.amplitude);
        for (std::size_t i = 0; i < std::min(d.waves.size(), kMaxTileWaves); ++i) {
            d.waves[i].amplitude = f(p.waveAmplitude[i], d.waves[i].amplitude);
            d.waves[i].speed = f(p.waveSpeed[i], d.waves[i].speed);
            d.waves[i].wavelength = f(p.waveWavelength[i], d.waves[i].wavelength);
            d.waves[i].direction = f(p.waveDirection[i], d.waves[i].direction);
            d.waves[i].crest = f(p.waveCrest[i], d.waves[i].crest);
            d.waves[i].onLand = f(p.waveOnLand[i], d.waves[i].onLand);
        }
        d.breathingAmplitude = f(p.breathingAmplitude, d.breathingAmplitude);
        d.breathingPeriod = f(p.breathingPeriod, d.breathingPeriod);
        d.rolling = {f(p.rollingX, d.rolling.x), f(p.rollingZ, d.rolling.y)};
        d.rings.amplitude = f(p.ringAmplitude, d.rings.amplitude);
        d.rings.speed = f(p.ringSpeed, d.rings.speed);
        d.rings.decay = f(p.ringDecay, d.rings.decay);
        d.contourInterval = f(p.contourInterval, d.contourInterval);
        d.contourOffset = f(p.contourOffset, d.contourOffset);
        d.contourFade = f(p.contourFade, d.contourFade); // ADR-1995
        for (int i = 0; i < 4; ++i) {
            d.glow[i] = f(p.glow[static_cast<std::size_t>(i)], d.glow[i]);
        }
        d.landingGain = f(p.landingGain, d.landingGain); // ADR-1960
        if (p.landingColor != nullptr) {
            d.landingColor = p.landingColor->value();
        }
        d.live = tileLiveEvents_;
        if (tileMotion_ != nullptr && !tileMotionLive_) {
            tileMotion_->apply(d, currentTime_); // ADR-1998: the song's ground at this instant, as every body reads it
        }
    }
    return out;
}

TileDynamics Composition::baseTileDynamics() const {
    TileDynamics out = volumeSetting_.tileDynamics;
    if (tileDynamicsAuthored_) {
        const TileDynamicsParams& p = tileDynamicsParams_;
        TileDynamics& d = out;
        const auto f = [](const params::Parameter<float>* q, float fallback) {
            return q != nullptr ? q->baseComponent(0) : fallback;
        };
        d.amplitude = f(p.amplitude, d.amplitude);
        for (std::size_t i = 0; i < std::min(d.waves.size(), kMaxTileWaves); ++i) {
            d.waves[i].amplitude = f(p.waveAmplitude[i], d.waves[i].amplitude);
            d.waves[i].speed = f(p.waveSpeed[i], d.waves[i].speed);
            d.waves[i].wavelength = f(p.waveWavelength[i], d.waves[i].wavelength);
            d.waves[i].direction = f(p.waveDirection[i], d.waves[i].direction);
            d.waves[i].crest = f(p.waveCrest[i], d.waves[i].crest);
            d.waves[i].onLand = f(p.waveOnLand[i], d.waves[i].onLand);
        }
        d.breathingAmplitude = f(p.breathingAmplitude, d.breathingAmplitude);
        d.breathingPeriod = f(p.breathingPeriod, d.breathingPeriod);
        d.rolling = {f(p.rollingX, d.rolling.x), f(p.rollingZ, d.rolling.y)};
        d.rings.amplitude = f(p.ringAmplitude, d.rings.amplitude);
        d.rings.speed = f(p.ringSpeed, d.rings.speed);
        d.rings.decay = f(p.ringDecay, d.rings.decay);
        d.contourInterval = f(p.contourInterval, d.contourInterval);
        d.contourOffset = f(p.contourOffset, d.contourOffset);
        d.contourFade = f(p.contourFade, d.contourFade); // ADR-1995
        for (int i = 0; i < 4; ++i) {
            d.glow[i] = f(p.glow[static_cast<std::size_t>(i)], d.glow[i]);
        }
    }
    return out;
}

// ---- ADR-1998: the moving ground's music as a function of song time ----

std::vector<params::IParameter*> Composition::tileMotionParameters() const {
    std::vector<params::IParameter*> out;
    if (!tileDynamicsAuthored_) {
        return out;
    }
    const TileDynamicsParams& p = tileDynamicsParams_;
    const auto add = [&out](params::IParameter* q) {
        if (q != nullptr) out.push_back(q);
    };
    add(p.amplitude);
    for (std::size_t i = 0; i < kMaxTileWaves; ++i) {
        add(p.waveAmplitude[i]);
        add(p.waveSpeed[i]);
        add(p.waveWavelength[i]);
        add(p.waveDirection[i]);
        add(p.waveOnLand[i]);
    }
    add(p.breathingAmplitude);
    add(p.breathingPeriod);
    add(p.rollingX);
    add(p.rollingZ);
    add(p.ringAmplitude);
    add(p.ringSpeed);
    add(p.ringDecay);
    add(p.ringTrigger);
    add(p.ringStrength);
    add(p.ringX);
    add(p.ringZ);
    add(p.ringAhead);
    return out;
}

bool Composition::tileMotionLane(const params::IParameter* q, TileMotionField& field, int& wave) const {
    const TileDynamicsParams& p = tileDynamicsParams_;
    wave = -1;
    const auto is = [q](const params::Parameter<float>* x) { return x != nullptr && x == q; };
    if (is(p.amplitude)) { field = TileMotionField::Amplitude; return true; }
    for (std::size_t i = 0; i < kMaxTileWaves; ++i) {
        wave = static_cast<int>(i);
        if (is(p.waveAmplitude[i])) { field = TileMotionField::WaveAmplitude; return true; }
        if (is(p.waveSpeed[i])) { field = TileMotionField::WaveSpeed; return true; }
        if (is(p.waveWavelength[i])) { field = TileMotionField::WaveWavelength; return true; }
        if (is(p.waveDirection[i])) { field = TileMotionField::WaveDirection; return true; }
        if (is(p.waveOnLand[i])) { field = TileMotionField::WaveOnLand; return true; }
    }
    wave = -1;
    if (is(p.breathingAmplitude)) { field = TileMotionField::BreathingAmplitude; return true; }
    if (is(p.breathingPeriod)) { field = TileMotionField::BreathingPeriod; return true; }
    if (is(p.rollingX)) { field = TileMotionField::RollingX; return true; }
    if (is(p.rollingZ)) { field = TileMotionField::RollingZ; return true; }
    if (is(p.ringAmplitude)) { field = TileMotionField::RingAmplitude; return true; }
    if (is(p.ringSpeed)) { field = TileMotionField::RingSpeed; return true; }
    if (is(p.ringDecay)) { field = TileMotionField::RingDecay; return true; }
    return false; // the trigger and what places a ring: not a lane
}

void Composition::setTileMotionSeries(std::shared_ptr<const TileMotionSeries> series) {
    tileMotionSeries_ = std::move(series);
    rebuildTileMotion();
}

void Composition::rebuildTileMotion() {
    if (tileMotionSeries_ == nullptr || !tileDynamicsAuthored_ || tileMotionLive_) {
        tileMotion_.reset();
        tileMotionBuiltKey_ = 0;
        return;
    }
    const TileMotionSeries& series = *tileMotionSeries_;
    const TileDynamicsParams& p = tileDynamicsParams_;
    const auto find = [&series](const params::IParameter* q) -> const std::vector<float>* {
        for (const auto& [param, values] : series.values) {
            if (param == q && q != nullptr) return &values;
        }
        return nullptr;
    };
    const std::vector<float>* trigger = find(p.ringTrigger);
    // the rings ahead of the camera are placed by the flight's camera, which is a function of time; with no flight a
    // ring ahead cannot be placed before the frame, so the rings stay live (ADR-1953)
    const float aheadBase = p.ringAhead != nullptr ? p.ringAhead->baseComponent(0) : 0.0f;
    const std::vector<float>* aheadSeries = find(p.ringAhead);
    const bool needsCamera = aheadBase > 0.0f || aheadSeries != nullptr;
    // a disabled flight still says where the film's camera is: a review camera parked elsewhere sees the film's rings
    const FlightTable* table = trigger != nullptr && needsCamera ? ensureFlightTable(true) : nullptr;
    const bool rings = trigger != nullptr && (!needsCamera || table != nullptr);
    std::uint64_t key = series.key ^ (rings && needsCamera ? flightKey_ * 0x9e3779b97f4a7c15ull : 0u);
    key = key == 0 ? 1 : key;
    if (tileMotion_ != nullptr && key == tileMotionBuiltKey_) {
        return;
    }
    auto track = std::make_shared<TileMotionTrack>();
    track->rate = series.rate;
    track->key = key;
    for (const auto& [param, values] : series.values) {
        TileMotionTrack::Lane lane;
        if (tileMotionLane(param, lane.field, lane.wave)) {
            lane.values = values;
            track->lanes.push_back(std::move(lane));
        }
    }
    if (rings) {
        // the trigger's rising edges through 0.5 on the grid, as `updateTileDynamics` finds them per frame
        track->hasRings = true;
        const auto at = [&](const params::Parameter<float>* q, std::size_t k, float fallback) {
            if (q == nullptr) return fallback;
            if (const std::vector<float>* v = find(q); v != nullptr && !v->empty()) return (*v)[std::min(k, v->size() - 1)];
            return q->baseComponent(0);
        };
        float previous = 0.0f;
        for (std::size_t k = 0; k < trigger->size(); ++k) {
            const float x = (*trigger)[k];
            if (x >= 0.5f && previous < 0.5f) {
                const double t = static_cast<double>(k) / series.rate;
                TileEvent e;
                e.time = static_cast<float>(t);
                e.strength = at(p.ringStrength, k, 1.0f);
                const float ahead = at(p.ringAhead, k, 0.0f);
                if (ahead > 0.0f && table != nullptr) {
                    const FlightPose pose = flightPoseAt(flight_, *table, t);
                    glm::vec2 heading(pose.target.x - pose.eye.x, pose.target.z - pose.eye.z);
                    heading = glm::dot(heading, heading) > 1e-8f ? glm::normalize(heading) : glm::vec2(0.0f, -1.0f);
                    e.position = glm::vec2(pose.eye.x, pose.eye.z) + heading * ahead;
                } else {
                    e.position = {at(p.ringX, k, 0.0f), at(p.ringZ, k, 0.0f)};
                }
                track->rings.push_back(e);
            }
            previous = x;
        }
    }
    tileMotion_ = std::move(track);
    tileMotionBuiltKey_ = key;
}

void Composition::refreshTileGround(double now) {
    const ProceduralGeometry* ground = nullptr;
    for (const ProceduralGeometry& p : scene_.procedurals) {
        if (p.distribution.generator.isTiles() &&
            (flight_.ground.empty() || p.name == flight_.ground ||
             (p.name.size() > flight_.ground.size() && p.name.ends_with(flight_.ground)))) {
            ground = &p;
            break;
        }
    }
    if (ground == nullptr || entityWorld_.empty()) {
        entityWorld_.setGround(nullptr);
        return;
    }
    tileGroundOffset_ = glm::vec3(ground->distributionTransform.matrix()[3]);
    rebuildTileMotion();
    if (tileMotionLive_ && tileDynamicsAuthored_) {
        // ADR-1998, live: the bodies read the live ground (its finals and live rings), and the lanes run from the last
        // frame's values to this one's, so a swell's rise between the two frames reaches the crest a body feels
        const TileDynamics live = liveTileDynamics();
        const std::vector<params::IParameter*> inputs = tileMotionParameters();
        std::vector<float> nowValues;
        nowValues.reserve(inputs.size());
        for (const params::IParameter* q : inputs) nowValues.push_back(q->finalComponent(0));
        auto track = std::make_shared<TileMotionTrack>();
        const bool continues = tileLivePreviousTime_ >= 0.0 && now > tileLivePreviousTime_ &&
                               now - tileLivePreviousTime_ < 0.5 && tileLivePrevious_.size() == nowValues.size();
        track->start = continues ? tileLivePreviousTime_ : now;
        track->rate = continues ? 1.0 / (now - tileLivePreviousTime_) : 60.0;
        std::size_t i = 0;
        for (const params::IParameter* q : inputs) {
            TileMotionTrack::Lane lane;
            if (tileMotionLane(q, lane.field, lane.wave)) {
                lane.values = continues ? std::vector<float>{tileLivePrevious_[i], nowValues[i]}
                                        : std::vector<float>{nowValues[i]};
                track->lanes.push_back(std::move(lane));
            }
            ++i;
        }
        tileLivePrevious_ = std::move(nowValues);
        tileLivePreviousTime_ = now;
        tileGround_.set(ground->distribution.generator.tiles, live, live, ground->distribution.generator.cellSize,
                        tileGroundOffset_);
        tileGround_.setMotion(std::move(track));
    } else {
        tileGround_.set(ground->distribution.generator.tiles, liveTileDynamics(), baseTileDynamics(),
                        ground->distribution.generator.cellSize, tileGroundOffset_);
        tileGround_.setMotion(tileMotion_);
    }
    entityWorld_.setGround(&tileGround_);
}

void Composition::applyParameters() {
    // ADR-343. Resolved first because the node loop below needs `glowScale` and `starBrightness`,
    // and written last (at the end of this function) because the sky and the lights it owns are
    // set by the blocks in between. One phase, one state, one frame.
    // ADR-350: the parameters are the authority and are pushed into the settings here, the same
    // direction `sky.zenithColor = c(skyZenith_, ...)` already runs. One source of truth: the scene
    // file supplies the defaults, the parameter carries them from then on.
    {
        DayNightParams& p = dayNightParams_;
        const auto f = [](const params::Parameter<float>* q, float fallback) {
            return q != nullptr ? q->value() : fallback;
        };
        const auto b = [](const params::Parameter<bool>* q, bool fallback) {
            return q != nullptr ? q->value() : fallback;
        };
        scene::DayNightSettings& dn = dayNight_;
        dn.enabled = b(p.enabled, dn.enabled);
        dn.paused = b(p.paused, dn.paused);
        dn.manualPhase = f(p.dayPhase, dn.manualPhase);
        dn.cycleSeconds = f(p.cycleSeconds, dn.cycleSeconds);
        dn.phaseOffset = f(p.phaseOffset, dn.phaseOffset);
        constexpr float kDegToRad = 0.01745329252f;
        if (p.sunPeakElevation != nullptr) dn.sunPeakElevation = p.sunPeakElevation->value() * kDegToRad;
        if (p.sunAzimuthAtDawn != nullptr) dn.sunAzimuthAtDawn = p.sunAzimuthAtDawn->value() * kDegToRad;
        if (p.sunAzimuthSweep != nullptr) dn.sunAzimuthSweep = p.sunAzimuthSweep->value() * kDegToRad;
        if (p.sunAzimuthBias != nullptr) dn.sunAzimuthBias = p.sunAzimuthBias->value() * kDegToRad;
        if (p.sunElevationBias != nullptr) dn.sunElevationBias = p.sunElevationBias->value() * kDegToRad;
        dn.sunIntensityScale = f(p.sunIntensityScale, dn.sunIntensityScale);
        dn.moonIntensityScale = f(p.moonIntensityScale, dn.moonIntensityScale);
        dn.starBrightnessScale = f(p.starBrightnessScale, dn.starBrightnessScale);
        dn.hdriIntensityScale = f(p.hdriIntensityScale, dn.hdriIntensityScale);
        dn.glowInfluence = f(p.glowInfluence, dn.glowInfluence);
        dn.fogHorizonBlend = f(p.fogHorizonBlend, dn.fogHorizonBlend);
    }
    if (dayNight_.enabled) {
        dayNightState_ = resolveDayNight(dayNight_, phaseAt(dayNight_, currentTime_));
    }

    // Root: uniform scale about the bounds centre and rotation about +Y, as a Transform so it
    // composes with the node and rest transforms.
    const float rootScale = (rootScale_ != nullptr ? rootScale_->value() : 1.0f) +
                            (rootImpulse_ != nullptr ? rootImpulse_->value() : 0.0f);
    Transform root;
    root.rotation = glm::angleAxis(rootAngle_, glm::vec3(0.0f, 1.0f, 0.0f));
    root.scale = glm::vec3(rootScale);
    root.position = center_ - root.rotation * (center_ * rootScale);

    for (std::size_t i = 0; i < nodes_.size() && i < ranges_.size(); ++i) {
        CompositionNode& node = *nodes_[i];
        NodeRange& range = ranges_[i];

        // Keep the authored values in step with the parameter bases so saving and re-attaching
        // see what the user set.
        if (node.positionParam != nullptr) {
            node.transform.position = node.positionParam->base();
        }
        if (node.rotationParam != nullptr) {
            node.transform.rotation = quatFromEulerDegrees(node.rotationParam->base());
        }
        if (node.scaleParam != nullptr) {
            node.transform.scale = node.scaleParam->base();
        }
        if (node.visibleParam != nullptr) {
            node.visible = node.visibleParam->base();
        }
        if (node.emissiveParam != nullptr) {
            node.emissiveBoost = node.emissiveParam->base();
        }
        if (node.roughnessParam != nullptr) {
            node.roughnessScale = node.roughnessParam->base();
        }
        for (std::size_t k = 0; k < node.morphParams.size() && k < node.morph.size(); ++k) {
            if (node.morphParams[k] != nullptr) {
                node.morph[k].second = node.morphParams[k]->base();
            }
        }
        if (node.opacityParam != nullptr) {
            node.opacityScale = node.opacityParam->base();
        }

        // Wave 2: the DRAWN transform, with any XFORM offset on this node or an ancestor composed in
        // (the simulation and HIST keep reading `nodeWorldTransform`; see `setEffectOffsets`).
        const Transform nodeT = nodeDrawnWorldTransform(node);
        bool visible = nodeVisible(node);
        // ADR-903: the boost every drawable of this node takes after its material program.
        const float emissiveBoost = nodeEmissiveBoost(node);
        // A star that has been faded to zero emission is not gone -- it is still geometry, and its
        // base colour is black, so at noon the sky filled with small DARK squares instead of with
        // nothing. Scaling emission is how a star dims; hiding it is how a star sets. Seen in a
        // frame; no number in the cycle table showed it.
        if (dayNight_.enabled && dayNightState_.starBrightness <= 1e-3f &&
            std::find(dayNight_.starNodes.begin(), dayNight_.starNodes.end(), node.name) !=
                dayNight_.starNodes.end()) {
            visible = false;
        }
        const float roughnessScale =
            node.roughnessParam != nullptr ? node.roughnessParam->value() : node.roughnessScale;
        const float opacityScale =
            node.opacityParam != nullptr ? node.opacityParam->value() : node.opacityScale;
        // Only touch a material's opacity on a node that has been faded at all, ever. Writing
        // `rest * 1.0` every frame for every node would be correct and would also mean every node
        // in the scene had its alpha mode reassigned sixty times a second for nothing.
        const bool fading = opacityScale < 1.0f || !range.restOpacity.empty();
        const Transform full = compose(root, nodeT);
        range.world = full;
        range.worldValid = true;
        range.visible = visible;

        // The lights the node's asset brought in. Applied here, per frame, rather than at rebuild:
        // `rebuild` repopulates `scene_.lights` wholesale, so a value written onto a light was
        // discarded at the next rebuild -- which made lights the one thing in a scene that could not
        // be keyed, modulated or edited at all. Multiplied onto the asset's own numbers so the scale
        // does not compound frame on frame, and so a scene need not restate a lamp's candela to dim
        // it. The node also carries the light *with* it: a moved lamp lights where it now is.
        if (range.lightCount > 0 && range.firstLight + range.lightCount <= scene_.lights.size()) {
            const float lightScale =
                node.lightIntensityParam != nullptr ? node.lightIntensityParam->value() : 1.0f;
            const glm::vec3 lightTint =
                node.lightColorParam != nullptr ? node.lightColorParam->value() : glm::vec3(1.0f);
            for (std::size_t k = 0; k < range.lightCount; ++k) {
                PunctualLight& light = scene_.lights[range.firstLight + k];
                if (k < range.restLightIntensity.size()) {
                    // A hidden node's lights go out with it, which is what hiding a lamp means.
                    light.intensity = visible ? range.restLightIntensity[k] * lightScale : 0.0f;
                }
                if (k < range.restLightColor.size()) {
                    light.color = range.restLightColor[k] * lightTint;
                }
            }
        }

        const Scene* child = (node.kind == NodeKind::Scene && node.child) ? &node.child->scene() : nullptr;
        if (child != nullptr && child->entities.size() == range.entityCount) {
            // Nested parameters moved the child's entities: take its current state as the rest.
            for (std::size_t k = 0; k < range.entityCount; ++k) {
                range.restTransforms[k] = child->entities[k].transform;
                range.restRoughness[k] = child->entities[k].material.roughness;
            }
        }
        for (std::size_t k = 0; k < range.entityCount && range.firstEntity + k < scene_.entities.size();
             ++k) {
            Entity& e = scene_.entities[range.firstEntity + k];
            e.transform = compose(full, range.restTransforms[k]);
            e.visible = visible && (child == nullptr || child->entities[k].visible);
            if (!node.castsShadow) {
                e.castsShadow = false; // ADR-1547: only ever clears; the node flag is not a parameter
            }
            // ADR-2020: not onto a water entity, whose `program` is the name of its surface.
            if (!node.program.empty() && e.style != MeshStyle::Water) {
                e.material.program = prefixed(sanitise(prefix_), node.program); // ADR-1572
            }
            // ADR-903: the boost is the entity's emission lane, applied by the shader after any
            // material program -- not a multiplier on `emissiveIntensity`, which a program that
            // asserts emission discards (ADR-179). A nested scene's entity keeps its own node's
            // boost and takes this one on top.
            e.emissionGain = (child != nullptr ? child->entities[k].emissionGain : 1.0f) * emissiveBoost;
            if (e.style == MeshStyle::Lit) {
                e.material.roughness = std::clamp(range.restRoughness[k] * roughnessScale, 0.0f, 1.0f);
            }
            if (node.tint) { // ADR-1044
                if (range.restBaseColor.size() != range.entityCount) {
                    range.restBaseColor.assign(range.entityCount, glm::vec3(1.0f));
                    for (std::size_t q = 0; q < range.entityCount && range.firstEntity + q < scene_.entities.size(); ++q) {
                        range.restBaseColor[q] = scene_.entities[range.firstEntity + q].material.baseColor;
                    }
                }
                const glm::vec3 tint = node.tintParam != nullptr ? node.tintParam->value() : *node.tint;
                e.material.baseColor = range.restBaseColor[k] * tint;
            }
            if (fading) {
                // Capture before the first write, once. `restOpacity` is empty on a freshly built
                // range, which is exactly when the asset's own numbers are still in place.
                if (range.restOpacity.size() != range.entityCount) {
                    range.restOpacity.assign(range.entityCount, 1.0f);
                    range.restAlphaMode.assign(range.entityCount, 0u);
                    for (std::size_t q = 0;
                         q < range.entityCount && range.firstEntity + q < scene_.entities.size();
                         ++q) {
                        const Entity& src = scene_.entities[range.firstEntity + q];
                        range.restOpacity[q] = src.material.opacity;
                        range.restAlphaMode[q] = static_cast<std::uint8_t>(src.material.alphaMode);
                    }
                }
                e.material.opacity = std::clamp(range.restOpacity[k] * opacityScale, 0.0f, 1.0f);
                // The half without which the number does nothing: `pbr_shade.wgsl` throws an
                // OPAQUE material's alpha away. Restored to the asset's own mode the moment the
                // fade is over, so a node is never left in a blend pipeline it did not ask for.
                e.material.alphaMode = opacityScale < 1.0f
                                           ? AlphaMode::Blend
                                           : static_cast<AlphaMode>(range.restAlphaMode[k]);
            }
        }

        if (node.kind == NodeKind::Procedural && range.proceduralIndex >= 0 &&
            static_cast<std::size_t>(range.proceduralIndex) < scene_.procedurals.size()) {
            // Parameters drive a live copy; the node transform folds into the distribution
            // transform so the instance records already sit in world space.
            ProceduralGeometry& pg = scene_.procedurals[static_cast<std::size_t>(range.proceduralIndex)];
            // Values only. Generating here as well as in rebuildProcedurals() was 2 regenerations
            // per object per frame, for ever, on an editor nobody was touching: this one runs
            // against an empty context and stores *that* hash, so the one below always disagreed
            // with it and always regenerated, and next frame this one disagreed right back. On
            // glowmere-stylized that measured as 22 regenerations per idle frame -- exactly twice
            // the eleven procedural nodes -- where the right answer is none.
            if (legacyProceduralGeneration_) {
                applyProceduralParameters(node.proceduralParams, node.proceduralRest, pg);
            } else {
                applyProceduralParameterValues(node.proceduralParams, node.proceduralRest, pg);
            }
            prefixFieldReferences(pg, sanitise(prefix_));
            pg.distributionTransform = Transform::fromMatrix(full.matrix() * pg.distributionTransform.matrix());
            pg.visible = pg.visible && visible;
            // The asset's other materials (ADR-044) follow part 0 through exactly the same
            // parameters, each against its own rest copy, so a live change to the count or the
            // distribution moves every part of the asset together.
            for (std::size_t k = 0; k < range.proceduralSubCount &&
                                    static_cast<std::size_t>(range.proceduralIndex) + 1 + k < scene_.procedurals.size() &&
                                    k < node.proceduralSubRest.size();
                 ++k) {
                const ProceduralGeometry& subRest = node.proceduralSubRest[k];
                ProceduralGeometry& sub =
                    scene_.procedurals[static_cast<std::size_t>(range.proceduralIndex) + 1 + k];
                const std::string name = sub.name;
                if (legacyProceduralGeneration_) {
                    applyProceduralParameters(node.proceduralParams, subRest, sub);
                } else {
                    applyProceduralParameterValues(node.proceduralParams, subRest, sub);
                }
                sub.name = name;
                // The material parameters were registered from part 0's material, so applying them
                // here would repaint the leaves in the bark's colour -- the exact bug this split
                // exists to fix. Where a parameter still sits at part 0's authored value this part
                // keeps its own; where something moved it (an author, a preset, a route) the move
                // applies to every part, because that is what the author asked for.
                const Material& base = node.proceduralRest.material;
                const Material& own = subRest.material;
                if (sub.material.baseColor == base.baseColor) sub.material.baseColor = own.baseColor;
                if (sub.material.opacity == base.opacity) sub.material.opacity = own.opacity;
                if (sub.material.emissiveColor == base.emissiveColor) sub.material.emissiveColor = own.emissiveColor;
                if (sub.material.emissiveIntensity == base.emissiveIntensity)
                    sub.material.emissiveIntensity = own.emissiveIntensity;
                if (sub.material.roughness == base.roughness) sub.material.roughness = own.roughness;
                if (sub.material.metallic == base.metallic) sub.material.metallic = own.metallic;
                if (k + 1 < node.materialPartParams.size()) {
                    node.materialPartParams[k + 1].apply(sub.material);
                }
                prefixFieldReferences(sub, sanitise(prefix_));
                sub.distributionTransform =
                    Transform::fromMatrix(full.matrix() * sub.distributionTransform.matrix());
                sub.visible = sub.visible && visible;
                // ADR-903: the node's boost and this part's own gain, after the program.
                sub.emissionGain = emissiveBoost * partEmissiveGain(node, k + 1);
                sub.emissionHue = 0.0f;
            }
            if (!node.materialPartParams.empty()) {
                node.materialPartParams[0].apply(pg.material);
            }
            pg.emissionGain = emissiveBoost * partEmissiveGain(node, 0);
            pg.emissionHue = 0.0f;
            // generated by rebuildProcedurals() once every object and spline has its finals
        }
        // ADR-905: a terrain's scatter layers. Each layer's gain and hue -- its parameters' finals,
        // or the file's values for a composition nobody attached -- ride on the terrain's own boost,
        // and reach every part of the layer.
        if (node.kind == NodeKind::Terrain) {
            // The bases back into the layers, as the node's own values are above, so a save keeps
            // what the user set. None of the three is structural, so this moves no terrain key.
            for (std::size_t l = 0; l < node.scatterParams.size() && l < node.ecology.layers.size(); ++l) {
                const CompositionNode::ScatterLayerParameters& p = node.scatterParams[l];
                world::ScatterLayer& layer = node.ecology.layers[l];
                if (p.emissionGain != nullptr) layer.emissionGain = p.emissionGain->base();
                if (p.hueOffset != nullptr) layer.hueOffset = p.hueOffset->base();
                if (p.emissiveFieldAmount != nullptr) layer.emissiveFieldAmount = p.emissiveFieldAmount->base();
                // ADR-938: and how it sways. `motion` is not in the layer's structural hash either.
                const std::span<const ScatterSwayControl> sway = scatterSwayControls();
                for (std::size_t c = 0; c < sway.size(); ++c) {
                    if (p.sway[c] != nullptr) {
                        layer.motion.*sway[c].member = p.sway[c]->base();
                    }
                }
            }
            for (const NodeRange::EcologyLayerRun& run : range.ecologyLayers) {
                if (run.layer >= node.ecology.layers.size()) {
                    continue;
                }
                const world::ScatterLayer& layer = node.ecology.layers[run.layer];
                const CompositionNode::ScatterLayerParameters* p =
                    run.layer < node.scatterParams.size() ? &node.scatterParams[run.layer] : nullptr;
                const auto value = [](const params::Parameter<float>* q, float authored) {
                    return q != nullptr ? q->value() : authored;
                };
                const float gain = value(p != nullptr ? p->emissionGain : nullptr, layer.emissionGain);
                const float hue = value(p != nullptr ? p->hueOffset : nullptr, layer.hueOffset);
                const float field =
                    value(p != nullptr ? p->emissiveFieldAmount : nullptr, layer.emissiveFieldAmount);
                // ADR-938: the species' wind response, from its sway controls' finals. Every part of
                // the layer (bark, leaves) sways as one plant, so each gets the same numbers; the
                // renderer resolves them into gains every frame (ADR-055), for Tier 0 and Tier 1 alike.
                wind::VegetationMotion motion = layer.motion;
                if (p != nullptr) {
                    const std::span<const ScatterSwayControl> sway = scatterSwayControls();
                    for (std::size_t c = 0; c < sway.size(); ++c) {
                        motion.*sway[c].member = value(p->sway[c], layer.motion.*sway[c].member);
                    }
                }
                for (std::size_t q = run.first; q < run.first + run.count && q < scene_.procedurals.size(); ++q) {
                    ProceduralGeometry& part = scene_.procedurals[q];
                    part.emissionGain = emissiveBoost * gain;
                    part.emissionHue = hue;
                    part.emissiveFieldAmount = field;
                    const wind::SimLod simulate = part.motion.simulate;
                    part.motion = motion;
                    part.motion.simulate = simulate;
                }
            }
        }
        if (node.kind == NodeKind::Spline && range.splineIndex >= 0 &&
            static_cast<std::size_t>(range.splineIndex) < scene_.splines.splines.size()) {
            spatial::Spline& sp = scene_.splines.splines[static_cast<std::size_t>(range.splineIndex)];
            const std::string name = sp.name;
            applySplineParameters(node.splineParams, node.splineRest, sp);
            sp.name = name;
            foldSplineFrame(sp, full);
        }
        if (node.kind == NodeKind::Sdf && range.sdfIndex >= 0 &&
            static_cast<std::size_t>(range.sdfIndex) < scene_.sdfs.size()) {
            SdfObject& so = scene_.sdfs[static_cast<std::size_t>(range.sdfIndex)];
            const std::string name = so.name;
            SdfObject live = so;
            applySdfParameters(node.sdfParams, node.sdfRest, live);
            // keep the structural outputs (mesh cache) of the scene copy
            live.structureVersion = so.structureVersion;
            live.builtHash = so.builtHash;
            live.mesh = std::move(so.mesh);
            live.meshHash = so.meshHash;
            so = std::move(live);
            so.name = name;
            prefixFieldReferences(so, sanitise(prefix_));
            so.transform = compose(full, so.transform);
            so.visible = so.visible && visible;
            so.emissionGain = emissiveBoost; // ADR-903
        }
        if (node.kind == NodeKind::Field && range.fieldIndex >= 0 &&
            static_cast<std::size_t>(range.fieldIndex) < scene_.fields.fields.size()) {
            spatial::FieldSpec& f = scene_.fields.fields[static_cast<std::size_t>(range.fieldIndex)];
            const std::string name = f.name;
            applyFieldParameters(node.fieldParams, node.fieldRest, f);
            f.name = name;
            prefixFieldReferences(f, sanitise(prefix_));
            foldFieldFrame(f, full);
            f.enabled = f.enabled && visible;
        }
        if (node.kind == NodeKind::Particles && range.particleIndex >= 0 &&
            static_cast<std::size_t>(range.particleIndex) < scene_.particles.size()) {
            ParticleSystem& ps = scene_.particles[static_cast<std::size_t>(range.particleIndex)];
            ps = node.particleRest;
            applyParticleParameters(node.particleParams, node.particleRest, ps);
            prefixFieldReferences(ps, sanitise(prefix_));
            const float scale = lengthScale(full);
            ps.position = transformPoint(full, ps.position);
            ps.attractorPosition = transformPoint(full, ps.attractorPosition);
            ps.extent *= scale;
            ps.sizeStart *= scale;
            ps.sizeEnd *= scale;
            ps.enabled = ps.enabled && visible;
            // ADR-903: a particle node's boost is its particles' HDR emission multiplier; `ps` was
            // reset from the rest above, so this does not compound.
            ps.emissive *= emissiveBoost;
        } else if (child != nullptr && child->particles.size() == range.particleCount) {
            const float scale = lengthScale(full);
            const std::string childPrefix = nestedPrefix(node);
            for (std::size_t k = 0; k < range.particleCount; ++k) {
                const ParticleSystem& src = child->particles[k];
                ParticleSystem& ps = scene_.particles[range.firstParticle + k];
                ps = src;
                prefixFieldReferences(ps, childPrefix);
                ps.position = transformPoint(full, src.position);
                ps.attractorPosition = transformPoint(full, src.attractorPosition);
                ps.extent = src.extent * scale;
                ps.sizeStart = src.sizeStart * scale;
                ps.sizeEnd = src.sizeEnd * scale;
                ps.enabled = src.enabled && visible;
                ps.emissive = src.emissive * emissiveBoost; // ADR-903
            }
        }
        if (child != nullptr && child->procedurals.size() == range.proceduralCount) {
            const std::string childPrefix = nestedPrefix(node);
            for (std::size_t k = 0; k < range.proceduralCount; ++k) {
                const ProceduralGeometry& src = child->procedurals[k];
                ProceduralGeometry& pg = scene_.procedurals[range.firstProcedural + k];
                const std::string name = pg.name;
                // keep this level's structural outputs; the child's records are regenerated below
                ProceduralGeometry copy = src;
                copy.instances = std::move(pg.instances);
                copy.cloud = std::move(pg.cloud);
                copy.structureVersion = pg.structureVersion;
                copy.builtHash = pg.builtHash;
                copy.meshHash = pg.meshHash;
                copy.boundsMin = pg.boundsMin;
                copy.boundsMax = pg.boundsMax;
                pg = std::move(copy);
                pg.name = name;
                prefixFieldReferences(pg, childPrefix);
                pg.distributionTransform = Transform::fromMatrix(full.matrix() * src.distributionTransform.matrix());
                pg.visible = pg.visible && visible;
                // ADR-903: the child's own lanes (copied with it) under this node's boost.
                pg.emissionGain = src.emissionGain * emissiveBoost;
            }
        }
        if (child != nullptr && child->splines.splines.size() == range.splineCount) {
            const std::string childPrefix = nestedPrefix(node);
            for (std::size_t k = 0; k < range.splineCount; ++k) {
                spatial::Spline& sp = scene_.splines.splines[range.firstSpline + k];
                const std::string name = sp.name;
                sp = child->splines.splines[k];
                sp.name = name;
                foldSplineFrame(sp, full);
            }
        }
        if (child != nullptr && child->sdfs.size() == range.sdfCount) {
            const std::string childPrefix = nestedPrefix(node);
            for (std::size_t k = 0; k < range.sdfCount; ++k) {
                const SdfObject& src = child->sdfs[k];
                SdfObject& so = scene_.sdfs[range.firstSdf + k];
                const std::string name = so.name;
                SdfObject copy = src;
                copy.structureVersion = so.structureVersion;
                copy.builtHash = so.builtHash;
                copy.mesh = std::move(so.mesh);
                copy.meshHash = so.meshHash;
                so = std::move(copy);
                so.name = name;
                prefixFieldReferences(so, childPrefix);
                so.transform = compose(full, src.transform);
                so.visible = src.visible && visible;
                so.emissionGain = src.emissionGain * emissiveBoost; // ADR-903
            }
        }
        if (child != nullptr && child->materialPrograms.size() == range.materialCount) {
            const std::string childPrefix = nestedPrefix(node);
            for (std::size_t k = 0; k < range.materialCount; ++k) {
                MaterialProgram& mp = scene_.materialPrograms[range.firstMaterial + k];
                const std::string name = mp.name;
                mp = child->materialPrograms[k];
                mp.name = name;
                prefixFieldReferences(mp, childPrefix);
            }
        }
        if (child != nullptr && child->fields.fields.size() == range.fieldCount) {
            const std::string childPrefix = nestedPrefix(node);
            for (std::size_t k = 0; k < range.fieldCount; ++k) {
                const spatial::FieldSpec& src = child->fields.fields[k];
                spatial::FieldSpec& f = scene_.fields.fields[range.firstField + k];
                const std::string name = f.name;
                f = src;
                f.name = name;
                prefixFieldReferences(f, childPrefix);
                foldFieldFrame(f, full);
                f.enabled = src.enabled && visible;
            }
        }
    }
    // ADR-906: a triggered field's clock for this frame, once every field -- a nested scene's
    // included -- has its finals. The clock is the engine's, bound to this frame's transport second.
    resolveFieldTriggers(scene_.fields, triggerClock_,
                         triggerClock_ != nullptr ? triggerClock_->seconds() : currentTime_);
    // ADR-1116: and the audio history the audio fields read.
    scene_.fields.audio = audioHistory_;
    scene_.fields.inputKey = simulationInputKey_; // ADR-1119
    // ADR-1400: every resonator's modes at this frame's clock (a pure function of the audio history).
    spatial::resolveResonance(scene_.fields, resonanceCache_, currentTime_);
    // ADR-1122: the grids' behaviour finals. This composition's own grids lead `scene_.fields.grids` (the
    // rebuild pushes them before any nested scene's), so index i is grids_[i]. A nested scene's grids take
    // their behaviour from that scene's own parameters at its rebuild.
    for (std::size_t i = 0; i < gridParams_.size() && i < grids_.size() && i < scene_.fields.grids.size(); ++i) {
        applyGridParameters(gridParams_[i], grids_[i], scene_.fields.grids[i]);
    }
    // ADR-1200: the ecosystem, with its finals. Layers share their templates by pointer, so this is cheap.
    scene_.ecosystem = ecosystem_;
    if (cloudParams_) { // ADR-1289, with ADR-2100's finals
        applyCloudParameters(*cloudParams_, clouds_, scene_.clouds);
    } else {
        scene_.clouds = clouds_;
    }
    updateCloudWakes(); // ADR-2113
    applyEcosystemParameters(ecosystemParams_, ecosystem_, scene_.ecosystem);
    updateAstral(); // ADR-1221: before the camera, which it may place
    updateAttractorWorld(); // ADR-1850: likewise
    // ADR-1862: the mesh wire, with its finals (a route on meshWire/wave is the revelation front).
    if (meshWireParams_) {
        applyMeshWireParameters(*meshWireParams_, meshWire_, scene_.meshWire);
    } else {
        scene_.meshWire = meshWire_;
    }
    // ADR-1885: the scan belongs to this world's portal; once the camera has crossed it, it is done (the world may be
    // seen again later, through another portal or on a return, without it)
    if (!legs_.empty() && legCrossing(0) < 1e28 && currentTime_ >= legCrossing(0)) scene_.meshWire.targets.clear();

    // ADR-358: the authored lights' own parameters, into the scene copies `rebuild` made.
    //
    // Before the node-riding block below, not after: that block re-places a light expressed in a
    // node's local frame, and it has to re-place the direction these parameters just set rather
    // than one a rebuild left behind. `base()` back into `authoredLights_` for the reason the node
    // loop above does it -- saving the scene has to see what the user set, not what the file said
    // (ADR-225) -- and `value()`, which carries any modulation on top, into the render copy.
    for (std::size_t i = 0; i < authoredLights_.size() && i < authoredLightParams_.size(); ++i) {
        const AuthoredLightParams& p = authoredLightParams_[i];
        PunctualLight& rest = authoredLights_[i].light;
        bakeLight(p, rest);
        const std::size_t lightIndex = authoredLightFirst_ + i;
        if (lightIndex >= scene_.lights.size()) {
            continue;
        }
        PunctualLight& live = scene_.lights[lightIndex];
        // ADR-3355: final values, the switches too -- `rest` holds the base, for the save.
        live.enabled = p.enabled != nullptr ? p.enabled->value() : rest.enabled;
        // ADR-1042: a light another journey chapter owns is off while the camera is elsewhere.
        if (journey_ && journey_->size() > 1 &&
            !journey_->lightActive(authoredLightId(authoredLights_[i]), journeyCameraDistance())) {
            live.enabled = false;
        }
        live.intensity = p.intensity != nullptr ? p.intensity->value() : rest.intensity;
        if (rest.flicker > 0.0f) { // ADR-1888: a fire's flicker, a pure function of the clock
            const auto t = static_cast<float>(currentTime_) * rest.flickerRate;
            // slow terms only (M1b): at flickerRate 2.6 the fastest is about 3.5 Hz. The old 13.7 and 29.3 terms ran at
            // 6-12 Hz, near a 30 fps render's Nyquist, and the lit ground strobed frame to frame (measured 7 %)
            const float n = 0.6f * std::sin(t * 6.2831853f) * std::sin(t * 2.3f + 1.7f) + 0.4f * std::sin(t * 4.1f + 0.4f);
            live.intensity *= std::max(0.0f, 1.0f + rest.flicker * n);
        }
        live.color = p.color != nullptr ? p.color->value() : rest.color;
        live.softness = p.angularSize != nullptr ? p.angularSize->value() : rest.softness;
        live.shadowStrength = p.shadowStrength != nullptr ? p.shadowStrength->value() : rest.shadowStrength;
        // The same rule for the render copy, against the *final* value so that a route or a
        // keyframe driving the aim still turns the light -- but an unmodulated, unmoved light
        // renders with the direction its file authored rather than a round trip of it.
        if (p.azimuth != nullptr && p.elevation != nullptr &&
            (p.azimuth->value() != p.azimuth->defaultComponent(0) ||
             p.elevation->value() != p.elevation->defaultComponent(0))) {
            live.direction = lightDirectionFromAngles(p.azimuth->value(), p.elevation->value());
        } else {
            live.direction = rest.direction;
        }
        // `value()` rather than `base()`, so each of these carries whatever modulation or timeline
        // automation sits on top of it. That is the difference between a light a route can drive
        // and a light a route merely names.
        live.position = p.position != nullptr ? p.position->value() : rest.position;
        live.temperature = p.temperature != nullptr ? p.temperature->value() : rest.temperature;
        live.tint = p.tint != nullptr ? p.tint->value() : rest.tint;
        live.castsShadow = p.castsShadow != nullptr ? p.castsShadow->value() : rest.castsShadow;
        live.contactShadow = p.contactShadow != nullptr ? p.contactShadow->value() : rest.contactShadow;
        live.volumetricShadow = rest.volumetricShadow; // ADR-2214
        live.angularRadius = rest.angularRadius;       // ADR-2491
        live.shadowBias = p.shadowBias != nullptr ? p.shadowBias->value() : rest.shadowBias;
        live.volumetricStrength = p.volumetric != nullptr ? p.volumetric->value() : rest.volumetricStrength;
        if (p.range != nullptr) live.range = p.range->value();
        if (p.innerCone != nullptr) live.innerConeAngle = glm::radians(p.innerCone->value());
        if (p.outerCone != nullptr) live.outerConeAngle = glm::radians(p.outerCone->value());
        if (p.width != nullptr) live.width = p.width->value();
        if (p.height != nullptr) live.height = p.height->value();
        if (p.radius != nullptr) live.radius = p.radius->value();
    }

    // ADR-278: an authored light that rides a node. Here rather than in `rebuild` for the reason
    // the node's *own* asset lights are scaled here -- `rebuild` runs when the scene changes and a
    // node moves every frame -- and before the ecology erase and the rig's resize-from-the-back, so
    // these indices are the ones `rebuild` handed out and not a frame's worth of appended lights
    // later.
    //
    // Position **and** direction, which is the half the glTF path does not do: the loop above
    // refreshes an asset light's intensity and colour and its comment claims "a moved lamp lights
    // where it now is", but nothing re-places it, so an imported lamp's beam stays at the rebuild's
    // transform for ever. No asset in this repository carries a KHR_lights_punctual light, so that
    // has never shown up in a frame; it is recorded in ADR-278 rather than fixed here, because
    // fixing it means storing a rest transform per asset light and there is nothing to test it on.
    for (std::size_t i = 0; i < authoredLights_.size() && i < authoredLightNodeIndex_.size(); ++i) {
        const std::size_t nodeIndex = authoredLightNodeIndex_[i];
        if (nodeIndex == kNoNode || nodeIndex >= ranges_.size() || !ranges_[nodeIndex].worldValid) {
            continue;
        }
        const std::size_t lightIndex = authoredLightFirst_ + i;
        if (lightIndex >= scene_.lights.size()) {
            continue;
        }
        const AuthoredLight& a = authoredLights_[i];
        PunctualLight& light = scene_.lights[lightIndex];
        const Transform& world = ranges_[nodeIndex].world;
        // ADR-3355: from the values just applied above, in the node's frame, so a route or a key on a riding light
        // still moves it; the authored ones only where there is no parameter to have applied.
        const bool applied = i < authoredLightParams_.size();
        light.position = authoredLightPlace(i).position;
        light.direction = transformDirection(world, applied ? light.direction : a.light.direction);
        light.up = transformDirection(world, a.light.up);
        // A hidden node's light goes out with it, which is what hiding a lamp means -- the same
        // rule, in the same words, as the asset lights ten lines up.
        if (!nodeVisible(*nodes_[nodeIndex])) {
            light.intensity = 0.0f;
        } else if (!applied) {
            light.intensity = a.light.intensity;
        }
    }

    // Own material programs: finals into the scene copies.
    for (std::size_t i = 0; i < materialParams_.size() && i < ownMaterialCount_ && i < scene_.materialPrograms.size(); ++i) {
        MaterialProgram& mp = scene_.materialPrograms[i];
        const std::string name = mp.name;
        applyMaterialProgramParameters(materialParams_[i], materialPrograms_[i], mp);
        mp.name = name;
        prefixFieldReferences(mp, sanitise(prefix_));
    }
    rebuildProcedurals();
    rebuildSdfs();

    // ---- which camera, then where it is (ADR-245) ----------------------------------------------
    //
    // Two steps that used to be one. `resolveActiveCamera` is a pure function of the clock and says
    // which camera owns the frame and why; the evaluation below moves only that camera (and, during
    // a blend, the one it is coming from). Every other camera in the collection costs its
    // parameters and nothing else -- no spline sample, no arithmetic, no draw.
    const CameraId cameraWas = activeCamera_.camera;
    // ADR-892: a continuous take owns the frame. The shots and the event cameras are left where
    // they are and simply not consulted, so the event table keeps being observed and an Edited or
    // Song cut later resolves exactly as ADR-245 describes.
    activeCamera_ = continuousTake_ ? continuousTakeCamera(cameraDirection_)
                                    : resolveActiveCamera(cameraDirection_, cameraEvents_, currentTime_);
    // ADR-391. The viewport's own viewpoint used to be expressed here, as a redirection of the
    // resolver's *answer* to the main camera ("free roam"). It is not expressed here any more, and
    // the reason is worth keeping: redirecting the answer made `activeCamera_` stop reporting the
    // film -- it said "Viewport", so the Cameras panel could no longer tell you which camera owned
    // the cut while you were flying -- and pointing it at the main camera meant navigating still
    // wrote `camera/*`, which is the whole defect. The frame the viewport shows is now decided
    // *after* the film's camera is final, in `applyViewportView`, and `activeCamera_` is left
    // telling the truth about the film in every mode.
    // What the director just did and why, once per change (multicam-demo section 21). Cheap enough
    // to leave on: a camera that changes sixty times a second is a bug worth hearing about.
    if (activeCamera_.camera != cameraWas && cameraDirection_.directing()) {
        log::info("camera: {} ({}{}{}) at {:.2f} s", activeCamera_.name,
                  activeCameraReasonName(activeCamera_.reason),
                  activeCamera_.eventName.empty() ? "" : " ", activeCamera_.eventName, currentTime_);
    }
    // ADR-912: a change of camera with no blend in progress is a cut. A blend starts from the
    // outgoing camera's own pose, so it is motion and keeps its history; a new shot on the same
    // camera is the same rig evaluated at the same instant, so it is not a cut either.
    if (activeCamera_.camera != cameraWas && !activeCamera_.blending()) {
        cameraCutThisFrame_ = true;
        ++cameraCutSerial_;
    }
    const float fov0 = cameraFov_ != nullptr ? cameraFov_->value() : cameraFovSetting_;
    float fov = fov0;
    if (!cameraDirection_.directing() && activeCamera_.camera == kMainCamera) {
        // The untouched path: one camera, evaluated exactly as this file has always evaluated it.
        const CameraPose pose = evaluateMainCamera();
        scene_.camera.position = pose.position;
        scene_.camera.target = pose.target;
        followCameraWarps(pose.position);
    } else {
        const auto poseOf = [&](CameraId id) -> CameraPose {
            if (id == kMainCamera) {
                return evaluateMainCamera();
            }
            const CameraRig* rig = cameraDirection_.find(id);
            if (rig == nullptr) {
                return evaluateMainCamera();
            }
            const CameraChannels* ch = nullptr;
            for (const CameraChannels& c : cameraChannels_) {
                if (c.id == id) {
                    ch = &c;
                    break;
                }
            }
            return evaluateAuthoredCamera(*rig, ch);
        };
        CameraPose pose = poseOf(activeCamera_.camera);
        if (activeCamera_.blending()) {
            pose = blendPoses(poseOf(activeCamera_.previous), pose, activeCamera_.blend);
        }
        ensureDistinctAim(pose);
        scene_.camera.position = pose.position;
        scene_.camera.target = pose.target;
        fov = pose.fovDegrees;
        // An authored camera focuses on what it is aimed at. Without this it inherits whatever
        // `camera/lens/focusDistance` the Auto-director baked for a shot on a different camera
        // entirely, and the subject of the shot somebody composed comes back out of focus.
        if (activeCamera_.camera != kMainCamera) {
            activeCamera_.focusDistance = glm::length(pose.target - pose.position);
        }
        // The active camera's optical identity, published for the engine's physical lens block to
        // pick up (ADR-037 owns the lens; this only says which focal length the picture is on).
        activeCamera_.focalLength = pose.focalLength;
    }
    applyAstralCamera(fov); // ADR-1221: the conductor places the camera, and shake and breath still compose with it
    applyAttractorCamera(fov); // ADR-1850: the generated composition places it, likewise
    applyFlightCamera(fov); // ADR-1956: the flight over a tiles ground, likewise
    // Shake last, and in every mode: it is an offset applied to whatever placed the camera, which
    // is what makes it compose with an orbit, a spline ride and a baked cinematic move alike
    // instead of being a fourth way to position a camera (ADR-098, brief section 14).
    if (cameraShakeAmplitude_ != nullptr) {
        CameraShake shake;
        shake.amplitude = cameraShakeAmplitude_->value();
        shake.frequency = cameraShakeFrequency_ != nullptr ? cameraShakeFrequency_->value() : 9.0f;
        shake.decaySeconds = cameraShakeDecay_ != nullptr ? cameraShakeDecay_->value() : 0.0f;
        shake.rotationDegrees = cameraShakeRotation_ != nullptr ? cameraShakeRotation_->value() : 0.0f;
        shake.startSeconds =
            cameraShakeStart_ != nullptr ? static_cast<double>(cameraShakeStart_->value()) : 0.0;
        applyCameraShake(shake, currentTime_, scene_.camera.position, scene_.camera.target);
    }
    // ADR-1048: breathing, after the shake and in every mode, for the same reason as the shake.
    if (cameraBreath_[0] != nullptr) {
        CameraBreath breath;
        breath.amount = cameraBreath_[0]->value();
        breath.forward = cameraBreath_[1]->value();
        breath.lift = cameraBreath_[2]->value();
        breath.side = cameraBreath_[3]->value();
        breath.yaw = cameraBreath_[4]->value();
        breath.pitch = cameraBreath_[5]->value();
        breath.fov = cameraBreath_[6]->value();
        applyCameraBreath(breath, scene_.camera.position, scene_.camera.target, fov);
    }
    scene_.camera.fovYRadians = glm::radians(fov);
    // ADR-1075: camera/roll turns the up vector about the line of sight; 0 is the world's up exactly.
    {
        float roll = cameraRoll_ != nullptr ? cameraRoll_->value() : 0.0f;
        roll += splineBankDegrees(); // ADR-1166
        roll += attractorRollDegrees_; // ADR-1853: the flythrough banks through the bends
        roll += flightRollDegrees_; // ADR-1956
        glm::vec3 up = splineCameraUp(); // ADR-1541: the world's up unless the spline's frame is asked for
        if (flightActive_) {
            up = flightUp_; // ADR-1956: the flight's own up, the travel direction on a top-down leg
        }
        const glm::vec3 forward = scene_.camera.target - scene_.camera.position;
        if (roll != 0.0f && glm::dot(forward, forward) > 1e-12f) {
            up = glm::angleAxis(glm::radians(roll), glm::normalize(forward)) * up;
        }
        scene_.camera.up = up;
    }
    {
        // ADR-1058: the automatic near plane is 0.5% of the world's radius. That suits an object to orbit;
        // a journey's camera walks through 3 m rooms inside an 80 m world, and a 0.4 m near plane there
        // cuts open any wall the camera passes within 0.4 m of (the SDF march starts at the near plane).
        float autoNear = std::clamp(radius_ * 0.005f, 0.01f, 0.5f);
        if (journey_ && (cameraMode_ != nullptr ? cameraMode_->value() : cameraModeSetting_) == 3) autoNear = std::min(autoNear, 0.05f);
        const float authored = cameraNear_ != nullptr ? cameraNear_->value() : cameraNearSetting_;
        scene_.camera.nearPlane = authored > 0.0f ? std::max(authored, 0.001f) : autoNear;
    }
    scene_.camera.farPlane = std::max(radius_ * 50.0f, 2000.0f); // free cameras look across whole worlds
    if (const float authoredFar = cameraFar_ != nullptr ? cameraFar_->value() : cameraFarSetting_; authoredFar > 0.0f) {
        scene_.camera.farPlane = std::max(authoredFar, scene_.camera.nearPlane * 2.0f); // ADR-1280
    }
    applyFraming();
    // ADR-391, and the position in this function is the whole of its correctness. The film's camera
    // is now final -- resolved, evaluated, shaken, framed -- and `activeCamera_` has published what
    // owns it. Only now may the viewport put a different frame on screen, and everything below this
    // line follows the frame that is actually being looked at: the terrain's LOD, the water, the
    // rig lights that stand relative to the view, the renderer's culling, and (through
    // `Scene::camera`) every ray the editor casts to pick, drag a gizmo or box-select. That is not
    // a nicety -- a picker that rays from a camera nobody is looking through selects whatever is
    // under a point in a frame that is not on screen, and it looks right until you click something.
    //
    // In `Film` mode this is a branch and a return, so every render is byte-for-byte what it was.
    applyViewportView(fov0);
    // ADR-912: published every frame, so nothing that rebuilds the camera block can lose it.
    scene_.camera.cutSerial = cameraCutSerial_;
    updateTerrainLod();
    updateWaterSurfaces();
    // Last frame's ecology lights come off before the rig block, which removes its own lights by
    // resizing from the back and would otherwise take these with them.
    if (ecologyLightCount_ > 0) {
        std::erase_if(scene_.lights,
                      [](const PunctualLight& l) { return l.name.starts_with(kEcologyLightPrefix); });
        ecologyLightCount_ = 0;
    }

    if (brightness_ != nullptr) {
        scene_.environment.brightness = brightness_->value();
        if (viewingFromEditor()) {
            // ADR-2892: a fade to black is the film's; the editor viewpoint never dims below the authored level.
            scene_.environment.brightness = std::max(scene_.environment.brightness, brightness_->base());
        }
    }
    scene_.environment.stylized = stylized_ != nullptr ? stylized_->value() : stylizedSetting_;
    if (addedKeyLight_ && !scene_.lights.empty() && keyLight_ != nullptr) {
        scene_.lights.back().intensity = defaultKeyLight().intensity * keyLight_->value();
    }
    // ---- light rig (ADR-033) ----
    // Expanded after the camera is final so `followCamera` lights sit relative to this frame's
    // view, and re-expanded every frame so the rig's parameters are live.
    if (lightRig_) {
        if (rigLightCount_ > 0 && rigLightCount_ <= scene_.lights.size()) {
            scene_.lights.resize(scene_.lights.size() - rigLightCount_);
        }
        LightRig live = *lightRig_;
        if (!lightRigParams_.all.empty()) {
            applyLightRigParameters(lightRigParams_, *lightRig_, live);
        }
        const float scale = keyLight_ != nullptr ? std::max(keyLight_->value(), 0.0f) : 1.0f;
        live.keyIntensity *= scale;
        live.ambientIntensity *= scale;
        // A rig lights a subject, not a bounding box. When the composition names what the frame
        // is about, size the rig to that focal point; otherwise fall back to the whole scene.
        // Without this a world with distant background geometry pushes its key light hundreds of
        // units away, and an area light there contributes almost nothing.
        glm::vec3 subjectCenter = center_;
        float subjectRadius = radius_;
        const FocalPoint* focus = compositionData_.cameraTarget.empty()
                                      ? (compositionData_.focalPoints.empty()
                                             ? nullptr
                                             : &compositionData_.focalPoints.front())
                                      : compositionData_.find(compositionData_.cameraTarget);
        if (focus != nullptr) {
            subjectCenter = focus->position;
            subjectRadius = std::max(focus->radius, 1e-3f);
        }
        std::vector<PunctualLight> expanded =
            live.expand(subjectCenter, subjectRadius, scene_.camera.position, glm::vec3(0.0f, 1.0f, 0.0f));
        rigLightCount_ = expanded.size();
        for (PunctualLight& light : expanded) {
            light.name = sanitise(prefix_) + light.name;
            scene_.lights.push_back(std::move(light));
        }
    }
    updateEcologyLights();
    scene_.environment.fogColor = fogColor_ != nullptr ? fogColor_->value()
                                                       : (fogColorSet_ ? fogColorSetting_ : scene_.environment.backgroundColor);
    {
        scene::Environment& env = scene_.environment;
        auto pick = [](const params::Parameter<float>* p, float fallback) {
            return p != nullptr ? p->value() : fallback;
        };
        env.volumeDensity = pick(volumeDensity_, volumeSetting_.volumeDensity);
        env.fogHeight = pick(fogHeight_, volumeSetting_.fogHeight);
        env.fogHeightFalloff = pick(fogHeightFalloff_, volumeSetting_.fogHeightFalloff);
        env.fogUpperDensity = pick(fogUpperDensity_, volumeSetting_.fogUpperDensity);
        env.fogHeightCurve = pick(fogHeightCurve_, volumeSetting_.fogHeightCurve);
        env.fogGroundFollow = pick(fogGroundFollow_, volumeSetting_.fogGroundFollow);
        env.fogPooling = pick(fogPooling_, volumeSetting_.fogPooling);
        env.fogSpectral = fogSpectral_ != nullptr ? fogSpectral_->value() : volumeSetting_.fogSpectral; // ADR-1908
        env.waterSurface = pick(waterSurface_, volumeSetting_.waterSurface);                              // ADR-1910
        env.waterDownwelling = waterDownwelling_ != nullptr ? waterDownwelling_->value() : volumeSetting_.waterDownwelling;
        env.horizonDensity = pick(horizonDensity_, volumeSetting_.horizonDensity);
        env.bands = volumeSetting_.bands; // ADR-1151
        scene::applyReflectionBandParameters(bandParams_, env.bands);
        env.volumeScattering = pick(volumeScattering_, volumeSetting_.volumeScattering);
        env.volumeAbsorption = pick(volumeAbsorption_, volumeSetting_.volumeAbsorption);
        env.volumeAnisotropy = pick(volumeAnisotropy_, volumeSetting_.volumeAnisotropy);
        env.volumeNoiseAmount = pick(volumeNoise_, volumeSetting_.volumeNoiseAmount);
        env.volumeNoiseScale = pick(volumeNoiseScale_, volumeSetting_.volumeNoiseScale);
        env.volumeNoiseSpeed = pick(volumeNoiseSpeed_, volumeSetting_.volumeNoiseSpeed);
        env.volumeEmission = pick(volumeEmission_, volumeSetting_.volumeEmission);
        env.volumeSteps = volumeSteps_ != nullptr ? volumeSteps_->value() : volumeSetting_.volumeSteps;
        env.volumeShadowSteps = volumeShadowSteps_ != nullptr ? volumeShadowSteps_->value()
                                                             : volumeSetting_.volumeShadowSteps;
        env.volumeShadowStrength = pick(volumeShadowStrength_, volumeSetting_.volumeShadowStrength);
        env.volumeJitter = pick(volumeJitter_, volumeSetting_.volumeJitter);
        env.shadowCascades = volumeSetting_.shadowCascades;
        env.shadowResolution = volumeSetting_.shadowResolution; // ADR-1867
        env.shadowRange = pick(shadowRange_, volumeSetting_.shadowRange);
        env.shadowCasterReach = volumeSetting_.shadowCasterReach; // ADR-1858
        env.aoFadeStart = volumeSetting_.aoFadeStart; // CP-A r3: the AO distance fade
        env.aoFadeEnd = volumeSetting_.aoFadeEnd;
        env.aoRadius = volumeSetting_.aoRadius; // Phase 5
        env.horizonFill = volumeSetting_.horizonFill; // Phase 5
        env.tileDynamics = liveTileDynamics(); // ADR-1953: the authored block, then its parameters
        env.tileDynamics.springs.clear(); // ADR-1954: the characters' landings, in the ground's generator space
        env.tileDynamics.ballImpacts.clear();
        if (tileGround_.valid()) {
            for (const TileEvent& e : tileGround_.landings()) {
                env.tileDynamics.springs.push_back(
                    TileEvent{e.time, e.position - glm::vec2(tileGroundOffset_.x, tileGroundOffset_.z), e.strength});
                if (e.strength < 0.0f) env.tileDynamics.ballImpacts.push_back(e); // ADR-2008: world space
            }
        }
        env.shadowSplitLambda = volumeSetting_.shadowSplitLambda; // ADR-1867
        env.ambientOcclusion = volumeSetting_.ambientOcclusion; // ADR-1406
        env.contactShadows = volumeSetting_.contactShadows;
        env.depthPrepass = volumeSetting_.depthPrepass;
        env.glossyReflections = volumeSetting_.glossyReflections; // ADR-1820
        env.volumeMaxDistance = pick(volumeMaxDistance_, volumeSetting_.volumeMaxDistance);
        // ADR-2210
        env.volumetricLight.enabled =
            volumetricEnabled_ != nullptr ? volumetricEnabled_->value() : volumeSetting_.volumetricLight.enabled;
        env.volumetricLight.distance =
            std::clamp(pick(volumetricDistance_, volumeSetting_.volumetricLight.distance),
                       scene::kVolumetricLightMinDistance, scene::kVolumetricLightMaxDistance);
        env.volumetricLight.intensity =
            std::max(pick(volumetricIntensity_, volumeSetting_.volumetricLight.intensity), 0.0f);
        env.volumetricLight.region.shape = volumeSetting_.volumetricLight.region.shape; // ADR-2580
        env.volumetricLight.region.center = volumetricRegionCenter_ != nullptr ? volumetricRegionCenter_->value()
                                                                              : volumeSetting_.volumetricLight.region.center;
        env.volumetricLight.region.halfExtent = glm::max(volumetricRegionSize_ != nullptr
                                                             ? volumetricRegionSize_->value()
                                                             : volumeSetting_.volumetricLight.region.halfExtent,
                                                         glm::vec3(scene::kVolumetricRegionMinHalfExtent));
        env.volumetricLight.region.edge = std::max(
            pick(volumetricRegionEdge_, volumeSetting_.volumetricLight.region.edge), 0.0f);
        env.volumetricLight.cloudDepth =
            volumetricCloudDepth_ != nullptr ? volumetricCloudDepth_->value() : volumeSetting_.volumetricLight.cloudDepth;
        // ADR-573 (§27): picked, not copied. It used not to be assigned here at all.
        env.volumeLocalLights = pick(volumeLocalLights_, volumeSetting_.volumeLocalLights);
        // Field names are prefixed like every other reference so a nested scene stays self-contained.
        env.volumeDensityField =
            volumeDensityFieldSetting_.empty() ? std::string() : sanitise(prefix_) + volumeDensityFieldSetting_;
        env.volumeColorField =
            volumeColorFieldSetting_.empty() ? std::string() : sanitise(prefix_) + volumeColorFieldSetting_;
        // ADR-055. A live `scene/windSpeed` parameter so the whole field can be turned up, down or
        // off without editing the file -- which is also how the A/B measurement is taken.
        // ADR-574. The comment that used to stand here said the distance fog's share of the mist
        // layer and the styled hemisphere "are copied, not picked" because "nothing about them is
        // animated". **It was false about the four lines it covered**: `styledSkyAmbient` and
        // `styledGroundAmbient` are registered parameters and ARE picked, two lines down. Someone
        // gave them parameters and left the reason saying they had not.
        //
        // And the surviving half of the reason was circular. Nothing animated `fogHeightAmount`
        // because nothing COULD: with no parameter there is no keyframe, no route and no row. A
        // reason that is true only because of the thing it justifies is not a reason (ADR-385).
        //
        // So it is picked. Still unreachable and worth saying where a reader will meet it:
        // `styledAmbientFloor` below has no parameter either, and `styledSkyAmbient` and
        // `styledGroundAmbient` have parameters that no panel draws -- ADR-058 shipped four
        // controls and not one of them is on a panel. Those three are lighting rather than fog;
        // ADR-574 records the measurement and leaves them to their owner.
        env.fogHeightAmount = pick(fogHeightAmount_, volumeSetting_.fogHeightAmount);
        env.fogSky = std::clamp(pick(fogSky_, volumeSetting_.fogSky), 0.0f, 1.0f); // ADR-918
        env.fogSkyDistance = std::max(pick(fogSkyDistance_, volumeSetting_.fogSkyDistance), 0.0f);
        env.fogSkyBeyond = std::max(volumeSetting_.fogSkyBeyond, 0.0f); // ADR-2108
        env.styledSkyAmbient =
            styledSkyAmbient_ != nullptr ? styledSkyAmbient_->value() : volumeSetting_.styledSkyAmbient;
        env.styledGroundAmbient = styledGroundAmbient_ != nullptr ? styledGroundAmbient_->value()
                                                                  : volumeSetting_.styledGroundAmbient;
        env.styledAmbientFloor = volumeSetting_.styledAmbientFloor;
        // ADR-360: every field of the wind is a live parameter now, not just two, so the whole
        // field can be turned up, down, off, gustier or calmer from the UI, keyed on the timeline
        // and driven by audio (`music.build -> scene/windSpeed` is the intended idiom).
        env.wind = windSetting_;
        env.wind.enabled = windEnabled_ != nullptr ? windEnabled_->value() : windSetting_.enabled;
        env.wind.speed = pick(windSpeed_, windSetting_.speed);
        env.wind.direction = pick(windDirection_, windSetting_.direction);
        env.wind.gustAmount = pick(windGustAmount_, windSetting_.gustAmount);
        env.wind.gustScale = pick(windGustScale_, windSetting_.gustScale);
        env.wind.gustSpeed = pick(windGustSpeed_, windSetting_.gustSpeed);
        env.wind.gustSharpness = pick(windGustSharpness_, windSetting_.gustSharpness);
        env.wind.turbulence = pick(windTurbulence_, windSetting_.turbulence);
        env.wind.turbulenceScale = pick(windTurbulenceScale_, windSetting_.turbulenceScale);
        env.wind.turbulenceSpeed = pick(windTurbulenceSpeed_, windSetting_.turbulenceSpeed);
        env.wind.regionScale = pick(windRegionScale_, windSetting_.regionScale);
        env.wind.regionAmount = pick(windRegionAmount_, windSetting_.regionAmount);
        env.wind.regionDrift = pick(windRegionDrift_, windSetting_.regionDrift);
        env.wind.flutterScale = pick(windFlutterScale_, windSetting_.flutterScale);
    }
    // ADR-360: and the per-body amounts, so `nodes/<tree>/wind/strength` is a live slider.
    refreshWindBodyAmounts();
    refreshSwayAmounts();
    if (gridIntensity_ != nullptr) {
        scene_.environment.gridIntensity = gridIntensity_->value();
    }
    scene_.environment.environmentIntensity =
        envIntensity_ != nullptr ? envIntensity_->value() : envIntensitySetting_;
    scene_.environment.environmentRotation =
        envRotation_ != nullptr ? envRotation_->value() : envRotationSetting_;
    // ADR-049: the visible sky's own two controls, independent of the shading intensity above.
    scene_.environment.showSkybox = showSkybox_ != nullptr ? showSkybox_->value() : showSkyboxSetting_;
    scene_.environment.proceduralSkyBackground = proceduralSkyBackground_ != nullptr
                                                     ? proceduralSkyBackground_->value()
                                                     : proceduralSkyBackgroundSetting_;
    scene_.environment.skyIntensity =
        skyVisibleIntensity_ != nullptr ? skyVisibleIntensity_->value() : skyIntensitySetting_; // ADR-2103
    scene_.environment.skyTint = skyTint_ != nullptr ? skyTint_->value() : skyTintSetting_;
    scene_.environment.skyBloom = skyBloom_ != nullptr ? skyBloom_->value() : skyBloomSetting_;
    scene_.environment.lightFromEnvironment =
        lightFromEnvironment_ != nullptr ? lightFromEnvironment_->value() : lightFromEnvironmentSetting_;
    scene_.environment.fallbackAmbient = fallbackAmbientSetting_; // ADR-1882
    if (lightFromEnvironmentSetting_ && envDominantDirection_.has_value()) {
        // Aim the key light away from the map's brightest pixel, after the rig has expanded, so
        // the moon in frame and the moonlight on the terrain are the same moon. The rig still owns
        // the light's colour, intensity and shadow settings -- only its direction is taken over,
        // and only when the scene asks. Rotating the sky rotates the light with it.
        const float a = scene_.environment.environmentRotation;
        const glm::vec3& m = *envDominantDirection_;
        const glm::vec3 towards(std::cos(a) * m.x - std::sin(a) * m.z, m.y,
                                std::sin(a) * m.x + std::cos(a) * m.z);
        if (PunctualLight* key = const_cast<PunctualLight*>(skyKeyLight(scene_.lights)); key != nullptr) {
            const float keyDistance = glm::length(key->position - center_);
            key->direction = -towards;
            key->position = center_ + towards * keyDistance; // area lights shade from the position too
        }
    }
    {
        SkySettings& sky = scene_.environment.sky;
        sky = skySetting_;
        const auto f = [](const params::Parameter<float>* p, float fallback) {
            return p != nullptr ? p->value() : fallback;
        };
        const auto c = [](const params::Parameter<glm::vec3>* p, const glm::vec3& fallback) {
            return p != nullptr ? p->value() : fallback;
        };
        if (skyEnabled_ != nullptr) {
            sky.enabled = skyEnabled_->value();
        }
        if (skyBackground_ != nullptr) {
            sky.showBackground = skyBackground_->value();
        }
        sky.zenithColor = c(skyZenith_, sky.zenithColor);
        sky.horizonColor = c(skyHorizon_, sky.horizonColor);
        sky.groundColor = c(skyGround_, sky.groundColor);
        sky.sunColor = c(skySunColor_, sky.sunColor);
        sky.hazeWidth = f(skyHaze_, sky.hazeWidth);
        sky.sunIntensity = f(skySunIntensity_, sky.sunIntensity);
        sky.sunAngularRadius = f(skySunSize_, sky.sunAngularRadius);
        sky.sunGlowWidth = f(skySunGlow_, sky.sunGlowWidth);
        sky.intensity = f(skyIntensity_, sky.intensity);
    }
    applyDayNight();
    updateCorruption(); // ADR-1873: after the camera, whose distance to the focus opens the aperture
}

// ADR-346: resolving the environment map, on its own, so that changing it does not mean rebuilding
// the world.
//
// This used to live inline at the top of `rebuild()`, and `setEnvironmentMap` asked for a rebuild
// to make it run. `dirty_` has no granularity, so swapping a map re-flattened everything: on the
// Tree of Life ocean world that is 273-293 ms for 557 entities and 1,069 meshes, to change one
// texture id. A day/night cycle swaps twice per revolution and paid it both times.
//
// The texture ids are cached by path because `addTexture` appends: called repeatedly outside a
// rebuild it would grow the scene's texture list without bound, and a cycle that runs for an hour
// would leak a texture every two minutes. The cache is cleared by `rebuild()`, which clears the
// scene and with it every id this could hand back.
void Composition::resolveEnvironmentMap() {
    environmentDirty_ = false;
    scene_.environment.environmentMap = kInvalidTexture;
    if (!environmentPath_.empty()) {
        const std::string key = environmentPath_.generic_string();
        const auto cached = std::find_if(environmentTextureCache_.begin(), environmentTextureCache_.end(),
                                         [&key](const auto& e) { return e.path == key; });
        if (cached != environmentTextureCache_.end()) {
            scene_.environment.environmentMap = cached->texture;
            envDominantDirection_ = cached->dominant;
            return;
        }
        auto image = registry_.loadImage(environmentPath_, false);
        if (!image) {
            log::warn("composition '{}': environment map: {}", name_, image.error().message);
        } else if (!(*image)->image.isHdr()) {
            log::warn("composition '{}': environment map '{}' is not an HDR image", name_,
                      environmentPath_.string());
        } else {
            scene_.environment.environmentMap = scene_.addTexture((*image)->image);
            // ADR-049: find the sun/moon once, here, so `lightFromEnvironment` costs nothing per
            // frame. Reported because an author aiming a sky wants to see the number move.
            const glm::vec3 dominant = environmentDominantDirection((*image)->image);
            envDominantDirection_ = dominant;
            environmentTextureCache_.push_back({key, scene_.environment.environmentMap, dominant});
            log::info("composition '{}': environment '{}' ({}x{}); brightest direction "
                      "({:.3f}, {:.3f}, {:.3f}), elevation {:.1f} deg",
                      name_, environmentPath_.string(), (*image)->image.width, (*image)->image.height,
                      dominant.x, dominant.y, dominant.z,
                      std::asin(std::clamp(dominant.y, -1.0f, 1.0f)) * 57.2957795f);
        }
    }
    if (scene_.environment.environmentMap == kInvalidTexture) {
        envDominantDirection_.reset();
    }
}

// ADR-343: the cycle has the last word on the fields it owns. It runs after the sky block and the
// environment block above deliberately -- an author's static sky colour is the value the cycle
// starts from when it is off, and is overwritten when it is on, rather than the two fighting.
void Composition::applyDayNight() {
    if (!dayNight_.enabled) {
        return;
    }
    const DayNightState& s = dayNightState_;
    Environment& env = scene_.environment;
    env.environmentIntensity *= s.hdriIntensity;
    // ADR-705: the cycle drives the ONE density. It used to drive the surface pass's own
    // exp-squared density, which no longer exists.
    env.volumeDensity = s.volumeDensity;
    env.fogColor = s.fogColor;
    // ADR-049 splits these two and the distinction bites here: `Environment::skyIntensity` scales
    // the *visible background pass*, `SkySettings::intensity` scales the sky as an IBL source.
    // Driving only the latter left the night sky rendering at full daylight brightness -- 102/110/
    // 125 sRGB at midnight -- which is a bright sky at midnight and the end of the Glowmere
    // contrast the night depends on.
    env.skyIntensity = s.skyIntensity;
    SkySettings& sky = env.sky;
    sky.zenithColor = s.zenithColor;
    sky.horizonColor = s.horizonColor;
    sky.groundColor = s.groundColor;
    sky.hazeWidth = s.haze;
    sky.intensity = s.skyIntensity;
    // Every water surface in the scene follows the cycle too, so the sea is part of the world
    // changing state rather than a sheet the sky happens to fall on (brief §28).
    for (WaterSurface& water : scene_.waters) {
        water.settings.reflection = s.waterReflection;
        water.settings.deepColor = s.waterDeepColor;
    }
    // The sun and the moon are two directionals the scene named. The sun travels; the moon does
    // not, because its disc is a feature of the night environment map and the map does not move
    // unless `environmentRotation` moves all of it together.
    // The day/night map swap. The renderer holds one environment cube, so the two maps cannot be
    // blended in shading -- this binds whichever the curve selects. `setEnvironmentMap` marks the
    // composition dirty and the rebuild lands at the top of the next update(), so there is no
    // re-entrancy here; it also guards against redundant sets, so this is a no-op on all but the
    // two frames per cycle where the curve crosses. Those two frames pay a full rebuild, which is
    // why `hdriBlend` is shaped to cross where `hdriIntensity` is lowest.
    if (s.useNightMap != dayNightNightMap_) {
        const std::string& want = s.useNightMap ? dayNight_.nightMap : dayNight_.dayMap;
        if (!want.empty()) {
            dayNightNightMap_ = s.useNightMap;
            setEnvironmentMap(want);
        }
    }
    for (PunctualLight& light : scene_.lights) {
        if (!dayNight_.sunLight.empty() && light.name == dayNight_.sunLight) {
            light.direction = s.sunDirection;
            light.color = s.sunColor;
            light.intensity = s.sunIntensity;
            light.enabled = s.sunIntensity > 1e-3f;
        } else if (!dayNight_.moonLight.empty() && light.name == dayNight_.moonLight) {
            light.intensity = s.moonIntensity;
            light.enabled = s.moonIntensity > 1e-3f;
            // Aim the moon light at the night map's brightest feature -- its moon -- and rotate it
            // with the map. `lightFromEnvironment` does this too, but it aims `skyKeyLight`, which
            // is "the first enabled directional with role Key, else the first enabled directional
            // of any role". At night the sun is disabled and the first enabled directional is
            // whatever fill the scene happens to list first, so it aimed the wrong light and the
            // moonlight silently stopped agreeing with the visible moon the moment the map was
            // rotated. Naming the light and rotating its direction here cannot pick the wrong one.
            if (envDominantDirection_.has_value()) {
                const float a = scene_.environment.environmentRotation;
                const glm::vec3& m = *envDominantDirection_;
                const glm::vec3 towards(std::cos(a) * m.x - std::sin(a) * m.z, m.y,
                                        std::sin(a) * m.x + std::cos(a) * m.z);
                light.direction = -glm::normalize(towards);
            }
        }
    }
}

// ---- files -------------------------------------------------------------------------------------

// Composition framing (ADR-038): nudges the camera's aim so the named focal point lands at
// `targetScreenPosition` instead of the centre of frame. The position is untouched -- this is a
// pan and tilt, the way a framing decision is made on a real head -- and `framingStrength`
// interpolates between the authored aim and the fully framed one, so a shot can be nudged rather
// than snapped. The aspect comes from the lens's sensor, which is the authored intent; the render
// target's aspect is not known here and would make the framing depend on the output size.
// ADR-053: the light a glowing ecology casts. The scatter layers are reduced at build time to
// soft emitters, one per occupied cell of a coarse grid, and this picks the ones that put the most
// light into the picture (ADR-945) and makes them real lights, each a pool on the ground round its
// patch. The count is bounded by the light budget rather than by how much is growing, so a meadow
// of ten thousand glowing ferns costs the same as a hundred.
void Composition::updateEcologyLights() {
    ecologyLightCount_ = 0;
    if (!ecologyLightsEnabled_) {
        return;
    }
    // ADR-905: the parameter's final -- a route or a key on `scene/ecologyLight` -- and the file's
    // value for a composition nobody attached. Zero makes no lights, exactly as a scene that never
    // asked for any has always had.
    const float gain = ecologyLight_ != nullptr ? ecologyLight_->value() : ecologyLightGain_;
    if (gain <= 0.0f) {
        return;
    }
    const std::size_t budget = kMaxEcologyLights > scene_.lights.size()
                                   ? kMaxEcologyLights - scene_.lights.size()
                                   : 0;
    if (budget == 0) {
        return;
    }

    // ADR-945: the patches that put the most light into this picture, not the nearest ones. Every
    // input is this frame's -- the camera, the clusters, the parameters -- so a seek lands on the
    // lights play would have (ADR-089); nothing here remembers the last frame.
    const float reach = ecologyPoolReachParam_ != nullptr ? ecologyPoolReachParam_->value() : ecologyPoolReach_;
    const float faintest =
        ecologyPoolFaintestParam_ != nullptr ? ecologyPoolFaintestParam_->value() : ecologyPoolFaintest_;
    EcologyLightView view;
    view.eye = scene_.camera.position;
    view.farthest = ecologyPoolDistanceParam_ != nullptr ? ecologyPoolDistanceParam_->value() : ecologyLightRange_;
    {
        const float aspect = static_cast<float>(viewportWidth_) / static_cast<float>(std::max(viewportHeight_, 1u));
        view.planes = world::frustumPlanes(scene_.camera.projection(std::max(aspect, 1e-3f)) * scene_.camera.view());
    }

    struct Source {
        const world::GlowCluster* cluster;
        const CompositionNode* node;
        GlowPool pool;
        float layerGain;
        float layerHue;
    };
    std::vector<Source> sources;
    std::vector<EcologyLightCandidate> candidates;
    for (std::size_t i = 0; i < nodes_.size() && i < ranges_.size(); ++i) {
        const CompositionNode& node = *nodes_[i];
        if (node.kind != NodeKind::Terrain || node.glow.empty()) {
            continue;
        }
        const glm::mat4 m = nodeTransform(node).matrix();
        const float boostBase = node.emissiveParam != nullptr ? node.emissiveParam->base() : node.emissiveBoost;
        // Per layer, once: whether it glows enough to cast a pool, and the gain and hue its light
        // takes. The threshold and the ranking read the gain's BASE -- what the artist set -- so a
        // route pulsing the fungi on the beat brightens their pools without reshuffling which
        // patches have lights on every beat; the light's intensity reads the final (ADR-905).
        struct LayerLight {
            bool casts = false;
            float baseGain = 1.0f;
            float gain = 1.0f;
            float hue = 0.0f;
            float lift = 0.0f;
        };
        std::vector<LayerLight> layers(node.ecology.layers.size());
        for (std::size_t l = 0; l < layers.size(); ++l) {
            const world::ScatterLayer& layer = node.ecology.layers[l];
            const CompositionNode::ScatterLayerParameters* p =
                l < node.scatterParams.size() ? &node.scatterParams[l] : nullptr;
            LayerLight& out = layers[l];
            out.baseGain = p != nullptr && p->emissionGain != nullptr ? p->emissionGain->base() : layer.emissionGain;
            out.gain = p != nullptr && p->emissionGain != nullptr ? p->emissionGain->value() : layer.emissionGain;
            out.hue = p != nullptr && p->hueOffset != nullptr ? p->hueOffset->value() : layer.hueOffset;
            out.lift = layer.height * 0.5f; // `aggregateGlow`'s default lift, the one the build uses
            out.casts = out.gain > 0.0f && layerGlowStrength(layer, out.baseGain) >= faintest;
        }
        for (const world::GlowCluster& g : node.glow) {
            if (g.layer >= layers.size() || !layers[g.layer].casts) {
                continue;
            }
            const LayerLight& layer = layers[g.layer];
            world::GlowCluster placed = g;
            placed.position = glm::vec3(m * glm::vec4(g.position, 1.0f));
            const GlowPool pool = glowPool(placed, layer.lift, reach);
            candidates.push_back({pool.position, pool.range, g.power * boostBase * std::max(layer.baseGain, 0.0f)});
            sources.push_back({&g, &node, pool, layer.gain, layer.hue});
        }
    }
    const std::vector<EcologyLightChoice> chosen = chooseEcologyLights(candidates, view, budget);

    // Highest contribution first: the clustered pass keeps the first 32 lights of a froxel in buffer
    // order, so where a distant froxel is crowded the pools it keeps are the ones that matter most.
    std::size_t made = 0;
    for (const EcologyLightChoice& choice : chosen) {
        const Source& src = sources[choice.index];
        const world::GlowCluster& g = *src.cluster;
        PunctualLight light;
        light.name = fmt::format("{}{}", kEcologyLightPrefix, made);
        // A point light, not a Sphere: a sphere emitter goes through the LTC area-light
        // integration, and at a couple of hundred of them that dominated the frame. What a patch
        // of glow needs is a soft pool, which its height over the ground gives (`glowPool`).
        light.type = PunctualLight::Type::Point;
        light.role = PunctualLight::Role::Practical;
        light.position = src.pool.position;
        // ADR-905: the light a layer casts follows the glow it shows -- the terrain's boost and the
        // layer's own gain and hue, the same finals its surfaces take after their program.
        light.color = src.layerHue != 0.0f ? color::hueShift(g.color, src.layerHue) : g.color;
        // The aggregate's power is a sum of emissive weights, not photometric candela; `gain` is the
        // scene's scale for it. Where the light stands does not change it: a wider pool is the same
        // light spread further. `weight` fades a light in at the budget's cut and out at the
        // distance limit, so a pool crossing either as the camera moves does not pop.
        light.intensity = g.power * gain * nodeEmissiveBoost(*src.node) * std::max(src.layerGain, 0.0f) * choice.weight;
        light.radius = std::max(g.radius, 0.25f);
        light.range = src.pool.range;
        light.castsShadow = false;   // hundreds of these; none of them can afford a shadow map
        light.contactShadow = false;
        light.volumetricStrength = 0.0f; // the volumetrics see these through the glow field, not here
        scene_.lights.push_back(std::move(light));
        ++made;
    }
    ecologyLightCount_ = made;
}

void Composition::setViewport(std::uint32_t width, std::uint32_t height) {
    viewportWidth_ = std::max(width, 1u);
    viewportHeight_ = std::max(height, 1u);
}

// ADR-099 §15. The water's reactive properties are ordinary parameters, so by the time this runs
// the modulator has already put the frame's signal through each route's gain, curve, threshold,
// attack/decay and depth. All that is left is to copy the finals into the surface the renderer
// reads -- which is the whole of "water music reactivity": no second modulation system, and a
// project can point `audio.bass` at `nodes/valley/water/glow` with no C++ written for it.
void Composition::updateWaterSurfaces() {
    for (const auto& nodePtr : nodes_) {
        const CompositionNode& node = *nodePtr;
        if (node.kind != NodeKind::Terrain || node.waterSurfaceIndex < 0) {
            continue;
        }
        const auto slot = static_cast<std::size_t>(node.waterSurfaceIndex);
        if (slot >= scene_.waters.size()) {
            continue;
        }
        WaterSettings& w = scene_.waters[slot].settings;
        w = node.terrain.water; // the authored rest, then whatever the routes moved
        if (node.waterGlowParam != nullptr) w.glow = node.waterGlowParam->value();
        if (node.waterSparkleParam != nullptr) w.sparkle = node.waterSparkleParam->value();
        if (node.waterRippleParam != nullptr) w.ripple = node.waterRippleParam->value();
        if (node.waterFlowSpeedParam != nullptr) w.rippleSpeed = node.waterFlowSpeedParam->value();
        if (node.waterSwellParam != nullptr) w.swell = node.waterSwellParam->value();
        if (node.waterFoamParam != nullptr) w.foam = node.waterFoamParam->value();
        if (node.waterCascadeParam != nullptr) w.cascade = node.waterCascadeParam->value();
        if (node.waterGlowColorParam != nullptr) w.glowColor = node.waterGlowColorParam->value();
        if (node.waterClarityParam != nullptr) w.clarity = node.waterClarityParam->value();
        if (node.waterMaxOpacityParam != nullptr) w.maxOpacity = node.waterMaxOpacityParam->value();
        if (node.waterFresnelParam != nullptr) w.fresnel = node.waterFresnelParam->value();
        if (node.waterReflectionParam != nullptr) w.reflection = node.waterReflectionParam->value();
        if (node.waterRoughnessParam != nullptr) w.roughness = node.waterRoughnessParam->value();
        if (node.waterRefractionParam != nullptr) w.refraction = node.waterRefractionParam->value();
        if (node.waterRippleScaleParam != nullptr) w.rippleScale = node.waterRippleScaleParam->value();
        if (node.waterShallowDepthParam != nullptr) w.shallow = node.waterShallowDepthParam->value();
        if (node.waterShallowColorParam != nullptr) w.shallowColor = node.waterShallowColorParam->value();
        if (node.waterDeepColorParam != nullptr) w.deepColor = node.waterDeepColorParam->value();
        if (node.waterStreaksParam != nullptr) w.flowStreaks = node.waterStreaksParam->value(); // ADR-1643
        if (node.waterStreakColor1Param != nullptr) w.streakColor1 = node.waterStreakColor1Param->value();
        if (node.waterStreakColor2Param != nullptr) w.streakColor2 = node.waterStreakColor2Param->value();
        if (node.waterStreakColor3Param != nullptr) w.streakColor3 = node.waterStreakColor3Param->value();
        if (node.waterSkyMirrorParam != nullptr) w.skyMirror = node.waterSkyMirrorParam->value(); // ADR-1650
        // ADR-916: every tear control. The seven a route cannot drive are copied the same way, so an
        // edit in the panel or a project's saved value reaches the surface like any other.
        const CompositionNode::WaterTearParameters& tp = node.waterTearParams;
        if (tp.amount != nullptr) w.tears = tp.amount->value();
        if (tp.shear != nullptr) w.tearShear = tp.shear->value();
        if (tp.coverage != nullptr) w.tearCoverage = tp.coverage->value();
        if (tp.cell != nullptr) w.tearCell = tp.cell->value();
        if (tp.spacing != nullptr) w.tearSpacing = tp.spacing->value();
        if (tp.stretch != nullptr) w.tearStretch = tp.stretch->value();
        if (tp.followWind != nullptr) w.tearFollowsWind = tp.followWind->value();
        if (tp.direction != nullptr) w.tearAngle = tp.direction->value();
        if (tp.drift != nullptr) w.tearDrift = tp.drift->value();
        if (tp.wind != nullptr) w.tearWind = tp.wind->value();
    }
}

// ADR-099 §13. Every floating layer's instances, recomputed from the timeline second.
//
// The cost is the layer's instance count times a nearest-point query on a polyline, which for
// Glowmere's two hundred pads on a hundred-segment river is tens of microseconds -- and it buys
// the property that matters more than the microseconds: there is no state. A seek to t = 40 s puts
// every pad where a continuous playback would have had it, so a scrub, a re-render and a live
// preview of the same second agree exactly.
//
// Instances are written into the node's ProceduralGeometry and `structureVersion` is bumped, which
// is the renderer's upload key. That is a per-frame upload of count * 96 bytes -- 19 KB for two
// hundred pads -- and the bounds recompute that goes with it is a pass over the same array.
void Composition::updateFloaters(double time) {
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        CompositionNode& node = *nodes_[i];
        if (node.kind != NodeKind::Procedural || !node.floats.has_value()) {
            continue;
        }
        if (i >= ranges_.size() || ranges_[i].proceduralIndex < 0) {
            continue;
        }
        const auto slot = static_cast<std::size_t>(ranges_[i].proceduralIndex);
        if (slot >= scene_.procedurals.size()) {
            continue;
        }
        const CompositionNode* source = findNode(node.floats->water);
        if (source == nullptr || source->kind != NodeKind::Terrain) {
            // Named a node that is not a terrain, or nothing at all. Said once, loudly: a floating
            // layer that silently places nothing is precisely the failure this codebase keeps
            // repeating, and an empty river is not obviously a bug when you are looking at it.
            if (!node.floatWarned) {
                log::warn("node '{}': float/water names '{}', which is not a terrain node in this "
                          "composition; nothing will float",
                          node.name, node.floats->water);
                node.floatWarned = true;
            }
            continue;
        }
        if (source->waterBodies.empty()) {
            if (!node.floatWarned) {
                log::warn("node '{}': terrain '{}' has no water bodies; nothing will float", node.name,
                          node.floats->water);
                node.floatWarned = true;
            }
            continue;
        }
        evaluateFloaters(source->waterBodies, *node.floats, static_cast<float>(time), floaterScratch_);

        ProceduralGeometry& pg = scene_.procedurals[slot];
        // The node's own transform moves the world the water is in, so it moves what floats on it.
        const glm::mat4 model = nodeWorldTransform(node).matrix();
        pg.instances.resize(floaterScratch_.size());
        glm::vec3 lo(std::numeric_limits<float>::max());
        glm::vec3 hi(std::numeric_limits<float>::lowest());
        for (std::size_t k = 0; k < floaterScratch_.size(); ++k) {
            const Floater& f = floaterScratch_[k];
            const glm::vec3 world = glm::vec3(model * glm::vec4(f.position, 1.0f));
            spatial::InstanceRecord& rec = pg.instances[k];
            rec.position = glm::vec4(world, 1.0f);
            const glm::quat q = f.rotation;
            rec.rotation = glm::vec4(q.x, q.y, q.z, q.w);
            const float normalised =
                floaterScratch_.size() > 1
                    ? static_cast<float>(k) / static_cast<float>(floaterScratch_.size() - 1)
                    : 0.0f;
            rec.scale = glm::vec4(glm::vec3(f.scale), normalised);
            rec.random = glm::vec4(f.random, std::fmod(f.random * 7.13f, 1.0f),
                                   std::fmod(f.random * 3.77f, 1.0f), f.speed);
            rec.color = glm::vec4(1.0f, 1.0f, 1.0f, static_cast<float>(k));
            rec.emissive = glm::vec4(1.0f, 1.0f, 1.0f, f.random);
            lo = glm::min(lo, world);
            hi = glm::max(hi, world);
        }
        if (pg.instances.empty()) {
            lo = glm::vec3(0.0f);
            hi = glm::vec3(0.0f);
        }
        pg.boundsMin = lo;
        pg.boundsMax = hi;
        // The renderer uploads instances when this changes, which for a drifting layer is every
        // frame. Deliberately the same key rather than a second one: "the records are different"
        // is exactly what `structureVersion` means, and a layer that moves has different records.
        ++pg.structureVersion;
    }
}

void Composition::updateTerrainLod() {
    // The frustum is built at no narrower than a deliberately wide aspect: culling a chunk the
    // frame turns out to include is a hole in the ground, while keeping one it does not include
    // costs a draw call, so the error is taken on the safe side. Widening is safe in the strong
    // sense -- a wider frustum *contains* a narrower one at the same vertical field of view, which
    // `tests/unit/test_camera_lab_frustum.cpp` asserts rather than assumes.
    //
    // **What this costs, measured, because an inequality with no number attached cannot be judged.**
    // Against a grid of chunk-sized boxes in front of a real camera, the floor keeps this many more
    // than the exact aspect would: +16.7% at 2.39:1, +33.3% at 16:9, +64.7% at 4:3, +100% at 1:1 and
    // +180% at 9:16. It is free only above 2.5, and it is most expensive in exactly the portrait
    // orientation a short-form deliverable is rendered at.
    //
    // **And its original reason has expired.** The floor dates from when the composition did not
    // know the extent it would be drawn into -- the note further down this function still describes
    // the viewport as something "waiting" to be plumbed in, and it is wrong: `Engine::update` calls
    // `Composition::setViewport` before `applyParameters` runs, in the live path and in
    // `RenderJob`'s offline path both, so `viewportWidth_`/`viewportHeight_` are this frame's render
    // extent and `Composition::cullEntityNodes` twenty lines away already culls at the exact aspect
    // with no floor at all. Kept, not removed, because removing it changes how much ground is
    // submitted and the counters that certify this engine's draw budgets are somebody else's
    // baseline; the case for removing it is the five numbers above.
    constexpr float kCullAspectFloor = 2.5f;
    const float kCullAspect =
        std::max(kCullAspectFloor, static_cast<float>(viewportWidth_) / static_cast<float>(viewportHeight_));
    std::optional<world::FrustumPlanes> planes;
    for (std::size_t i = 0; i < nodes_.size() && i < ranges_.size(); ++i) {
        const CompositionNode& node = *nodes_[i];
        if (node.kind != NodeKind::Terrain || node.chunks.empty()) {
            continue;
        }
        const NodeRange& range = ranges_[i];
        if (range.entityCount < node.chunks.size()) {
            continue; // a rebuild is pending; the entities and the chunks do not correspond yet
        }
        const bool lodEnabled = node.terrainLodParam == nullptr || node.terrainLodParam->value();
        const bool cullEnabled = node.terrainCullParam == nullptr || node.terrainCullParam->value();
        world::TerrainSettings settings = node.terrain;
        if (node.terrainLodDistanceParam != nullptr) {
            settings.lodDistance = node.terrainLodDistanceParam->value();
        }
        if (node.terrainViewDistanceParam != nullptr) {
            settings.viewDistance = node.terrainViewDistanceParam->value();
        }
        // LOD is a screen-space decision, so it takes this frame's actual viewport height rather
        // than the reference one `lodDistance` is authored against. Both halves now hold: changing
        // focal length re-picks levels, and so does resizing the window -- a taller window makes
        // the same ground larger in pixels and pulls the switch further out.
        const float projScale =
            world::lodProjectionScale(scene_.camera.effectiveFovY(), static_cast<float>(viewportHeight_));
        if (cullEnabled && !planes) {
            planes = world::frustumPlanes(scene_.camera.projection(kCullAspect) * scene_.camera.view());
        }
        const glm::vec3 eye = scene_.camera.position;
        // Water entities follow the ground chunks, one per chunk that has any, in chunk order. A
        // chunk's water is visible exactly when the chunk is: it is the same piece of world.
        std::size_t waterEntity = range.firstEntity + node.chunks.size();
        for (std::size_t c = 0; c < node.chunks.size(); ++c) {
            const world::TerrainChunk& chunk = node.chunks[c];
            Entity& e = scene_.entities[range.firstEntity + c];
            const std::size_t water = chunk.water != kInvalidMesh ? waterEntity++ : scene_.entities.size();
            const auto setWaterCulled = [&](bool culled) {
                if (water < scene_.entities.size()) {
                    scene_.entities[water].cameraCulled = culled;
                }
            };
            // The camera's verdict on this chunk, re-decided every frame; a chunk that was off
            // screen last frame must be able to come back.
            const auto setCameraCulled = [&](bool on) {
                e.cameraCulled = on;
                if (water < scene_.entities.size()) {
                    scene_.entities[water].cameraCulled = on;
                }
            };
            setCameraCulled(false);
            if (!e.visible) {
                setWaterCulled(true);
                continue; // the node itself is hidden; nothing below can turn it back on
            }
            // Chunk bounds are in the world map's own space; the node transform moves the world.
            const glm::mat4 m = e.transform.matrix();
            glm::vec3 lo(std::numeric_limits<float>::max());
            glm::vec3 hi(std::numeric_limits<float>::lowest());
            for (int k = 0; k < 8; ++k) {
                const glm::vec3 corner((k & 1) ? chunk.boundsMax.x : chunk.boundsMin.x,
                                       (k & 2) ? chunk.boundsMax.y : chunk.boundsMin.y,
                                       (k & 4) ? chunk.boundsMax.z : chunk.boundsMin.z);
                const glm::vec3 p = glm::vec3(m * glm::vec4(corner, 1.0f));
                lo = glm::min(lo, p);
                hi = glm::max(hi, p);
            }
            // Distance to the box, not to its centre: a chunk the camera is standing on is at
            // distance zero however big it is, and gets LOD 0.
            const float distance = glm::distance(eye, glm::clamp(eye, lo, hi));
            // A chunk casts into the shadow maps only while it is near enough for its shadow to be
            // resolvable. Beyond that it is still drawn -- it is on screen -- but not into three
            // cascades whose texels are far coarser than the shadow it would throw.
            const float shadowReach =
                settings.shadowDistance > 0.0f ? settings.shadowDistance : settings.viewDistance;
            if (distance > settings.viewDistance) {
                // Past the view distance the chunk is not in this world as far as the frame is
                // concerned: no mesh is picked for it and nothing it might cast could reach a
                // cascade, which only ever covers the near part of the camera's frustum.
                e.castsShadow = false;
                setCameraCulled(true);
                continue;
            }
            e.castsShadow = distance <= shadowReach;
            // The water's own flag is left where it was set at build: false. ADR-099 made the
            // surface translucent, and a translucent sheet throwing a hard shadow onto its own bed
            // was a bug nobody had looked at. The renderer excludes MeshStyle::Water from the
            // shadow passes anyway; keeping the flag honest means the two agree about why.
            if (planes && !world::aabbVisible(*planes, lo, hi)) {
                // Off screen, not absent. The camera passes skip it; the shadow passes still get
                // it as a candidate and test it against each cascade's own frustum, because a hill
                // behind the camera casts into shot (ADR-046). Its LOD mesh is still picked below
                // -- a caster needs geometry, and its silhouette is what the map records.
                setCameraCulled(true);
            }
            // LOD follows how big the ground looks, not how far away it is, and `projScale` above
            // is built from this frame's actual `viewportHeight_` -- so changing the focal length
            // re-picks levels and so does resizing the window.
            //
            // This comment used to say the opposite, in the same function as the code that had
            // already fixed it: that the composition "knows the lens but not the viewport", that
            // window size did not re-pick levels, and that the cull aspect *below* was waiting for
            // the same plumbing. Three claims, all stale, and the cull aspect is above. Left
            // recorded rather than deleted because a comment that contradicts the code thirty lines
            // above it is a specific kind of trap: it reads as authority, and the next person to
            // touch terrain LOD would have plumbed in a viewport that was already there.
            int lod = lodEnabled ? world::chunkLod(settings, distance, projScale) : 0;
            // ADR-980: a chunk that carries water keeps its ground fine enough that the drawn bank
            // meets the drawn sheet where the world's does; a coarse bank pokes up through the river.
            if (chunk.water != kInvalidMesh) {
                lod = std::min(lod, world::kWaterChunkMaxLod);
            }
            const MeshId mesh = chunk.meshes[static_cast<std::size_t>(std::clamp(lod, 0, kMaxTerrainLodIndex))];
            if (mesh != kInvalidMesh) {
                e.mesh = mesh;
            }
        }
    }
}

// ---- what the viewport is looking through (ADR-391) --------------------------------------------

void Composition::setViewportView(ViewportView view) {
    // A `Through` that names nothing is a `Film`, normalised here rather than at every reader. The
    // id is checked at use, not here: a caller may legitimately set the mode before the camera it
    // names exists (a project load re-creates the rigs), and refusing it here would turn a reorder
    // into a silent mode change.
    if (view.mode == ViewportCamera::Through && view.camera == kNoCamera) {
        view.mode = ViewportCamera::Film;
    }
    viewportView_ = view;
}

void Composition::applyViewportView(float mainFovDegrees) {
    viewportOwnsFrame_ = false;
    if (viewportView_.showsFilm()) {
        return; // every render, and every frame of every project that has not asked for anything
    }
    if (viewportView_.mode == ViewportCamera::Editor) {
        viewportOwnsFrame_ = true;
        if (!editorCameraSeeded_) {
            // **Seeded from the film, once.** Switching to the editor viewpoint must not teleport
            // you: the first frame under it is the frame you were already looking at, and only then
            // does it become yours. Without this, taking the viewport off a shot threw you to
            // wherever a default pose happened to be -- which is the "there is no reliable way to
            // leave the director camera" report in a different costume.
            editorCamera_.position = scene_.camera.position;
            editorCamera_.target = scene_.camera.target;
            editorCamera_.fovDegrees = glm::degrees(scene_.camera.fovYRadians);
            editorCamera_.focalLength = 0.0f;
            editorCameraSeeded_ = true;
        }
        CameraPose pose = editorCamera_;
        ensureDistinctAim(pose);
        scene_.camera.position = pose.position;
        scene_.camera.target = pose.target;
        scene_.camera.fovYRadians =
            glm::radians(pose.fovDegrees > 0.0f ? pose.fovDegrees : mainFovDegrees);
        // The editor's viewpoint has no opinion about the lens, which is what stops an authored
        // 24 mm rig holding the film from re-imposing its focal length on a frame it is not in
        // (`Engine::update` reads these two and pushes them onto the physical lens). Focus, on the
        // other hand, is what the *viewport* is aimed at -- a frame focused on a subject somewhere
        // off screen is the same defect as a picker that rays from the wrong camera.
        activeCamera_.focalLength = 0.0f;
        activeCamera_.focusDistance = glm::length(pose.target - pose.position);
        return;
    }
    // Through a camera: the rig's own pose, its own lens, whatever the director is doing.
    const CameraRig* rig = cameraDirection_.find(viewportView_.camera);
    if (rig == nullptr) {
        return; // a camera that is gone cannot be looked through; the film keeps the frame
    }
    if (rig->id == kMainCamera) {
        // The main camera *is* `camera/*`, so "through the main camera" is the film's own answer
        // whenever the film is on it -- and when it is not, it is the pose the main camera would
        // have. Evaluated rather than taken from `scene_.camera`, which may hold an authored rig.
        const CameraPose pose = evaluateMainCamera();
        scene_.camera.position = pose.position;
        scene_.camera.target = pose.target;
        scene_.camera.fovYRadians = glm::radians(mainFovDegrees);
        activeCamera_.focalLength = 0.0f;
        activeCamera_.focusDistance = glm::length(pose.target - pose.position);
        return;
    }
    const CameraChannels* channels = nullptr;
    for (const CameraChannels& c : cameraChannels_) {
        if (c.id == rig->id) {
            channels = &c;
            break;
        }
    }
    CameraPose pose = evaluateAuthoredCamera(*rig, channels);
    ensureDistinctAim(pose);
    viewportOwnsFrame_ = true;
    scene_.camera.position = pose.position;
    scene_.camera.target = pose.target;
    scene_.camera.fovYRadians = glm::radians(pose.fovDegrees);
    activeCamera_.focalLength = pose.focalLength;
    activeCamera_.focusDistance = glm::length(pose.target - pose.position);
}

void Composition::applyFraming() {
    const float strength = std::clamp(compositionData_.framingStrength, 0.0f, 1.0f);
    if (strength <= 0.0f || compositionData_.cameraTarget.empty()) {
        return;
    }
    const FocalPoint* focus = compositionData_.find(compositionData_.cameraTarget);
    if (focus == nullptr) {
        return;
    }
    const glm::vec3 toFocus = focus->position - scene_.camera.position;
    if (glm::dot(toFocus, toFocus) < 1e-8f) {
        return;
    }
    const glm::vec3 original =
        safeNormalize(scene_.camera.target - scene_.camera.position, glm::vec3(0.0f, 0.0f, -1.0f));
    const glm::vec3 worldUp = safeNormalize(scene_.camera.up, glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::vec3 subject = safeNormalize(toFocus, original);

    // Where the focal point should sit, as an offset from the centre of frame. Screen coordinates
    // have a top-left origin, so y flips into NDC.
    const float tanY = std::tan(scene_.camera.effectiveFovY() * 0.5f);
    const float aspect = scene_.camera.lens.sensorHeight > 1e-4f
                             ? scene_.camera.lens.sensorWidth / scene_.camera.lens.sensorHeight
                             : 16.0f / 9.0f;
    const float ndcX = compositionData_.targetScreenPosition.x * 2.0f - 1.0f;
    const float ndcY = 1.0f - compositionData_.targetScreenPosition.y * 2.0f;

    // Each step aims so that the requested screen offset, measured in the basis the previous step
    // produced, points at the subject. Rotating the aim moves the basis too, so one step leaves a
    // fraction of a percent of frame height on the table; three converge well inside a pixel.
    glm::vec3 forward = original;
    for (int i = 0; i < 3; ++i) {
        const glm::vec3 right = safeNormalize(glm::cross(forward, worldUp), glm::vec3(1.0f, 0.0f, 0.0f));
        const glm::vec3 up = glm::cross(right, forward);
        const glm::vec3 wanted =
            safeNormalize(forward + right * (ndcX * tanY * aspect) + up * (ndcY * tanY), forward);
        forward = safeNormalize(glm::rotation(wanted, subject) * forward, forward);
    }

    // Interpolate the aim itself, so a shot can be nudged towards the framing rather than snapped.
    const glm::vec3 aimed =
        safeNormalize(glm::slerp(glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::rotation(original, forward), strength) *
                          original,
                      forward);
    const float distance = std::max(glm::length(scene_.camera.target - scene_.camera.position), 1e-3f);
    scene_.camera.target = scene_.camera.position + aimed * distance;
}

Result<void> Composition::setLightRig(const std::filesystem::path& path) {
    lightRigPath_ = path;
    if (params_ != nullptr && !lightRigParams_.all.empty()) {
        unregisterLightRigParameters(*params_, lightRigParams_);
        lightRigParams_ = {};
    }
    lightRig_.reset();
    rigLightCount_ = 0;
    dirty_ = true;
    if (path.empty()) {
        return {};
    }
    auto rig = LightRig::loadFile(registry_.resolve(path));
    if (!rig) {
        return std::unexpected(rig.error());
    }
    return installLightRig(std::move(*rig), path);
}

Result<void> Composition::installLightRig(LightRig rig, const std::filesystem::path& sourcePath) {
    if (auto ok = rig.validate(); !ok) {
        return std::unexpected(ok.error());
    }
    // Same teardown as the path overload, because installing a rig built in memory has to leave the
    // parameter set in the same state as installing one read from a file. Registering over the top
    // of the previous rig's parameters is how a scene ends up with two "lightrig/.../keyIntensity"
    // entries, one of which nothing reads.
    if (params_ != nullptr && !lightRigParams_.all.empty()) {
        unregisterLightRigParameters(*params_, lightRigParams_);
        lightRigParams_ = {};
    }
    lightRigPath_ = sourcePath;
    lightRig_ = std::move(rig);
    rigLightCount_ = 0;
    dirty_ = true;
    if (params_ != nullptr) {
        lightRigParams_ = registerLightRigParameters(*params_, *lightRig_, prefix_);
    }
    return {};
}

void Composition::setEnvironmentMap(const std::filesystem::path& path) {
    // Setting the same map twice changes nothing about the flattened scene, and `dirty_` is not a
    // request to re-read the file -- the registry caches images by path, so a second rebuild would
    // resolve to the identical texture. It is a request to rebuild everything: 256 terrain chunks,
    // 260k scatter cells, every procedural cloud.
    //
    // Which is what the load path was asking for. `attach()` rebuilds (it fits the camera to the
    // flattened bounds), and `loadComposition` then calls `reapplyEnvironment()`, which called this
    // unconditionally with the path the scene had just been loaded with -- so every scene carrying
    // an environment map built its world twice on open. Measured on
    // examples/world/terrain.scene.json: 775 ms in the first frame's engine update, 397 ms after.
    //
    // Compared as resolved paths, because the two sides genuinely differ in form: the scene file
    // stores a relative path and the engine hands back the absolute one it resolved in order to
    // load the image. Comparing the raw strings would never match and the guard would never fire.
    const bool same = environmentPath_.empty() && path.empty()
                          ? true
                          : (!environmentPath_.empty() && !path.empty() &&
                             registry_.resolve(environmentPath_) == registry_.resolve(path));
    if (same) {
        return;
    }
    environmentPath_ = path;
    // ADR-346: an environment change is an environment change. It used to set `dirty_`, and
    // `dirty_` has no granularity -- so swapping a map re-flattened 557 entities and 1,069 meshes
    // to change one texture id, 273-293 ms, twice per day/night cycle.
    environmentDirty_ = true;
}

nlohmann::json Composition::toJson() const {
    json scene = toJson(nullptr);
    fileNames_.apply(scene);
    return scene;
}

nlohmann::json Composition::nodeToJson(const std::string& name) const {
    const json scene = toJson(&name);
    for (const json& node : scene.at("nodes")) {
        if (node.value("name", std::string{}) == name) {
            return node;
        }
    }
    return {};
}

// ADR-358: what a light's parameters say, into the light a save writes and a rebuild starts from.
void Composition::bakeLight(const AuthoredLightParams& p, PunctualLight& rest) {
    if (p.enabled != nullptr) rest.enabled = p.enabled->base();
    if (p.intensity != nullptr) rest.intensity = p.intensity->base();
    if (p.color != nullptr) rest.color = p.color->base();
    if (p.angularSize != nullptr) rest.softness = p.angularSize->base();
    if (p.shadowStrength != nullptr) rest.shadowStrength = p.shadowStrength->base();
    // Only when somebody actually moved the angles.
    //
    // This guard is not an optimisation. `lightAngles` and `lightDirectionFromAngles` are a
    // lossy pair -- a direction taken to azimuth/elevation and back lands about 6e-8 away --
    // so rewriting the direction unconditionally rewrote it *differently* on every load, and
    // `authoredLightsAgainst` then saw an edit in a scene nobody had touched. Every project
    // whose scene has a directional or a spot light would have started writing a `lights` key
    // on every save, which is precisely the byte-stability the record depends on not having.
    // Measured: (-0.35320863, -0.88302159, -0.30905756) parsed, against
    // (-0.35320857, -0.88302159, -0.30905750) after one angle round trip.
    //
    // The comparison is against the seed rather than the previous frame, because the seed is
    // exactly "what the file said" -- so an untouched light keeps the file's own floats and a
    // moved one is recomputed from the angles the user set.
    const bool aimMoved = p.azimuth != nullptr && p.elevation != nullptr &&
                          (p.azimuth->base() != p.azimuth->defaultComponent(0) ||
                           p.elevation->base() != p.elevation->defaultComponent(0));
    if (aimMoved) {
        rest.direction = lightDirectionFromAngles(p.azimuth->base(), p.elevation->base());
    }
    if (p.position != nullptr) rest.position = p.position->base();
    if (p.temperature != nullptr) rest.temperature = p.temperature->base();
    if (p.tint != nullptr) rest.tint = p.tint->base();
    if (p.castsShadow != nullptr) rest.castsShadow = p.castsShadow->base();
    if (p.contactShadow != nullptr) rest.contactShadow = p.contactShadow->base();
    if (p.shadowBias != nullptr) rest.shadowBias = p.shadowBias->base();
    if (p.volumetric != nullptr) rest.volumetricStrength = p.volumetric->base();
    if (p.range != nullptr) rest.range = p.range->base();
    if (p.innerCone != nullptr) rest.innerConeAngle = glm::radians(p.innerCone->base());
    if (p.outerCone != nullptr) rest.outerConeAngle = glm::radians(p.outerCone->base());
    if (p.width != nullptr) rest.width = p.width->base();
    if (p.height != nullptr) rest.height = p.height->base();
    if (p.radius != nullptr) rest.radius = p.radius->base();
}

nlohmann::json Composition::toJson(const std::string* onlyNode) const {
    // ADR-3276: written in the middle of the piece, it is still the scene and not the moment.
    const AuthoredValues authored(*this);
    std::optional<params::RunWrites::Authored> run;
    if (runWrites_ != nullptr && params_ != nullptr) {
        run.emplace(*runWrites_, *params_);
    }
    json j;
    j["format"] = kFormatName;
    j["version"] = kFormatVersion;
    j["name"] = name_;

    json camera = json::object();
    if (cameraDistance_ != nullptr) {
        camera["distance"] = cameraDistance_->base();
    } else if (cameraDistanceSetting_) {
        camera["distance"] = *cameraDistanceSetting_;
    }
    if (cameraHeight_ != nullptr) {
        camera["height"] = cameraHeight_->base();
    } else if (cameraHeightSetting_) {
        camera["height"] = *cameraHeightSetting_;
    }
    camera["orbitSpeed"] =
        cameraOrbitSpeed_ != nullptr ? cameraOrbitSpeed_->base() : cameraOrbitSpeedSetting_;
    { // ADR-1123: written only when the orbit has a pivot, so every scene without one keeps its file byte for byte
        const float w = cameraOrbitPivotWeight_ != nullptr ? cameraOrbitPivotWeight_->base() : cameraOrbitPivotWeightSetting_;
        if (w > 0.0f) {
            const glm::vec3 pv = cameraOrbitPivot_ != nullptr ? cameraOrbitPivot_->base() : cameraOrbitPivotSetting_;
            camera["orbitPivot"] = {pv.x, pv.y, pv.z};
            camera["orbitPivotWeight"] = w;
        }
    }
    camera["fov"] = cameraFov_ != nullptr ? cameraFov_->base() : cameraFovSetting_;
    if (const float nearPlane = cameraNear_ != nullptr ? cameraNear_->base() : cameraNearSetting_; nearPlane > 0.0f) {
        camera["near"] = nearPlane; // ADR-1058
    }
    if (const float farPlane = cameraFar_ != nullptr ? cameraFar_->base() : cameraFarSetting_; farPlane > 0.0f) {
        camera["far"] = farPlane; // ADR-1280
    }
    camera["mode"] = cameraMode_ != nullptr ? cameraMode_->base() : cameraModeSetting_;
    if (!cameraSplineSetting_.empty()) {
        camera["spline"] = cameraSplineSetting_;
    }
    if (journey_) {
        camera["journey"] = journey_->toJson(); // ADR-1042
    }
    {
        const glm::vec3 cp = cameraPosition_ != nullptr ? cameraPosition_->base() : cameraPositionSetting_;
        const glm::vec3 ct = cameraTarget_ != nullptr ? cameraTarget_->base() : cameraTargetSetting_;
        camera["position"] = {cp.x, cp.y, cp.z};
        camera["target"] = {ct.x, ct.y, ct.z};
    }
    j["camera"] = std::move(camera);
    // ADR-245: the camera collection and the shot track, written only when there is more than the
    // one camera every scene has always had -- so a scene file untouched by the multi-camera system
    // is byte-identical to what it was.
    if (cameraDirection_.directing()) {
        j["cameraDirection"] = cameraDirection_.toJson();
    }

    json environment = json::object();
    if (!environmentPath_.empty()) {
        environment["map"] = environmentPath_.generic_string();
    }
    if (!lightRigPath_.empty()) {
        environment["lightRig"] = lightRigPath_.generic_string();
    } else if (lightRig_) {
        // A rig built in memory has no file to point at, so it is written out in full. Without this
        // a generated world's rig survives exactly as long as the process: an offline render saves
        // the project and reloads it in a fresh engine, and the world came back lit by the default
        // key with the art direction's key-to-ambient ratio silently gone.
        environment["lightRig"] = lightRig_->toJson();
    }
    environment["intensity"] = envIntensity_ != nullptr ? envIntensity_->base() : envIntensitySetting_;
    environment["rotation"] = envRotation_ != nullptr ? envRotation_->base() : envRotationSetting_;
    environment["skyIntensity"] = skyIntensitySetting_;
    environment["stylized"] = stylized_ != nullptr ? stylized_->base() : stylizedSetting_;
    environment["skybox"] = showSkyboxSetting_;
    // ADR-2151: read since ADR-345 and never written, so a save put the HDRI back behind the scene. Only when on.
    if (proceduralSkyBackground_ != nullptr ? proceduralSkyBackground_->base() : proceduralSkyBackgroundSetting_) {
        environment["proceduralSkyBackground"] = true;
    }
    // ADR-350: `dayNight` was READ and never written. A scene that carried a cycle and was saved
    // lost the entire block -- curves, bindings, cycle length, all of it. That is not a missing
    // UI, it is data loss, and it is the same defect as the 94 orphaned `atmos/*` parameters this
    // project has already been bitten by once.
    {
        const scene::DayNightSettings& dn = dayNight_;
        const scene::DayNightSettings def{};
        json d = json::object();
        d["enabled"] = dn.enabled;
        if (dn.paused != def.paused) d["paused"] = dn.paused;
        if (dn.manualPhase != def.manualPhase) d["dayPhase"] = dn.manualPhase;
        if (dn.cycleSeconds != def.cycleSeconds) d["cycleSeconds"] = dn.cycleSeconds;
        if (dn.phaseOffset != def.phaseOffset) d["phaseOffset"] = dn.phaseOffset;
        if (dn.sunPeakElevation != def.sunPeakElevation) d["sunPeakElevation"] = dn.sunPeakElevation;
        if (dn.sunAzimuthAtDawn != def.sunAzimuthAtDawn) d["sunAzimuthAtDawn"] = dn.sunAzimuthAtDawn;
        if (dn.sunAzimuthSweep != def.sunAzimuthSweep) d["sunAzimuthSweep"] = dn.sunAzimuthSweep;
        if (dn.sunAzimuthBias != def.sunAzimuthBias) d["sunAzimuthOffset"] = dn.sunAzimuthBias;       // ADR-1961
        if (dn.sunElevationBias != def.sunElevationBias) d["sunElevationOffset"] = dn.sunElevationBias;
        if (dn.sunIntensityScale != def.sunIntensityScale) d["sunIntensityScale"] = dn.sunIntensityScale;
        if (dn.moonIntensityScale != def.moonIntensityScale) d["moonIntensityScale"] = dn.moonIntensityScale;
        if (dn.starBrightnessScale != def.starBrightnessScale) d["starBrightnessScale"] = dn.starBrightnessScale;
        if (dn.hdriIntensityScale != def.hdriIntensityScale) d["hdriIntensityScale"] = dn.hdriIntensityScale;
        if (dn.glowInfluence != def.glowInfluence) d["glowInfluence"] = dn.glowInfluence;
        if (dn.fogHorizonBlend != def.fogHorizonBlend) d["fogHorizonBlend"] = dn.fogHorizonBlend;
        if (!dn.sunLight.empty()) d["sunLight"] = dn.sunLight;
        if (!dn.moonLight.empty()) d["moonLight"] = dn.moonLight;
        if (!dn.dayMap.empty()) d["dayMap"] = dn.dayMap;
        if (!dn.nightMap.empty()) d["nightMap"] = dn.nightMap;
        if (!dn.starNodes.empty()) d["starNodes"] = dn.starNodes;
        if (!dn.glowNodes.empty()) d["glowNodes"] = dn.glowNodes;
        const auto writeVec3Curve = [&d](const char* key,
                                         const std::vector<scene::PhaseKey<glm::vec3>>& keys) {
            json a = json::array();
            for (const auto& k : keys) {
                a.push_back({{"phase", k.phase},
                             {"value", json::array({k.value.x, k.value.y, k.value.z})}});
            }
            d[key] = std::move(a);
        };
        const auto writeFloatCurve = [&d](const char* key,
                                          const std::vector<scene::PhaseKey<float>>& keys) {
            json a = json::array();
            for (const auto& k : keys) {
                a.push_back({{"phase", k.phase}, {"value", k.value}});
            }
            d[key] = std::move(a);
        };
        if (dn.enabled) {
            writeVec3Curve("zenithColor", dn.zenithColor);
            writeVec3Curve("horizonColor", dn.horizonColor);
            writeVec3Curve("groundColor", dn.groundColor);
            writeVec3Curve("sunColor", dn.sunColor);
            writeVec3Curve("fogColor", dn.fogColor);
            writeVec3Curve("waterDeepColor", dn.waterDeepColor);
            writeFloatCurve("sunIntensity", dn.sunIntensity);
            if (!dn.sunAzimuthOffset.empty()) writeFloatCurve("sunAzimuthOffsetCurve", dn.sunAzimuthOffset);     // ADR-1961
            if (!dn.sunElevationOffset.empty()) writeFloatCurve("sunElevationOffsetCurve", dn.sunElevationOffset);
            writeFloatCurve("moonIntensity", dn.moonIntensity);
            writeFloatCurve("skyIntensity", dn.skyIntensity);
            writeFloatCurve("haze", dn.haze);
            writeFloatCurve("starBrightness", dn.starBrightness);
            writeFloatCurve("hdriIntensity", dn.hdriIntensity);
            writeFloatCurve("hdriBlend", dn.hdriBlend);
            writeFloatCurve("glowScale", dn.glowScale);
            writeFloatCurve("volumeDensity", dn.volumeDensity);
            writeFloatCurve("waterReflection", dn.waterReflection);
        }
        environment["dayNight"] = std::move(d);
    }
    environment["skyBloom"] = skyBloomSetting_;
    if (skyTintSetting_ != glm::vec3(1.0f)) { // ADR-2103: written only when set
        environment["skyTint"] = {skyTintSetting_.x, skyTintSetting_.y, skyTintSetting_.z};
    }
    // ADR-905: the parameter's base, as the volumetric block below does, so a save keeps what the
    // user set on `scene/ecologyLight` rather than the value the file was loaded with.
    if (const float ecologyLight = ecologyLight_ != nullptr ? ecologyLight_->base() : ecologyLightGain_;
        ecologyLight > 0.0f) {
        environment["ecologyLight"] = ecologyLight;
        environment["ecologyLightRange"] =
            ecologyPoolDistanceParam_ != nullptr ? ecologyPoolDistanceParam_->base() : ecologyLightRange_;
        environment["ecologyGlowCell"] = ecologyGlowCell_;
        environment["ecologyPoolReach"] =
            ecologyPoolReachParam_ != nullptr ? ecologyPoolReachParam_->base() : ecologyPoolReach_;
        environment["ecologyPoolFaintest"] =
            ecologyPoolFaintestParam_ != nullptr ? ecologyPoolFaintestParam_->base() : ecologyPoolFaintest_;
    }
    if (lightFromEnvironmentSetting_) {
        environment["lightFromEnvironment"] = true;
    }
    if (!fallbackAmbientSetting_) {
        environment["fallbackAmbient"] = false; // ADR-1882
    }
    {
        // ADR-358. Out here rather than in the volumetric block below, which is where it was
        // first written and where a test caught it: that block is guarded by the volume being ON,
        // and this scene has no volume, so the save dropped the range and the reload cast no
        // shadow again -- ADR-207/230's silent deletion, one field along. Written only when the
        // scene has an opinion, so a file that never set it is byte-identical after a round trip.
        // (`shadowCascades` is still in that block, which since ADR-2151 is written when any of its values is set.)
        if (volumeSetting_.shadowResolution > 0) { // ADR-1867: outside the volume guard (see above), only when set
            environment["shadowResolution"] = volumeSetting_.shadowResolution;
        }
        const float range = shadowRange_ != nullptr ? shadowRange_->base() : volumeSetting_.shadowRange;
        if (range > 0.0f) {
            environment["shadowRange"] = range;
        }
        if (volumeSetting_.shadowSplitLambda >= 0.0f) { // ADR-1867: written only when set
            environment["shadowSplitLambda"] = volumeSetting_.shadowSplitLambda;
        }
        if (volumeSetting_.shadowCasterReach > 0.0f) { // ADR-1858: written only when set
            environment["shadowCasterReach"] = volumeSetting_.shadowCasterReach;
        }
        if (tileDynamicsAuthored_) { // ADR-1953
            environment["tileDynamics"] = tileDynamicsToJson(volumeSetting_.tileDynamics);
        }
        if (volumeSetting_.aoRadius > 0.0f) { // Phase 5: written only when set
            environment["aoRadius"] = volumeSetting_.aoRadius;
        }
        if (volumeSetting_.horizonFill > 0.0f) { // Phase 5: written only when set
            environment["horizonFill"] = volumeSetting_.horizonFill;
        }
        if (volumeSetting_.aoFadeEnd > volumeSetting_.aoFadeStart) { // CP-A r3: written only when set
            environment["aoFadeStart"] = volumeSetting_.aoFadeStart;
            environment["aoFadeEnd"] = volumeSetting_.aoFadeEnd;
        }
        // ADR-1406: written only when the scene turned them off
        if (!volumeSetting_.ambientOcclusion) {
            environment["ambientOcclusion"] = false;
        }
        if (!volumeSetting_.contactShadows) {
            environment["contactShadows"] = false;
        }
        if (volumeSetting_.glossyReflections) { // ADR-1820
            environment["glossyReflections"] = true;
        }
        if (volumeSetting_.depthPrepass) {
            environment["depthPrepass"] = true;
        }
    }
    {
        // Procedural sky (ADR-036): written only when it differs from the defaults, so scene files
        // that never touched it stay byte-identical.
        const SkySettings def;
        SkySettings sky = skySetting_;
        const auto f = [](const params::Parameter<float>* p, float fallback) {
            return p != nullptr ? p->base() : fallback;
        };
        const auto c = [](const params::Parameter<glm::vec3>* p, const glm::vec3& fallback) {
            return p != nullptr ? p->base() : fallback;
        };
        if (skyEnabled_ != nullptr) {
            sky.enabled = skyEnabled_->base();
        }
        if (skyBackground_ != nullptr) {
            sky.showBackground = skyBackground_->base();
        }
        sky.zenithColor = c(skyZenith_, sky.zenithColor);
        sky.horizonColor = c(skyHorizon_, sky.horizonColor);
        sky.groundColor = c(skyGround_, sky.groundColor);
        sky.sunColor = c(skySunColor_, sky.sunColor);
        sky.hazeWidth = f(skyHaze_, sky.hazeWidth);
        sky.sunIntensity = f(skySunIntensity_, sky.sunIntensity);
        sky.sunAngularRadius = f(skySunSize_, sky.sunAngularRadius);
        sky.sunGlowWidth = f(skySunGlow_, sky.sunGlowWidth);
        sky.intensity = f(skyIntensity_, sky.intensity);
        json sj = json::object();
        const auto colourEq = [](const glm::vec3& a, const glm::vec3& b) { return a == b; };
        if (sky.enabled != def.enabled) sj["enabled"] = sky.enabled;
        if (sky.showBackground != def.showBackground) sj["background"] = sky.showBackground;
        if (sky.useKeyLight != def.useKeyLight) sj["useKeyLight"] = sky.useKeyLight;
        if (!colourEq(sky.zenithColor, def.zenithColor))
            sj["zenithColor"] = {sky.zenithColor.r, sky.zenithColor.g, sky.zenithColor.b};
        if (!colourEq(sky.horizonColor, def.horizonColor))
            sj["horizonColor"] = {sky.horizonColor.r, sky.horizonColor.g, sky.horizonColor.b};
        if (!colourEq(sky.groundColor, def.groundColor))
            sj["groundColor"] = {sky.groundColor.r, sky.groundColor.g, sky.groundColor.b};
        if (!colourEq(sky.sunColor, def.sunColor))
            sj["sunColor"] = {sky.sunColor.r, sky.sunColor.g, sky.sunColor.b};
        if (!colourEq(sky.sunDirection, def.sunDirection))
            sj["sunDirection"] = {sky.sunDirection.x, sky.sunDirection.y, sky.sunDirection.z};
        if (sky.hazeWidth != def.hazeWidth) sj["haze"] = sky.hazeWidth;
        if (sky.sunIntensity != def.sunIntensity) sj["sunIntensity"] = sky.sunIntensity;
        if (sky.sunAngularRadius != def.sunAngularRadius) sj["sunSize"] = sky.sunAngularRadius;
        if (sky.sunGlowWidth != def.sunGlowWidth) sj["sunGlow"] = sky.sunGlowWidth;
        if (sky.intensity != def.intensity) sj["intensity"] = sky.intensity;
        if (sky.cirrus.amount > 0.0f) sj["cirrus"] = skyCirrusToJson(sky.cirrus); // ADR-1864
        if (!sj.empty()) {
            environment["sky"] = std::move(sj);
        }
    }
    {
        const glm::vec3 fc = fogColor_ != nullptr ? fogColor_->base() : (fogColorSet_ ? fogColorSetting_ : scene_.environment.backgroundColor);
        environment["fogColor"] = {fc.r, fc.g, fc.b};
        const glm::vec3 bg = scene_.environment.backgroundColor;
        environment["background"] = {bg.r, bg.g, bg.b};
        // ADR-058: written only when moved, so a scene that never mentioned them round-trips
        // byte for byte.
        const scene::Environment envDefaults;
        const auto& v = volumeSetting_;
        const auto colourEq3 = [](const glm::vec3& a, const glm::vec3& b) { return a == b; };
        // ADR-574: the PARAMETER's base where there is one, not the authored setting. A control an
        // artist can move and cannot keep is not a control -- the same half of "reachable" ADR-573's
        // case asks about, and writing `v.fogHeightAmount` here would have lost every change made
        // through the row this ADR just added.
        const float heightAmount =
            fogHeightAmount_ != nullptr ? fogHeightAmount_->base() : v.fogHeightAmount;
        if (heightAmount != envDefaults.fogHeightAmount) {
            environment["fogHeightAmount"] = heightAmount;
        }
        // ADR-918: the parameter's base, for ADR-574's reason just above.
        const float fogSky = fogSky_ != nullptr ? fogSky_->base() : v.fogSky;
        if (fogSky != envDefaults.fogSky) {
            environment["fogSky"] = fogSky;
        }
        const float fogSkyDistance = fogSkyDistance_ != nullptr ? fogSkyDistance_->base() : v.fogSkyDistance;
        if (fogSkyDistance != envDefaults.fogSkyDistance) {
            environment["fogSkyDistance"] = fogSkyDistance;
        }
        if (v.fogSkyBeyond != envDefaults.fogSkyBeyond) { // ADR-2108
            environment["fogSkyBeyond"] = v.fogSkyBeyond;
        }
        if (!colourEq3(v.styledSkyAmbient, envDefaults.styledSkyAmbient)) {
            environment["styledSkyAmbient"] = {v.styledSkyAmbient.r, v.styledSkyAmbient.g, v.styledSkyAmbient.b};
        }
        if (!colourEq3(v.styledGroundAmbient, envDefaults.styledGroundAmbient)) {
            environment["styledGroundAmbient"] = {v.styledGroundAmbient.r, v.styledGroundAmbient.g,
                                                  v.styledGroundAmbient.b};
        }
        if (v.styledAmbientFloor != envDefaults.styledAmbientFloor) {
            environment["styledAmbientFloor"] = v.styledAmbientFloor;
        }
    }
    {
        // Volumetric atmosphere (ADR-032); written when it is on, so existing files are unchanged by a round trip --
        // and (ADR-2151) when it is off but the scene set any of its values. `fogHeight`/`fogHeightFalloff` shape the
        // surface fog (`fogHeightAmount`) with no march, `shadowCascades` is read with or without one, and a density
        // a route or the panel raises later marches with the rest. Before this a save reset them to the defaults.
        const auto volumeBlock = [&](const scene::Environment& s, bool live) {
            auto base = [live](const params::Parameter<float>* p, float fallback) {
                return live && p != nullptr ? p->base() : fallback;
            };
            json vol = json::object();
            vol["volumeDensity"] = base(volumeDensity_, s.volumeDensity);
            vol["fogHeight"] = base(fogHeight_, s.fogHeight);
            vol["fogHeightFalloff"] = base(fogHeightFalloff_, s.fogHeightFalloff);
            vol["fogUpperDensity"] = base(fogUpperDensity_, s.fogUpperDensity);
            vol["fogHeightCurve"] = base(fogHeightCurve_, s.fogHeightCurve);
            // ADR-705: written only when set, so a file that never used it round-trips unchanged.
            if (const float horizon = base(horizonDensity_, s.horizonDensity); horizon > 0.0f) {
                vol["horizonDensity"] = horizon;
            }
            vol["volumeScattering"] = base(volumeScattering_, s.volumeScattering);
            vol["volumeAbsorption"] = base(volumeAbsorption_, s.volumeAbsorption);
            vol["volumeAnisotropy"] = base(volumeAnisotropy_, s.volumeAnisotropy);
            vol["volumeLocalLights"] = base(volumeLocalLights_, s.volumeLocalLights);
            vol["volumeNoise"] = base(volumeNoise_, s.volumeNoiseAmount);
            vol["volumeNoiseScale"] = base(volumeNoiseScale_, s.volumeNoiseScale);
            vol["volumeNoiseSpeed"] = base(volumeNoiseSpeed_, s.volumeNoiseSpeed);
            vol["volumeEmission"] = base(volumeEmission_, s.volumeEmission);
            vol["volumeSteps"] = live && volumeSteps_ != nullptr ? volumeSteps_->base() : s.volumeSteps;
            vol["volumeShadowSteps"] =
                live && volumeShadowSteps_ != nullptr ? volumeShadowSteps_->base() : s.volumeShadowSteps;
            vol["volumeShadowStrength"] =
                base(volumeShadowStrength_, s.volumeShadowStrength);
            vol["volumeJitter"] = base(volumeJitter_, s.volumeJitter);
            vol["shadowCascades"] = s.shadowCascades;
            vol["volumeMaxDistance"] = base(volumeMaxDistance_, s.volumeMaxDistance);
            return vol;
        };
        const float density = volumeDensity_ != nullptr ? volumeDensity_->base() : volumeSetting_.volumeDensity;
        const json vol = volumeBlock(volumeSetting_, true);
        if (density > 0.0f || !volumeDensityFieldSetting_.empty() || !volumeColorFieldSetting_.empty() ||
            vol != volumeBlock(scene::Environment{}, false)) {
            for (const auto& [key, value] : vol.items()) {
                environment[key] = value;
            }
            if (!volumeDensityFieldSetting_.empty()) {
                environment["volumeDensityField"] = volumeDensityFieldSetting_;
            }
            if (!volumeColorFieldSetting_.empty()) {
                environment["volumeColorField"] = volumeColorFieldSetting_;
            }
        }
        // ADR-715. Outside the gate above because the surface fog reads the layer too
        // (`fogHeightAmount`), with or without the march; written only when it is not 0, so every
        // scene saved before the key existed round-trips to the same bytes.
        const float follow = fogGroundFollow_ != nullptr ? fogGroundFollow_->base() : volumeSetting_.fogGroundFollow;
        if (follow != 0.0f) {
            environment["fogGroundFollow"] = follow;
        }
        // ADR-2210: only when it differs from the default, so every scene saved before the block existed
        // round-trips to the same bytes.
        {
            scene::VolumetricLight vl = volumeSetting_.volumetricLight;
            if (volumetricEnabled_ != nullptr) vl.enabled = volumetricEnabled_->base();
            if (volumetricDistance_ != nullptr) vl.distance = volumetricDistance_->base();
            if (volumetricIntensity_ != nullptr) vl.intensity = volumetricIntensity_->base();
            if (volumetricRegionCenter_ != nullptr) vl.region.center = volumetricRegionCenter_->base();
            if (volumetricRegionSize_ != nullptr) vl.region.halfExtent = volumetricRegionSize_->base();
            if (volumetricRegionEdge_ != nullptr) vl.region.edge = volumetricRegionEdge_->base();
            if (volumetricCloudDepth_ != nullptr) vl.cloudDepth = volumetricCloudDepth_->base();
            const scene::VolumetricLight def{};
            if (vl != def) {
                json block = json::object();
                if (vl.enabled != def.enabled) block["enabled"] = vl.enabled;
                if (vl.distance != def.distance) block["distance"] = vl.distance;
                if (vl.intensity != def.intensity) block["intensity"] = vl.intensity;
                if (vl.region != def.region) { // ADR-2580
                    json region = json::object();
                    region["shape"] = vl.region.shape == scene::VolumetricRegionShape::Box
                                          ? "box"
                                          : (vl.region.shape == scene::VolumetricRegionShape::Ellipsoid ? "ellipsoid"
                                                                                                         : "none");
                    region["center"] = {vl.region.center.x, vl.region.center.y, vl.region.center.z};
                    region["halfExtent"] = {vl.region.halfExtent.x, vl.region.halfExtent.y, vl.region.halfExtent.z};
                    region["edge"] = vl.region.edge;
                    block["region"] = region;
                }
                if (vl.cloudDepth != def.cloudDepth) block["cloudDepth"] = vl.cloudDepth; // ADR-2581
                environment["volumetricLight"] = block;
            }
        }
        // ADR-717, by the same rule: only when not 0.
        const float pooling = fogPooling_ != nullptr ? fogPooling_->base() : volumeSetting_.fogPooling;
        if (pooling != 0.0f) {
            environment["fogPooling"] = pooling;
        }
        // ADR-1908, by the same rule
        const glm::vec3 spectral = fogSpectral_ != nullptr ? fogSpectral_->base() : volumeSetting_.fogSpectral;
        if (spectral != glm::vec3(0.0f)) {
            environment["fogSpectral"] = {spectral.x, spectral.y, spectral.z};
        }
        // ADR-1910, by the same rule: the column is written only when it absorbs
        const glm::vec3 down = waterDownwelling_ != nullptr ? waterDownwelling_->base() : volumeSetting_.waterDownwelling;
        if (down != glm::vec3(0.0f)) {
            environment["waterDownwelling"] = {down.x, down.y, down.z};
            environment["waterSurface"] = waterSurface_ != nullptr ? waterSurface_->base() : volumeSetting_.waterSurface;
        }
    }
    // ADR-1151: written only when authored, with the parameters' base values, so a scene without bands
    // saves exactly the file it had.
    if (volumeSetting_.bands.enabled) {
        scene::ReflectionBands saved = volumeSetting_.bands;
        const auto base = [](const params::Parameter<float>* p, float& out) {
            if (p != nullptr) {
                out = p->base();
            }
        };
        base(bandParams_.phase, saved.phase);
        base(bandParams_.rotation, saved.rotation);
        base(bandParams_.gain, saved.gain);
        base(bandParams_.softboxIntensity, saved.softbox.intensity);
        base(bandParams_.softboxAzimuth, saved.softbox.azimuth);
        base(bandParams_.softboxElevation, saved.softbox.elevation);
        for (std::size_t k = 0; k < bandParams_.strips.size() && k < saved.strips.size(); ++k) {
            base(bandParams_.strips[k].intensity, saved.strips[k].intensity);
            base(bandParams_.strips[k].offset, saved.strips[k].offset);
            base(bandParams_.strips[k].width, saved.strips[k].width);
            base(bandParams_.strips[k].warmth, saved.strips[k].warmth);
        }
        environment["bands"] = scene::reflectionBandsToJson(saved);
    }
    j["environment"] = std::move(environment);
    // ADR-278: the lights the scene authored, written back so a save cannot silently delete them --
    // which is ADR-207/230's world-effects bug, and the reason `environment["lightRig"]` twenty
    // lines up writes an in-memory rig out in full. Emitted only when there are any, so a scene that
    // authors none is byte-identical to one written before this key was read.
    if (!authoredLights_.empty()) {
        json lights = json::array();
        for (std::size_t i = 0; i < authoredLights_.size(); ++i) {
            AuthoredLight a = authoredLights_[i];
            if (i < authoredLightParams_.size()) { // the parameters', not the last frame's (ADR-3276)
                const AuthoredLightParams& p = authoredLightParams_[i];
                if (p.azimuth != nullptr && p.elevation != nullptr && i < authoredLightsRest_.size()) {
                    // A light turned and turned back has the file's own direction again.
                    float azimuth = 0.0f;
                    float elevation = 0.0f;
                    lightAngles(authoredLightsRest_[i].light.direction, azimuth, elevation);
                    if (azimuth == p.azimuth->defaultComponent(0) && elevation == p.elevation->defaultComponent(0)) {
                        a.light.direction = authoredLightsRest_[i].light.direction;
                    }
                }
                bakeLight(p, a.light);
            }
            lights.push_back(authoredLightToJson(a));
        }
        j["lights"] = std::move(lights);
    }
    // ADR-059: written back as it was read. The live values are parameters and belong to the
    // project; what the scene owns is the look it was authored with.
    if (!postJson_.is_null() && !postJson_.empty()) {
        j["post"] = postJson_;
    }
    // ADR-193. Emitted only when it is not the default, so an untouched scene is byte-identical to
    // one written before this key existed.
    if (navCellSize_ != 4.0f) {
        j["navCellSize"] = navCellSize_;
    }
    if (navBodyRadius_ > 0.0f) {
        j["navBodyRadius"] = navBodyRadius_;
    }
    if (navWadeDepth_ != 0.0f) {
        j["navWadeDepth"] = navWadeDepth_;
    }
    // ADR-360. This used to be `if (windSetting_.enabled)`, which made the writer unreachable from
    // the same place the reader was: `enabled` had no control, so it could only ever be true if the
    // file already said so, and a scene that did not say so could never start saying it. A save now
    // records whatever the parameters currently say, and emits nothing at all while the wind is
    // still at its defaults -- so a scene written before this key existed is byte-identical.
    {
        wind::WindParams w = windSetting_;
        auto base = [](const params::Parameter<float>* p, float fallback) {
            return p != nullptr ? p->base() : fallback;
        };
        w.enabled = windEnabled_ != nullptr ? windEnabled_->base() : windSetting_.enabled;
        w.speed = base(windSpeed_, windSetting_.speed);
        w.direction = base(windDirection_, windSetting_.direction);
        w.gustAmount = base(windGustAmount_, windSetting_.gustAmount);
        w.gustScale = base(windGustScale_, windSetting_.gustScale);
        w.gustSpeed = base(windGustSpeed_, windSetting_.gustSpeed);
        w.gustSharpness = base(windGustSharpness_, windSetting_.gustSharpness);
        w.turbulence = base(windTurbulence_, windSetting_.turbulence);
        w.turbulenceScale = base(windTurbulenceScale_, windSetting_.turbulenceScale);
        w.turbulenceSpeed = base(windTurbulenceSpeed_, windSetting_.turbulenceSpeed);
        w.regionScale = base(windRegionScale_, windSetting_.regionScale);
        w.regionAmount = base(windRegionAmount_, windSetting_.regionAmount);
        w.regionDrift = base(windRegionDrift_, windSetting_.regionDrift);
        w.flutterScale = base(windFlutterScale_, windSetting_.flutterScale);
        if (wind::windToJson(w) != wind::windToJson(wind::WindParams{})) {
            j["wind"] = wind::windToJson(w);
        }
    }

    json nodes = json::array();
    for (const auto& nodePtr : nodes_) {
        const CompositionNode& node = *nodePtr;
        if (onlyNode != nullptr && node.name != *onlyNode) {
            continue;
        }
        // Graph-installed nodes are re-emitted by the graph on load; only hand-made nodes are written.
        if (std::find(graphNodes_.begin(), graphNodes_.end(), node.name) != graphNodes_.end()) {
            continue;
        }
        json n;
        n["name"] = node.name;
        n["kind"] = nodeKindName(node.kind);
        if (!node.asset.empty()) {
            n["asset"] = node.asset.generic_string();
        }
        if (!node.parent.empty()) {
            n["parent"] = node.parent;
        }
        // The parameter's base value when there is one, the authored transform when there is not.
        // Rotation always did this; position and scale did not, so a node moved or resized through
        // its parameter -- which is the only way the editor can move it, and what a preset writes --
        // came back where it started the moment the scene was saved and reloaded. Three fields that
        // disagreed about where a node's transform lives is exactly the class of bug where an edit
        // silently does nothing (ADR-092).
        n["position"] = vecToJson(node.positionParam != nullptr ? node.positionParam->base()
                                                                : node.transform.position);
        n["rotation"] = vecToJson(node.rotationParam != nullptr ? node.rotationParam->base()
                                                                : eulerDegrees(node.transform.rotation));
        n["scale"] = vecToJson(node.scaleParam != nullptr ? node.scaleParam->base()
                                                          : node.transform.scale);
        if (node.tint) { // ADR-1044
            const glm::vec3 t = node.tintParam != nullptr ? node.tintParam->base() : *node.tint;
            n["tint"] = {t.x, t.y, t.z};
        }
        if (!node.bob.empty()) n["bob"] = node.bob; // ADR-2112
        if (node.journeyAnchor) { // ADR-1042
            n["journey"] = {{"distance", node.journeyDistanceParam != nullptr ? node.journeyDistanceParam->base()
                                                                             : *node.journeyAnchor}};
        }
        
        n["visible"] = node.visibleParam != nullptr ? node.visibleParam->base() : node.visible;
        if (!node.castsShadow) {
            n["castsShadow"] = false; // ADR-1547: written only when off
        }
        if (!node.program.empty()) {
            n["program"] = node.program; // ADR-1572: written only when set
        }
        if (!node.waterMaterialsJson.is_null()) {
            n["waterMaterials"] = node.waterMaterialsJson; // ADR-2020: as authored, written only when authored
        }
        if (node.kind == NodeKind::Gltf && !node.morph.empty()) {
            json morph = json::object();
            for (std::size_t k = 0; k < node.morph.size(); ++k) {
                const bool live = k < node.morphParams.size() && node.morphParams[k] != nullptr;
                morph[node.morph[k].first] = live ? node.morphParams[k]->base() : node.morph[k].second;
            }
            n["morph"] = std::move(morph);
        }
        if (!node.materialTextures.empty()) {
            n["materialTextures"] = materialTexturesToJson(node.materialTextures); // written only when set
        }
        // Only when locked: an additive key that no existing scene carries, so a file written by
        // this build and read by an older one loses a working preference and nothing else, and a
        // file that was never locked round-trips byte for byte.
        if (node.locked) {
            n["locked"] = true;
        }
        if (node.importance) { // ADR-1097: additive, written only when authored
            n["importance"] = importanceName(*node.importance);
        }
        if (node.temporalSlot != 0) { // ADR-1934: additive, written only when authored
            n["temporalSlot"] = node.temporalSlot;
        }
        if (!node.tags.empty()) { // ADR-833: additive, written only when authored
            n["tags"] = node.tags;
        }
        n["emissiveBoost"] = node.emissiveParam != nullptr ? node.emissiveParam->base() : node.emissiveBoost;
        n["roughnessScale"] = node.roughnessParam != nullptr ? node.roughnessParam->base() : node.roughnessScale;
        if (const float opacity = node.opacityParam != nullptr ? node.opacityParam->base() : node.opacityScale;
            opacity != 1.0f) { // ADR-2040: additive, written only when the node is faded
            n["opacity"] = opacity;
        }
        // ADR-360. Written only when the node declares a wind body, so nothing else grows a key,
        // and written from the parameters' BASE so a session's edits survive the save -- the
        // failure this whole ADR is about was a reader whose writer could not be reached.
        // ADR-370: only when asked for, like everything else additive here.
        if (!node.canopySource.empty()) {
            n["canopySource"] = node.canopySource;
            n["canopyFrom"] = node.canopyFrom;
        }
        // ADR-380.
        if (node.vortexAttractor) {
            n["vortexAttractor"] = true;
            n["vortexReach"] = node.vortexReach;
        }
        // ADR-376: the tree's emissive life, written only when declared.
        if (node.energyAuthored) {
            auto eb = [](const params::Parameter<float>* p, float fallback) {
                return p != nullptr ? p->base() : fallback;
            };
            auto ec = [](const params::Parameter<glm::vec3>* p, const glm::vec3& fallback) {
                const glm::vec3 v = p != nullptr ? p->base() : fallback;
                return json::array({v.x, v.y, v.z});
            };
            json e;
            e["intensity"] = eb(node.energyIntensityParam, node.energy.intensity);
            e["pulseSpeed"] = eb(node.energyPulseSpeedParam, node.energy.pulseSpeed);
            e["pulseWidth"] = eb(node.energyPulseWidthParam, node.energy.pulseWidth);
            e["propagation"] = eb(node.energyPropagationParam, node.energy.propagation);
            e["root"] = eb(node.energyRootParam, node.energy.root);
            e["trunk"] = eb(node.energyTrunkParam, node.energy.trunk);
            e["branch"] = eb(node.energyBranchParam, node.energy.branch);
            e["canopy"] = eb(node.energyCanopyParam, node.energy.canopy);
            e["noise"] = eb(node.energyNoiseParam, node.energy.noiseAmount);
            e["noiseScale"] = node.energy.noiseScale;
            e["noiseSpeed"] = node.energy.noiseSpeed;
            e["bloom"] = eb(node.energyBloomParam, node.energy.bloom);
            e["shimmer"] = eb(node.shimmerParam, node.energy.shimmer);
            e["shimmerSpeed"] = eb(node.shimmerSpeedParam, node.energy.shimmerSpeed);
            e["shimmerScale"] = eb(node.shimmerScaleParam, node.energy.shimmerScale);
            e["shimmerVariation"] = node.energy.shimmerVariation;
            e["colorNear"] = ec(node.energyColorNearParam, node.energy.colorNear);
            e["colorFar"] = ec(node.energyColorFarParam, node.energy.colorFar);
            n["energy"] = std::move(e);
        }
        if (node.windAuthored) {
            auto base = [](const params::Parameter<float>* p, float fallback) {
                return p != nullptr ? p->base() : fallback;
            };
            json w;
            w["strength"] = base(node.windStrengthParam, node.wind.strength);
            w["trunk"] = base(node.windTrunkParam, node.wind.trunk);
            w["branch"] = base(node.windBranchParam, node.wind.branch);
            w["foliage"] = base(node.windFoliageParam, node.wind.foliage);
            w["flutter"] = base(node.windFlutterParam, node.wind.flutter);
            w["lag"] = base(node.windLagParam, node.wind.lag);
            n["wind"] = std::move(w);
        }
        if (node.motionAuthored) {
            wind::VegetationMotion m = node.motion;
            const std::span<const ScatterSwayControl> controls = scatterSwayControls();
            for (std::size_t c = 0; c < controls.size(); ++c) {
                if (node.swayParams[c] != nullptr) {
                    m.*controls[c].member = node.swayParams[c]->base();
                }
            }
            json mj = wind::motionToJson(m);
            mj.erase("simulate"); // a model is not a chain of simulated stems
            n["motion"] = std::move(mj);
        }
        if (node.limbsAuthored) {
            n["limbs"] = json{{"strength", node.limbStrengthParam != nullptr ? node.limbStrengthParam->base() : node.limbs.strength},
                              {"maxBend", node.limbMaxBendParam != nullptr ? node.limbMaxBendParam->base() : node.limbs.maxBend}};
        }
        if (node.lod.enabled) { // ADR-351; written only when asked for, so nothing else grows a key
            json lod;
            lod["enabled"] = true;
            lod["thinning"] = node.lod.thinning;
            lod["hysteresis"] = node.lod.hysteresis;
            if (node.lod.maxScreenError >= 0.0f) {
                lod["maxScreenError"] = node.lod.maxScreenError;
            }
            if (!node.lod.ratios.empty()) {
                lod["ratios"] = node.lod.ratios;
            }
            n["lod"] = std::move(lod);
        }
        if (node.kind == NodeKind::Gltf && node.animation.authored()) { // ADR-086
            // ADR-3276: the clip the file asked for, not the one a cue, a crowd or a behaviour is playing.
            const CompositionNode::AuthoredClip clip = node.animationAuthored.value_or(
                CompositionNode::AuthoredClip{node.animation.state, node.animation.blend, node.animation.speed});
            json anim = json::object();
            if (!clip.state.empty()) {
                anim["state"] = clip.state;
            }
            if (clip.blend >= 0.0f) {
                anim["blend"] = clip.blend;
            }
            if (clip.speed != 1.0f) {
                anim["speed"] = clip.speed;
            }
            if (node.animation.phase != 0.0f) {
                anim["phase"] = node.animation.phase; // ADR-2116
            }
            if (!node.animation.crowd.empty()) { // ADR-2117
                anim["crowd"] = node.animation.crowd;
                if (node.animation.crowdWeight != 1.0f) {
                    anim["crowdWeight"] = node.animation.crowdWeight;
                }
            }
            if (node.animation.updateHz != 0.0f) {
                anim["updateHz"] = node.animation.updateHz;
            }
            if (node.animation.nearDistance != 15.0f) {
                anim["nearDistance"] = node.animation.nearDistance;
            }
            if (node.animation.farHz != 20.0f) {
                anim["farHz"] = node.animation.farHz;
            }
            if (node.animation.cullDistance != 120.0f) {
                anim["cullDistance"] = node.animation.cullDistance;
            }
            if (!node.animation.layers.empty()) { // ADR-300
                json layers = json::array();
                for (const PoseLayer& layer : node.animation.layers) {
                    json l = json::object();
                    l["name"] = layer.name;
                    l["kind"] = poseLayerKindName(layer.kind);
                    if (layer.drive != PoseLayerDrive::Manual) {
                        l["drive"] = poseLayerDriveName(layer.drive);
                    }
                    // **`weight` is authored state for a Manual layer and per-frame state for every
                    // other drive, and only the first kind may be saved.** The parser already draws
                    // exactly this line -- `layer.weight = drive == Manual ? *weight : 0.0f` -- and
                    // this side did not, so a manual layer's authored weight was read and never
                    // written back. Loading and saving `glowmere-valley-2-multicam` turned fifteen
                    // layers off: both stride warpers and the secondary-motion layer on all five
                    // aliens, silently, in a file that still loaded cleanly (ADR-618).
                    //
                    // Written **here, before the Foot/Reach early-out below**, deliberately. There
                    // are two `push_back` sites in this loop and a key added to one of them is a
                    // key the other drops -- which is the same defect one level down, and the
                    // reason this comment is at the top of the function rather than beside a
                    // `l["weight"]` in each branch.
                    if (layer.drive == PoseLayerDrive::Manual && layer.weight != 0.0f) {
                        l["weight"] = layer.weight;
                    }
                    // ADR-359: a foot layer is a different set of keys, not the same set with some
                    // of them empty. Written through the shared path it came out with `"joints":
                    // []` and `"clip": ""`, and the file it produced would not load -- a save that
                    // breaks the scene it saved is worse than one that refuses.
                    if (layer.kind == PoseLayerKind::Lean) {
                        l["degreesPerAccel"] = layer.leanDegreesPerAccel;
                        l["degreesPerTurn"] = layer.leanDegreesPerTurn;
                        l["maxDegrees"] = layer.leanMaxDegrees;
                    }
                    if (layer.kind == PoseLayerKind::Secondary) {
                        l["degrees"] = layer.secondaryDegrees;
                        l["period"] = layer.secondaryPeriod;
                        l["phase"] = layer.secondaryPhase;
                        l["spread"] = layer.secondarySpread;
                        l["stillness"] = layer.secondaryStillness;
                        l["axis"] = json::array({layer.secondaryAxis.x, layer.secondaryAxis.y,
                                                 layer.secondaryAxis.z});
                    }
                    if (layer.kind == PoseLayerKind::Stride) {
                        l["joint"] = layer.strideJoint;
                        if (!layer.strideOrigin.empty()) {
                            l["origin"] = layer.strideOrigin;
                        }
                        l["strideMin"] = layer.strideMin;
                        l["strideMax"] = layer.strideMax;
                        l["strideLift"] = layer.strideLift;
                    }
                    if (layer.kind == PoseLayerKind::Foot ||
                        layer.kind == PoseLayerKind::Reach) {
                        l["chain"] = json::array({layer.chainRoot, layer.chainMid, layer.chainTip});
                        if (glm::dot(layer.poleDirection, layer.poleDirection) > 0.0f) {
                            l["poleDirection"] = vecToJson(layer.poleDirection);
                        }
                        if (layer.footAlign != 1.0f) {
                            l["footAlign"] = layer.footAlign;
                        }
                        if (layer.groundOffset != 0.0f) {
                            l["groundOffset"] = layer.groundOffset;
                        }
                        if (layer.extension != 1.0f) {
                            l["extension"] = layer.extension;
                        }
                        if (layer.footLock != 0.0f) {
                            l["footLock"] = layer.footLock;
                        }
                        if (layer.footLockMode == FootLockMode::Stance) {
                            l["footLockMode"] = "stance";
                        }
                        if (layer.keepSwing != 0.0f) {
                            l["keepSwing"] = layer.keepSwing;
                        }
                        if (!layer.toeJoint.empty()) {
                            l["toe"] = layer.toeJoint;
                        }
                        if (glm::dot(layer.soleUp, layer.soleUp) > 0.0f) {
                            l["soleUp"] = vecToJson(layer.soleUp);
                        }
                        layers.push_back(std::move(l));
                        continue;
                    }
                    l["joints"] = layer.mask.joints;
                    if (!layer.mask.weights.empty()) {
                        l["weights"] = layer.mask.weights;
                    }
                    if (layer.mask.descendants) {
                        l["descendants"] = true;
                    }
                    if (!layer.pivot.empty()) {
                        l["pivot"] = layer.pivot;
                    }
                    if (layer.forward != glm::vec3(0.0f, 0.0f, 1.0f)) {
                        l["forward"] = vecToJson(layer.forward);
                    }
                    if (layer.kind == PoseLayerKind::Aim) {
                        l["maxYaw"] = layer.maxYawDegrees;
                        l["maxPitch"] = layer.maxPitchDegrees;
                    } else {
                        l["clip"] = layer.clip;
                        if (layer.clipRate != 1.0f) {
                            l["clipRate"] = layer.clipRate;
                        }
                    }
                    layers.push_back(std::move(l));
                }
                anim["layers"] = std::move(layers);
            }
            if (!node.animation.contacts.empty()) { // ADR-546
                anim["contacts"] = node.animation.contacts;
            }
            if (node.animation.contactMode == ContactMode::Sweep) { // ADR-987
                anim["contactMode"] = "sweep";
            }
            if (node.animation.matchPhase) { // ADR-547
                anim["matchPhase"] = true;
            }
            if (node.animation.inertialize != 0.0f) {
                anim["inertialize"] = node.animation.inertialize;
            }
            if (node.animation.bodyCompensation.enabled) { // ADR-544
                const BodyCompensationSpec& bc = node.animation.bodyCompensation;
                const BodyCompensationLimits defaults;
                json bcJson;
                bcJson["enabled"] = true;
                if (!bc.joint.empty()) {
                    bcJson["joint"] = bc.joint;
                }
                if (bc.limits.maxDown != defaults.maxDown) {
                    bcJson["maxDown"] = bc.limits.maxDown;
                }
                if (bc.limits.maxUp != defaults.maxUp) {
                    bcJson["maxUp"] = bc.limits.maxUp;
                }
                if (bc.limits.maxLateral != defaults.maxLateral) {
                    bcJson["maxLateral"] = bc.limits.maxLateral;
                }
                if (bc.limits.compliance != defaults.compliance) {
                    bcJson["compliance"] = vecToJson(bc.limits.compliance);
                }
                if (bc.limits.iterations != defaults.iterations) {
                    bcJson["iterations"] = bc.limits.iterations;
                }
                anim["bodyCompensation"] = std::move(bcJson);
            }
            if (!node.animation.rootMotion.empty()) { // ADR-337
                json rm = json::array();
                for (const RootMotionSpec& spec : node.animation.rootMotion) {
                    // The short form round-trips as the short form. A save that rewrote every
                    // `"Landing"` as `{"clip": "Landing", "axes": "xyz"}` would make a scene file
                    // a diff nobody wrote every time it was opened (ADR-271).
                    const bool plain = spec.joint.empty() && spec.axes.x && spec.axes.y && spec.axes.z;
                    if (plain) {
                        rm.push_back(spec.clip);
                        continue;
                    }
                    json e = json::object();
                    e["clip"] = spec.clip;
                    if (!spec.joint.empty()) {
                        e["joint"] = spec.joint;
                    }
                    e["axes"] = rootMotionAxesName(spec.axes);
                    rm.push_back(std::move(e));
                }
                anim["rootMotion"] = std::move(rm);
            }
            if (!anim.empty()) {
                n["animation"] = std::move(anim);
            }
        }
        if (node.kind == NodeKind::Particles) {
            n["particles"] = particlesToJson(node.particles);
        }
        if (node.kind == NodeKind::Procedural) {
            n["procedural"] = node.procedural.toJson();
            // A model nobody gave a material draws in its own. Writing the engine's default for it would read back as
            // somebody's choice, and repaint every part.
            if (!node.proceduralMaterialAuthored && node.procedural.source.kind == PrimitiveKind::Mesh &&
                n["procedural"]["material"] == ProceduralGeometry{}.toJson()["material"]) {
                n["procedural"].erase("material");
            }
            if (node.floats.has_value()) {
                n["float"] = node.floats->toJson();
            }
        }
        if (node.kind == NodeKind::City) {
            // The description, never the placements (ADR-100). A city is re-planned and re-placed
            // from these numbers on every rebuild, exactly as a terrain's scatter is.
            const world::CitySettings& cs = node.city;
            n["city"] = json{{"moduleSize", cs.moduleSize},
                             {"tileUnits", cs.tileUnits},
                             {"blocksX", cs.blocksX},
                             {"blocksZ", cs.blocksZ},
                             {"blockCells", cs.blockCells},
                             {"roadCells", cs.roadCells},
                             {"seed", cs.seed},
                             {"plazaFraction", cs.plazaFraction},
                             {"crossingFraction", cs.crossingFraction},
                             {"plotFill", cs.plotFill},
                             {"propsPerCell", cs.propsPerCell},
                             {"propSpread", cs.propSpread},
                             {"streetPropChance", cs.streetPropChance},
                             {"cornerMix", cs.cornerMix},
                             {"overlayChance", cs.overlayChance},
                             {"overlayRun", cs.overlayRun},
                             {"buildDepth", cs.buildDepth},
                             {"footwayMetres", cs.footwayMetres}};
            if (!node.cityLibrary.empty()) {
                n["cityLibrary"] = node.cityLibrary.generic_string();
            }
        }
        if (node.kind == NodeKind::Field) {
            n["field"] = node.field.toJson();
        }
        if (node.kind == NodeKind::Spline) {
            n["spline"] = node.spline.toJson();
        }
        if (node.kind == NodeKind::Sdf) {
            n["sdf"] = node.sdf.toJson();
        }
        if (node.kind == NodeKind::Terrain) {
            n["world"] = world::worldMapToJson(node.worldMap);
            if (!node.ecology.empty()) {
                n["scatter"] = world::ecologyToJson(node.ecology);
            }
            if (!node.ecology.clearances.empty()) {
                n["clearings"] = world::clearancesToJson(node.ecology.clearances);
            }
            const world::TerrainSettings& ts = node.terrain;
            n["terrain"] = json{{"chunkSize", ts.chunkSize},   {"resolution", ts.resolution},
                                {"lodLevels", ts.lodLevels},   {"lodDistance", ts.lodDistance},
                                {"viewDistance", ts.viewDistance}, {"shadowDistance", ts.shadowDistance},
                                {"skirtDepth", ts.skirtDepth},
                                {"groundMottle", ts.groundMottle},
                                {"groundGlow", ts.groundGlow},
                                {"groundGlowScale", ts.groundGlowScale},
                                {"groundGlowCoverage", ts.groundGlowCoverage},
                                {"groundGlowColor", vecToJson(ts.groundGlowColor)},
                                {"flow", world::waterFlowToJson(node.waterFlow)},
                                {"water",
                                 json{{"enabled", ts.water.enabled},
                                      {"shallow", ts.water.shallow},
                                      {"roughness", ts.water.roughness},
                                      {"shallowColor", vecToJson(ts.water.shallowColor)},
                                      {"deepColor", vecToJson(ts.water.deepColor)},
                                      {"emissiveColor", vecToJson(ts.water.emissiveColor)},
                                      {"emissiveIntensity", ts.water.emissiveIntensity},
                                      {"clarity", ts.water.clarity},
                                      {"maxOpacity", ts.water.maxOpacity},
                                      {"edgeFade", ts.water.edgeFade},
                                      {"fresnel", ts.water.fresnel},
                                      {"reflection", ts.water.reflection},
                                      {"reflectionTint", vecToJson(ts.water.reflectionTint)},
                                      {"specular", ts.water.specular},
                                      {"ripple", ts.water.ripple},
                                      {"rippleScale", ts.water.rippleScale},
                                      {"rippleSpeed", ts.water.rippleSpeed},
                                      {"chop", ts.water.chop},
                                      {"foam", ts.water.foam},
                                      {"foamWidth", ts.water.foamWidth},
                                      {"foamColor", vecToJson(ts.water.foamColor)},
                                      {"refraction", ts.water.refraction},
                                      {"glow", ts.water.glow},
                                      {"glowColor", vecToJson(ts.water.glowColor)},
                                      {"glowScale", ts.water.glowScale},
                                      {"glowCoverage", ts.water.glowCoverage},
                                      {"glowDepth", ts.water.glowDepth},
                                      {"sparkle", ts.water.sparkle},
                                      {"sparkleColor", vecToJson(ts.water.sparkleColor)},
                                      {"swell", ts.water.swell},
                                      {"cascade", ts.water.cascade},
                                      {"tears", ts.water.tears},
                                      {"tearShear", ts.water.tearShear},
                                      {"tearCoverage", ts.water.tearCoverage},
                                      {"tearCell", ts.water.tearCell},
                                      {"tearSpacing", ts.water.tearSpacing},
                                      {"tearStretch", ts.water.tearStretch},
                                      {"tearDirection", ts.water.tearFollowsWind ? json("wind")
                                                                                 : json(ts.water.tearAngle)},
                                      {"tearDrift", ts.water.tearDrift},
                                      {"tearWind", ts.water.tearWind},
                                      {"ssr", ts.water.ssr},
                                      {"ssrDistance", ts.water.ssrDistance},
                                      {"ssrSteps", ts.water.ssrSteps},
                                      {"ssrGain", ts.water.ssrGain},
                                      {"transmission", ts.water.transmission},
                                      {"absorption", vecToJson(ts.water.absorption)},
                                      {"undulation", ts.water.undulation},
                                      {"undulationScale", ts.water.undulationScale},
                                      {"roughnessVariation", ts.water.roughnessVariation},
                                      {"streak", ts.water.streak},
                                      {"reflectionRays", ts.water.reflectionRays},
                                      {"tintPatches", ts.water.tintPatches},
                                      {"reflectionTint2", vecToJson(ts.water.reflectionTint2)},
                                      {"tintPatchScale", ts.water.tintPatchScale},
                                      {"glints", ts.water.glints}}}};
            {
                // ADR-1643: the flow streaks, written only when one of them is authored, so every scene saved
                // before them saves the file it had.
                const world::WaterSettings d{};
                const world::WaterSettings& w = ts.water;
                if (w.flowStreaks != d.flowStreaks || w.streakDensity != d.streakDensity ||
                    w.streakLength != d.streakLength || w.streakLines != d.streakLines ||
                    w.streakSpeed != d.streakSpeed || w.streakHighlight != d.streakHighlight ||
                    w.streakColorScale != d.streakColorScale || w.streakColor1 != d.streakColor1 ||
                    w.streakColor2 != d.streakColor2 || w.streakColor3 != d.streakColor3) {
                    json& wj = n["terrain"]["water"];
                    wj["flowStreaks"] = w.flowStreaks;
                    wj["streakDensity"] = w.streakDensity;
                    wj["streakLength"] = w.streakLength;
                    wj["streakLines"] = w.streakLines;
                    wj["streakSpeed"] = w.streakSpeed;
                    wj["streakHighlight"] = w.streakHighlight;
                    wj["streakColorScale"] = w.streakColorScale;
                    wj["streakColor1"] = vecToJson(w.streakColor1);
                    wj["streakColor2"] = vecToJson(w.streakColor2);
                    wj["streakColor3"] = vecToJson(w.streakColor3);
                }
                // ADR-1650: the sky mirror, written only when authored (every scene before it saves the file it had).
                if (w.skyMirror != d.skyMirror) {
                    n["terrain"]["water"]["skyMirror"] = w.skyMirror;
                }
                // ADR-2021: the same, for the three that shape the frame's reflection.
                if (w.ssrTint != d.ssrTint) {
                    n["terrain"]["water"]["ssrTint"] = vecToJson(w.ssrTint);
                }
                if (w.ssrBlur != d.ssrBlur) {
                    n["terrain"]["water"]["ssrBlur"] = w.ssrBlur;
                }
                if (w.ssrEdgeFade != d.ssrEdgeFade) {
                    n["terrain"]["water"]["ssrEdgeFade"] = w.ssrEdgeFade;
                }
                if (w.reflectBlended) { // ADR-2022: written only when on
                    n["terrain"]["water"]["reflectBlended"] = true;
                }
                // ADR-3183: the whitewater, written only when authored. (`flow` is a glTF sheet's; a terrain's
                // speed is its courses'.)
                if (w.whitewater != d.whitewater) {
                    n["terrain"]["water"]["whitewater"] = w.whitewater;
                }
                if (w.wakeLength != d.wakeLength) {
                    n["terrain"]["water"]["wakeLength"] = w.wakeLength;
                }
                if (w.splash != d.splash) {
                    n["terrain"]["water"]["splash"] = w.splash; // ADR-3199
                }
            }
        }
        // ADR-2151: an orb draws its authored `material` too (the reader says which kinds use it), and the block was
        // written for terrains only, so a save turned RendererQA's coloured and transparent orbs back into the default.
        // Any other kind's block is warned about and unused, and kept all the same: unused is not ours to delete.
        if (node.kind == NodeKind::Terrain || node.materialAuthored) {
            const Material& m = node.terrainMaterial;
            json mat{{"baseColor", vecToJson(m.baseColor)},
                     {"opacity", m.opacity},
                     {"emissiveColor", vecToJson(m.emissiveColor)},
                     {"emissiveIntensity", m.emissiveIntensity},
                     {"roughness", m.roughness},
                     {"metallic", m.metallic}};
            if (!m.program.empty()) {
                mat["program"] = m.program;
            }
            writeMaterialOptics(m, mat); // ADR-1143: thinFilm, anisotropy (only when authored)
            if (m.alphaMode != AlphaMode::Opaque) { // ADR-2151: read, never written; only when not the default
                mat["alphaMode"] = m.alphaMode == AlphaMode::Blend ? "blend" : "mask";
            }
            n["material"] = std::move(mat);
        }
        for (const auto& [key, value] : node.keptKeys.items()) { // ADR-2151: the node's `_` notes
            if (!n.contains(key)) n[key] = value;
        }
        nodes.push_back(std::move(n));
    }
    for (const json& skipped : skippedNodes_) { // ADR-2151: the nodes the load could not draw, as they were written
        nodes.push_back(skipped);
    }
    j["nodes"] = std::move(nodes);
    {
        const json composition = compositionData_.toJson();
        if (!composition.empty()) {
            j["composition"] = composition;
        }
    }
    // ADR-074: a top-level block, a sibling of `composition` rather than a member of it, because a
    // hero is a thing in the world and a focal point is an instruction to the camera. Written only
    // when there are heroes, so every scene that never declared one keeps the file it had.
    if (!heroes_.empty()) {
        json heroes = json::array();
        for (const world::HeroPoint& hero : authoredHeroes()) {
            heroes.push_back(hero.toJson());
        }
        j["heroes"] = std::move(heroes);
    }
    // ADR-702. Written only when there are effects, so every scene that never declared one writes
    // back exactly the file it had. Stored grouped by owner in stack order, so the file lists every
    // stack top to bottom -- the order a person sees in the panel.
    if (!effects_.empty()) {
        json effects = json::array();
        for (const world::EffectInstance& effect : effects_) {
            effects.push_back(effect.toJson());
        }
        j["effects"] = std::move(effects);
    }
    if (!profileLibraryPath_.empty()) {
        j["entityProfiles"] = profileLibraryPath_;
    }
    if (!entityDescs_.empty()) {
        j["entities"] = entity::entitiesToJson(entityDescs_);
    }
    // Phase D §26. Written when authored and never otherwise (the diff-noise rule, ADR-225).
    if (!eventProfiles_.empty()) {
        json events = json::array();
        for (const entity::EntityWorld::EventProfile& e : eventProfiles_) {
            json ej{{"name", e.name}, {"radius", e.radius}, {"magnitude", e.magnitude}};
            if (!e.signal.empty()) {
                ej["signal"] = e.signal;
                ej["threshold"] = e.threshold;
                ej["minInterval"] = e.minInterval;
            }
            if (!e.at.empty()) {
                ej["at"] = e.at;
            }
            events.push_back(std::move(ej));
        }
        j["worldEvents"] = std::move(events);
    }
    if (!fieldDescs_.empty()) {
        j["fields"] = entity::fieldsToJson(fieldDescs_);
    }
    // ADR-209. Written only when there is one, so every scene that never declared a director keeps
    // the file it had, byte for byte.
    if (!stagingDesc_.empty() || !stagingDesc_.actors.empty()) {
        j["staging"] = stage::stagingToJson(stagingDesc_);
    }
    if (graph_) {
        j["graph"] = graph_->toJson();
    }
    if (nlohmann::json block = crowd::crowdToJson(crowdDesc_); !block.empty()) { // ADR-2225; settings chosen before anybody walks too
        j["crowd"] = std::move(block);
    }
    if (!contactRules_.empty()) {
        j["contacts"] = contact::rulesToJson(contactRules_); // ADR-3238
    }
    if (astral_.enabled) {
        j["astral"] = astralToJson(astral_); // ADR-1221
    }
    if (!grids_.empty()) {
        json gridsJson = json::array();
        for (const spatial::GridField& g : grids_) {
            gridsJson.push_back(g.toJson()); // settings only, never the cell values
        }
        j["grids"] = std::move(gridsJson);
    }
    if (!ecosystem_.layers.empty()) {
        j["ecosystem"] = ecosystem_.toJson(); // ADR-1200
    }
    if (!clouds_.lobes.empty()) {
        j["clouds"] = clouds_.toJson(); // ADR-1289
    }
    if (!meshWire_.targets.empty()) {
        j["meshWire"] = meshWireToJson(meshWire_); // ADR-1862
    }
    if (!corruption_.targets.empty()) {
        j["corruption"] = corruptionToJson(corruption_); // ADR-1873
    }
    if (lunar_.enabled) {
        j["lunarWorld"] = lunarWorldToJson(lunar_); // ADR-1882
    }
    {
        // ADR-1879; ADR-1895: leg 0 as "portal", the later legs as "portals" (whichever leg is active now)
        // ADR-2151: `setPortal`/`addPortalLeg` lift the exit onto a generated ground (its height is authored above that
        // ground), so the file gets the height above the ground back. Writing the lifted height made every save raise
        // the exit by the ground again (strange-attractor-flythrough: -7.4 -> -22.8 on the second save).
        const auto portalJson = [](const PortalBlock& b, const Composition* world) {
            nlohmann::json flight = nlohmann::json::array();
            for (const glm::vec4& w : b.flight) flight.push_back({w.x, w.y, w.z, w.w});
            float exitY = b.exit.y;
            if (world != nullptr && world->lunarWorld().world) exitY -= world->lunarWorld().world->sample(b.exit.x, b.exit.z);
            nlohmann::json pj = {{"world", b.world}, {"exit", {b.exit.x, exitY, b.exit.z}}, {"exitYaw", b.exitYaw}, {"flight", flight}};
            if (b.join.z > 0.0f) pj["join"] = {b.join.x, b.join.y, b.join.z};
            if (b.lookAhead != 1.2f) pj["lookAhead"] = b.lookAhead; // ADR-1909: written only when set
            if (b.lookDown != 0.1f) pj["lookDown"] = b.lookDown;
            if (b.climbLook != 0.25f) pj["climbLook"] = b.climbLook;
            if (!b.aims.empty()) {
                nlohmann::json aims = nlohmann::json::array();
                for (const auto& a : b.aims) aims.push_back({a[0], a[1], a[2], a[3], a[4]});
                pj["aims"] = aims;
            }
            if (glm::length(b.exitAxis) > 1e-6f) {
                pj["exitAxis"] = {b.exitAxis.x, b.exitAxis.y, b.exitAxis.z};
                pj["entryUp"] = {b.entryUp.x, b.entryUp.y, b.entryUp.z};
                pj["exitUp"] = {b.exitUp.x, b.exitUp.y, b.exitUp.z};
            }
            if (b.hasEntry) {
                pj["entry"] = {b.entry.x, b.entry.y, b.entry.z};
                pj["entryAxis"] = {b.entryAxis.x, b.entryAxis.y, b.entryAxis.z};
            }
            return pj;
        };
        const auto blockOf = [&](int k) -> const PortalBlock& {
            return k == activeLeg_ ? portal_ : legs_[static_cast<std::size_t>(k)].portal;
        };
        const auto ownedWorldOf = [&](int k) -> const Composition* { // the world the exit was lifted onto (not the root)
            return k == activeLeg_ ? portalWorld_.get() : legs_[static_cast<std::size_t>(k)].world.get();
        };
        if (!legs_.empty() && !blockOf(0).world.empty()) j["portal"] = portalJson(blockOf(0), ownedWorldOf(0));
        if (legs_.size() > 1) {
            nlohmann::json more = nlohmann::json::array();
            for (int k = 1; k < static_cast<int>(legs_.size()); ++k) more.push_back(portalJson(blockOf(k), ownedWorldOf(k)));
            j["portals"] = more;
        }
    }
    if (attractorWorld_.enabled) {
        j["attractorWorld"] = attractorWorldToJson(attractorWorld_); // ADR-1850
    }
    if (!flight_.route.empty()) {
        j["flight"] = flightToJson(flight_); // ADR-1956
    }
    if (!materialPrograms_.empty()) {
        json programs = json::array();
        for (const MaterialProgram& mp : materialPrograms_) {
            if (std::find(graphMaterials_.begin(), graphMaterials_.end(), mp.name) != graphMaterials_.end()) {
                continue;
            }
            programs.push_back(mp.toJson());
        }
        j["materialPrograms"] = std::move(programs);
    }
    if (!looks_.empty()) { // ADR-1886; written back since ADR-2151, in the form `fromJsonImpl` reads
        json looks = json::array();
        for (const Look& look : looks_) {
            json params = json::object();
            for (std::size_t i = 0; i < look.values.size(); ++i) {
                const auto& [path, v] = look.values[i];
                const Look::Form form = i < look.forms.size() ? look.forms[i]
                                        : v.size() == 1      ? Look::Form::Number
                                                             : Look::Form::List;
                if (form == Look::Form::Bool && v.size() == 1) {
                    params[path] = v[0] != 0.0f;
                } else if (form == Look::Form::Number && v.size() == 1) {
                    params[path] = v[0];
                } else {
                    params[path] = v;
                }
            }
            looks.push_back(json{{"name", look.name}, {"from", look.fromCrossing}, {"params", std::move(params)}});
        }
        j["looks"] = std::move(looks);
    }
    // ADR-2151: what the document carried that this build does not read, last, and never over a key written above.
    for (const auto& [key, value] : keptKeys_.items()) {
        if (!j.contains(key)) {
            j[key] = value;
        }
    }
    return j;
}

namespace {
// A water object -- `terrain.water`, or one entry of a gltf node's `waterMaterials` (ADR-2020) -- read over `w`'s
// current values. One reader for both, so the two accept the same keys, types, ranges and defaults by construction
// rather than by two lists kept in step by hand. `where` opens every message ("node 'valley'"), which keeps the
// terrain's messages the words they always were.
Result<void> readWaterSettings(const json& wj, const std::string& where, WaterSettings& w) {
    struct WaterFloat { const char* key; float* target; };
    if (wj.contains("enabled")) {
        if (!wj.at("enabled").is_boolean()) {
            return fail("{}: water 'enabled' must be a boolean", where);
        }
        w.enabled = wj.at("enabled").get<bool>();
    }
    if (wj.contains("reflectBlended")) { // ADR-2022
        if (!wj.at("reflectBlended").is_boolean()) {
            return fail("{}: water 'reflectBlended' must be a boolean", where);
        }
        w.reflectBlended = wj.at("reflectBlended").get<bool>();
    }
    for (const WaterFloat& f :
         {WaterFloat{"shallow", &w.shallow}, WaterFloat{"roughness", &w.roughness},
          WaterFloat{"emissiveIntensity", &w.emissiveIntensity},
          WaterFloat{"clarity", &w.clarity}, WaterFloat{"maxOpacity", &w.maxOpacity},
          WaterFloat{"edgeFade", &w.edgeFade}, WaterFloat{"fresnel", &w.fresnel},
          WaterFloat{"reflection", &w.reflection},
          WaterFloat{"specular", &w.specular}, WaterFloat{"ripple", &w.ripple},
          WaterFloat{"rippleScale", &w.rippleScale},
          WaterFloat{"rippleSpeed", &w.rippleSpeed}, WaterFloat{"chop", &w.chop},
          WaterFloat{"foam", &w.foam}, WaterFloat{"foamWidth", &w.foamWidth},
          WaterFloat{"refraction", &w.refraction}, WaterFloat{"glow", &w.glow},
          WaterFloat{"glowScale", &w.glowScale},
          WaterFloat{"glowCoverage", &w.glowCoverage},
          WaterFloat{"glowDepth", &w.glowDepth},
          WaterFloat{"sparkle", &w.sparkle}, WaterFloat{"swell", &w.swell},
          WaterFloat{"cascade", &w.cascade},
          // ADR-3182, ADR-3183: a sheet's current and the foam it makes
          WaterFloat{"flow", &w.flow}, WaterFloat{"whitewater", &w.whitewater},
          WaterFloat{"wakeLength", &w.wakeLength}, WaterFloat{"splash", &w.splash},
          WaterFloat{"tears", &w.tears}, WaterFloat{"tearShear", &w.tearShear},
          WaterFloat{"tearCoverage", &w.tearCoverage},
          WaterFloat{"tearCell", &w.tearCell},
          WaterFloat{"tearSpacing", &w.tearSpacing},
          WaterFloat{"tearStretch", &w.tearStretch},
          WaterFloat{"tearDrift", &w.tearDrift}, WaterFloat{"tearWind", &w.tearWind},
          // ADR-1286: the cinematic path
          WaterFloat{"ssr", &w.ssr}, WaterFloat{"ssrDistance", &w.ssrDistance},
          WaterFloat{"ssrSteps", &w.ssrSteps}, WaterFloat{"ssrGain", &w.ssrGain},
          WaterFloat{"transmission", &w.transmission},
          WaterFloat{"undulation", &w.undulation},
          WaterFloat{"undulationScale", &w.undulationScale},
          WaterFloat{"roughnessVariation", &w.roughnessVariation},
          WaterFloat{"streak", &w.streak}, WaterFloat{"reflectionRays", &w.reflectionRays},
          WaterFloat{"tintPatches", &w.tintPatches},
          WaterFloat{"tintPatchScale", &w.tintPatchScale}, WaterFloat{"glints", &w.glints},
          // ADR-1643: the flow streaks
          WaterFloat{"flowStreaks", &w.flowStreaks},
          WaterFloat{"streakDensity", &w.streakDensity},
          WaterFloat{"streakLength", &w.streakLength},
          WaterFloat{"streakLines", &w.streakLines},
          WaterFloat{"streakSpeed", &w.streakSpeed},
          WaterFloat{"streakHighlight", &w.streakHighlight},
          WaterFloat{"streakColorScale", &w.streakColorScale},
          // ADR-1650: the sky mirror
          WaterFloat{"skyMirror", &w.skyMirror},
          // ADR-2021: the frame's reflection, shaped
          WaterFloat{"ssrBlur", &w.ssrBlur}, WaterFloat{"ssrEdgeFade", &w.ssrEdgeFade}}) {
        auto v = readFloat(wj, f.key, *f.target);
        if (!v) {
            return fail("{}: water: {}", where, v.error().message);
        }
        *f.target = *v;
    }
    // ADR-916: "wind" (the seams run along the scene wind) or an angle in radians
    // about +Y, the wind's own convention (0 = +X, pi/2 = +Z).
    if (wj.contains("tearDirection")) {
        const json& d = wj.at("tearDirection");
        if (d.is_string() && d.get<std::string>() == "wind") {
            w.tearFollowsWind = true;
        } else if (d.is_number()) {
            w.tearFollowsWind = false;
            w.tearAngle = d.get<float>();
        } else {
            return fail("{}: water 'tearDirection' must be \"wind\" or an angle in radians", where);
        }
    }
    for (const auto& [key, target] : {std::pair{"shallowColor", &w.shallowColor},
                                      std::pair{"deepColor", &w.deepColor},
                                      std::pair{"emissiveColor", &w.emissiveColor},
                                      std::pair{"reflectionTint", &w.reflectionTint},
                                      std::pair{"foamColor", &w.foamColor},
                                      std::pair{"glowColor", &w.glowColor},
                                      std::pair{"sparkleColor", &w.sparkleColor},
                                      std::pair{"absorption", &w.absorption},
                                      std::pair{"reflectionTint2", &w.reflectionTint2},
                                      std::pair{"streakColor1", &w.streakColor1},
                                      std::pair{"streakColor2", &w.streakColor2},
                                      std::pair{"streakColor3", &w.streakColor3},
                                      std::pair{"ssrTint", &w.ssrTint}}) { // ADR-2021
        auto v = readVec<3>(wj, key, *target);
        if (!v) {
            return fail("{}: water: {}", where, v.error().message);
        }
        *target = *v;
    }
    if (auto vr = w.validate(); !vr) {
        return fail("{}: {}", where, vr.error().message);
    }
    return {};
}
} // namespace

Result<std::unique_ptr<Composition>> Composition::fromJson(const nlohmann::json& j,
                                                           assets::AssetRegistry& registry, int depth) {
    return fromJsonImpl(j, registry, depth, {}, {});
}

Result<std::unique_ptr<Composition>> Composition::fromJsonImpl(const nlohmann::json& j,
                                                               assets::AssetRegistry& registry, int depth,
                                                               std::vector<std::filesystem::path> ancestors,
                                                               std::filesystem::path sourcePath) {
    if (!j.is_object()) {
        return fail("scene file: root is not an object");
    }
    auto format = readString(j, "format", "");
    if (!format) {
        return std::unexpected(format.error());
    }
    if (*format != kFormatName) {
        return fail("not an avgen scene file (format '{}')", *format);
    }
    if (!j.contains("version") || !j.at("version").is_number_integer()) {
        return fail("scene file: missing 'version'");
    }
    if (const int version = j.at("version").get<int>(); version != kFormatVersion) {
        return fail("unsupported scene file version {} (expected {})", version, kFormatVersion);
    }
    if (depth > kMaxNestingDepth) {
        return fail("scene nests deeper than {} levels", kMaxNestingDepth);
    }
    auto name =
        readString(j, "name", sourcePath.empty() ? std::string("composition") : sourcePath.stem().string());
    if (!name) {
        return std::unexpected(name.error());
    }

    auto comp = std::make_unique<Composition>(registry, *name);
    comp->depth_ = depth;
    comp->ancestors_ = std::move(ancestors);
    comp->sourcePath_ = std::move(sourcePath);
    // `sourcePath` is moved-from above: everything below uses the composition's copy.
    const std::filesystem::path& scenePath = comp->sourcePath_;

    // ADR-278. Before this, a top-level key the parser did not read was walked past in silence --
    // which is how `"lights"` sat in two lab fixtures for weeks while both scenes were lit by
    // `defaultKeyLight()` at a different angle, colour and intensity than their own files stated.
    // A warning rather than a refusal; `core/json_keys.hpp` gives the reasons and the `_` exemption.
    const std::string where =
        scenePath.empty() ? ("scene '" + comp->name_ + "'") : ("scene file '" + scenePath.string() + "'");
    json_keys::warnUnknownKeys(j, kSceneKeys, where);
    // ADR-2151: and kept. A warning says this build does not understand a key; it is not permission to delete it, and
    // every save, assistant rollback snapshot and document edit goes through `toJson`. `_` keys are the comment
    // convention, so they are kept as well as exempt.
    for (const auto& [key, value] : j.items()) {
        if (key.starts_with('_') || std::find(std::begin(kSceneKeys), std::end(kSceneKeys), key) == std::end(kSceneKeys)) {
            comp->keptKeys_[key] = value;
        }
    }
    if (j.contains("environment") && j.at("environment").is_object()) {
        json_keys::warnUnknownKeys(j.at("environment"), kEnvironmentKeys, where + ": environment");
        const json& envJson = j.at("environment");
        if (envJson.contains("sky") && envJson.at("sky").is_object()) {
            json_keys::warnUnknownKeys(envJson.at("sky"), kSkyKeys, where + ": environment.sky");
        }
    }

    if (j.contains("camera")) {
        const json& c = j.at("camera");
        if (!c.is_object()) {
            return fail("'camera' must be an object");
        }
        if (c.contains("distance")) {
            auto v = readFloat(c, "distance", 0.0f);
            if (!v) {
                return std::unexpected(v.error());
            }
            if (*v > 0.0f) { // 0 (or negative) means "fit to the bounds"
                comp->cameraDistanceSetting_ = *v;
            }
        }
        if (c.contains("height")) {
            auto v = readFloat(c, "height", 0.0f);
            if (!v) {
                return std::unexpected(v.error());
            }
            comp->cameraHeightSetting_ = *v;
        }
        auto orbit = readFloat(c, "orbitSpeed", comp->cameraOrbitSpeedSetting_);
        if (!orbit) {
            return std::unexpected(orbit.error());
        }
        comp->cameraOrbitSpeedSetting_ = *orbit;
        if (c.contains("orbitPivotWeight")) { // ADR-1123
            auto w = readFloat(c, "orbitPivotWeight", 0.0f);
            if (!w) {
                return std::unexpected(w.error());
            }
            comp->cameraOrbitPivotWeightSetting_ = std::clamp(*w, 0.0f, 1.0f);
        }
        if (c.contains("orbitPivot") && c["orbitPivot"].is_array() && c["orbitPivot"].size() == 3 &&
            c["orbitPivot"][0].is_number()) {
            comp->cameraOrbitPivotSetting_ = glm::vec3(c["orbitPivot"][0].get<float>(), c["orbitPivot"][1].get<float>(),
                                                       c["orbitPivot"][2].get<float>());
        }
        if (c.contains("mode") && c["mode"].is_number_integer()) {
            comp->cameraModeSetting_ = std::clamp(c["mode"].get<int>(), 0, 3);
        }
        if (c.contains("journey")) { // ADR-1042
            auto journey = Journey::fromJson(c["journey"]);
            if (!journey) {
                return std::unexpected(journey.error());
            }
            comp->journey_ = std::move(*journey);
        }
        if (c.contains("spline") && c["spline"].is_string()) {
            comp->cameraSplineSetting_ = c["spline"].get<std::string>();
        }
        auto readVec = [&](const char* key, glm::vec3& out) {
            if (c.contains(key) && c[key].is_array() && c[key].size() == 3 && c[key][0].is_number()) {
                out = glm::vec3(c[key][0].get<float>(), c[key][1].get<float>(), c[key][2].get<float>());
            }
        };
        readVec("position", comp->cameraPositionSetting_);
        readVec("target", comp->cameraTargetSetting_);
        auto fov = readFloat(c, "fov", comp->cameraFovSetting_);
        if (!fov) {
            return std::unexpected(fov.error());
        }
        comp->cameraFovSetting_ = *fov;
        auto nearPlane = readFloat(c, "near", 0.0f); // ADR-1058
        if (!nearPlane) {
            return std::unexpected(nearPlane.error());
        }
        comp->cameraNearSetting_ = std::max(0.0f, *nearPlane);
        auto farPlane = readFloat(c, "far", 0.0f); // ADR-1280
        if (!farPlane) {
            return std::unexpected(farPlane.error());
        }
        comp->cameraFarSetting_ = std::max(0.0f, *farPlane);
    }
    if (j.contains("cameraDirection")) {
        auto direction = CameraDirection::fromJson(j.at("cameraDirection"));
        if (!direction) {
            return std::unexpected(direction.error());
        }
        comp->cameraDirection_ = std::move(*direction);
    }
    comp->cameraDirection_.ensureMainCamera();
    // A rig is a scene-level idea, so it is accepted at the top level as well as inside
    // `environment`; the environment block wins when both name one.
    if (j.contains("lightRig")) {
        if (j.at("lightRig").is_object()) {
            auto inline_ = LightRig::fromJson(j.at("lightRig"));
            if (!inline_) {
                log::warn("composition '{}': light rig: {}", comp->name_, inline_.error().message);
            } else if (auto r = comp->installLightRig(std::move(*inline_)); !r) {
                log::warn("composition '{}': light rig: {}", comp->name_, r.error().message);
            }
        } else {
            auto topRig = readString(j, "lightRig", "");
            if (!topRig) {
                return std::unexpected(topRig.error());
            }
            if (!topRig->empty()) {
                if (auto r = comp->setLightRig(*topRig); !r) {
                    log::warn("composition '{}': light rig: {}", comp->name_, r.error().message);
                }
            }
        }
    }
    // ADR-278: the lights the scene file authors. A malformed one fails the whole file rather than
    // being dropped, for the reason a malformed hero does and with more force: a light that quietly
    // did not load looks exactly like a light nobody wrote, which is the state this key was in.
    if (j.contains("lights")) {
        const json& lightsJson = j.at("lights");
        if (!lightsJson.is_array()) {
            return fail("scene file '{}': 'lights' must be an array", scenePath.string());
        }
        std::vector<AuthoredLight> lights;
        lights.reserve(lightsJson.size());
        for (std::size_t i = 0; i < lightsJson.size(); ++i) {
            auto light = authoredLightFromJson(lightsJson[i], where);
            if (!light) {
                return fail("scene file '{}': lights[{}]: {}", scenePath.string(), i,
                            light.error().message);
            }
            lights.push_back(std::move(*light));
        }
        if (auto ok = comp->setAuthoredLights(std::move(lights)); !ok) {
            return fail("scene file '{}': {}", scenePath.string(), ok.error().message);
        }
    }
    // ADR-055: the wind is a top-level block, a sibling of `environment` rather than a member of
    // it, because it is the weather rather than the sky: it moves geometry, and a later tier will
    // move cloth and particles with the same numbers.
    // ADR-193: how coarse the navigation graph is, in metres. 0 disables pathfinding and leaves the
    // straight-line steering, which is correct and cannot route. Validated here rather than clamped
    // silently: a scene asking for a 0.1 m grid over a kilometre of world is asking for a hundred
    // million cells, and finding that out as a warning beats finding it as a stall.
    // ADR-199: the widest body the graph has to serve. 0 keeps the navigator's own person-sized
    // default, which is what every scene written before this gets.
    if (j.contains("navBodyRadius")) {
        if (!j.at("navBodyRadius").is_number()) {
            return fail("'navBodyRadius' must be a number of metres");
        }
        const auto metres = j.at("navBodyRadius").get<float>();
        if (metres < 0.0f || metres > 40.0f) {
            return fail("'navBodyRadius' {} is out of range; use 0 for the default or 0..40 metres",
                        metres);
        }
        comp->setNavBodyRadius(metres);
    }
    if (j.contains("navCellSize")) {
        if (!j.at("navCellSize").is_number()) {
            return fail("'navCellSize' must be a number of metres (0 disables pathfinding)");
        }
        const auto metres = j.at("navCellSize").get<float>();
        if (metres < 0.0f || metres > 64.0f) {
            return fail("'navCellSize' {} is out of range; use 0 to disable or 0.5..64 metres", metres);
        }
        comp->setNavCellSize(metres);
    }
    // How deep a walker wades. 0 keeps water binary, which is what it has always been. Validated
    // rather than clamped for the same reason as the cell size: a scene asking for a four-metre
    // wade band is asking for its characters to walk along the bed of the river, and a number
    // silently pulled back to something sensible is a scene that does not do what it says.
    if (j.contains("navWadeDepth")) {
        if (!j.at("navWadeDepth").is_number()) {
            return fail("'navWadeDepth' must be a number of metres (0 stops walkers at the water)");
        }
        const auto metres = j.at("navWadeDepth").get<float>();
        if (metres < 0.0f || metres > 8.0f) {
            return fail("'navWadeDepth' {} is out of range; use 0 to stop at the water or 0..8 metres",
                        metres);
        }
        comp->setNavWadeDepth(metres);
    }
    if (j.contains("wind")) {
        if (!j.at("wind").is_object()) {
            return fail("'wind' must be an object");
        }
        comp->windSetting_ = wind::windFromJson(j.at("wind"));
    }
    // ADR-059: kept verbatim; the Engine turns it into parameter base values when the scene loads.
    if (j.contains("post")) {
        comp->postJson_ = j.at("post");
    }
    // ADR-387 §19: a scene saved before the vortex became an authored effect carries it under
    // `environment.vortex`. It is read into this and converted into an effect instance after the
    // `effects` array is read, because the conversion has to know what ids are taken.
    std::optional<world::Vortex> legacyVortex;
    if (j.contains("environment")) {
        const json& e = j.at("environment");
        if (!e.is_object()) {
            return fail("'environment' must be an object");
        }
        auto map = readString(e, "map", "");
        if (!map) {
            return std::unexpected(map.error());
        }
        comp->environmentPath_ = *map;
        // ADR-343: the day/night cycle. Absent or `enabled: false` leaves the environment exactly
        // as it was, so every existing scene is untouched by this.
        if (e.contains("dayNight") && e.at("dayNight").is_object()) {
            const json& d = e.at("dayNight");
            DayNightSettings& dn = comp->dayNight_;
            const auto rf = [&d](const char* key, float& out) {
                if (d.contains(key) && d.at(key).is_number()) {
                    out = d.at(key).get<float>();
                }
            };
            const auto rb = [&d](const char* key, bool& out) {
                if (d.contains(key) && d.at(key).is_boolean()) {
                    out = d.at(key).get<bool>();
                }
            };
            const auto rs = [&d](const char* key, std::string& out) {
                if (d.contains(key) && d.at(key).is_string()) {
                    out = d.at(key).get<std::string>();
                }
            };
            const auto rl = [&d](const char* key, std::vector<std::string>& out) {
                if (d.contains(key) && d.at(key).is_array()) {
                    out.clear();
                    for (const json& item : d.at(key)) {
                        if (item.is_string()) {
                            out.push_back(item.get<std::string>());
                        }
                    }
                }
            };
            rb("enabled", dn.enabled);
            rb("paused", dn.paused);
            rf("cycleSeconds", dn.cycleSeconds);
            rf("phaseOffset", dn.phaseOffset);
            rf("dayPhase", dn.manualPhase);
            rf("sunPeakElevation", dn.sunPeakElevation);
            rf("sunAzimuthAtDawn", dn.sunAzimuthAtDawn);
            rf("sunAzimuthSweep", dn.sunAzimuthSweep);
            rf("sunAzimuthOffset", dn.sunAzimuthBias);     // ADR-1961
            rf("sunElevationOffset", dn.sunElevationBias);
            rf("sunIntensityScale", dn.sunIntensityScale);
            rf("moonIntensityScale", dn.moonIntensityScale);
            rf("starBrightnessScale", dn.starBrightnessScale);
            rf("hdriIntensityScale", dn.hdriIntensityScale);
            rf("glowInfluence", dn.glowInfluence);
            rs("sunLight", dn.sunLight);
            rs("moonLight", dn.moonLight);
            rs("dayMap", dn.dayMap);
            rs("nightMap", dn.nightMap);
            rl("starNodes", dn.starNodes);
            rl("glowNodes", dn.glowNodes);
            // ADR-350: read the curves back. The writer emits them, so without this a save and a
            // reload would silently restore the defaults and an author's edited colour stop would
            // vanish -- the same defect as the missing writer, one layer along.
            const auto readFloatCurve = [&d](const char* key, std::vector<PhaseKey<float>>& out) {
                if (!d.contains(key) || !d.at(key).is_array()) {
                    return;
                }
                std::vector<PhaseKey<float>> keys;
                for (const json& k : d.at(key)) {
                    if (k.is_object() && k.contains("phase") && k.contains("value") &&
                        k.at("phase").is_number() && k.at("value").is_number()) {
                        keys.push_back({k.at("phase").get<float>(), k.at("value").get<float>()});
                    }
                }
                if (!keys.empty()) {
                    out = std::move(keys);
                }
            };
            const auto readVec3Curve = [&d](const char* key, std::vector<PhaseKey<glm::vec3>>& out) {
                if (!d.contains(key) || !d.at(key).is_array()) {
                    return;
                }
                std::vector<PhaseKey<glm::vec3>> keys;
                for (const json& k : d.at(key)) {
                    if (k.is_object() && k.contains("phase") && k.at("phase").is_number() &&
                        k.contains("value") && k.at("value").is_array() && k.at("value").size() == 3) {
                        const json& v = k.at("value");
                        keys.push_back({k.at("phase").get<float>(),
                                        glm::vec3(v[0].get<float>(), v[1].get<float>(), v[2].get<float>())});
                    }
                }
                if (!keys.empty()) {
                    out = std::move(keys);
                }
            };
            readVec3Curve("zenithColor", dn.zenithColor);
            readVec3Curve("horizonColor", dn.horizonColor);
            readVec3Curve("groundColor", dn.groundColor);
            readVec3Curve("sunColor", dn.sunColor);
            readVec3Curve("fogColor", dn.fogColor);
            readVec3Curve("waterDeepColor", dn.waterDeepColor);
            readFloatCurve("sunIntensity", dn.sunIntensity);
            readFloatCurve("sunAzimuthOffsetCurve", dn.sunAzimuthOffset);     // ADR-1961
            readFloatCurve("sunElevationOffsetCurve", dn.sunElevationOffset);
            readFloatCurve("moonIntensity", dn.moonIntensity);
            readFloatCurve("skyIntensity", dn.skyIntensity);
            readFloatCurve("haze", dn.haze);
            readFloatCurve("starBrightness", dn.starBrightness);
            readFloatCurve("hdriIntensity", dn.hdriIntensity);
            readFloatCurve("hdriBlend", dn.hdriBlend);
            readFloatCurve("glowScale", dn.glowScale);
            readFloatCurve("volumeDensity", dn.volumeDensity);
            readFloatCurve("waterReflection", dn.waterReflection);
            // Curves the scene did not override get the Tree of Life defaults, so `enabled: true`
            // on its own is a complete cycle rather than a black world. `fill` only writes into an
            // empty list, so anything read above survives this.
            dn.applyDefaults();
        }
        // Either a path to a rig file or the rig itself. Generated worlds write the latter, because
        // their rig comes from an art-direction profile rather than from a file somebody authored.
        if (e.contains("lightRig") && e.at("lightRig").is_object()) {
            auto inline_ = LightRig::fromJson(e.at("lightRig"));
            if (!inline_) {
                log::warn("composition '{}': light rig: {}", comp->name_, inline_.error().message);
            } else if (auto r = comp->installLightRig(std::move(*inline_)); !r) {
                log::warn("composition '{}': light rig: {}", comp->name_, r.error().message);
            }
        } else {
            auto lightRig = readString(e, "lightRig", "");
            if (!lightRig) {
                return std::unexpected(lightRig.error());
            }
            if (!lightRig->empty()) {
                // A missing or malformed rig is a warning: the world still loads, lit by its
                // default key.
                if (auto r = comp->setLightRig(*lightRig); !r) {
                    log::warn("composition '{}': light rig: {}", comp->name_, r.error().message);
                }
            }
        }
        auto intensity = readFloat(e, "intensity", comp->envIntensitySetting_);
        if (!intensity) {
            return std::unexpected(intensity.error());
        }
        comp->envIntensitySetting_ = *intensity;
        if (e.contains("stylized")) {
            if (!e["stylized"].is_boolean()) {
                return fail("'stylized' must be a boolean");
            }
            comp->stylizedSetting_ = e["stylized"].get<bool>();
        }
        // ADR-049. `rotation` had a parameter but no scene-file key, so until now an HDRI could
        // only be aimed by hand at runtime; `skyIntensity` and `skyBloom` belong to the visible
        // sky alone, and `intensity` above stays the lighting control.
        for (const std::pair<const char*, float*> key :
             {std::pair<const char*, float*>{"rotation", &comp->envRotationSetting_},
              std::pair<const char*, float*>{"skyIntensity", &comp->skyIntensitySetting_},
              std::pair<const char*, float*>{"skyBloom", &comp->skyBloomSetting_},
              // ADR-053. Off unless a scene asks for it: turning a glowing ecology into hundreds
              // of lights changes what every other scene costs, so it is opt-in.
              std::pair<const char*, float*>{"ecologyLight", &comp->ecologyLightGain_},
              std::pair<const char*, float*>{"ecologyLightRange", &comp->ecologyLightRange_},
              std::pair<const char*, float*>{"ecologyGlowCell", &comp->ecologyGlowCell_},
              // ADR-945: the pool each glowing patch lights, and the faintest glow that casts one.
              std::pair<const char*, float*>{"ecologyPoolReach", &comp->ecologyPoolReach_},
              std::pair<const char*, float*>{"ecologyPoolFaintest", &comp->ecologyPoolFaintest_}}) {
            auto value = readFloat(e, key.first, *key.second);
            if (!value) {
                return std::unexpected(value.error());
            }
            *key.second = *value;
        }
        if (e.contains("skyTint")) { // ADR-2103
            const json& t = e["skyTint"];
            if (!t.is_array() || t.size() != 3 || !t[0].is_number() || !t[1].is_number() || !t[2].is_number()) {
                return fail("'skyTint' must be [r, g, b]");
            }
            comp->skyTintSetting_ = glm::vec3(t[0].get<float>(), t[1].get<float>(), t[2].get<float>());
        }
        // `showSkybox` is the other Environment field that had no scene-file key: a scene could
        // light itself from a map but not choose whether to stand it behind the world.
        if (e.contains("skybox")) {
            if (!e["skybox"].is_boolean()) {
                return fail("'skybox' must be a boolean");
            }
            comp->showSkyboxSetting_ = e["skybox"].get<bool>();
        }
        // ADR-345: light from the map, stand under the procedural sky. Off unless asked for.
        if (e.contains("proceduralSkyBackground")) {
            if (!e["proceduralSkyBackground"].is_boolean()) {
                return fail("'proceduralSkyBackground' must be a boolean");
            }
            comp->proceduralSkyBackgroundSetting_ = e["proceduralSkyBackground"].get<bool>();
        }
        if (e.contains("lightFromEnvironment")) {
            if (!e["lightFromEnvironment"].is_boolean()) {
                return fail("'lightFromEnvironment' must be a boolean");
            }
            comp->lightFromEnvironmentSetting_ = e["lightFromEnvironment"].get<bool>();
        }
        if (e.contains("fallbackAmbient")) { // ADR-1882
            if (!e["fallbackAmbient"].is_boolean()) {
                return fail("'fallbackAmbient' must be a boolean");
            }
            comp->fallbackAmbientSetting_ = e["fallbackAmbient"].get<bool>();
        }
        auto readColour = [&](const char* key, glm::vec3& out) -> bool {
            if (e.contains(key) && e[key].is_array() && e[key].size() == 3 && e[key][0].is_number()) {
                out = glm::vec3(e[key][0].get<float>(), e[key][1].get<float>(), e[key][2].get<float>());
                return true;
            }
            return false;
        };
        comp->fogColorSet_ = readColour("fogColor", comp->fogColorSetting_);
        // ADR-058: the surface fog's share of the mist layer, and the styled hemisphere. All four
        // default to what the shader used to hard-code, so an existing scene is unchanged.
        {
            auto value = readFloat(e, "fogHeightAmount", comp->volumeSetting_.fogHeightAmount);
            if (!value) {
                return std::unexpected(value.error());
            }
            comp->volumeSetting_.fogHeightAmount = *value;
        }
        {
            // ADR-918. Absent means 0, the constant fog colour every scene had before.
            auto value = readFloat(e, "fogSky", comp->volumeSetting_.fogSky);
            if (!value) {
                return std::unexpected(value.error());
            }
            comp->volumeSetting_.fogSky = std::clamp(*value, 0.0f, 1.0f);
        }
        {
            // Absent means 0: automatic, where the fog is thick.
            auto value = readFloat(e, "fogSkyDistance", comp->volumeSetting_.fogSkyDistance);
            if (!value) {
                return std::unexpected(value.error());
            }
            comp->volumeSetting_.fogSkyDistance = std::max(*value, 0.0f);
        }
        {
            // ADR-2108: absent means 0, off
            auto value = readFloat(e, "fogSkyBeyond", comp->volumeSetting_.fogSkyBeyond);
            if (!value) {
                return std::unexpected(value.error());
            }
            comp->volumeSetting_.fogSkyBeyond = std::max(*value, 0.0f);
        }
        readColour("styledSkyAmbient", comp->volumeSetting_.styledSkyAmbient);
        readColour("styledGroundAmbient", comp->volumeSetting_.styledGroundAmbient);
        {
            auto value = readFloat(e, "styledAmbientFloor", comp->volumeSetting_.styledAmbientFloor);
            if (!value) {
                return std::unexpected(value.error());
            }
            comp->volumeSetting_.styledAmbientFloor = *value;
        }
        if (e.contains("tileDynamics")) { // ADR-1953
            auto dyn = tileDynamicsFromJson(e.at("tileDynamics"));
            if (!dyn) {
                return std::unexpected(dyn.error());
            }
            comp->volumeSetting_.tileDynamics = std::move(*dyn);
            comp->tileDynamicsAuthored_ = true;
        }
        if (e.contains("fogSpectral")) { // ADR-1908
            auto value = readVec<3>(e, "fogSpectral", comp->volumeSetting_.fogSpectral);
            if (!value) {
                return std::unexpected(value.error());
            }
            comp->volumeSetting_.fogSpectral = *value;
        }
        if (e.contains("waterDownwelling")) { // ADR-1910
            auto value = readVec<3>(e, "waterDownwelling", comp->volumeSetting_.waterDownwelling);
            if (!value) {
                return std::unexpected(value.error());
            }
            comp->volumeSetting_.waterDownwelling = glm::max(*value, glm::vec3(0.0f));
        }
        if (e.contains("waterSurface")) { // ADR-1910
            auto value = readFloat(e, "waterSurface", comp->volumeSetting_.waterSurface);
            if (!value) {
                return std::unexpected(value.error());
            }
            comp->volumeSetting_.waterSurface = *value;
        }
        {
            scene::Environment& v = comp->volumeSetting_;
            struct FloatKey {
                const char* key;
                float* target;
            };
            for (const FloatKey fk : {FloatKey{"volumeDensity", &v.volumeDensity},
                                      FloatKey{"fogHeight", &v.fogHeight},
                                      FloatKey{"fogHeightFalloff", &v.fogHeightFalloff},
                                      FloatKey{"fogUpperDensity", &v.fogUpperDensity},
                                      FloatKey{"fogHeightCurve", &v.fogHeightCurve},
                                      FloatKey{"fogGroundFollow", &v.fogGroundFollow},
                                      FloatKey{"fogPooling", &v.fogPooling},
                                      FloatKey{"horizonDensity", &v.horizonDensity},
                                      FloatKey{"volumeShadowStrength", &v.volumeShadowStrength},
                                      FloatKey{"volumeScattering", &v.volumeScattering},
                                      FloatKey{"volumeAbsorption", &v.volumeAbsorption},
                                      FloatKey{"volumeAnisotropy", &v.volumeAnisotropy},
                                      FloatKey{"volumeLocalLights", &v.volumeLocalLights},
                                      FloatKey{"volumeNoise", &v.volumeNoiseAmount},
                                      FloatKey{"volumeNoiseScale", &v.volumeNoiseScale},
                                      FloatKey{"volumeNoiseSpeed", &v.volumeNoiseSpeed},
                                      FloatKey{"volumeEmission", &v.volumeEmission},
                                      FloatKey{"volumeMaxDistance", &v.volumeMaxDistance},
                                      FloatKey{"shadowRange", &v.shadowRange},
                                      FloatKey{"shadowCasterReach", &v.shadowCasterReach},
                                      FloatKey{"aoFadeStart", &v.aoFadeStart},
                                      FloatKey{"aoFadeEnd", &v.aoFadeEnd},
                                      FloatKey{"aoRadius", &v.aoRadius},
                                      FloatKey{"horizonFill", &v.horizonFill},
                                      FloatKey{"shadowSplitLambda", &v.shadowSplitLambda}}) {
                auto value = readFloat(e, fk.key, *fk.target);
                if (!value) {
                    return std::unexpected(value.error());
                }
                *fk.target = *value;
            }
            for (const auto& [key, target] : {std::pair<const char*, bool*>{"ambientOcclusion", &v.ambientOcclusion},
                                              std::pair<const char*, bool*>{"contactShadows", &v.contactShadows},
                                              std::pair<const char*, bool*>{"depthPrepass", &v.depthPrepass},
                                              std::pair<const char*, bool*>{"glossyReflections", &v.glossyReflections}}) {
                auto value = readBool(e, key, *target); // ADR-1406
                if (!value) {
                    return std::unexpected(value.error());
                }
                *target = *value;
            }
            if (e.contains("volumetricLight")) { // ADR-2210
                const nlohmann::json& vj = e.at("volumetricLight");
                if (!vj.is_object()) {
                    return fail("environment.volumetricLight must be an object");
                }
                static constexpr std::string_view kVolumetricLightKeys[] = {"enabled", "distance", "intensity", "region",
                                                                           "cloudDepth"};
                json_keys::warnUnknownKeys(vj, kVolumetricLightKeys, "environment.volumetricLight");
                scene::VolumetricLight& vl = v.volumetricLight;
                auto enabled = readBool(vj, "enabled", vl.enabled);
                if (!enabled) {
                    return std::unexpected(enabled.error());
                }
                vl.enabled = *enabled;
                for (const FloatKey fk : {FloatKey{"distance", &vl.distance}, FloatKey{"intensity", &vl.intensity}}) {
                    auto value = readFloat(vj, fk.key, *fk.target);
                    if (!value) {
                        return std::unexpected(value.error());
                    }
                    *fk.target = *value;
                }
                vl.distance = std::clamp(vl.distance, scene::kVolumetricLightMinDistance,
                                         scene::kVolumetricLightMaxDistance);
                vl.intensity = std::max(vl.intensity, 0.0f);
                auto cloudDepth = readBool(vj, "cloudDepth", vl.cloudDepth); // ADR-2581
                if (!cloudDepth) {
                    return std::unexpected(cloudDepth.error());
                }
                vl.cloudDepth = *cloudDepth;
                if (vj.contains("region")) { // ADR-2580
                    const nlohmann::json& rj = vj.at("region");
                    if (!rj.is_object()) {
                        return fail("environment.volumetricLight.region must be an object");
                    }
                    static constexpr std::string_view kRegionKeys[] = {"shape", "center", "halfExtent", "edge"};
                    json_keys::warnUnknownKeys(rj, kRegionKeys, "environment.volumetricLight.region");
                    scene::VolumetricRegion& region = vl.region;
                    auto shape = readString(rj, "shape", "none");
                    if (!shape) {
                        return std::unexpected(shape.error());
                    }
                    if (*shape == "none") {
                        region.shape = scene::VolumetricRegionShape::None;
                    } else if (*shape == "box") {
                        region.shape = scene::VolumetricRegionShape::Box;
                    } else if (*shape == "ellipsoid") {
                        region.shape = scene::VolumetricRegionShape::Ellipsoid;
                    } else {
                        return fail("environment.volumetricLight.region.shape must be \"none\", \"box\" or "
                                    "\"ellipsoid\"");
                    }
                    auto center = readVec<3>(rj, "center", region.center);
                    if (!center) {
                        return std::unexpected(center.error());
                    }
                    region.center = *center;
                    auto half = readVec<3>(rj, "halfExtent", region.halfExtent);
                    if (!half) {
                        return std::unexpected(half.error());
                    }
                    region.halfExtent = glm::max(*half, glm::vec3(scene::kVolumetricRegionMinHalfExtent));
                    auto edge = readFloat(rj, "edge", region.edge);
                    if (!edge) {
                        return std::unexpected(edge.error());
                    }
                    region.edge = std::max(*edge, 0.0f);
                }
            }
            if (e.contains("bands")) { // ADR-1151
                auto bands = scene::readReflectionBands(e.at("bands"));
                if (!bands) {
                    return std::unexpected(bands.error());
                }
                v.bands = std::move(*bands);
            }
            // ADR-387, consolidation §19: the legacy `environment.vortex` block. It was ADR-371's
            // singleton; the vortex is an authored atmospheric effect now. Reading it here and
            // converting it below preserves every value of every scene saved in the old form
            // rather than silently discarding the configuration -- the file keeps loading, and the
            // next save writes it in the new place.
            if (e.contains("vortex") && e.at("vortex").is_object()) {
                const nlohmann::json& vj = e.at("vortex");
                world::Vortex& vx = legacyVortex.emplace();
                auto f = [&vj](const char* key, float& out) {
                    if (vj.contains(key) && vj.at(key).is_number()) {
                        out = vj.at(key).get<float>();
                    }
                };
                auto c3 = [&vj](const char* key, glm::vec3& out) {
                    if (vj.contains(key) && vj.at(key).is_array() && vj.at(key).size() == 3) {
                        out = glm::vec3(vj.at(key)[0].get<float>(), vj.at(key)[1].get<float>(),
                                        vj.at(key)[2].get<float>());
                    }
                };
                c3("center", vx.field.center);
                f("radius", vx.field.radius);
                f("thickness", vx.field.thickness);
                f("swirl", vx.field.swirl);
                f("rotationSpeed", vx.field.rotationSpeed);
                f("density", vx.density);
                f("innerVoid", vx.field.innerVoid);
                f("contrast", vx.field.contrast);
                f("turbulence", vx.field.turbulence);
                f("turbulenceScale", vx.field.turbulenceScale);
                f("breathAmount", vx.field.breathAmount);
                f("breathSpeed", vx.field.breathSpeed);
                f("emission", vx.emission);
                f("filaments", vx.filaments);
                f("spill", vx.spill);
                f("cometResponse", vx.cometResponse);
                f("cometReach", vx.cometReach);
                f("funnelDepth", vx.field.funnelDepth);
                f("throat", vx.field.throat);
                f("throatDensity", vx.field.throatDensity);
                c3("colorDeep", vx.colorDeep);
                c3("colorMid", vx.colorMid);
                c3("colorAccent", vx.colorAccent);
            }
            if (e.contains("shadowCascades")) {
                if (!e["shadowCascades"].is_number_unsigned()) {
                    return fail("'shadowCascades' must be an unsigned integer (0 = the quality tier)");
                }
                v.shadowCascades = std::min(e["shadowCascades"].get<std::uint32_t>(), 4u);
            }
            if (e.contains("shadowResolution")) { // ADR-1867
                if (!e["shadowResolution"].is_number_integer() || e["shadowResolution"].get<std::int64_t>() < 0) {
                    return fail("'shadowResolution' must be a whole number (0 = the quality tier)");
                }
                const auto r = static_cast<std::uint32_t>(std::min<std::int64_t>(e["shadowResolution"].get<std::int64_t>(), 1 << 20));
                if (r != 0 && (r < 256 || r > 8192)) {
                    return fail("'shadowResolution' must be 0 (the tier) or 256..8192");
                }
                v.shadowResolution = r;
            }
            if (e.contains("volumeSteps")) {
                if (!e["volumeSteps"].is_number_integer()) {
                    return fail("'volumeSteps' must be an integer");
                }
                v.volumeSteps = std::clamp(e["volumeSteps"].get<int>(), 4, 256);
            }
            // ADR-570: clamped to the same 0..16 the parameter is, so a hand-written scene cannot
            // ask for a cost the slider refuses to offer.
            if (e.contains("volumeShadowSteps")) {
                if (!e["volumeShadowSteps"].is_number_integer()) {
                    return fail("'volumeShadowSteps' must be an integer");
                }
                v.volumeShadowSteps = std::clamp(e["volumeShadowSteps"].get<int>(), 0, 16);
            }
            if (e.contains("volumeJitter")) {
                if (!e["volumeJitter"].is_number()) {
                    return fail("'volumeJitter' must be a number");
                }
                v.volumeJitter = std::clamp(e["volumeJitter"].get<float>(), 0.0f, 1.0f);
            }
            auto densityField = readString(e, "volumeDensityField", comp->volumeDensityFieldSetting_);
            if (!densityField) {
                return std::unexpected(densityField.error());
            }
            comp->volumeDensityFieldSetting_ = *densityField;
            auto colourField = readString(e, "volumeColorField", comp->volumeColorFieldSetting_);
            if (!colourField) {
                return std::unexpected(colourField.error());
            }
            comp->volumeColorFieldSetting_ = *colourField;
        }
        glm::vec3 background;
        if (readColour("background", background)) {
            comp->scene_.environment.backgroundColor = background;
        }
        // Procedural sky (ADR-036). Every member has a default, so an older scene file loads with
        // the sky on and simply gains reflections.
        if (e.contains("sky")) {
            const json& sj = e.at("sky");
            if (!sj.is_object()) {
                return fail("'sky' must be an object");
            }
            SkySettings& sky = comp->skySetting_;
            struct SkyFloat {
                const char* key;
                float* target;
            };
            for (const SkyFloat sf : {SkyFloat{"haze", &sky.hazeWidth},
                                      SkyFloat{"sunIntensity", &sky.sunIntensity},
                                      SkyFloat{"sunSize", &sky.sunAngularRadius},
                                      SkyFloat{"sunGlow", &sky.sunGlowWidth},
                                      SkyFloat{"intensity", &sky.intensity}}) {
                auto value = readFloat(sj, sf.key, *sf.target);
                if (!value) {
                    return std::unexpected(value.error());
                }
                *sf.target = *value;
            }
            struct SkyColour {
                const char* key;
                glm::vec3* target;
            };
            for (const SkyColour sc : {SkyColour{"zenithColor", &sky.zenithColor},
                                       SkyColour{"horizonColor", &sky.horizonColor},
                                       SkyColour{"groundColor", &sky.groundColor},
                                       SkyColour{"sunColor", &sky.sunColor},
                                       SkyColour{"sunDirection", &sky.sunDirection}}) {
                if (sj.contains(sc.key) && sj[sc.key].is_array() && sj[sc.key].size() == 3 &&
                    sj[sc.key][0].is_number()) {
                    *sc.target = glm::vec3(sj[sc.key][0].get<float>(), sj[sc.key][1].get<float>(),
                                           sj[sc.key][2].get<float>());
                }
            }
            if (sj.contains("cirrus")) { // ADR-1864
                auto cirrus = skyCirrusFromJson(sj.at("cirrus"));
                if (!cirrus) {
                    return std::unexpected(cirrus.error());
                }
                sky.cirrus = *cirrus;
            }
            struct SkyFlag {
                const char* key;
                bool* target;
            };
            for (const SkyFlag sb : {SkyFlag{"enabled", &sky.enabled}, SkyFlag{"background", &sky.showBackground},
                                     SkyFlag{"useKeyLight", &sky.useKeyLight}}) {
                if (sj.contains(sb.key)) {
                    if (!sj[sb.key].is_boolean()) {
                        return fail("sky '{}' must be a boolean", sb.key);
                    }
                    *sb.target = sj[sb.key].get<bool>();
                }
            }
        }
    }

    if (j.contains("composition")) {
        auto data = CompositionData::fromJson(j.at("composition"));
        if (!data) {
            return fail("scene file '{}': composition: {}", scenePath.string(), data.error().message);
        }
        comp->compositionData_ = std::move(*data);
    }
    // ADR-074. Read through HeroPoint::fromJson, which validates, so the failure modes the type
    // already knows about -- an activation radius inside the stand-off, an unknown reaction profile
    // -- are refused here with the hero's own name in the message. Refusing the file rather than
    // skipping the entry is the point: this whole block exists because an offline render reloads
    // the project before drawing it, and a hero that quietly failed to load would look exactly like
    // a hero nobody declared (ADR-067, ADR-070 -- twice bitten).
    if (j.contains("heroes")) {
        const json& heroesJson = j.at("heroes");
        if (!heroesJson.is_array()) {
            return fail("'heroes' must be an array");
        }
        std::vector<world::HeroPoint> heroes;
        heroes.reserve(heroesJson.size());
        for (std::size_t i = 0; i < heroesJson.size(); ++i) {
            auto hero = world::HeroPoint::fromJson(heroesJson[i]);
            if (!hero) {
                return fail("scene file '{}': heroes[{}]: {}", scenePath.string(), i,
                            hero.error().message);
            }
            heroes.push_back(std::move(*hero));
        }
        if (auto ok = comp->setHeroes(std::move(heroes)); !ok) {
            return fail("scene file '{}': {}", scenePath.string(), ok.error().message);
        }
    }
    // ADR-702: the effects, every owner's, in one array. Read after the heroes, because an effect can
    // be attached to one and a `hero` source names one. A malformed entry is an error rather than a
    // silent omission, because an effect that does not load is an effect that never fires with
    // nothing saying why -- and that includes an entry in the pre-ADR-702 format, which is named.
    for (const char* legacy : {"worldEffects", "atmosphericEffects"}) {
        if (j.contains(legacy)) {
            return fail("scene file '{}': '{}' is the pre-ADR-702 effect format; effects are one "
                        "'effects' array now (tools/migrate_effects.py converts a file)",
                        scenePath.string(), legacy);
        }
    }
    if (j.contains("effects")) {
        const json& effectsJson = j.at("effects");
        if (!effectsJson.is_array()) {
            return fail("scene file '{}': 'effects' must be an array", scenePath.string());
        }
        std::vector<world::EffectInstance> effects;
        effects.reserve(effectsJson.size());
        for (std::size_t i = 0; i < effectsJson.size(); ++i) {
            auto effect = world::EffectInstance::fromJson(effectsJson[i]);
            if (!effect) {
                return fail("scene file '{}': effects[{}]: {}", scenePath.string(), i, effect.error().message);
            }
            effects.push_back(std::move(*effect));
        }
        // Stored in stack order whatever order the file listed them in; `validateEffects` below then
        // checks the orders the file stated were a real stack.
        world::normaliseEffectOrder(effects);
        if (auto ok = comp->setEffects(std::move(effects)); !ok) {
            return fail("scene file '{}': {}", scenePath.string(), ok.error().message);
        }
    }
    // ADR-387 §19: the migration. Only a vortex that was actually on is carried over -- a zero
    // radius was ADR-371's "off", and turning it into a disabled effect instance would put a row
    // in the World Effects panel for something the scene never had. Values are copied, not
    // re-defaulted: §10 asks that the Tree of Life look identical, and the only way to be sure of
    // that is for the numbers to be the same numbers.
    if (legacyVortex && legacyVortex->active()) {
        std::vector<world::EffectInstance> effects = comp->effects_;
        const bool alreadyAuthored =
            std::any_of(effects.begin(), effects.end(), [](const world::EffectInstance& e) {
                return e.kind == world::EffectKind::Vortex;
            });
        if (!alreadyAuthored) {
            world::EffectInstance e;
            e.id = world::uniqueEffectId(effects, "vortex");
            e.name = "vortex";
            e.kind = world::EffectKind::Vortex;
            e.enabled = true;
            e.activation = world::Activation::Always;
            e.vortex = *legacyVortex;
            if (auto added = world::insertEffect(effects, std::move(e)); !added) {
                return fail("scene file '{}': migrating 'environment.vortex': {}", scenePath.string(),
                            added.error().message);
            }
            if (auto ok = comp->setEffects(std::move(effects)); !ok) {
                return fail("scene file '{}': migrating 'environment.vortex': {}", scenePath.string(),
                            ok.error().message);
            }
        }
    }
    // ADR-097: the profile library the scene names, read once before the entities that reference
    // it by name. A scene with none behaves exactly as it did -- a `"profile"` is then a path.
    entity::ProfileLibrary profileLibrary;
    if (j.contains("entityProfiles")) {
        if (!j.at("entityProfiles").is_string()) {
            return fail("scene file '{}': 'entityProfiles' must be a path to a profile library",
                        scenePath.string());
        }
        const std::string relative = j.at("entityProfiles").get<std::string>();
        std::filesystem::path path = relative;
        if (path.is_relative() && !scenePath.empty()) {
            path = scenePath.parent_path() / path;
        } else if (path.is_relative()) {
            path = registry.resolve(path); // ADR-2151: a document from memory (a rollback) resolves as `graph` does
        }
        auto loaded = entity::loadProfileLibrary(path);
        if (!loaded) {
            return fail("scene file '{}': {}", scenePath.string(), loaded.error().message);
        }
        profileLibrary = std::move(*loaded);
        comp->setEntityProfileLibraryPath(relative);
        log::info("scene '{}': entity profile library '{}': {} profile(s)", scenePath.string(),
                  relative, profileLibrary.size());
    }
    if (j.contains("entities")) {
        auto entities =
            entity::entitiesFromJson(j.at("entities"), !scenePath.empty() ? scenePath.parent_path() : registry.resolve("."),
                                     &profileLibrary); // ADR-2151: not the process's folder for a document from memory
        if (!entities) {
            return fail("scene file '{}': {}", scenePath.string(), entities.error().message);
        }
        if (auto ok = comp->setEntities(std::move(*entities)); !ok) {
            return fail("scene file '{}': {}", scenePath.string(), ok.error().message);
        }
    }
    // Phase D §26: `"worldEvents": [{"name": "bloom", "radius": 45, "magnitude": 0.8}]` -- how far
    // a named event carries and how loud it is. Before the entities are bound, so the first
    // `rebuild` hands them to the world.
    if (j.contains("worldEvents")) {
        const json& events = j.at("worldEvents");
        if (!events.is_array()) {
            return fail("scene file '{}': 'worldEvents' must be an array", scenePath.string());
        }
        std::vector<entity::EntityWorld::EventProfile> profiles;
        for (const json& e : events) {
            if (!e.is_object() || !e.contains("name") || !e.at("name").is_string()) {
                return fail("scene file '{}': every world event needs a string 'name'",
                            scenePath.string());
            }
            entity::EntityWorld::EventProfile profile;
            profile.name = e.at("name").get<std::string>();
            if (e.contains("radius") && e.at("radius").is_number()) {
                profile.radius = std::max(0.0f, e.at("radius").get<float>());
            }
            if (e.contains("magnitude") && e.at("magnitude").is_number()) {
                profile.magnitude = std::clamp(e.at("magnitude").get<float>(), 0.0f, 1.0f);
            }
            if (e.contains("signal") && e.at("signal").is_string()) {
                profile.signal = e.at("signal").get<std::string>();
            }
            if (e.contains("threshold") && e.at("threshold").is_number()) {
                profile.threshold = e.at("threshold").get<float>();
            }
            if (e.contains("at") && e.at("at").is_string()) {
                profile.at = e.at("at").get<std::string>();
            }
            if (e.contains("minInterval") && e.at("minInterval").is_number()) {
                profile.minInterval = std::max(0.0f, e.at("minInterval").get<float>());
            }
            profiles.push_back(std::move(profile));
        }
        comp->setEventProfiles(std::move(profiles));
    }
    if (j.contains("fields")) {
        auto fields = entity::fieldsFromJson(j.at("fields"));
        if (!fields) {
            return fail("scene file '{}': {}", scenePath.string(), fields.error().message);
        }
        if (auto ok = comp->setFields(std::move(*fields)); !ok) {
            return fail("scene file '{}': {}", scenePath.string(), ok.error().message);
        }
    }
    // ADR-209: the director, read after the entities it directs so `setStaging`'s validation has
    // the actor list to check against. A malformed scenario fails the whole file rather than being
    // dropped, for the same reason a malformed hero does: a director that silently is not there is
    // a scene that does nothing with no explanation.
    if (j.contains("staging")) {
        auto staging = stage::stagingFromJson(j.at("staging"));
        if (!staging) {
            return fail("scene file '{}': {}", scenePath.string(), staging.error().message);
        }
        if (auto ok = comp->setStaging(std::move(*staging)); !ok) {
            return fail("scene file '{}': {}", scenePath.string(), ok.error().message);
        }
    }
    if (j.contains("crowd")) {
        // ADR-2225 (115): the navigated crowd, as document data.
        auto crowd = crowd::crowdFromJson(j.at("crowd"));
        if (!crowd) {
            return fail("scene file '{}': {}", scenePath.string(), crowd.error().message);
        }
        comp->crowdDesc_ = std::move(*crowd);
    }
    if (j.contains("contacts")) {
        // ADR-3238: what answers a contact.
        auto rules = contact::rulesFromJson(j.at("contacts"));
        if (!rules) {
            return fail("scene file '{}': {}", scenePath.string(), rules.error().message);
        }
        comp->setContactRules(std::move(*rules));
    }
    if (j.contains("graph")) {
        const json& gj = j.at("graph");
        Result<graph::Graph> g = graph::Graph::fromJson(gj);
        if (gj.is_string()) {
            // Relative to the scene file when it has a path, else through the asset registry
            // (which knows the project's base directory).
            std::filesystem::path file = gj.get<std::string>();
            if (file.is_relative() && !scenePath.empty()) {
                file = scenePath.parent_path() / file;
            } else if (file.is_relative()) {
                file = registry.resolve(file);
            }
            g = graph::Graph::loadFile(file);
        } else if (g) { // ADR-3278: the graph files a graph in the scene names are beside the scene
            g->sourceDir = !scenePath.empty() ? scenePath.parent_path() : registry.resolve("."); // ADR-3356: its own
            graph::setSourceDirectory(g->sourceDir);
        }
        if (!g) {
            return fail("scene file '{}': graph: {}", scenePath.string(), g.error().message);
        }
        if (auto ok = comp->setGraph(std::move(*g)); !ok) {
            return fail("scene file '{}': graph: {}", scenePath.string(), ok.error().message);
        }
    }
    if (j.contains("attractorWorld")) { // ADR-1850
        auto a = attractorWorldFromJson(j.at("attractorWorld"));
        if (!a) {
            return fail("scene file '{}': {}", scenePath.string(), a.error().message);
        }
        comp->setAttractorWorld(std::move(*a));
    }
    if (j.contains("astral")) { // ADR-1221
        auto a = astralFromJson(j.at("astral"));
        if (!a) {
            return fail("scene file '{}': {}", scenePath.string(), a.error().message);
        }
        comp->setAstral(std::move(*a));
    }
    if (j.contains("grids")) {
        const json& gridsJson = j.at("grids");
        if (!gridsJson.is_array()) {
            return fail("'grids' must be an array");
        }
        for (const json& gj : gridsJson) {
            auto g = spatial::GridField::fromJson(gj);
            if (!g) {
                return fail("scene file '{}': grid: {}", scenePath.string(), g.error().message);
            }
            // ADR-3145: the starting values from a file beside the scene (a volume an art application wrote).
            if (!g->initialFile.empty()) {
                if (auto loaded = spatial::loadGridInitialFile(*g, registry.resolve(g->initialFile)); !loaded) {
                    return fail("scene file '{}': {}", scenePath.string(), loaded.error().message);
                }
            }
            // ADR-3148: an animated volume's frames, opened (checked, not loaded) from a file beside the scene.
            if (!g->framesFile.empty()) {
                if (auto opened = spatial::loadGridFrames(*g, registry.resolve(g->framesFile)); !opened) {
                    return fail("scene file '{}': {}", scenePath.string(), opened.error().message);
                }
            }
            if (auto added = comp->addGrid(std::move(*g)); !added) {
                return fail("scene file '{}': {}", scenePath.string(), added.error().message);
            }
        }
    }
    if (j.contains("flight")) { // ADR-1956
        auto f = flightFromJson(j.at("flight"));
        if (!f) {
            return fail("scene file '{}': {}", scenePath.string(), f.error().message);
        }
        comp->flight_ = std::move(*f);
    }
    if (j.contains("meshWire")) { // ADR-1862
        auto wire = meshWireFromJson(j.at("meshWire"));
        if (!wire) {
            return fail("scene file '{}': {}", scenePath.string(), wire.error().message);
        }
        comp->setMeshWire(std::move(*wire));
    }
    if (j.contains("corruption")) { // ADR-1873
        auto corruption = corruptionFromJson(j.at("corruption"));
        if (!corruption) {
            return fail("scene file '{}': {}", scenePath.string(), corruption.error().message);
        }
        comp->setCorruption(std::move(*corruption));
    }
    if (j.contains("lunarWorld")) { // ADR-1882
        auto l = lunarWorldFromJson(j.at("lunarWorld"));
        if (!l) {
            return fail("scene file '{}': {}", scenePath.string(), l.error().message);
        }
        comp->setLunarWorld(std::move(*l));
    }
    // ADR-1879; ADR-1895: "portal" is the journey's first leg, "portals" the further legs (in order)
    const auto parsePortal = [&](const json& pj, PortalBlock& pb) -> Result<void> {
        try {
            pb.world = pj.at("world").get<std::string>();
            const json& e = pj.at("exit");
            pb.exit = glm::vec3(e.at(0).get<float>(), e.at(1).get<float>(), e.at(2).get<float>());
            pb.exitYaw = pj.value("exitYaw", 0.0f);
            if (pj.contains("flight")) {
                for (const json& w : pj.at("flight")) {
                    pb.flight.emplace_back(w.at(0).get<float>(), w.at(1).get<float>(), w.at(2).get<float>(), w.at(3).get<float>());
                }
            }
            const auto vec3At = [&](const char* key, glm::vec3& out) {
                if (pj.contains(key)) {
                    const json& v = pj.at(key);
                    out = glm::vec3(v.at(0).get<float>(), v.at(1).get<float>(), v.at(2).get<float>());
                }
            };
            vec3At("exitAxis", pb.exitAxis);
            if (pj.contains("aims")) {
                for (const json& a : pj.at("aims")) {
                    pb.aims.push_back({a.at(0).get<float>(), a.at(1).get<float>(), a.at(2).get<float>(), a.at(3).get<float>(),
                                       a.at(4).get<float>()});
                }
            }
            pb.lookAhead = pj.value("lookAhead", pb.lookAhead); // ADR-1909
            pb.lookDown = pj.value("lookDown", pb.lookDown);
            pb.climbLook = pj.value("climbLook", pb.climbLook);
            vec3At("entryUp", pb.entryUp);
            vec3At("exitUp", pb.exitUp);
            if (pj.contains("entry")) { // ADR-1895
                pb.hasEntry = true;
                vec3At("entry", pb.entry);
                vec3At("entryAxis", pb.entryAxis);
            }
            if (pj.contains("join")) {
                const json& jn = pj.at("join");
                pb.join = glm::vec3(jn.at(0).get<float>(), jn.at(1).get<float>(), jn.at(2).get<float>());
            }
            for (auto it = pj.begin(); it != pj.end(); ++it) {
                if (it.key() != "world" && it.key() != "exit" && it.key() != "exitYaw" && it.key() != "flight" && it.key() != "join" &&
                    it.key() != "exitAxis" && it.key() != "entryUp" && it.key() != "exitUp" && it.key() != "aims" &&
                    it.key() != "entry" && it.key() != "entryAxis" && it.key() != "lookAhead" && it.key() != "lookDown" &&
                    it.key() != "climbLook") {
                    return fail("scene file '{}': portal has no key '{}'", scenePath.string(), it.key());
                }
            }
        } catch (const json::exception& e) {
            return fail("scene file '{}': portal: {}", scenePath.string(), e.what());
        }
        return {};
    };
    const std::filesystem::path portalBase = !scenePath.empty() ? scenePath.parent_path() : std::filesystem::path(".");
    if (j.contains("portal")) { // ADR-1879
        PortalBlock pb;
        if (auto r = parsePortal(j.at("portal"), pb); !r) return std::unexpected(r.error());
        if (pb.world == "@root") { // ADR-1885: back to the journey's root, linked at attach
            comp->setPortalToRoot(std::move(pb));
        } else {
            auto world = Composition::loadFile(portalBase / pb.world, registry, depth + 1);
            if (!world) {
                return fail("scene file '{}': portal world '{}': {}", scenePath.string(), pb.world, world.error().message);
            }
            if (auto r = comp->setPortal(std::move(pb), std::move(*world)); !r) {
                return fail("scene file '{}': {}", scenePath.string(), r.error().message);
            }
        }
    }
    if (j.contains("portals")) { // ADR-1895
        if (!j.contains("portal") || !j.at("portals").is_array()) {
            return fail("scene file '{}': 'portals' (the later legs) needs a 'portal' (the first) and must be a list",
                        scenePath.string());
        }
        for (const json& pj : j.at("portals")) {
            PortalBlock pb;
            if (auto r = parsePortal(pj, pb); !r) return std::unexpected(r.error());
            if (pb.world == "@root") return fail("scene file '{}': a later leg cannot lead to '@root'", scenePath.string());
            auto world = Composition::loadFile(portalBase / pb.world, registry, depth + 1);
            if (!world) {
                return fail("scene file '{}': portal world '{}': {}", scenePath.string(), pb.world, world.error().message);
            }
            if (auto r = comp->addPortalLeg(std::move(pb), std::move(*world)); !r) {
                return fail("scene file '{}': {}", scenePath.string(), r.error().message);
            }
        }
    }
    if (j.contains("looks")) { // ADR-1886
        std::vector<Look> looks;
        try {
            for (const json& lj : j.at("looks")) {
                Look look;
                look.name = lj.value("name", std::string("look"));
                look.fromCrossing = lj.value("from", 0);
                for (auto it = lj.at("params").begin(); it != lj.at("params").end(); ++it) {
                    std::vector<float> v;
                    if (it->is_array()) {
                        for (const json& x : *it) v.push_back(x.get<float>());
                        look.forms.push_back(Look::Form::List);
                    } else if (it->is_boolean()) {
                        v.push_back(it->get<bool>() ? 1.0f : 0.0f);
                        look.forms.push_back(Look::Form::Bool);
                    } else {
                        v.push_back(it->get<float>());
                        look.forms.push_back(Look::Form::Number);
                    }
                    look.values.emplace_back(it.key(), std::move(v));
                }
                looks.push_back(std::move(look));
            }
        } catch (const json::exception& e) {
            return fail("scene file '{}': looks: {}", scenePath.string(), e.what());
        }
        comp->setLooks(std::move(looks));
    }
    if (j.contains("clouds")) { // ADR-1289
        const std::filesystem::path base = !scenePath.empty() ? scenePath.parent_path() : registry.resolve(".");
        auto clouds = Clouds::fromJson(j.at("clouds"), base);
        if (!clouds) {
            return fail("scene file '{}': {}", scenePath.string(), clouds.error().message);
        }
        comp->setClouds(std::move(*clouds));
    }
    if (j.contains("ecosystem")) { // ADR-1200
        auto eco = Ecosystem::fromJson(j.at("ecosystem"));
        if (!eco) {
            return fail("scene file '{}': {}", scenePath.string(), eco.error().message);
        }
        const std::filesystem::path base = !scenePath.empty() ? scenePath.parent_path() : registry.resolve(".");
        if (auto loaded = eco->loadTemplates(base); !loaded) {
            return fail("scene file '{}': {}", scenePath.string(), loaded.error().message);
        }
        if (auto set = comp->setEcosystem(std::move(*eco)); !set) {
            return fail("scene file '{}': {}", scenePath.string(), set.error().message);
        }
    }
    if (j.contains("materialPrograms")) {
        const json& programs = j.at("materialPrograms");
        if (!programs.is_array()) {
            return fail("'materialPrograms' must be an array");
        }
        for (const json& pj : programs) {
            // An entry is either the program inline or a path to a `.material.json` file, the same
            // two forms `graph` accepts, so a library material is shared rather than pasted in.
            Result<MaterialProgram> mp = fail("material program must be an object or a file path");
            if (pj.is_string()) {
                std::filesystem::path file = pj.get<std::string>();
                if (file.is_relative() && !scenePath.empty()) {
                    file = scenePath.parent_path() / file;
                } else if (file.is_relative()) {
                    file = registry.resolve(file);
                }
                mp = MaterialProgram::loadFile(file);
                if (mp) { // ADR-3278: a save writes the program into the scene, so its images are named from the scene
                    std::error_code ec;
                    const auto folder = std::filesystem::absolute(
                        !scenePath.empty() ? scenePath.parent_path() : registry.resolve("."), ec);
                    for (MaterialTexture& t : mp->textures) {
                        if (std::filesystem::path(t.path).is_relative()) {
                            const auto image = std::filesystem::absolute(t.resolvedPath, ec).lexically_normal();
                            const auto rel = image.lexically_relative(folder.lexically_normal());
                            t.path = (rel.empty() ? image : rel).generic_string();
                        }
                    }
                }
            } else if (pj.is_object()) {
                mp = MaterialProgram::fromJson(pj);
                if (mp) { // ADR-1642: an inline program's images sit beside the scene file
                    resolveMaterialTexturePaths(mp->textures,
                                                !scenePath.empty() ? scenePath.parent_path() : registry.resolve("."));
                }
            }
            if (!mp) {
                return fail("scene file '{}': material program: {}", scenePath.string(), mp.error().message);
            }
            if (auto added = comp->addMaterialProgram(std::move(*mp)); !added) {
                return fail("scene file '{}': {}", scenePath.string(), added.error().message);
            }
        }
    }
    if (j.contains("nodes")) {
        const json& nodes = j.at("nodes");
        if (!nodes.is_array()) {
            return fail("'nodes' must be an array");
        }
        std::vector<std::pair<std::string, std::string>> pendingParents; // (node, parent)
        for (const json& item : nodes) {
            if (!item.is_object()) {
                return fail("scene node must be an object");
            }
            CompositionNode node;
            auto nodeName = readString(item, "name", "");
            if (!nodeName) {
                return std::unexpected(nodeName.error());
            }
            node.name = *nodeName;
            for (const auto& [key, value] : item.items()) { // ADR-2151: kept, as at the top level
                if (key.starts_with('_')) node.keptKeys[key] = value;
            }
            auto kindName = readString(item, "kind", "");
            if (!kindName) {
                return std::unexpected(kindName.error());
            }
            auto kind = nodeKindFromName(*kindName);
            if (!kind) {
                return fail("node '{}': {}", node.name, kind.error().message);
            }
            node.kind = *kind;
            auto asset = readString(item, "asset", "");
            if (!asset) {
                return std::unexpected(asset.error());
            }
            node.asset = *asset;
            auto parent = readString(item, "parent", "");
            if (!parent) {
                return std::unexpected(parent.error());
            }
            const std::string parentName = *parent; // applied after every node exists (forward references)
            if (item.contains("tint")) { // ADR-1044
                const auto& tj = item.at("tint");
                if (!tj.is_array() || tj.size() != 3 || !tj[0].is_number() || !tj[1].is_number() || !tj[2].is_number()) {
                    return fail("node '{}': 'tint' must be [r, g, b]", node.name);
                }
                node.tint = glm::vec3(tj[0].get<float>(), tj[1].get<float>(), tj[2].get<float>());
            }
            if (item.contains("journey")) { // ADR-1042: {"distance": metres along the journey}
                const auto& jn = item.at("journey");
                if (!jn.is_object() || (jn.contains("distance") && !jn.at("distance").is_number())) {
                    return fail("node '{}': 'journey' must be an object with a numeric 'distance'", node.name);
                }
                node.journeyAnchor = jn.value("distance", 0.0f);
            }
            if (item.contains("bob")) { // ADR-2112
                if (!item.at("bob").is_string()) return fail("node '{}': 'bob' must be a cloud formation's name", node.name);
                node.bob = item.at("bob").get<std::string>();
            }
            auto position = readVec<3>(item, "position", node.transform.position);
            auto rotation = readVec<3>(item, "rotation", glm::vec3(0.0f));
            auto scale = readVec<3>(item, "scale", node.transform.scale);
            auto visible = readBool(item, "visible", true);
            auto locked = readBool(item, "locked", false);
            auto castsShadow = readBool(item, "castsShadow", true); // ADR-1547
            // ADR-1097: optional; absent = inferred.
            if (item.contains("importance")) {
                Importance importance = Importance::Normal;
                if (!item.at("importance").is_string() ||
                    !importanceFromName(item.at("importance").get<std::string>(), importance)) {
                    return fail("node '{}': 'importance' must be one of hero, foreground, normal, background, ambient",
                                node.name);
                }
                node.importance = importance;
            }
            if (item.contains("temporalSlot")) { // ADR-1934
                if (!item.at("temporalSlot").is_number_integer() || item.at("temporalSlot").get<int>() < 0 ||
                    item.at("temporalSlot").get<int>() > 16) {
                    return fail("node '{}': 'temporalSlot' must be an integer 0..16", node.name);
                }
                node.temporalSlot = item.at("temporalSlot").get<int>();
            }
            // ADR-833 (Phase D §25): the node's semantic words.
            if (item.contains("tags")) {
                if (!item.at("tags").is_array()) {
                    return fail("node '{}': 'tags' must be an array of strings", node.name);
                }
                for (const auto& tag : item.at("tags")) {
                    if (!tag.is_string() || tag.get<std::string>().empty()) {
                        return fail("node '{}': 'tags' must be an array of non-empty strings", node.name);
                    }
                    node.tags.push_back(tag.get<std::string>());
                }
            }
            auto emissive = readFloat(item, "emissiveBoost", 1.0f);
            auto roughness = readFloat(item, "roughnessScale", 1.0f);
            // ADR-2040: the node's starting opacity, the base of `nodes/<name>/opacity`. It was written by
            // scene builders and never read, so a fade authored in the file drew at full strength.
            if (item.contains("opacity")) {
                const json& o = item.at("opacity");
                if (!o.is_number() || !std::isfinite(o.get<double>()) || o.get<double>() < 0.0 ||
                    o.get<double>() > 1.0) {
                    return fail("node '{}': 'opacity' must be a number 0..1", node.name);
                }
                node.opacityScale = o.get<float>();
            }
            // ADR-370: which node's canopy a particle emitter is measured from.
            if (item.contains("canopySource") && item.at("canopySource").is_string()) {
                node.canopySource = item.at("canopySource").get<std::string>();
            }
            if (item.contains("canopyFrom") && item.at("canopyFrom").is_number()) {
                node.canopyFrom = item.at("canopyFrom").get<float>();
            }
            if (item.contains("vortexAttractor") && item.at("vortexAttractor").is_boolean()) {
                node.vortexAttractor = item.at("vortexAttractor").get<bool>();
            }
            if (item.contains("vortexReach") && item.at("vortexReach").is_number()) {
                node.vortexReach = item.at("vortexReach").get<float>();
            }
            // ADR-376: the tree's emissive life. Absent is off.
            if (item.contains("energy") && item.at("energy").is_object()) {
                const nlohmann::json& ej = item.at("energy");
                node.energyAuthored = true;
                auto f = [&ej](const char* key, float& out) {
                    if (ej.contains(key) && ej.at(key).is_number()) { out = ej.at(key).get<float>(); }
                };
                auto c3 = [&ej](const char* key, glm::vec3& out) {
                    if (ej.contains(key) && ej.at(key).is_array() && ej.at(key).size() == 3) {
                        out = glm::vec3(ej.at(key)[0].get<float>(), ej.at(key)[1].get<float>(),
                                        ej.at(key)[2].get<float>());
                    }
                };
                f("intensity", node.energy.intensity);
                f("pulseSpeed", node.energy.pulseSpeed);
                f("pulseWidth", node.energy.pulseWidth);
                f("propagation", node.energy.propagation);
                f("root", node.energy.root);
                f("trunk", node.energy.trunk);
                f("branch", node.energy.branch);
                f("canopy", node.energy.canopy);
                f("noise", node.energy.noiseAmount);
                f("noiseScale", node.energy.noiseScale);
                f("noiseSpeed", node.energy.noiseSpeed);
                f("bloom", node.energy.bloom);
                f("shimmer", node.energy.shimmer);
                f("shimmerSpeed", node.energy.shimmerSpeed);
                f("shimmerScale", node.energy.shimmerScale);
                f("shimmerVariation", node.energy.shimmerVariation);
                c3("colorNear", node.energy.colorNear);
                c3("colorFar", node.energy.colorFar);
            }
            // ADR-360: the wind body. Absent is the ordinary state, not a fault.
            if (item.contains("wind") && item.at("wind").is_object()) {
                const nlohmann::json& w = item.at("wind");
                node.windAuthored = true;
                auto read = [&w](const char* key, float& out) {
                    if (w.contains(key) && w.at(key).is_number()) {
                        out = w.at(key).get<float>();
                    }
                };
                read("strength", node.wind.strength);
                read("trunk", node.wind.trunk);
                read("branch", node.wind.branch);
                read("foliage", node.wind.foliage);
                read("flutter", node.wind.flutter);
                read("lag", node.wind.lag);
            }
            // A model swaying as one tree: the scatter layer's `motion` block (a procedural node keeps its own inside
            // `procedural`). `"preset": "tree"` starts from wind::treeMotion().
            if (item.contains("motion")) {
                const nlohmann::json& mj = item.at("motion");
                if (!mj.is_object()) {
                    return fail("node '{}': 'motion' must be an object", node.name);
                }
                if (node.kind != NodeKind::Gltf && node.kind != NodeKind::Group) {
                    return fail("node '{}': 'motion' sways a model (a gltf or group node); a {} node does not take it{}",
                                node.name, nodeKindName(node.kind),
                                node.kind == NodeKind::Procedural ? " (a procedural's sway is procedural.motion)" : "");
                }
                if (mj.contains("preset") && (!mj.at("preset").is_string() || mj.at("preset").get<std::string>() != "tree")) {
                    return fail("node '{}': motion.preset must be \"tree\"", node.name);
                }
                node.motion = wind::motionFromJson(mj, node.motion);
                const wind::VegetationMotion& m = node.motion;
                if (!(m.stiffness > 0.0f) || !(m.mass > 0.0f) || m.damping < 0.0f || m.windSensitivity < 0.0f ||
                    m.tipAmplitude < 0.0f || !(m.bendLimit >= 0.0f)) {
                    return fail("node '{}': motion: stiffness and mass must be positive; damping, windSensitivity, "
                                "tipAmplitude and bendLimit must not be negative",
                                node.name);
                }
                node.motionAuthored = true;
            }
            // A hero tree: a skinned model's bones driven by the wind through the tree's spring physics.
            if (item.contains("limbs")) {
                const nlohmann::json& lj = item.at("limbs");
                if (!lj.is_object()) {
                    return fail("node '{}': 'limbs' must be an object", node.name);
                }
                if (node.kind != NodeKind::Gltf) {
                    return fail("node '{}': 'limbs' moves a skinned model's bones (a gltf node); a {} node has none",
                                node.name, nodeKindName(node.kind));
                }
                for (const auto& [key, value] : lj.items()) {
                    if (key != "strength" && key != "maxBend") {
                        return fail("node '{}': limbs: unknown key '{}' (strength, maxBend)", node.name, key);
                    }
                    if (!value.is_number()) {
                        return fail("node '{}': limbs.{} must be a number", node.name, key);
                    }
                }
                node.limbs.strength = lj.value("strength", node.limbs.strength);
                node.limbs.maxBend = lj.value("maxBend", node.limbs.maxBend);
                if (node.limbs.strength < 0.0f || node.limbs.maxBend < 0.0f) {
                    return fail("node '{}': limbs: strength and maxBend must not be negative", node.name);
                }
                node.limbsAuthored = true;
            }
            const Error* fieldError = nullptr;
            auto check = [&](const auto& r) {
                if (!r && fieldError == nullptr) {
                    fieldError = &r.error();
                }
            };
            check(position);
            check(rotation);
            check(scale);
            check(visible);
            check(castsShadow);
            check(emissive);
            check(roughness);
            if (fieldError != nullptr) {
                return fail("node '{}': {}", node.name, fieldError->message);
            }
            node.transform.position = *position;
            node.transform.rotation = quatFromEulerDegrees(*rotation);
            node.transform.scale = *scale;
            node.visible = *visible;
            node.castsShadow = *castsShadow;
            if (const auto it = item.find("program"); it != item.end()) { // ADR-1572
                if (!it->is_string()) {
                    return fail("node '{}': 'program' must be a string", node.name);
                }
                node.program = it->get<std::string>();
            }
            if (const auto it = item.find("morph"); it != item.end()) {
                if (node.kind != NodeKind::Gltf) {
                    return fail("node '{}': 'morph' applies to gltf nodes only", node.name);
                }
                if (!it->is_object()) {
                    return fail("node '{}': 'morph' must be an object of morph target name -> weight", node.name);
                }
                node.morph.clear();
                for (const auto& [target, weight] : it->items()) {
                    if (target.empty() || target.find('/') != std::string::npos) {
                        return fail("node '{}': morph: '{}' is not a target name (non-empty, no '/')", node.name,
                                    target);
                    }
                    if (!weight.is_number() || !std::isfinite(weight.get<double>())) {
                        return fail("node '{}': morph '{}' must be a finite number", node.name, target);
                    }
                    node.morph.emplace_back(target, weight.get<float>());
                }
            }
            if (const auto it = item.find("waterMaterials"); it != item.end()) { // ADR-2020
                if (node.kind != NodeKind::Gltf) {
                    return fail("node '{}': 'waterMaterials' applies to gltf nodes only", node.name);
                }
                if (!it->is_object()) {
                    return fail("node '{}': 'waterMaterials' must be an object of glTF material name -> water",
                                node.name);
                }
                for (const auto& [material, wj] : it->items()) {
                    const std::string where = fmt::format("node '{}': waterMaterials '{}'", node.name, material);
                    if (!wj.is_object()) {
                        return fail("{}: must be an object (the keys terrain.water takes)", where);
                    }
                    CompositionNode::WaterMaterial wm;
                    wm.material = material;
                    if (auto read = readWaterSettings(wj, where, wm.settings); !read) {
                        return std::unexpected(read.error());
                    }
                    node.waterMaterials.push_back(std::move(wm));
                }
                // A node alone cannot carry more surfaces than the renderer has slots; the scene-wide count (with
                // the terrains' water) is checked once every node is read.
                const auto enabled = std::ranges::count_if(
                    node.waterMaterials, [](const CompositionNode::WaterMaterial& m) { return m.settings.enabled; });
                if (enabled > static_cast<std::ptrdiff_t>(kMaxWaterSurfaces)) {
                    return fail("node '{}': waterMaterials names {} enabled materials; a scene draws at most {} water "
                                "surfaces (kMaxWaterMaterials)",
                                node.name, enabled, kMaxWaterSurfaces);
                }
                node.waterMaterialsJson = *it;
            }
            if (const auto it = item.find("materialTextures"); it != item.end()) {
                if (node.kind != NodeKind::Gltf && node.kind != NodeKind::Terrain && node.kind != NodeKind::Procedural) {
                    return fail("node '{}': 'materialTextures' applies to gltf, scatter and terrain nodes only", node.name);
                }
                auto read = materialTexturesFromJson(*it, node.name, node.kind == NodeKind::Terrain);
                if (!read) {
                    return std::unexpected(read.error());
                }
                node.materialTextures = std::move(*read);
            }
            node.locked = *locked;
            node.emissiveBoost = *emissive;
            node.roughnessScale = *roughness;
            if (item.contains("lod")) { // ADR-351: runtime LOD for this node's imported meshes
                const json& lod = item.at("lod");
                if (!lod.is_object()) {
                    return fail("node '{}': 'lod' must be an object", node.name);
                }
                auto enabled = readBool(lod, "enabled", true);
                auto thinning = readBool(lod, "thinning", true);
                auto hysteresis = readFloat(lod, "hysteresis", 0.0f);
                auto screenError = readFloat(lod, "maxScreenError", -1.0f);
                if (!enabled) return std::unexpected(enabled.error());
                if (!thinning) return std::unexpected(thinning.error());
                if (!hysteresis) return std::unexpected(hysteresis.error());
                if (!screenError) return std::unexpected(screenError.error());
                node.lod.enabled = *enabled;
                node.lod.thinning = *thinning;
                node.lod.hysteresis = *hysteresis;
                node.lod.maxScreenError = *screenError;
                node.lod.ratios.clear();
                if (lod.contains("ratios")) {
                    const json& ratios = lod.at("ratios");
                    if (!ratios.is_array()) {
                        return fail("node '{}': 'lod.ratios' must be an array of numbers", node.name);
                    }
                    for (const json& r : ratios) {
                        if (!r.is_number()) {
                            return fail("node '{}': 'lod.ratios' must be an array of numbers", node.name);
                        }
                        node.lod.ratios.push_back(r.get<float>());
                    }
                }
                // A key this block does not know is named rather than ignored, for the reason the
                // animation block below gives: a misspelt setting that parses is a setting that is
                // configured in the file and absent from the engine.
                for (const auto& [key, unused] : lod.items()) {
                    if (key != "enabled" && key != "thinning" && key != "hysteresis" &&
                        key != "ratios" && key != "maxScreenError") {
                        return fail("node '{}': unknown key 'lod.{}'", node.name, key);
                    }
                }
                if (node.lod.enabled && node.kind != NodeKind::Gltf) {
                    log::warn("node '{}': 'lod' is only read on a gltf node; this one is a {}",
                              node.name, nodeKindName(node.kind));
                }
            }
            if (item.contains("animation")) { // ADR-086: a skinned character's opening state
                const json& anim = item.at("animation");
                if (!anim.is_object()) {
                    return fail("node '{}': 'animation' must be an object", node.name);
                }
                auto state = readString(anim, "state", "");
                auto blend = readFloat(anim, "blend", -1.0f);
                auto speed = readFloat(anim, "speed", 1.0f);
                auto phase = readFloat(anim, "phase", 0.0f); // ADR-2116
                auto hz = readFloat(anim, "updateHz", 0.0f);
                auto near = readFloat(anim, "nearDistance", 15.0f);
                auto farHz = readFloat(anim, "farHz", 20.0f);
                auto cull = readFloat(anim, "cullDistance", 120.0f);
                if (!state) return std::unexpected(state.error());
                if (!blend) return std::unexpected(blend.error());
                if (!speed) return std::unexpected(speed.error());
                if (!phase) return std::unexpected(phase.error());
                if (!hz) return std::unexpected(hz.error());
                if (!near) return std::unexpected(near.error());
                if (!farHz) return std::unexpected(farHz.error());
                if (!cull) return std::unexpected(cull.error());
                // A key this block does not know is named rather than ignored. `"lodCount"` was
                // silently accepted for months against a parser that reads `"count"`, and the
                // ladder read as configured in the file while being a single rung in the engine.
                // ADR-278 generalised this loop out of here; what is left is the key list.
                static constexpr std::string_view kAnimationKeys[] = {
                    "state", "blend",        "speed",  "phase", "crowd", "crowdWeight", "updateHz",  "nearDistance",
                    "farHz",   "cullDistance", "layers",    "rootMotion",
                    "bodyCompensation", "contacts", "contactMode", "matchPhase", "inertialize"};
                json_keys::warnUnknownKeys(anim, kAnimationKeys,
                                           where + ": node '" + node.name + "': animation");
                node.animation.state = *state;
                node.animation.blend = *blend;
                node.animation.speed = *speed;
                node.animation.phase = *phase;
                node.animation.crowd = anim.value("crowd", std::string()); // ADR-2117
                node.animation.crowdWeight = anim.value("crowdWeight", 1.0f);
                node.animation.updateHz = *hz;
                node.animation.nearDistance = *near;
                node.animation.farHz = *farHz;
                node.animation.cullDistance = *cull;
                // ADR-300: the layer stack. Every field of a mask is named by the scene because
                // every rig names its joints differently -- `head.x` on the alien pack, `Head01` on
                // the bull, `Head` on the chicken. A name this rig does not carry is warned about
                // when the rig is built, never silently dropped.
                // ADR-546/547: which joints to analyse, and what to do with the result.
                if (anim.contains("contacts")) {
                    const json& contacts = anim.at("contacts");
                    if (!contacts.is_array() ||
                        !std::all_of(contacts.begin(), contacts.end(),
                                     [](const json& j) { return j.is_string(); })) {
                        return fail("node '{}': animation 'contacts' must be an array of joint names",
                                    node.name);
                    }
                    node.animation.contacts.clear();
                    for (const json& entry : contacts) {
                        node.animation.contacts.push_back(entry.get<std::string>());
                    }
                }
                // ADR-987: "height" (the default) or "sweep".
                if (anim.contains("contactMode")) {
                    const json& mode = anim.at("contactMode");
                    if (!mode.is_string() ||
                        (mode.get<std::string>() != "height" && mode.get<std::string>() != "sweep")) {
                        return fail("node '{}': animation 'contactMode' must be \"height\" or \"sweep\"",
                                    node.name);
                    }
                    node.animation.contactMode =
                        mode.get<std::string>() == "sweep" ? ContactMode::Sweep : ContactMode::Height;
                }
                node.animation.matchPhase = anim.value("matchPhase", false);
                {
                    auto inert = readFloat(anim, "inertialize", 0.0f);
                    if (!inert) {
                        return fail("node '{}': animation 'inertialize': {}", node.name,
                                    inert.error().message);
                    }
                    if (*inert < 0.0f) {
                        return fail("node '{}': animation 'inertialize' is a half-life in seconds and "
                                    "cannot be negative (got {})",
                                    node.name, *inert);
                    }
                    node.animation.inertialize = *inert;
                }
                // ADR-544: reachable contact solving. Parsed before the layers so a scene that
                // enables it and authors no foot layer still gets its body joint resolved and
                // still hears about a joint name this rig does not carry.
                if (anim.contains("bodyCompensation")) {
                    const json& bc = anim.at("bodyCompensation");
                    if (!bc.is_object()) {
                        return fail("node '{}': animation 'bodyCompensation' must be an object", node.name);
                    }
                    static constexpr std::string_view kBodyKeys[] = {
                        "enabled", "joint", "maxDown", "maxUp", "maxLateral", "compliance", "iterations"};
                    json_keys::warnUnknownKeys(bc, kBodyKeys,
                                               where + ": node '" + node.name + "': bodyCompensation");
                    BodyCompensationSpec spec;
                    spec.enabled = bc.value("enabled", true);
                    spec.joint = bc.value("joint", std::string());
                    auto down = readFloat(bc, "maxDown", spec.limits.maxDown);
                    auto up = readFloat(bc, "maxUp", spec.limits.maxUp);
                    auto lateral = readFloat(bc, "maxLateral", spec.limits.maxLateral);
                    if (!down || !up || !lateral) {
                        return fail("node '{}': animation bodyCompensation: {}", node.name,
                                    (!down ? down : (!up ? up : lateral)).error().message);
                    }
                    if (*down < 0.0f || *up < 0.0f || *lateral < 0.0f) {
                        return fail("node '{}': animation bodyCompensation: a limit is a distance and "
                                    "cannot be negative (down {}, up {}, lateral {})",
                                    node.name, *down, *up, *lateral);
                    }
                    spec.limits.maxDown = *down;
                    spec.limits.maxUp = *up;
                    spec.limits.maxLateral = *lateral;
                    if (bc.contains("compliance")) {
                        auto compliance = readVec<3>(bc, "compliance", spec.limits.compliance);
                        if (!compliance) {
                            return fail("node '{}': animation bodyCompensation: 'compliance' must be three "
                                        "numbers, one per axis ({})",
                                        node.name, compliance.error().message);
                        }
                        spec.limits.compliance = *compliance;
                    }
                    if (bc.contains("iterations")) {
                        if (!bc.at("iterations").is_number_unsigned()) {
                            return fail("node '{}': animation bodyCompensation: 'iterations' must be a "
                                        "positive whole number of solver sweeps",
                                        node.name);
                        }
                        spec.limits.iterations =
                            std::max(1u, bc.at("iterations").get<std::uint32_t>());
                    }
                    node.animation.bodyCompensation = std::move(spec);
                }
                if (anim.contains("layers")) {
                    const json& layers = anim.at("layers");
                    if (!layers.is_array()) {
                        return fail("node '{}': animation 'layers' must be an array", node.name);
                    }
                    for (const json& entry : layers) {
                        if (!entry.is_object()) {
                            return fail("node '{}': every animation layer must be an object", node.name);
                        }
                        PoseLayer layer;
                        auto lname = readString(entry, "name", "");
                        auto kind = readString(entry, "kind", "aim");
                        auto drive = readString(entry, "drive", "manual");
                        auto pivot = readString(entry, "pivot", "");
                        auto clipName = readString(entry, "clip", "");
                        auto clipRate = readFloat(entry, "clipRate", 1.0f);
                        auto maxYaw = readFloat(entry, "maxYaw", 70.0f);
                        auto maxPitch = readFloat(entry, "maxPitch", 35.0f);
                        auto weight = readFloat(entry, "weight", 0.0f);
                        if (!lname) return std::unexpected(lname.error());
                        if (!kind) return std::unexpected(kind.error());
                        if (!drive) return std::unexpected(drive.error());
                        if (!pivot) return std::unexpected(pivot.error());
                        if (!clipName) return std::unexpected(clipName.error());
                        if (!clipRate) return std::unexpected(clipRate.error());
                        if (!maxYaw) return std::unexpected(maxYaw.error());
                        if (!maxPitch) return std::unexpected(maxPitch.error());
                        if (!weight) return std::unexpected(weight.error());
                        layer.name = *lname;
                        if (!poseLayerKindFromName(*kind, layer.kind)) {
                            // The list is generated rather than written out. It said
                            // "(aim, additive)" while the engine had supported `foot` for a whole
                            // phase -- a hand-maintained enumeration in an error message is a
                            // claim about every value that will ever be added, and it was already
                            // wrong before anyone read it.
                            std::string known;
                            for (const PoseLayerKind k :
                                 {PoseLayerKind::Aim, PoseLayerKind::Additive, PoseLayerKind::Foot,
                                  PoseLayerKind::Stride, PoseLayerKind::Secondary,
                                  PoseLayerKind::Lean, PoseLayerKind::Reach}) {
                                if (!known.empty()) {
                                    known += ", ";
                                }
                                known += poseLayerKindName(k);
                            }
                            return fail("node '{}': animation layer '{}': unknown kind '{}' ({})",
                                        node.name, layer.name, *kind, known);
                        }
                        if (!poseLayerDriveFromName(*drive, layer.drive)) {
                            return fail("node '{}': animation layer '{}': unknown drive '{}' (manual, look, "
                                        "reaction, ground)",
                                        node.name, layer.name, *drive);
                        }
                        layer.pivot = *pivot;
                        layer.clip = *clipName;
                        layer.clipRate = *clipRate;
                        layer.maxYawDegrees = *maxYaw;
                        layer.maxPitchDegrees = *maxPitch;
                        // A manual layer is one a tool or a test drives, so its authored weight is
                        // its opening value; a driven layer's weight is written every frame from
                        // the seam and an authored one would be overwritten before it was read.
                        layer.weight = layer.drive == PoseLayerDrive::Manual ? *weight : 0.0f;
                        if (entry.contains("forward")) {
                            auto fwd = readVec<3>(entry, "forward", layer.forward);
                            if (!fwd) return std::unexpected(fwd.error());
                            layer.forward = *fwd;
                        }
                        if (entry.contains("joints")) {
                            const json& joints = entry.at("joints");
                            if (!joints.is_array()) {
                                return fail("node '{}': animation layer '{}': 'joints' must be an array of "
                                            "joint names",
                                            node.name, layer.name);
                            }
                            for (const json& j : joints) {
                                if (!j.is_string()) {
                                    return fail("node '{}': animation layer '{}': 'joints' must be an array "
                                                "of joint names",
                                                node.name, layer.name);
                                }
                                layer.mask.joints.push_back(j.get<std::string>());
                            }
                        }
                        if (entry.contains("weights")) {
                            const json& weights = entry.at("weights");
                            if (!weights.is_array()) {
                                return fail("node '{}': animation layer '{}': 'weights' must be an array",
                                            node.name, layer.name);
                            }
                            for (const json& w : weights) {
                                if (!w.is_number()) {
                                    return fail("node '{}': animation layer '{}': 'weights' must be numbers",
                                                node.name, layer.name);
                                }
                                layer.mask.weights.push_back(w.get<float>());
                            }
                            if (layer.mask.weights.size() > layer.mask.joints.size()) {
                                return fail("node '{}': animation layer '{}': {} weights for {} joints",
                                            node.name, layer.name, layer.mask.weights.size(),
                                            layer.mask.joints.size());
                            }
                        }
                        auto descendants = readBool(entry, "descendants", false);
                        if (!descendants) return std::unexpected(descendants.error());
                        layer.mask.descendants = *descendants;
                        // ADR-359: a foot layer is addressed by a chain and never by a mask, so it
                        // reads a different set of keys and refuses a mask outright here rather
                        // than letting `bind` report a no-op after the scene has loaded.
                        if (layer.kind == PoseLayerKind::Lean) {
                            auto accel = readFloat(entry, "degreesPerAccel", layer.leanDegreesPerAccel);
                            auto turn = readFloat(entry, "degreesPerTurn", layer.leanDegreesPerTurn);
                            auto cap = readFloat(entry, "maxDegrees", layer.leanMaxDegrees);
                            if (!accel) return std::unexpected(accel.error());
                            if (!turn) return std::unexpected(turn.error());
                            if (!cap) return std::unexpected(cap.error());
                            layer.leanDegreesPerAccel = *accel;
                            layer.leanDegreesPerTurn = *turn;
                            layer.leanMaxDegrees = *cap;
                            if (layer.leanMaxDegrees < 0.0f) {
                                return fail("node '{}': animation layer '{}': 'maxDegrees' cannot be "
                                            "negative",
                                            node.name, layer.name);
                            }
                        }
                        if (layer.kind == PoseLayerKind::Secondary) {
                            // Phase B §26-§28. Masked like an aim layer, because the oscillation
                            // is applied per joint and a chest and a head are different amounts of
                            // it -- the opposite of a foot layer, where half a knee is meaningless.
                            auto degrees = readFloat(entry, "degrees", layer.secondaryDegrees);
                            auto period = readFloat(entry, "period", layer.secondaryPeriod);
                            auto phase = readFloat(entry, "phase", layer.secondaryPhase);
                            auto spread = readFloat(entry, "spread", layer.secondarySpread);
                            auto still = readFloat(entry, "stillness", layer.secondaryStillness);
                            if (!degrees) return std::unexpected(degrees.error());
                            if (!period) return std::unexpected(period.error());
                            if (!phase) return std::unexpected(phase.error());
                            if (!spread) return std::unexpected(spread.error());
                            if (!still) return std::unexpected(still.error());
                            layer.secondaryDegrees = *degrees;
                            layer.secondaryPeriod = *period;
                            layer.secondaryPhase = *phase;
                            layer.secondarySpread = *spread;
                            layer.secondaryStillness = *still;
                            if (layer.secondaryPeriod <= 0.0f) {
                                return fail("node '{}': animation layer '{}': 'period' must be above "
                                            "zero seconds",
                                            node.name, layer.name);
                            }
                            if (entry.contains("axis")) {
                                auto axis = readVec<3>(entry, "axis", layer.secondaryAxis);
                                if (!axis) return std::unexpected(axis.error());
                                layer.secondaryAxis = *axis;
                            }
                        }
                        if (layer.kind == PoseLayerKind::Stride) {
                            // Phase B §7. Addressed by one joint and a body to measure it from,
                            // not by a mask: what it scales is an excursion, which needs two ends.
                            if (!entry.contains("joint") || !entry.at("joint").is_string()) {
                                return fail("node '{}': animation layer '{}': a stride layer needs a "
                                            "'joint' -- the foot whose step is shortened",
                                            node.name, layer.name);
                            }
                            layer.strideJoint = entry.at("joint").get<std::string>();
                            if (entry.contains("origin") && entry.at("origin").is_string()) {
                                layer.strideOrigin = entry.at("origin").get<std::string>();
                            }
                            auto lo = readFloat(entry, "strideMin", layer.strideMin);
                            auto hi = readFloat(entry, "strideMax", layer.strideMax);
                            auto lift = readFloat(entry, "strideLift", layer.strideLift);
                            if (!lo) return std::unexpected(lo.error());
                            if (!hi) return std::unexpected(hi.error());
                            if (!lift) return std::unexpected(lift.error());
                            layer.strideMin = *lo;
                            layer.strideMax = *hi;
                            layer.strideLift = *lift;
                            if (layer.strideMin > layer.strideMax) {
                                return fail("node '{}': animation layer '{}': strideMin {} is above "
                                            "strideMax {}, so every ratio clamps to the wrong end",
                                            node.name, layer.name, layer.strideMin, layer.strideMax);
                            }
                        }
                        if (layer.kind == PoseLayerKind::Foot ||
                            layer.kind == PoseLayerKind::Reach) {
                            if (!entry.contains("chain")) {
                                return fail("node '{}': animation layer '{}': a {} layer needs a "
                                            "'chain' of exactly three joint names -- root, mid and tip",
                                            node.name, layer.name, poseLayerKindName(layer.kind));
                            }
                            const json& chain = entry.at("chain");
                            if (!chain.is_array() || chain.size() != 3 ||
                                !std::all_of(chain.begin(), chain.end(),
                                             [](const json& j) { return j.is_string(); })) {
                                return fail("node '{}': animation layer '{}': 'chain' must be exactly three "
                                            "joint names -- the hip, the knee and the foot",
                                            node.name, layer.name);
                            }
                            layer.chainRoot = chain[0].get<std::string>();
                            layer.chainMid = chain[1].get<std::string>();
                            layer.chainTip = chain[2].get<std::string>();
                            if (!layer.mask.joints.empty()) {
                                return fail("node '{}': animation layer '{}': a foot layer is driven by its "
                                            "chain and has no use for 'joints'; a two-bone solve cannot be "
                                            "applied to some of its joints and not others",
                                            node.name, layer.name);
                            }
                            auto align = readFloat(entry, "footAlign", 1.0f);
                            auto offset = readFloat(entry, "groundOffset", 0.0f);
                            auto reach = readFloat(entry, "extension", 1.0f);
                            // ADR-615: `footLock` is parsed here because its four neighbours above
                            // always were and it never was -- an omission, not a decision. Until
                            // this line existed a scene that authored the key was told it "is not
                            // one this build reads and was ignored", which was true and made the
                            // whole foot-lock subsystem (ADR-557's derived anchor, `inContact`,
                            // `contactElapsed`, `bodyVelocity`) unreachable from any scene. The
                            // default stays 0 -- off -- so nothing changes until an author asks.
                            auto lock = readFloat(entry, "footLock", 0.0f);
                            // ADR-988: how much of the clip's foot in the air the plant keeps. 0, the
                            // default, is every scene before it.
                            auto swing = readFloat(entry, "keepSwing", 0.0f);
                            if (!align) return std::unexpected(align.error());
                            if (!offset) return std::unexpected(offset.error());
                            if (!reach) return std::unexpected(reach.error());
                            if (!lock) return std::unexpected(lock.error());
                            if (!swing) return std::unexpected(swing.error());
                            if (*swing < 0.0f || *swing > 1.0f) {
                                return fail("node '{}': animation layer '{}': keepSwing must be 0 to 1",
                                            node.name, layer.name);
                            }
                            layer.footAlign = *align;
                            layer.groundOffset = *offset;
                            layer.extension = *reach;
                            layer.footLock = *lock;
                            layer.keepSwing = *swing;
                            if (entry.contains("toe")) {
                                if (!entry.at("toe").is_string()) {
                                    return fail("node '{}': animation layer '{}': toe must be a joint name",
                                                node.name, layer.name);
                                }
                                layer.toeJoint = entry.at("toe").get<std::string>();
                            }
                            // ADR-987: what the lock holds the foot to. "velocity" (ADR-557, the
                            // default) or "stance" (a walking foot held where it landed).
                            if (entry.contains("footLockMode")) {
                                const json& mode = entry.at("footLockMode");
                                if (!mode.is_string() || (mode.get<std::string>() != "velocity" &&
                                                          mode.get<std::string>() != "stance")) {
                                    return fail("node '{}': animation layer '{}': footLockMode must be "
                                                "\"velocity\" or \"stance\"",
                                                node.name, layer.name);
                                }
                                layer.footLockMode = mode.get<std::string>() == "stance" ? FootLockMode::Stance
                                                                                        : FootLockMode::Velocity;
                            }
                            if (entry.contains("poleDirection")) {
                                auto pole = readVec<3>(entry, "poleDirection", layer.poleDirection);
                                if (!pole) return std::unexpected(pole.error());
                                layer.poleDirection = *pole;
                            }
                            if (entry.contains("soleUp")) {
                                auto sole = readVec<3>(entry, "soleUp", layer.soleUp);
                                if (!sole) return std::unexpected(sole.error());
                                layer.soleUp = *sole;
                            }
                        } else if (layer.kind != PoseLayerKind::Stride && layer.mask.joints.empty()) {
                            // **A stride layer is addressed by `joint`, not by a mask** -- the same
                            // way a foot layer is addressed by `chain`. Without this exemption the
                            // check refused every stride layer with "masks no joints", which is the
                            // third catch-all over this enum to fire tonight: `rebind`'s clip
                            // lookup, the error message's hand-written kind list, and this.
                            //
                            // The pattern is worth naming. A branch that says "anything that is
                            // not X" is a claim about every value that will ever be added to the
                            // enum, and it is the author of the *next* value who pays for it.
                            return fail("node '{}': animation layer '{}' masks no joints, so it could only "
                                        "ever do nothing",
                                        node.name, layer.name);
                        }
                        for (const auto& key : entry.items()) {
                            // The size is deduced rather than written, because a hand-kept count
                            // beside a hand-kept list is two things that can disagree.
                            static constexpr std::array kLayerKeys{
                                std::string_view{"name"},      std::string_view{"kind"},
                                std::string_view{"drive"},     std::string_view{"joints"},
                                std::string_view{"weights"},   std::string_view{"descendants"},
                                std::string_view{"pivot"},     std::string_view{"forward"},
                                std::string_view{"maxYaw"},    std::string_view{"maxPitch"},
                                std::string_view{"clip"},      std::string_view{"clipRate"},
                                std::string_view{"weight"},    std::string_view{"chain"},
                                std::string_view{"poleDirection"}, std::string_view{"footAlign"},
                                std::string_view{"groundOffset"},  std::string_view{"extension"},
                                std::string_view{"soleUp"},        std::string_view{"footLock"},
                                std::string_view{"footLockMode"},  std::string_view{"keepSwing"},
                                std::string_view{"toe"},
                                // Stride (Phase B §7)
                                std::string_view{"joint"},     std::string_view{"origin"},
                                std::string_view{"strideMin"}, std::string_view{"strideMax"},
                                std::string_view{"strideLift"},
                                // Secondary motion (Phase B §26-§28)
                                std::string_view{"degrees"},   std::string_view{"period"},
                                std::string_view{"phase"},     std::string_view{"spread"},
                                std::string_view{"stillness"}, std::string_view{"axis"},
                                // Lean (Phase B §19)
                                std::string_view{"degreesPerAccel"},
                                std::string_view{"degreesPerTurn"},
                                std::string_view{"maxDegrees"}};
                            if (std::find(kLayerKeys.begin(), kLayerKeys.end(), key.key()) ==
                                kLayerKeys.end()) {
                                log::warn("scene file '{}': node '{}': animation layer key '{}' is not one "
                                          "this build reads and was ignored",
                                          scenePath.string(), node.name, key.key());
                            }
                        }
                        node.animation.layers.push_back(std::move(layer));
                    }
                }
                // ADR-337: the per-clip root-motion opt-in. By clip *name*, because the thing
                // being opted in is a take an animator authored and the engine's own vocabulary
                // for a take is its name. A clip this rig does not have is warned about when the
                // rig is built, with the node's name on it -- never silently dropped, which is
                // the ADR-274 lesson applied to an opt-in that could otherwise look like it was
                // working while doing nothing.
                if (anim.contains("rootMotion")) {
                    const json& rm = anim.at("rootMotion");
                    if (!rm.is_array()) {
                        return fail("node '{}': animation 'rootMotion' must be an array", node.name);
                    }
                    for (const json& entry : rm) {
                        RootMotionSpec spec;
                        if (entry.is_string()) {
                            // The short form. Every axis, the clip's own root joint: what an
                            // author means nine times in ten, spelled as `"rootMotion": ["Landing"]`.
                            spec.clip = entry.get<std::string>();
                        } else if (entry.is_object()) {
                            auto clipName = readString(entry, "clip", "");
                            auto jointName = readString(entry, "joint", "");
                            auto axes = readString(entry, "axes", "xyz");
                            if (!clipName) return std::unexpected(clipName.error());
                            if (!jointName) return std::unexpected(jointName.error());
                            if (!axes) return std::unexpected(axes.error());
                            spec.clip = *clipName;
                            spec.joint = *jointName;
                            if (!rootMotionAxesFromName(*axes, spec.axes)) {
                                return fail("node '{}': root motion for clip '{}': unknown axes '{}' "
                                            "(any of x, y and z, or 'none')",
                                            node.name, spec.clip, *axes);
                            }
                            for (const auto& key : entry.items()) {
                                static constexpr std::array<std::string_view, 3> kRootKeys{
                                    "clip", "joint", "axes"};
                                if (std::find(kRootKeys.begin(), kRootKeys.end(), key.key()) ==
                                    kRootKeys.end()) {
                                    log::warn("scene file '{}': node '{}': root motion key '{}' is not "
                                              "one this build reads and was ignored",
                                              scenePath.string(), node.name, key.key());
                                }
                            }
                        } else {
                            return fail("node '{}': every 'rootMotion' entry must be a clip name or "
                                        "an object",
                                        node.name);
                        }
                        if (spec.clip.empty()) {
                            return fail("node '{}': a 'rootMotion' entry names no clip", node.name);
                        }
                        node.animation.rootMotion.push_back(std::move(spec));
                    }
                }
            }
            if (item.contains("procedural")) {
                auto pg = ProceduralGeometry::fromJson(item.at("procedural"));
                if (!pg) {
                    return fail("scene file '{}': node '{}': {}", scenePath.string(), node.name, pg.error().message);
                }
                node.procedural = std::move(*pg);
                node.proceduralMaterialAuthored = item.at("procedural").contains("material");
            }
            // ADR-099 §13: a procedural node that floats. Read after "procedural" so a scene can
            // say "these are lily pads" and "they drift on the valley's river" in the same node.
            if (item.contains("float")) {
                auto spec = FloatSpec::fromJson(item.at("float"));
                if (!spec) {
                    return fail("scene file '{}': node '{}': {}", scenePath.string(), node.name,
                                spec.error().message);
                }
                node.floats = std::move(*spec);
            }
            if (node.kind == NodeKind::City) {
                // Everything optional, so `{"kind": "city"}` alone is a city at the shipped
                // settings rather than nothing -- the same courtesy the terrain node extends.
                if (item.contains("city")) {
                    const json& c = item.at("city");
                    if (!c.is_object()) {
                        return fail("node '{}': 'city' must be an object", node.name);
                    }
                    world::CitySettings& cs = node.city;
                    cs.moduleSize = c.value("moduleSize", cs.moduleSize);
                    cs.tileUnits = c.value("tileUnits", cs.tileUnits);
                    cs.blocksX = c.value("blocksX", cs.blocksX);
                    cs.blocksZ = c.value("blocksZ", cs.blocksZ);
                    cs.blockCells = c.value("blockCells", cs.blockCells);
                    cs.roadCells = c.value("roadCells", cs.roadCells);
                    cs.seed = c.value("seed", cs.seed);
                    cs.plazaFraction = c.value("plazaFraction", cs.plazaFraction);
                    cs.crossingFraction = c.value("crossingFraction", cs.crossingFraction);
                    cs.plotFill = c.value("plotFill", cs.plotFill);
                    cs.propsPerCell = c.value("propsPerCell", cs.propsPerCell);
                    cs.propSpread = c.value("propSpread", cs.propSpread);
                    cs.streetPropChance = c.value("streetPropChance", cs.streetPropChance);
                    cs.cornerMix = c.value("cornerMix", cs.cornerMix);
                    cs.overlayChance = c.value("overlayChance", cs.overlayChance);
                    cs.overlayRun = c.value("overlayRun", cs.overlayRun);
                    cs.buildDepth = c.value("buildDepth", cs.buildDepth);
                    cs.footwayMetres = c.value("footwayMetres", cs.footwayMetres);
                    // Refused at load rather than at rebuild: a city that cannot be planned is a
                    // scene file somebody has to fix, and the error names the field.
                    if (auto r = cs.validate(); !r) {
                        return fail("node '{}': {}", node.name, r.error().message);
                    }
                }
                if (item.contains("cityLibrary")) {
                    node.cityLibrary = item.at("cityLibrary").get<std::string>();
                }
            }
            if (item.contains("material")) {
                node.materialAuthored = true;
                const json& m = item.at("material");
                if (!m.is_object()) {
                    return fail("node '{}': 'material' must be an object", node.name);
                }
                Material& mat = node.terrainMaterial;
                auto baseColor = readVec<3>(m, "baseColor", mat.baseColor);
                auto emissiveColor = readVec<3>(m, "emissiveColor", mat.emissiveColor);
                if (!baseColor) {
                    return fail("node '{}': material: {}", node.name, baseColor.error().message);
                }
                if (!emissiveColor) {
                    return fail("node '{}': material: {}", node.name, emissiveColor.error().message);
                }
                mat.baseColor = *baseColor;
                mat.emissiveColor = *emissiveColor;
                struct MatFloat { const char* key; float* target; };
                for (const MatFloat& f :
                     {MatFloat{"opacity", &mat.opacity}, MatFloat{"emissiveIntensity", &mat.emissiveIntensity},
                      MatFloat{"roughness", &mat.roughness}, MatFloat{"metallic", &mat.metallic}}) {
                    auto v = readFloat(m, f.key, *f.target);
                    if (!v) {
                        return fail("node '{}': material: {}", node.name, v.error().message);
                    }
                    *f.target = *v;
                }
                if (m.contains("program")) {
                    if (!m.at("program").is_string()) {
                        return fail("node '{}': material 'program' must be a string", node.name);
                    }
                    mat.program = m.at("program").get<std::string>();
                }
                if (auto optics = readMaterialOptics(m, mat); !optics) { // ADR-1143
                    return fail("node '{}': material: {}", node.name, optics.error().message);
                }
                if (m.contains("engraving")) { // ADR-1152: only the SDF raymarch cuts an engraving
                    return fail("node '{}': material 'engraving' is drawn on SDF objects only (ADR-1152)", node.name);
                }
                if (m.contains("regions")) { // ADR-1149: drawn by the SDF raymarch's engraved variant only
                    return fail("node '{}': material 'regions' is drawn on SDF objects only (ADR-1149)", node.name);
                }
                if (m.contains("alphaMode")) {
                    // Parsed here rather than nowhere. A scene that wrote `"alphaMode":
                    // "blend"` was validated, ignored, and drawn opaque: RendererQA's
                    // `transparent-orb` has said blend since it was written and has never once
                    // been transparent, which is also why the QA scene the plan describes as
                    // covering transparency covers none.
                    if (!m.at("alphaMode").is_string()) {
                        return fail("node '{}': material 'alphaMode' must be a string", node.name);
                    }
                    const std::string mode = m.at("alphaMode").get<std::string>();
                    if (mode == "opaque") {
                        mat.alphaMode = AlphaMode::Opaque;
                    } else if (mode == "mask") {
                        mat.alphaMode = AlphaMode::Mask;
                    } else if (mode == "blend") {
                        mat.alphaMode = AlphaMode::Blend;
                    } else {
                        return fail("node '{}': material alphaMode '{}' is not opaque, mask or blend",
                                    node.name, mode);
                    }
                }
                // Which kinds actually read it. Terrain always did; an orb draws one mesh of its
                // own and can honestly wear an authored material. Everything else takes its
                // surface from somewhere the node cannot override -- a glTF asset's own
                // materials, a procedural's material block, a particle system's colours -- and
                // for those the block is dropped. Said out loud, because a material that is
                // parsed, validated and then ignored is exactly the kind of silent nothing this
                // scene format has shipped before.
                if (node.kind != NodeKind::Terrain && node.kind != NodeKind::Orb) {
                    log::warn("node '{}' ({}): a 'material' block on this kind is not used; "
                              "its surface comes from {}",
                              node.name, nodeKindName(node.kind),
                              node.kind == NodeKind::Gltf      ? "the asset's own materials"
                              : node.kind == NodeKind::Procedural ? "the procedural's material"
                              : node.kind == NodeKind::Particles  ? "the particle colours"
                                                                  : "elsewhere");
                }
            }
            if (node.kind == NodeKind::Terrain) {
                // "world" is the geography and "terrain" is how it is turned into meshes; both are
                // optional, so `{"kind": "terrain"}` alone gives the shipped world at shipped
                // settings rather than nothing.
                if (item.contains("world")) {
                    auto map = world::worldMapFromJson(item.at("world"));
                    if (!map) {
                        return fail("scene file '{}': node '{}': world: {}", scenePath.string(), node.name,
                                    map.error().message);
                    }
                    node.worldMap = std::move(*map);
                    // A painted or Houdini-made height image: read it here, from the project, and measure the map
                    // again with it in place (the parser measured the height range without it). A file that cannot be
                    // read is an error at load: a terrain that quietly falls back to its noise is the failure this
                    // key exists to end.
                    if (!node.worldMap.heightImage.empty()) {
                        const std::filesystem::path imagePath = registry.resolve(node.worldMap.heightImage);
                        auto image = assets::loadHeightImage(imagePath);
                        if (!image) {
                            return fail("scene file '{}': node '{}': world heightImage: {}", scenePath.string(),
                                        node.name, image.error().message);
                        }
                        node.worldMap.image = std::move(*image);
                        node.worldMap.prepare();
                    }
                } else {
                    node.worldMap = world::defaultWorld();
                }
                if (item.contains("terrain")) {
                    const json& t = item.at("terrain");
                    if (!t.is_object()) {
                        return fail("node '{}': 'terrain' must be an object", node.name);
                    }
                    world::TerrainSettings& ts = node.terrain;
                    struct TerrainFloat { const char* key; float* target; };
                    for (const TerrainFloat& f :
                         {TerrainFloat{"chunkSize", &ts.chunkSize}, TerrainFloat{"lodDistance", &ts.lodDistance},
                          TerrainFloat{"viewDistance", &ts.viewDistance},
                          TerrainFloat{"shadowDistance", &ts.shadowDistance},
                          TerrainFloat{"skirtDepth", &ts.skirtDepth},
                          TerrainFloat{"groundGlow", &ts.groundGlow},
                          TerrainFloat{"groundGlowScale", &ts.groundGlowScale},
                          TerrainFloat{"groundGlowCoverage", &ts.groundGlowCoverage}}) {
                        auto v = readFloat(t, f.key, *f.target);
                        if (!v) {
                            return fail("node '{}': terrain: {}", node.name, v.error().message);
                        }
                        *f.target = *v;
                    }
                    if (t.contains("groundGlowColor")) {
                        const json& a = t.at("groundGlowColor");
                        if (!a.is_array() || a.size() != 3 || !a.at(0).is_number()) {
                            return fail("node '{}': 'groundGlowColor' must be an array of 3 numbers", node.name);
                        }
                        ts.groundGlowColor = glm::vec3(a.at(0).get<float>(), a.at(1).get<float>(),
                                                       a.at(2).get<float>());
                    }
                    if (t.contains("groundMottle")) {
                        if (!t.at("groundMottle").is_boolean()) {
                            return fail("node '{}': terrain 'groundMottle' must be a boolean", node.name);
                        }
                        ts.groundMottle = t.at("groundMottle").get<bool>();
                    }
                    if (t.contains("water")) {
                        const json& wj = t.at("water");
                        if (!wj.is_object()) {
                            return fail("node '{}': terrain 'water' must be an object", node.name);
                        }
                        if (auto read = readWaterSettings(wj, fmt::format("node '{}'", node.name), ts.water); !read) {
                            return std::unexpected(read.error());
                        }
                    }
                    if (t.contains("flow")) {
                        auto flow = world::waterFlowFromJson(t.at("flow"));
                        if (!flow) {
                            return fail("node '{}': terrain: {}", node.name, flow.error().message);
                        }
                        node.waterFlow = *flow;
                    }
                    struct TerrainInt { const char* key; int* target; };
                    for (const TerrainInt& f :
                         {TerrainInt{"resolution", &ts.resolution}, TerrainInt{"lodLevels", &ts.lodLevels}}) {
                        auto v = readInt(t, f.key, *f.target);
                        if (!v) {
                            return fail("node '{}': terrain: {}", node.name, v.error().message);
                        }
                        *f.target = *v;
                    }
                }
                if (item.contains("scatter")) {
                    auto ecology = world::ecologyFromJson(item.at("scatter"));
                    if (!ecology) {
                        return fail("scene file '{}': node '{}': {}", scenePath.string(), node.name,
                                    ecology.error().message);
                    }
                    node.ecology = std::move(*ecology);
                }
                if (item.contains("clearings")) {
                    auto clearances = world::clearancesFromJson(item.at("clearings"));
                    if (!clearances) {
                        return fail("scene file '{}': node '{}': {}", scenePath.string(), node.name,
                                    clearances.error().message);
                    }
                    node.ecology.clearances = std::move(*clearances);
                }
            }
            if (item.contains("particles")) {
                auto particles = particlesFromJson(item.at("particles"));
                if (!particles) {
                    return fail("node '{}': {}", node.name, particles.error().message);
                }
                node.particles = std::move(*particles);
                // ADR-2393: a system whose standing spawns per lifetime exceed its pool warns (by name) and still loads.
                ParticleSystem named = node.particles;
                named.name = node.name;
                if (const std::string warning = particleRingBudgetWarning(named); !warning.empty()) {
                    log::warn("scene file '{}': {}", scenePath.string(), warning);
                }
            }
            if (item.contains("field")) {
                auto field = spatial::FieldSpec::fromJson(item.at("field"));
                if (!field) {
                    return fail("scene file '{}': node '{}': {}", scenePath.string(), node.name, field.error().message);
                }
                node.field = std::move(*field);
            }
            if (item.contains("spline")) {
                auto spline = spatial::Spline::fromJson(item.at("spline"));
                if (!spline) {
                    return fail("scene file '{}': node '{}': {}", scenePath.string(), node.name, spline.error().message);
                }
                node.spline = std::move(*spline);
            }
            if (item.contains("sdf")) {
                auto sdf = SdfObject::fromJson(item.at("sdf"));
                if (!sdf) {
                    return fail("scene file '{}': node '{}': {}", scenePath.string(), node.name, sdf.error().message);
                }
                node.sdf = std::move(*sdf);
            }

            const std::string label = node.name.empty() ? std::string(nodeKindName(node.kind)) : node.name;
            const NodeKind nodeKind = node.kind;
            const std::filesystem::path assetPath = node.asset;
            auto added = comp->addNode(std::move(node));
            if (added) {
                if (!parentName.empty()) {
                    pendingParents.emplace_back((*added)->name, parentName);
                }
            } else {
                // A nested scene file that exists but fails is a structural error (cycle, depth,
                // malformed); a missing asset only costs its node.
                std::error_code ec;
                if (nodeKind == NodeKind::Scene && !assetPath.empty() &&
                    std::filesystem::exists(registry.resolve(assetPath), ec) && !fence::refused(registry.resolve(assetPath))) {
                    return fail("node '{}': {}", label, added.error().message);
                }
                log::warn("scene '{}': node '{}' skipped: {}", comp->name_, label, added.error().message);
                comp->skippedNodes_.push_back(item); // ADR-2151: not drawn, but still the file's; a save writes it back
            }
        }
        for (const auto& [child, parentName] : pendingParents) {
            if (parentName == child || comp->wouldCycle(child, parentName)) {
                return fail("node '{}': parent '{}' forms a cycle", child, parentName);
            }
            if (comp->findNode(parentName) == nullptr) {
                log::warn("scene '{}': node '{}' parent '{}' not found (treated as root)", comp->name_, child,
                          parentName);
            }
            comp->findNode(child)->parent = parentName;
        }
        // ADR-2020: the scene-wide water count, refused here rather than drawn wrong (the renderer gives a surface
        // past its last slot the first surface's settings). Counted only when a gltf node asks for water, so a scene
        // of terrains alone keeps loading exactly as it did; each terrain's water is one surface whether or not any
        // chunk of it carries water, which is what the flatten registers.
        {
            std::size_t terrainWaters = 0;
            std::size_t gltfWaters = 0;
            for (const auto& n : comp->nodes_) {
                if (n->kind == NodeKind::Terrain && n->terrain.water.enabled) {
                    ++terrainWaters;
                }
                for (const CompositionNode::WaterMaterial& m : n->waterMaterials) {
                    gltfWaters += m.settings.enabled ? 1u : 0u;
                }
            }
            if (gltfWaters > 0 && terrainWaters + gltfWaters > kMaxWaterSurfaces) {
                return fail("{} water surfaces ({} from terrains, {} from gltf waterMaterials); a scene draws at most "
                            "{} (kMaxWaterMaterials)",
                            terrainWaters + gltfWaters, terrainWaters, gltfWaters, kMaxWaterSurfaces);
            }
        }
        // ADR-1140 / ADR-1142: cross-object references are refused at load, by name, rather than
        // left to draw nothing (ADR-704: a binding that silently answers 0 is the defect). Both
        // name a node of THIS file; nesting prefixes them together when the scene is flattened.
        for (const auto& nodePtr : comp->nodes_) {
            const CompositionNode& n = *nodePtr;
            if (n.kind == NodeKind::Particles && n.particleRest.latent.active()) {
                const std::string& target = n.particleRest.latent.sdf;
                const CompositionNode* sdfNode = comp->findNode(target);
                if (sdfNode == nullptr || sdfNode->kind != NodeKind::Sdf) {
                    return fail("node '{}': latent.sdf '{}' names no sdf node in this scene", n.name, target);
                }
                // ADR-1145: a compiled latent object runs a compiled variant of the force (no interpreter
                // stacks, and the ADR-1144 kinds); an interpreted one must fit the interpreter.
                if (auto fits = sdfNode->sdfRest.tree.validate(sdfNode->sdfRest.compile
                                                                   ? spatial::SdfEvaluator::Compiled
                                                                   : spatial::SdfEvaluator::Interpreter);
                    !fits) {
                    return fail("node '{}': latent.sdf '{}' cannot be evaluated by the particle simulation's "
                                "{}: {}",
                                n.name, target, sdfNode->sdfRest.compile ? "compiled force" : "interpreter",
                                fits.error().message);
                }
            }
            if (n.kind == NodeKind::Sdf && n.sdfRest.density.active()) {
                const std::string& target = n.sdfRest.density.particles;
                const CompositionNode* pNode = comp->findNode(target);
                if (pNode == nullptr || pNode->kind != NodeKind::Particles) {
                    return fail("node '{}': density.particles '{}' names no particles node in this scene", n.name,
                                target);
                }
                if (!pNode->particleRest.density.enabled) {
                    return fail("node '{}': density.particles '{}' has no density volume (give it a 'density' block)",
                                n.name, target);
                }
            }
        }
    }
    return comp;
}

Result<std::unique_ptr<Composition>> Composition::loadNested(const std::filesystem::path& path,
                                                             assets::AssetRegistry& registry, int depth,
                                                             std::vector<std::filesystem::path> ancestors,
                                                             const nlohmann::json& nodeEdits) {
    if (auto may = fence::admit(path); !may) { // ADR-3500
        return std::unexpected(may.error());
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return fail("scene file not found: '{}'", path.string());
    }
    std::ifstream in(path);
    if (!in) {
        return fail("cannot open scene file '{}'", path.string());
    }
    json j = json::parse(in, nullptr, /*allow_exceptions*/ false);
    if (j.is_discarded()) {
        return fail("scene file '{}': invalid JSON", path.string());
    }
    // ADR-330: the project's node edits, over the document, before it is parsed. A no-op for every
    // load but a project's, and for a project whose session never added or removed an object.
    const std::size_t authored = j.contains("nodes") && j["nodes"].is_array() ? j["nodes"].size() : 0;
    applyNodeEdits(j, nodeEdits);
    const std::size_t edited = j.contains("nodes") && j["nodes"].is_array() ? j["nodes"].size() : 0;
    auto comp = fromJsonImpl(j, registry, depth, std::move(ancestors), path);
    if (!comp) {
        return fail("scene file '{}': {}", path.filename().string(), comp.error().message);
    }
    if (edited != authored) {
        // Said out loud, because "the file has 80 objects and the window has 79" is the question
        // this whole mechanism exists to answer and the load is the only place that knows both.
        log::info("loaded scene '{}': {} node(s) ({} authored, {} after the project's edits)",
                  path.filename().string(), (*comp)->nodeCount(), authored, edited);
    } else {
        log::info("loaded scene '{}': {} node(s)", path.filename().string(), (*comp)->nodeCount());
    }
    return comp;
}

Result<std::unique_ptr<Composition>> Composition::loadFile(const std::filesystem::path& path,
                                                           assets::AssetRegistry& registry, int depth) {
    return loadNested(registry.resolve(path), registry, depth, {}, json());
}

Result<std::unique_ptr<Composition>> Composition::loadFile(const std::filesystem::path& path,
                                                           assets::AssetRegistry& registry,
                                                           const nlohmann::json& nodeEdits, int depth) {
    return loadNested(registry.resolve(path), registry, depth, {}, nodeEdits);
}

// ---- ADR-330: a project's node edits over the scene file it saves by reference -----------------

nlohmann::json nodeEditsAgainst(const nlohmann::json& liveNodes, const nlohmann::json& sceneDoc) {
    // A scene document this build could not read is not evidence that the session's node set is an
    // edit -- it is no evidence at all. Writing the difference against an empty list would record
    // every node in the world as an addition and bake a copy of the scene into the project, which
    // is the one outcome worse than the defect. So: no document, no record.
    if (!sceneDoc.is_object() || !liveNodes.is_array()) {
        return json();
    }
    const auto names = [](const json& nodes) {
        std::vector<std::string> out;
        if (nodes.is_array()) {
            for (const json& n : nodes) {
                if (n.is_object() && n.contains("name") && n["name"].is_string()) {
                    out.push_back(n["name"].get<std::string>());
                }
            }
        }
        return out;
    };
    const json& sceneNodes = sceneDoc.contains("nodes") ? sceneDoc.at("nodes") : json::array();
    const std::vector<std::string> onDisk = names(sceneNodes);
    const std::vector<std::string> live = names(liveNodes);
    const auto has = [](const std::vector<std::string>& v, const std::string& n) {
        return std::find(v.begin(), v.end(), n) != v.end();
    };

    json removed = json::array();
    for (const std::string& name : onDisk) {
        if (!has(live, name)) {
            removed.push_back(name);
        }
    }
    json added = json::array();
    for (const json& n : liveNodes) {
        if (!n.is_object() || !n.contains("name") || !n["name"].is_string()) {
            continue;
        }
        if (!has(onDisk, n["name"].get<std::string>())) {
            added.push_back(n);
        }
    }
    if (removed.empty() && added.empty()) {
        return json();
    }
    json edits = json::object();
    if (!removed.empty()) {
        edits["removed"] = std::move(removed);
    }
    if (!added.empty()) {
        edits["added"] = std::move(added);
    }
    return edits;
}

// ---- a project's authored lights over the scene file it saves by reference --------------------
//
// The fifth instance of the defect ADR-207, ADR-230, ADR-276 and ADR-330 each fixed once: a
// composition saved *by reference* carries only the scene's path, so anything the session authored
// and the scene file does not have is lost on save. `setAuthoredLights` gaining a UI caller is what
// makes that reachable for lights, and this is the key that makes it stick.
//
// Not `nodeEditsAgainst`'s shape, and the difference is the whole reason this exists. That function
// compares **by name**, a set difference, because a node's numbers already live in the `parameters`
// block. Lights are the opposite: most of a light's 25 fields -- `type`, `role`, `node`, `width`,
// `up` -- will never be parameters, so the list has to be copied whole, the way `effects` and
// `heroes` are, and a whole-list copy can only be decided by comparing the lists.
//
// Which forces the canonicalisation below. `authoredLightToJson` omits defaults, so comparing the
// live list against the raw document would report a scene that spells out `"intensity": 1.0` as an
// edit, and **every untouched project would start writing a `lights` key it does not need** --
// destroying the byte-stability control those four ADRs all rely on. So the scene's own list goes
// out and back through the same converters the live list came from, and only then are they compared.
Result<std::vector<Composition::AuthoredLight>> authoredLightsFromJson(const nlohmann::json& array,
                                                                       std::string_view where) {
    std::vector<Composition::AuthoredLight> out;
    if (!array.is_array()) {
        return fail("{}: 'lights' must be an array", where);
    }
    out.reserve(array.size());
    for (std::size_t i = 0; i < array.size(); ++i) {
        auto one = authoredLightFromJson(array[i], where);
        if (!one) {
            return fail("{}: lights[{}]: {}", where, i, one.error().message);
        }
        out.push_back(std::move(*one));
    }
    return out;
}

nlohmann::// ADR-2681: every field of a default light, as a file would spell it, for the API's key lookup (`document.schema`).
json Composition::authoredLightDefaultsJson() {
    json e = authoredLightToJson(AuthoredLight{}, true);
    e.erase("name");
    return e;
}

json Composition::authoredLightsRestJson() const {
    nlohmann::json out = nlohmann::json::array();
    for (const AuthoredLight& a : authoredLightsRest_) {
        out.push_back(authoredLightToJson(a));
    }
    return out;
}

nlohmann::json authoredLightsAgainst(const nlohmann::json& liveLights, const nlohmann::json& sceneDoc) {
    // A scene document this build could not read is not evidence that the session's lights are an
    // edit -- it is no evidence at all, and recording the difference against nothing would bake a
    // copy of the scene's lighting into the project. No document, no record. (`nodeEditsAgainst`
    // above, same reasoning, same guard.)
    if (!sceneDoc.is_object() || !liveLights.is_array()) {
        return json();
    }
    const json& sceneLights = sceneDoc.contains("lights") ? sceneDoc.at("lights") : json::array();
    json canonical = json::array();
    if (sceneLights.is_array()) {
        for (const json& e : sceneLights) {
            auto one = authoredLightFromJson(e, "scene");
            if (!one) {
                // Unreadable is the same as absent: no evidence. Refusing here rather than treating
                // the light as missing is what stops a parse failure looking like a deletion.
                return json();
            }
            canonical.push_back(authoredLightToJson(*one));
        }
    }
    if (canonical == liveLights) {
        return json();
    }
    return liveLights;
}


void applyNodeEdits(nlohmann::json& sceneDoc, const nlohmann::json& edits) {
    if (!edits.is_object() || edits.empty() || !sceneDoc.is_object()) {
        return;
    }
    if (!sceneDoc.contains("nodes") || !sceneDoc["nodes"].is_array()) {
        sceneDoc["nodes"] = json::array();
    }
    json& nodes = sceneDoc["nodes"];
    if (const auto it = edits.find("removed"); it != edits.end() && it->is_array()) {
        for (const json& entry : *it) {
            if (!entry.is_string()) {
                continue;
            }
            const std::string name = entry.get<std::string>();
            // `detachNode`'s own rule, reproduced: a child of the removed node keeps its local
            // transform under the grandparent. Dropping the entry and leaving the child naming a
            // parent that is gone would move it, and "delete a group and its contents jump" is a
            // worse bug than the one this fixes.
            std::string grandParent;
            for (const json& n : nodes) {
                if (n.is_object() && n.value("name", std::string{}) == name) {
                    grandParent = n.value("parent", std::string{});
                    break;
                }
            }
            json kept = json::array();
            for (json& n : nodes) {
                if (n.is_object() && n.value("name", std::string{}) == name) {
                    continue;
                }
                if (n.is_object() && n.value("parent", std::string{}) == name) {
                    if (grandParent.empty()) {
                        n.erase("parent");
                    } else {
                        n["parent"] = grandParent;
                    }
                }
                kept.push_back(std::move(n));
            }
            nodes = std::move(kept);
        }
    }
    // Additions after removals, so a name the session deleted and then reused is the session's
    // node and not the scene's.
    if (const auto it = edits.find("added"); it != edits.end() && it->is_array()) {
        for (const json& entry : *it) {
            if (entry.is_object()) {
                nodes.push_back(entry);
            }
        }
    }
}

Result<void> Composition::saveFile(const std::filesystem::path& path) const {
    // 113 (B): an exclusive temp and a rename -- a link at `path` is replaced, never written through
    if (auto r = api::writeFileAtomic(path, toJson().dump(2) + "\n"); !r) {
        return fail("cannot write scene file '{}': {}", path.string(), r.error().message);
    }
    return {};
}

} // namespace avgen::scene
