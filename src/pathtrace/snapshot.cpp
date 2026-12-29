#include "pathtrace/snapshot.hpp"

#include "core/log.hpp"
#include "core/wind.hpp"
#include "pathtrace/lights.hpp"
#include "pathtrace/surface.hpp"
#include "scene/procedural.hpp"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <fmt/format.h>
#include <glm/gtc/matrix_inverse.hpp>

#include <algorithm>
#include <array>
#include <span>

namespace avgen::pathtrace {
namespace {

// Normals transform by the inverse transpose, not by the matrix. With a uniform scale the two agree
// and the bug hides; the moment a scene scales an object non-uniformly the shading normals shear and
// the lighting goes subtly wrong in a way that looks like a BSDF problem. Done once per entity.
[[nodiscard]] glm::mat3 normalMatrix(const glm::mat4& m) { return glm::inverseTranspose(glm::mat3(m)); }

// Linear blend skinning, the same four-influence model `shaders/skinning.wgsl` runs on the GPU.
// `MeshData` is the BIND POSE; without this a character renders wherever the artist modelled it,
// which is usually the origin, and nothing in the image says why.
[[nodiscard]] glm::mat4 skinMatrix(const scene::SkinInfluence& inf,
                                   const std::vector<glm::mat4>& palette) {
    glm::mat4 m(0.0f);
    float total = 0.0f;
    for (int i = 0; i < 4; ++i) {
        const float w = inf.weights[i];
        if (w <= 0.0f) continue;
        const std::uint16_t j = inf.joints[i];
        if (j >= palette.size()) continue;   // a malformed index must not read out of bounds
        m += palette[j] * w;
        total += w;
    }
    // Weights are normalised on import, but a clipped or partially-out-of-range influence can leave
    // the sum short; renormalising keeps the vertex on the surface instead of shrinking it toward
    // the origin, which reads as a deflating character.
    if (total > 1e-6f && std::abs(total - 1.0f) > 1e-4f) m /= total;
    return total > 1e-6f ? m : glm::mat4(1.0f);
}

// ADR-2246: what a program reads or does that a ray tracer gives the neutral value for. The raster takes these from
// screen-space derivatives, the GTAO buffer, the frame's audio and effect uniforms, the field textures and the
// program's images; the tracer has none of them, so a program that uses one is traced with that one at rest -- and
// says so, by name.
[[nodiscard]] std::vector<std::string> programGaps(const scene::MaterialProgram& program) {
    std::vector<std::string> gaps;
    const auto add = [&](std::string g) {
        if (std::find(gaps.begin(), gaps.end(), g) == gaps.end()) gaps.push_back(std::move(g));
    };
    using K = scene::MaterialOpKind;
    using I = scene::MaterialInput;
    const auto scan = [&](const std::vector<scene::MaterialOp>& ops) {
        for (const scene::MaterialOp& op : ops) {
            if (!op.enabled) continue;
            switch (op.kind) {
            case K::Input:
                switch (op.input) {
                case I::Curvature: case I::Convexity: case I::Concavity: case I::Cavity: case I::NormalVariance:
                case I::Footprint:
                    add("screen-space geometry input"); break;
                case I::Occlusion: add("ambient-occlusion input"); break;
                case I::Audio: case I::AudioBands: case I::BeatPhase: add("audio input"); break;
                case I::TileGlow: case I::LandingGlow: add("tile glow input"); break;
                case I::KeyLightDirection: case I::KeyLightColor: case I::SkyAmbient: add("key light / sky input"); break;
                default: break;
                }
                break;
            case K::Field: add("field op"); break;
            case K::TextureTriplanar: case K::TextureTriplanarNormal: add("texture op"); break;
            case K::CurvatureMask: case K::EdgeWear: case K::RoughnessFilter: case K::TileBorder: case K::TileContour:
                add("screen-space geometry op"); break;
            default: break;
            }
        }
    };
    scan(program.ops);
    for (const scene::MaterialLayer& layer : program.layers) {
        if (layer.enabled) scan(layer.ops);
    }
    if (program.occlusionRegister >= 0 || program.heightRegister >= 0) add("occlusion / height output");
    return gaps;
}

} // namespace

std::string_view supportName(Support s) {
    switch (s) {
    case Support::Full: return "full";
    case Support::Degraded: return "degraded";
    case Support::Unsupported: return "unsupported";
    case Support::Composited: return "composited";
    }
    return "unknown";
}

void CapabilityReport::note(std::string feature, Support support, std::string detail, int count) {
    // Collapse repeats: one row per feature, counting how many were met.
    for (auto& e : entries) {
        if (e.feature == feature) {
            e.count += count;
            return;
        }
    }
    entries.push_back(Capability{std::move(feature), support, std::move(detail), count});
}

void CapabilityReport::caveat(std::string text) {
    for (const auto& c : caveats) {
        if (c == text) return;
    }
    caveats.push_back(std::move(text));
}

bool CapabilityReport::anyDegraded() const {
    return std::any_of(entries.begin(), entries.end(),
                       [](const Capability& c) { return c.support == Support::Degraded && c.count > 0; });
}

bool CapabilityReport::anyUnsupported() const {
    return std::any_of(entries.begin(), entries.end(),
                       [](const Capability& c) { return c.support == Support::Unsupported && c.count > 0; });
}

std::string CapabilityReport::format() const {
    std::string out;
    for (const auto& e : entries) {
        out += fmt::format("  [{:<11}] {:<22} x{:<6} {}\n", supportName(e.support), e.feature, e.count, e.detail);
    }
    for (const auto& c : caveats) {
        out += fmt::format("  [{:<11}] {}\n", "caveat", c);
    }
    return out;
}

bool TriangleMesh::valid() const {
    if (positions.empty() || indices.empty()) return false;
    if (indices.size() % 3 != 0) return false;
    if (normals.size() != positions.size()) return false;
    if (!uvs.empty() && uvs.size() != positions.size()) return false;
    if (!objectPositions.empty() && objectPositions.size() != positions.size()) return false;
    return std::all_of(indices.begin(), indices.end(),
                       [&](std::uint32_t i) { return i < positions.size(); });
}

std::size_t Snapshot::triangleCount() const {
    std::size_t n = 0;
    for (const auto& m : meshes) n += m.triangleCount();
    for (const auto& o : instanced) n += o.source.triangleCount();
    return n;
}

std::size_t Snapshot::visibleTriangleCount() const {
    std::size_t n = 0;
    for (const auto& m : meshes) n += m.triangleCount();
    for (const auto& o : instanced) n += o.source.triangleCount() * o.transforms.size();
    return n;
}

std::size_t Snapshot::instanceCount() const {
    std::size_t n = 0;
    for (const auto& o : instanced) n += o.transforms.size();
    return n;
}

std::string namesText(std::span<const std::string> names) {
    constexpr std::size_t kMost = 12;
    std::string out;
    for (std::size_t i = 0; i < std::min(names.size(), kMost); ++i) {
        out += (i == 0 ? "" : ", ") + names[i];
    }
    return names.size() > kMost ? fmt::format("{} and {} more", out, names.size() - kMost) : out;
}

bool rasterOwnedEntity(const scene::Entity& entity, bool skinned) {
    if (entity.style == scene::MeshStyle::Water || entity.style == scene::MeshStyle::Grid) return true;
    if (entity.material.alphaMode == scene::AlphaMode::Blend) return true;
    // ADR-3345: a surface shader's model is not drawn as glass, so the raster has it among its opaque surfaces, which a
    // traced frame stands in for.
    return !skinned && entity.material.refraction.enabled() && entity.surfaceShader == 0;
}

bool rasterOwnedProcedural(const scene::ProceduralGeometry& procedural) {
    return procedural.material.refraction.enabled();
}

Snapshot buildSnapshot(const scene::Scene& scene, const scene::Scene* previous, double renderTime,
                       const SnapshotOptions& options) {
    Snapshot snap;
    const bool hybrid = options.rasterOwnedPassThrough;
    // ADR-2252: what the raster draws itself in a hybrid job, said as Composited there and as Unsupported in a trace.
    const Support rasterSide = hybrid ? Support::Composited : Support::Unsupported;
    const auto rasterDetail = [&](std::string traced) {
        return hybrid ? std::string("drawn by the raster at the traced depth (traced-opaque mode); traced reflections, "
                                    "refractions and GI do not see it")
                      : traced;
    };
    int rasterOwnedEntities = 0;
    int rasterOwnedProcedurals = 0;
    snap.renderTime = renderTime;
    // ADR-2246: the programs, and each name resolved once so a hit does not look a string up.
    snap.programs = scene.materialPrograms;
    const auto programIndex = [&](const std::string& name) -> int {
        if (name.empty()) return -1;
        for (std::size_t i = 0; i < snap.programs.size(); ++i) {
            if (snap.programs[i].name == name) return static_cast<int>(i);
        }
        return -1;
    };
    snap.camera = scene.camera;
    if (previous != nullptr) {
        snap.hasMotion = true;
        snap.previousCamera = previous->camera;
    }
    snap.textures = scene.textures;

    // Environment (ADR-2240): the map when there is one, never a substitute for it.
    snap.environment = Environment::build(scene.environment, scene.lights, snap.textures);
    switch (snap.environment.lighting()) {
    case Environment::Lighting::Map:
        snap.capabilities.note("environment map", Support::Full,
                               fmt::format("{}x{} HDR map, importance-sampled, at environmentIntensity and "
                                           "environmentRotation; the camera sees it at skyIntensity and skyTint",
                                           snap.environment.mapWidth(), snap.environment.mapHeight()),
                               1);
        break;
    case Environment::Lighting::AnalyticSky:
        snap.capabilities.note("analytic sky", Support::Full,
                               "scene::skyRadiance, the same model shaders/environment.wgsl draws", 1);
        break;
    case Environment::Lighting::Background: break;
    }
    // ADR-2258: with no IBL (no map, no analytic sky) the raster adds a constant blue hemisphere to every lit surface
    // (pbr_shade.wgsl's fallback, ADR-1882) unless the scene turns it off or authored reflection bands replace it. It
    // is a shading term, not light, and the trace has only the background: said, not silently dropped.
    if (snap.environment.lighting() == Environment::Lighting::Background && scene.environment.fallbackAmbient &&
        !scene.environment.bands.enabled) {
        snap.capabilities.note("fallback ambient", Support::Unsupported,
                               "the raster's constant hemisphere for a scene with no IBL (ADR-1882) is a shading term, "
                               "not light: the trace is lit by the background colour only. Set "
                               "environment.fallbackAmbient false for parity",
                               1);
    }
    if (scene.environment.environmentMap != scene::kInvalidTexture &&
        snap.environment.lighting() != Environment::Lighting::Map) {
        snap.capabilities.note("environment map", Support::Unsupported,
                               "the scene names an environment map that is not a loaded HDR texture; the raster does "
                               "not use it either",
                               1);
    }

    // Renderer-level caveats, printed on every render whatever the scene holds. This one is here
    // rather than only in ADR-352 because the ADR is not where somebody debugging an unexpectedly
    // bright interior would think to look, and the startup log is.
    snap.capabilities.caveat(
        "the glTF metallic-roughness BRDF is kept faithful to the specification (ADR-352), and the "
        "specification's model GAINS energy at grazing angles: up to 1.68x directional albedo on a "
        "bright, smooth, non-metallic surface. It compounds per bounce. If an interior render looks "
        "inexplicably bright, check this first.");

    snap.lights = scene.lights;
    // ADR-2248: the effect-light pool (ADR-703, LIGHTMOD) as `SceneRenderer::updateLights` appends it -- unshadowed
    // point lights after the scene's own, while the raster's light list has room (kMaxSceneLights, 256).
    int effectLights = 0;
    {
        constexpr std::size_t kMaxSceneLights = 256; // rendering/light_data.hpp; the tracer links no renderer
        std::size_t enabled = static_cast<std::size_t>(
            std::count_if(scene.lights.begin(), scene.lights.end(), [](const scene::PunctualLight& l) { return l.enabled; }));
        const world::EffectLightFrame& pool = scene.entityFx.lights;
        const std::uint32_t count = std::min<std::uint32_t>(pool.count, world::kEffectLightBudget);
        for (std::uint32_t i = 0; i < count && enabled < kMaxSceneLights; ++i, ++enabled) {
            const world::EffectLight& in = pool.lights[i];
            scene::PunctualLight out;
            out.type = scene::PunctualLight::Type::Point;
            out.role = scene::PunctualLight::Role::Practical;
            out.position = in.position;
            out.color = in.color;
            out.intensity = in.intensity;
            out.range = std::max(in.range, 0.01f);
            out.castsShadow = false;
            out.contactShadow = false;
            out.volumetricStrength = in.volumetric;
            out.enabled = true;
            snap.lights.push_back(out);
            ++effectLights;
        }
    }
    snap.lightEmission.reserve(snap.lights.size());
    for (const auto& l : snap.lights) snap.lightEmission.push_back(lightEmission(l));
    int directional = 0;
    int directionalSized = 0; // ADR-2491
    int punctual = 0;
    int area = 0;
    for (const auto& l : scene.lights) {
        if (!l.enabled) continue;
        switch (l.type) {
        case scene::PunctualLight::Type::Directional:
            ++directional;
            if (l.angularRadius > 0.0f) ++directionalSized;
            break;
        case scene::PunctualLight::Type::Point:
        case scene::PunctualLight::Type::Spot: ++punctual; break;
        default: ++area; break;
        }
    }
    if (directional > directionalSized) {
        snap.capabilities.note("directional light", Support::Full, "sampled as a delta direction", directional - directionalSized);
    }
    if (directionalSized > 0) {
        snap.capabilities.note("directional light with an angular radius", Support::Full,
                               "sampled over its cone, so its shadows soften with distance (ADR-2491)", directionalSized);
    }
    if (area > 0) snap.capabilities.note("area light", Support::Full, "sampled over the emitter", area);
    if (punctual > 0) {
        snap.capabilities.note("point / spot light", Support::Degraded,
                               "treated as a delta position, so its shadow is hard; the realtime path softens it",
                               punctual);
    }

    // ---- geometry -------------------------------------------------------------------------------
    int skippedInvisible = 0;
    int skippedNoMesh = 0;
    int skippedSkinned = 0;
    int water = 0;
    int grid = 0;
    int degenerate = 0;
    int motionMismatched = 0;

    for (std::uint32_t ei = 0; ei < scene.entities.size(); ++ei) {
        const scene::Entity& e = scene.entities[ei];

        if (!e.visible) { ++skippedInvisible; continue; }
        if (e.mesh == scene::kInvalidMesh || e.mesh >= scene.meshes.size()) { ++skippedNoMesh; continue; }

        // NOTE: `cameraCulled` is deliberately NOT consulted. It means "outside the realtime
        // camera's frustum", and off-screen geometry still casts shadows and still bounces light
        // into the frame. Inheriting it would be the ADR-146 mistake in a new place.

        const scene::MeshData& src = scene.meshes[e.mesh];

        // Skinning. A rig whose palette is empty has not been evaluated this frame -- usually
        // `SkinnedRig::cullDistance` froze it -- and its bind pose is not where the character is.
        // Refusing is better than drawing it in the wrong place (spec section 87).
        const std::vector<glm::mat4>* palette = nullptr;
        if (e.rig != scene::kInvalidRig) {
            if (e.rig >= scene.rigs.size() || scene.rigs[e.rig].palette.empty() || src.skin.empty()) {
                ++skippedSkinned;
                continue;
            }
            palette = &scene.rigs[e.rig].palette;
        }
        if (src.vertices.empty() || src.indices.size() < 3) { ++degenerate; continue; }
        // ADR-2252: in a hybrid job the raster draws this surface over the traced frame; rays pass through it here.
        if (hybrid && rasterOwnedEntity(e, palette != nullptr)) { ++rasterOwnedEntities; continue; }

        if (e.style == scene::MeshStyle::Water) ++water;
        if (e.style == scene::MeshStyle::Grid) ++grid;

        TriangleMesh out;
        out.entityIndex = ei;
        out.entityName = e.name;
        out.material = e.material;
        // ADR-903/2246: the entity's emission lane (its node's emissiveBoost), applied after the program.
        out.emissionGain = e.emissionGain;
        out.program = programIndex(e.material.program);

        const glm::mat4 m = e.transform.matrix();
        const glm::mat3 nm = normalMatrix(m);

        out.objectToWorld = m;
        out.mirrored = glm::determinant(glm::mat3(m)) < 0.0f;
        out.deforming = palette != nullptr;
        out.positions.reserve(src.vertices.size());
        out.objectPositions.reserve(src.vertices.size());
        out.localPositions.reserve(src.vertices.size());
        out.normals.reserve(src.vertices.size());
        const bool hasUv = true; // scene::Vertex always carries a uv; it is zero when unauthored
        if (hasUv) out.uvs.reserve(src.vertices.size());

        // Morph targets: the targets the raster blends this frame (the same choice), before the skin.
        const auto activeMorphs = [](const scene::Scene& from, const scene::Entity& entity,
                                     std::array<scene::ActiveMorph, scene::kMaxActiveMorphTargets>& out) {
            if (entity.rig >= from.rigs.size() || entity.mesh >= from.meshes.size() ||
                entity.morphFirst == scene::Entity::kNoMorph || !from.meshes[entity.mesh].morphed()) {
                return std::uint32_t{0};
            }
            const std::vector<float>& weights = from.rigs[entity.rig].pose.weights;
            const std::uint32_t count = from.meshes[entity.mesh].morph.count;
            if (std::size_t{entity.morphFirst} + count > weights.size()) {
                return std::uint32_t{0};
            }
            return scene::activeMorphTargets(std::span<const float>(weights.data() + entity.morphFirst, count), out);
        };
        std::array<scene::ActiveMorph, scene::kMaxActiveMorphTargets> morphs{};
        const std::uint32_t morphCount = palette != nullptr ? activeMorphs(scene, e, morphs) : 0;
        out.deforming = out.deforming || morphCount > 0;
        for (std::size_t vi = 0; vi < src.vertices.size(); ++vi) {
            const scene::Vertex& v = src.vertices[vi];
            glm::vec3 pos = v.position;
            glm::vec3 nrm = v.normal;
            if (morphCount > 0) {
                scene::morphVertex(src, std::span<const scene::ActiveMorph>(morphs.data(), morphCount), vi, pos, nrm);
            }
            if (palette != nullptr && vi < src.skin.size()) {
                const glm::mat4 sk = skinMatrix(src.skin[vi], *palette);
                pos = glm::vec3(sk * glm::vec4(pos, 1.0f));
                // The skin matrix can scale and shear, so the normal takes its inverse transpose
                // too. Using the matrix directly shears the shading and looks like a BSDF fault.
                nrm = glm::inverseTranspose(glm::mat3(sk)) * nrm;
            }
            out.objectPositions.push_back(pos);
            out.localPositions.push_back(v.position); // bind space (pbr_skinned.wgsl), ADR-2246
            out.positions.push_back(glm::vec3(m * glm::vec4(pos, 1.0f)));
            const glm::vec3 n = nm * nrm;
            const float len = glm::length(n);
            out.normals.push_back(len > 1e-12f ? n / len : glm::vec3(0.0f, 1.0f, 0.0f));
            out.uvs.push_back(v.uv);
        }
        out.indices = src.indices;

        if (!out.valid()) { ++degenerate; continue; }
        if (e.surfaceShader != 0 && palette == nullptr) {
            snap.drawnPlain.push_back(e.materialName.empty() ? e.name : fmt::format("{} ({})", e.name, e.materialName));
        }

        // Previous-frame positions for the motion AOV. Matched by entity index, then verified by
        // vertex count: an index that now names a different object would otherwise produce a
        // confident, meaningless vector.
        if (previous != nullptr && ei < previous->entities.size()) {
            const scene::Entity& pe = previous->entities[ei];
            if (pe.mesh != scene::kInvalidMesh && pe.mesh < previous->meshes.size()) {
                const scene::MeshData& psrc = previous->meshes[pe.mesh];
                if (psrc.vertices.size() == src.vertices.size()) {
                    const glm::mat4 pm = pe.transform.matrix();
                    const std::vector<glm::mat4>* ppalette = nullptr;
                    if (pe.rig != scene::kInvalidRig && pe.rig < previous->rigs.size() &&
                        !previous->rigs[pe.rig].palette.empty() && !psrc.skin.empty()) {
                        ppalette = &previous->rigs[pe.rig].palette;
                    }
                    out.previousPositions.reserve(psrc.vertices.size());
                    std::array<scene::ActiveMorph, scene::kMaxActiveMorphTargets> pmorphs{};
                    const std::uint32_t pmorphCount = ppalette != nullptr ? activeMorphs(*previous, pe, pmorphs) : 0;
                    for (std::size_t vi = 0; vi < psrc.vertices.size(); ++vi) {
                        glm::vec3 pos = psrc.vertices[vi].position;
                        if (pmorphCount > 0) {
                            glm::vec3 unused = psrc.vertices[vi].normal;
                            scene::morphVertex(psrc, std::span<const scene::ActiveMorph>(pmorphs.data(), pmorphCount),
                                               vi, pos, unused);
                        }
                        if (ppalette != nullptr && vi < psrc.skin.size()) {
                            pos = glm::vec3(skinMatrix(psrc.skin[vi], *ppalette) * glm::vec4(pos, 1.0f));
                        }
                        out.previousPositions.push_back(glm::vec3(pm * glm::vec4(pos, 1.0f)));
                    }
                } else {
                    ++motionMismatched;
                }
            }
        }

        snap.meshes.push_back(std::move(out));
    }

    if (!snap.drawnPlain.empty()) {
        snap.capabilities.note("surface shader", Support::Unsupported,
                               "a surface shader runs only in the raster renderer: traced with the model's own material: " +
                                   namesText(snap.drawnPlain),
                               static_cast<int>(snap.drawnPlain.size()));
    }
    if (skippedInvisible > 0) {
        snap.capabilities.note("invisible entity", Support::Full, "not drawn, as the scene asks", skippedInvisible);
    }
    if (skippedNoMesh > 0) {
        snap.capabilities.note("entity with no mesh", Support::Full, "nothing to intersect", skippedNoMesh);
    }
    if (skippedSkinned > 0) {
        snap.capabilities.note("unposed rig", Support::Unsupported,
                               "the rig has no evaluated joint palette this frame (usually "
                               "SkinnedRig::cullDistance froze it), and its bind pose is not where the "
                               "character is; set cullDistance and updateHz to 0 for an offline trace",
                               skippedSkinned);
    }
    if (motionMismatched > 0) {
        snap.capabilities.note("motion: mesh changed", Support::Degraded,
                               "this mesh's vertex count differs between the two frames, so its "
                               "vertices cannot be paired and it has no motion vector; it is left at "
                               "zero rather than given a plausible wrong one",
                               motionMismatched);
    }
    if (degenerate > 0) {
        snap.capabilities.note("degenerate mesh", Support::Unsupported, "empty or malformed index/vertex data", degenerate);
    }
    if (water > 0 && !hybrid) {
        snap.capabilities.note("water surface", Support::Degraded,
                               "the mesh is a flat CPU sheet; ripples, swell, foam and refraction live in "
                               "shaders/water.wgsl and are not reproduced",
                               water);
    }
    if (grid > 0 && !hybrid) {
        snap.capabilities.note("grid-styled entity", Support::Degraded,
                               "MeshStyle::Grid is a shader look; shaded as an ordinary surface", grid);
    }

    // ---- what exists in the scene and cannot be reached at all ------------------------------------
    if (rasterOwnedEntities > 0) {
        snap.capabilities.note("raster-owned surface", Support::Composited,
                               "alpha-blended, water, grid-styled or refractive: passed through by every ray and drawn "
                               "by the raster over the traced frame (ADR-2252); traced reflections and GI do not see it",
                               rasterOwnedEntities);
    }
    if (!scene.particles.empty()) {
        snap.capabilities.note("particle system", rasterSide,
                               rasterDetail("GPU-only by construction (src/scene/particles.hpp): the CPU holds settings "
                                            "and the simulation lives in compute shaders, so no positions exist to "
                                            "intersect"),
                               static_cast<int>(scene.particles.size()));
    }
    // ADR-1117: a generator's records exist only on the GPU, for the window of the realtime camera; the
    // tracer has no records to intersect. Said here, never dropped silently -- bake the region to points
    // (Composition::bakeGeneratorToPoints) to trace it.
    {
        int generators = 0;
        for (const scene::ProceduralGeometry& proc : scene.procedurals) {
            generators += proc.isGenerator() && proc.visible ? 1 : 0;
        }
        if (generators > 0) {
            snap.capabilities.note("generator distribution", Support::Unsupported,
                                   std::string("its records are written by a GPU kernel per frame and exist only on the "
                                               "GPU (ADR-1117); bake the region to points to trace it") +
                                       (hybrid ? "; absent from the hybrid too, whose traced frame replaces the "
                                                 "raster's procedural draw"
                                               : ""),
                                   generators);
        }
    }
    // ADR-1119/1120: a simulated grid (agents included) is GPU state stepped on the timeline; the tracer
    // samples no fields, so whatever a grid drives (effectors, emission, volumes) is traced undriven.
    if (!scene.fields.grids.empty()) {
        snap.capabilities.note("simulated grid", Support::Unsupported,
                               "GPU state stepped on the timeline (ADR-032/1119/1120); the tracer samples no "
                               "fields, so what the grid drives is traced at rest",
                               static_cast<int>(scene.fields.grids.size()));
    }
    // ADR-1143: a material's thin film and anisotropy are terms of the realtime lit shader only. The
    // tracer's BSDF (bsdf.hpp) has neither, so such a surface is traced as its bare material: no temper
    // colour, an isotropic highlight. Said here rather than dropped silently.
    {
        int thinFilm = 0;
        int anisotropic = 0;
        // ADR-2243: the material fields coverage.cpp lists as unsupported, counted where the frame has them.
        int programs = 0;
        int transparent = 0;
        int masked = 0;
        int normalMapped = 0;
        int toon = 0;
        int wire = 0;
        int refractive = 0;
        int regions = 0;
        int transparentProcedural = 0;
        int heightMapped = 0;
        const auto count = [&](const scene::Material& m) {
            heightMapped += m.heightTexture.valid() && m.heightDepth > 0.0f ? 1 : 0;
            thinFilm += m.thinFilm.enabled() ? 1 : 0;
            anisotropic += m.anisotropy.enabled() ? 1 : 0;
            programs += m.program.empty() ? 0 : 1;
            transparent += m.alphaMode == scene::AlphaMode::Blend ? 1 : 0;
            masked += m.alphaMode == scene::AlphaMode::Mask ? 1 : 0;
            normalMapped += m.normalTexture.valid() ? 1 : 0;
            toon += m.toon.enabled() ? 1 : 0;
            wire += m.wire.enabled() ? 1 : 0;
            refractive += m.refraction.enabled() ? 1 : 0;
            regions += m.regions.enabled() ? 1 : 0;
        };
        for (const scene::Entity& e : scene.entities) {
            if (e.visible) count(e.material);
        }
        for (const scene::ProceduralGeometry& proc : scene.procedurals) {
            if (proc.visible) count(proc.material);
            transparentProcedural += proc.visible && proc.material.alphaMode == scene::AlphaMode::Blend ? 1 : 0;
        }
        for (const scene::SdfObject& sdf : scene.sdfs) {
            if (sdf.visible) count(sdf.material);
        }
        if (heightMapped > 0) {
            snap.capabilities.note("height-mapped material", Support::Degraded,
                                   "no parallax (ADR-3147): traced as the flat surface with its normal map",
                                   heightMapped);
        }
        if (thinFilm > 0) {
            snap.capabilities.note("thin-film material", Support::Degraded,
                                   "the BSDF has no thin-film term (ADR-1143): traced as the bare material, "
                                   "without its interference colour",
                                   thinFilm);
        }
        if (anisotropic > 0) {
            snap.capabilities.note("anisotropic material", Support::Degraded,
                                   "the BSDF's GGX lobe is isotropic (ADR-1143): the highlight is not stretched",
                                   anisotropic);
        }
        if (programs > 0) {
            snap.capabilities.note("material program", Support::Full,
                                   "evaluated per hit through scene::evaluateMaterialProgram, in the lit shader's order "
                                   "(ADR-2246), at the frame's render clock",
                                   programs);
        }
        if (transparent > 0 && !hybrid) {
            snap.capabilities.note("alpha-blended material", Support::Unsupported,
                                   "alpha blend is not traced (stochastic transparency is not built): the surface is "
                                   "opaque",
                                   transparent);
        }
        if (transparentProcedural > 0 && hybrid) {
            snap.capabilities.note("alpha-blended procedural", Support::Degraded,
                                   "the raster draws a procedural's Blend material opaque, so the hybrid traces it "
                                   "opaque too",
                                   transparentProcedural);
        }
        if (masked > 0) {
            snap.capabilities.note("alpha-masked material", Support::Full,
                                   "rays pass through texels below the cutoff, shadow rays included (ADR-2251); the "
                                   "raster's distance fade of the cutoff is not applied",
                                   masked);
        }
        if (normalMapped > 0) {
            snap.capabilities.note("normal map", Support::Full,
                                   "the raster's cotangent frame from the triangle's own uv gradient (ADR-2251)",
                                   normalMapped);
        }
        if (toon > 0) {
            snap.capabilities.note("toon material", Support::Unsupported,
                                   "cel lighting is a raster shading model: traced as the glTF BRDF", toon);
        }
        if (wire > 0) {
            snap.capabilities.note("wire lines", Support::Unsupported, "edge lines are a raster pass: not drawn", wire);
        }
        if (refractive > 0 && !hybrid) {
            snap.capabilities.note("refractive material", Support::Unsupported,
                                   "no transmission: traced opaque", refractive);
        }
        if (regions > 0) {
            snap.capabilities.note("surface regions", Support::Degraded,
                                   "per-region temper and polish (ADR-1149) are not applied", regions);
        }
    }
    // ADR-1151..1153: the reflection-only bands, an SDF material's engraving and flake particles are terms of the
    // realtime shaders only.
    if (scene.environment.bands.enabled) {
        snap.capabilities.note("reflection bands", Support::Unsupported,
                               "the environment's reflection-only bands (ADR-1151) are not in the tracer's "
                               "environment: surfaces lit only by them trace dark",
                               static_cast<int>(scene.environment.bands.strips.size()));
    }
    {
        int engraved = 0;
        for (const scene::SdfObject& sdf : scene.sdfs) {
            engraved += sdf.visible && sdf.material.engraving.enabled() ? 1 : 0;
        }
        if (engraved > 0) {
            snap.capabilities.note("engraved material", Support::Degraded,
                                   "the guilloche engraving (ADR-1152) is a shading term of the raymarch: traced "
                                   "as the smooth surface",
                                   engraved);
        }
    }
    // ---- procedural scatter ----------------------------------------------------------------
    //
    // The realtime renderer resolves these with `scene::makeSourceMesh` on the CPU and then
    // instances them on the GPU; the tracer calls the same function, so the two agree about what
    // the object IS. LOD level 0 always: rungs 2 and 3 are camera-facing billboards and a billboard
    // in a path trace is a flat card lit from the wrong direction.
    int proceduralInstances = 0;
    int proceduralFailed = 0;
    for (std::size_t pi = 0; pi < scene.procedurals.size(); ++pi) {
        const scene::ProceduralGeometry& proc = scene.procedurals[pi];
        if (!proc.visible || proc.instances.empty()) continue; // hidden: the raster draws none of it
        if (hybrid && rasterOwnedProcedural(proc)) { ++rasterOwnedProcedurals; continue; }

        auto sourceMesh = scene::makeSourceMesh(proc.source);
        if (!sourceMesh) {
            ++proceduralFailed;
            continue;
        }
        const scene::MeshData& src = *sourceMesh;
        if (src.vertices.empty() || src.indices.size() < 3) {
            ++proceduralFailed;
            continue;
        }

        // The instance transform is composed exactly as shaders/procedural.wgsl composes it --
        // `inst.position + quatRotate(inst.rotation, p * inst.scale)`, under the object model, which the raster passes
        // as the IDENTITY (scene_renderer.cpp `procedurals_->update(..., identity, ...)`) --
        // and NOT with `ProceduralGeometry::instanceMatrix`, which derives placement from the
        // distribution by contract and never reads `instances[i]`. The realtime renderer uploads
        // `object.instances` (procedural_renderer.cpp:1418), so that is what the tracer must read
        // or the two renderers draw different worlds. Measured the hard way: `instanceMatrix` put
        // twelve cubes spanning 22 m into a 7 m span.
        //
        // The records are WORLD space: generation composes `distributionTransform` onto every placement
        // (procedural.cpp generateCloud; ADR-2138 re-transforms them on a move the same way). Until ADR-2241 this
        // composed `distributionTransform` again, which was invisible while it was the identity (every unit test,
        // Glowmere's scatter) and moved every bobbing island, vehicle and moved node in Neon Dreams.
        const glm::mat4 sourceXf = proc.sourceTransform.matrix();

        InstancedObject obj;
        obj.name = proc.name.empty() ? fmt::format("procedural[{}]", pi) : proc.name;
        obj.source.entityIndex = static_cast<std::uint32_t>(pi);
        obj.source.pickSpace = scene::PickSpace::Procedural;
        obj.source.entityName = obj.name;
        obj.source.material = proc.material;
        obj.source.emissionGain = proc.emissionGain; // ADR-903/905, applied after the program (ADR-2246)
        obj.source.emissionHue = proc.emissionHue;
        obj.source.program = programIndex(proc.material.program);
        // procedural_renderer.cpp `u.chroma`: the living chroma (ADR-057) and the variation switch (ADR-904).
        {
            const auto& mv = proc.materialVariation;
            if (mv.chromaDrift > 0.0f && mv.chromaDriftScale > 1e-3f) {
                obj.chroma = glm::vec4(mv.chromaDrift, wind::kTau / mv.chromaDriftScale, wind::kTau * mv.chromaDriftSpeed,
                                       0.0f);
            }
            if (obj.source.program >= 0) {
                const scene::MaterialProgram& prog = snap.programs[static_cast<std::size_t>(obj.source.program)];
                if (prog.writesEmission() && !prog.emissionReadsInstance()) obj.chroma.w = 1.0f;
            }
        }
        obj.records = proc.instances;
        // The source keeps OBJECT space. `sourceTransform` is folded in here because it is the same
        // for every instance; everything that differs per copy stays in the transform.
        const glm::mat3 srcNormal = normalMatrix(sourceXf);
        obj.source.positions.reserve(src.vertices.size());
        obj.source.normals.reserve(src.vertices.size());
        obj.source.uvs.reserve(src.vertices.size());
        for (const scene::Vertex& v : src.vertices) {
            obj.source.positions.push_back(glm::vec3(sourceXf * glm::vec4(v.position, 1.0f)));
            obj.source.localPositions.push_back(v.position); // procedural.wgsl `out.localPos = in.position`
            const glm::vec3 n = srcNormal * v.normal;
            const float len = glm::length(n);
            obj.source.normals.push_back(len > 1e-12f ? n / len : glm::vec3(0.0f, 1.0f, 0.0f));
            obj.source.uvs.push_back(v.uv);
        }
        obj.source.indices = src.indices;
        if (!obj.source.valid()) { ++proceduralFailed; continue; }

        obj.transforms.reserve(proc.instances.size());
        obj.normalMatrices.reserve(proc.instances.size());
        for (const spatial::InstanceRecord& rec : proc.instances) {
            const glm::quat q{rec.rotation.w, rec.rotation.x, rec.rotation.y, rec.rotation.z};
            const glm::mat4 xf = glm::translate(glm::mat4(1.0f), glm::vec3(rec.position)) *
                                 glm::mat4_cast(q) *
                                 glm::scale(glm::mat4(1.0f), glm::vec3(rec.scale));
            obj.transforms.push_back(xf);
            obj.normalMatrices.push_back(normalMatrix(xf));
        }
        proceduralInstances += static_cast<int>(obj.transforms.size());
        snap.instanced.push_back(std::move(obj));
    }
    if (rasterOwnedProcedurals > 0) {
        snap.capabilities.note("refractive procedural", Support::Composited,
                               "passed through by every ray and drawn by the raster's refraction phase over the traced "
                               "frame (ADR-2252)",
                               rasterOwnedProcedurals);
    }
    if (proceduralInstances > 0) {
        snap.capabilities.note("procedural instance", Support::Degraded,
                               "drawn as Embree instances, so the geometry is stored once; deformers "
                               "and effectors are still not applied, and LOD rung 0 is always used",
                               proceduralInstances);
    }
    if (proceduralFailed > 0) {
        snap.capabilities.note("procedural source", Support::Unsupported,
                               "scene::makeSourceMesh could not produce geometry for this object",
                               proceduralFailed);
    }
    // ADR-2252: a Mesh-mode SDF's surface-nets mesh (SdfObject::mesh), drawn by the raster as an ordinary entity mesh
    // under the object's transform (sdf_renderer.cpp). The coverage table said it was traced and nothing traced it.
    {
        int meshed = 0;
        for (std::uint32_t si = 0; si < scene.sdfs.size(); ++si) {
            const scene::SdfObject& sdf = scene.sdfs[si];
            if (!sdf.visible || sdf.renderMode != scene::SdfRenderMode::Mesh) continue;
            const scene::MeshData& src = sdf.mesh;
            if (src.vertices.empty() || src.indices.size() < 3) continue;
            TriangleMesh out;
            out.entityIndex = si;
            out.pickSpace = scene::PickSpace::Sdf;
            out.entityName = sdf.name;
            out.material = sdf.material;
            out.emissionGain = sdf.emissionGain;
            out.program = programIndex(sdf.material.program);
            const glm::mat4 m = sdf.transform.matrix();
            const glm::mat3 nm = normalMatrix(m);
            out.objectToWorld = m;
            out.mirrored = glm::determinant(glm::mat3(m)) < 0.0f;
            for (const scene::Vertex& v : src.vertices) {
                out.objectPositions.push_back(v.position);
                out.localPositions.push_back(v.position);
                out.positions.push_back(glm::vec3(m * glm::vec4(v.position, 1.0f)));
                const glm::vec3 n = nm * v.normal;
                const float len = glm::length(n);
                out.normals.push_back(len > 1e-12f ? n / len : glm::vec3(0.0f, 1.0f, 0.0f));
                out.uvs.push_back(v.uv);
            }
            out.indices = src.indices;
            if (!out.valid()) continue;
            snap.meshes.push_back(std::move(out));
            ++meshed;
        }
        if (meshed > 0) {
            snap.capabilities.note("SDF object (mesh)", Support::Full,
                                   "its surface-nets mesh, as the raster draws it; the raymarch look terms (edge, rim, "
                                   "surfaces) are not applied",
                                   meshed);
        }
    }
    if (!scene.sdfs.empty()) {
        int raymarch = 0;
        for (const auto& s : scene.sdfs) {
            if (s.renderMode != scene::SdfRenderMode::Mesh) ++raymarch;
        }
        if (raymarch > 0) {
            snap.capabilities.note("SDF object (raymarch)", Support::Unsupported,
                                   std::string("no triangles exist in Raymarch mode; spatial::SdfTree is CPU-evaluable "
                                               "but sphere tracing is a separate integrator path") +
                                       (hybrid ? "; absent from the hybrid too, whose traced frame replaces the raster's "
                                                 "SDF draws"
                                               : ""),
                                   raymarch);
        }
    }
    if (scene.environment.volumeDensity > 0.0f) {
        snap.capabilities.note("volumetrics", rasterSide,
                               rasterDetail("participating media are a stated non-goal for now (spec section 72)"), 1);
    }

    // ---- the rest of the scene the tracer does not represent (ADR-2243; pathtrace/coverage.cpp) ----------
    const auto unsupported = [&](bool present, std::string feature, std::string detail, int count) {
        if (present) snap.capabilities.note(std::move(feature), Support::Unsupported, std::move(detail), count);
    };
    // ADR-2252: what the raster still draws around a traced frame in a hybrid job; unsupported in a trace.
    const auto rasterDrawn = [&](bool present, std::string feature, std::string detail, int count) {
        if (present) snap.capabilities.note(std::move(feature), rasterSide, rasterDetail(std::move(detail)), count);
    };
    rasterDrawn(scene.clouds.active(), "clouds",
                "Cloud Environment v2 (sea, lobes, glows, beams) is a GPU ray march with no CPU density: absent",
                static_cast<int>(scene.clouds.lobes.size() + scene.clouds.farLobes.size()) +
                    (scene.clouds.sea.enabled ? 1 : 0));
    rasterDrawn(scene.ecosystem.active(), "ecosystem environment", "GPU emitters and splats (ADR-1200): absent", 1);
    rasterDrawn(scene.astral.active(), "astral environment", "GPU particles (ADR-1221): absent", 1);
    rasterDrawn(scene.meshWire.active(), "mesh wire", "a blended line pass (ADR-1862): absent",
                static_cast<int>(scene.meshWire.targets.size()));
    unsupported(scene.corruption.active(), "corruption", "a raster vertex and shading term (ADR-1873): absent",
                static_cast<int>(scene.corruption.targets.size()));
    unsupported(scene.portal.active() || scene.portalClip != glm::vec4(0.0f), "portal",
                "another world through an opening, and its clip plane (ADR-1879): absent", 1);
    rasterDrawn(scene.temporal.anyEnabled(), "temporal effects", "frame echo and the temporal family are raster post",
                1);
    unsupported(!scene.presses.now.empty(), "plants pressed aside", "a raster vertex term (ADR-3235): they stand upright",
                static_cast<int>(scene.presses.now.size()));
    unsupported(!scene.answers.glows.empty() || !scene.answers.bursts.empty() || !scene.answers.ripples.empty(), "responses to touch",
                "the glows, specks and water rings where something is touched are left out",
                static_cast<int>(scene.answers.glows.size() + scene.answers.bursts.size() + scene.answers.ripples.size()));
    unsupported(scene.waves.count > 0, "wave effect", "a surface term of the lit pass (ADR-207): absent",
                static_cast<int>(scene.waves.count));
    rasterDrawn(scene.atmospherics.cometCount + scene.atmospherics.auroraCount + scene.atmospherics.mediumCount > 0,
                "atmospherics", "comets, auroras and placed media: absent",
                static_cast<int>(scene.atmospherics.cometCount + scene.atmospherics.auroraCount +
                                 scene.atmospherics.mediumCount));
    rasterDrawn(scene.distortion.count > 0, "distortion", "screen-space distortion: absent",
                static_cast<int>(scene.distortion.count));
    unsupported(scene.pulses.count > 0, "shockwave pulse",
                "the fronts displace vertices and add light in the raster's shaders (ADR-2124): absent",
                static_cast<int>(scene.pulses.count));
    if (effectLights > 0) {
        snap.capabilities.note("effect light", Support::Degraded,
                               "the effect-light pool (ADR-703) traced as the raster appends it: unshadowed point "
                               "lights; like every point light its shadow (none) and falloff match, its softness not",
                               effectLights);
    }
    unsupported(!scene.entityFx.empty(), "entity effect lane",
                "Glow, Pulse and Bloom Source lanes (ADR-703) are raster shading terms: absent",
                static_cast<int>(scene.entityFx.records.size()) - 1);
    rasterDrawn(!scene.ribbons.empty(), "ribbon", "camera-facing strips: absent",
                static_cast<int>(scene.ribbons.strips.size()));
    rasterDrawn(scene.stars.on, "stars", "the Stars effect's field is drawn by the background pass: absent", 1);
    rasterDrawn(!scene.shells.empty(), "shell", "analytic proxy shells: absent",
                static_cast<int>(scene.shells.instances.size()));
    snap.capabilities.caveat(
        hybrid ? "the camera is a pinhole at the camera's pose and field of view; the raster clips the traced frame at "
                 "its near and far planes, and its post chain (exposure, bloom, grade, depth of field, camera motion "
                 "blur, tone map) runs over the composite"
               : "the camera is a pinhole at the camera's pose and field of view: its near plane, depth of field and "
                 "motion blur are not modelled, and the output is scene-linear radiance with no exposure, bloom, grade "
                 "or tone map");

    for (const TriangleMesh& m : snap.meshes) snap.hasAlphaMask |= m.material.alphaMode == scene::AlphaMode::Mask;
    for (const InstancedObject& o : snap.instanced) {
        snap.hasAlphaMask |= o.source.material.alphaMode == scene::AlphaMode::Mask;
    }

    // ---- what each material program this frame uses leaves at rest (ADR-2246) --------------------------------
    {
        std::vector<int> used;
        for (const TriangleMesh& m : snap.meshes) {
            if (m.program >= 0) used.push_back(m.program);
        }
        for (const InstancedObject& o : snap.instanced) {
            if (o.source.program >= 0) used.push_back(o.source.program);
        }
        std::sort(used.begin(), used.end());
        used.erase(std::unique(used.begin(), used.end()), used.end());
        for (const int pi : used) {
            for (const std::string& gap : programGaps(snap.programs[static_cast<std::size_t>(pi)])) {
                snap.capabilities.note("program " + gap, Support::Degraded,
                                       "no ray-traced value: given the neutral one (0, or the flat normal), so the "
                                       "program's use of it is at rest",
                                       1);
            }
        }
    }

    // ---- emitters (ADR-2247) ---------------------------------------------------------------------
    //
    // A surface can emit when its factor does or its program writes emission (ADR-2246): which of its points
    // actually do is answered at the sampled point by the same shading a hit uses, so a program that lights one
    // window in three costs samples on the dark two but never biases the image. Collected after the geometry,
    // because the groups index into it.
    const auto canEmit = [&](const TriangleMesh& m) {
        if (m.emissionGain <= 0.0f) return false;
        const glm::vec3 e = m.material.emissiveColor * m.material.emissiveIntensity;
        if (e.x > 0.0f || e.y > 0.0f || e.z > 0.0f) return true;
        return m.program >= 0 && snap.programs[static_cast<std::size_t>(m.program)].writesEmission();
    };
    // Appends `mesh`'s triangles (positions as given) with their area CDF; returns the total area.
    const auto addTriangles = [&](const TriangleMesh& mesh, const std::vector<glm::vec3>& positions) -> float {
        float total = 0.0f;
        const std::size_t first = snap.emitterTriangles.size();
        for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
            const glm::vec3& v0 = positions[mesh.indices[t + 0]];
            const glm::vec3& v1 = positions[mesh.indices[t + 1]];
            const glm::vec3& v2 = positions[mesh.indices[t + 2]];
            const float area = 0.5f * glm::length(glm::cross(v1 - v0, v2 - v0));
            if (!(area > 1e-12f)) continue; // degenerate: zero area, would divide by zero
            total += area;
            snap.emitterTriangles.push_back(EmitterTriangle{static_cast<std::uint32_t>(t / 3), area, total});
        }
        for (std::size_t i = first; i < snap.emitterTriangles.size(); ++i) snap.emitterTriangles[i].cdf /= total;
        if (snap.emitterTriangles.size() > first) snap.emitterTriangles.back().cdf = 1.0f;
        return total;
    };
    snap.meshEmitterGroup.assign(snap.meshes.size(), -1);
    snap.instancedEmitterGroup.assign(snap.instanced.size(), -1);
    std::size_t emitterTriangleCount = 0;
    for (std::uint32_t mi = 0; mi < snap.meshes.size(); ++mi) {
        const TriangleMesh& mesh = snap.meshes[mi];
        if (!canEmit(mesh)) continue;
        const auto begin = static_cast<std::uint32_t>(snap.emitterTriangles.size());
        const float area = addTriangles(mesh, mesh.positions);
        if (!(area > 0.0f)) continue;
        EmitterGroup g;
        g.object = mi;
        g.triBegin = begin;
        g.triCount = static_cast<std::uint32_t>(snap.emitterTriangles.size()) - begin;
        g.area = area;
        g.weight = area;
        snap.meshEmitterGroup[mi] = static_cast<std::int32_t>(snap.emitterGroups.size());
        snap.emitterGroups.push_back(g);
        emitterTriangleCount += g.triCount;
    }
    std::size_t emitterInstances = 0;
    for (std::uint32_t oi = 0; oi < snap.instanced.size(); ++oi) {
        const InstancedObject& obj = snap.instanced[oi];
        if (!canEmit(obj.source)) continue;
        const auto begin = static_cast<std::uint32_t>(snap.emitterTriangles.size());
        const float area = addTriangles(obj.source, obj.source.positions);
        if (!(area > 0.0f)) continue;
        const auto count = static_cast<std::uint32_t>(snap.emitterTriangles.size()) - begin;
        snap.instancedEmitterGroup[oi] = static_cast<std::int32_t>(snap.emitterGroups.size());
        for (std::uint32_t ii = 0; ii < obj.transforms.size(); ++ii) {
            // The selection weight approximates the copy's world area (exact for a uniform scale); the density
            // stays exact whatever it is, because the triangle's world area is measured at the point.
            const glm::mat3 m3(obj.transforms[ii]);
            const float det = std::abs(glm::determinant(m3));
            EmitterGroup g;
            g.instanced = true;
            g.object = oi;
            g.instance = ii;
            g.triBegin = begin;
            g.triCount = count;
            g.area = area;
            g.weight = area * std::pow(det, 2.0f / 3.0f);
            snap.emitterGroups.push_back(g);
        }
        emitterTriangleCount += count;
        emitterInstances += obj.transforms.size();
    }
    // ADR-2253: power weighting. Each group's mean emitted luminance is estimated from the shading the tracer itself
    // gives a light sample (textures, program, instance lanes, emission lanes) at stratified triangle centroids --
    // 16 for a mesh, 4 for each instanced copy, which may differ per copy through its lanes or its program. A group
    // whose sampled points are all dark keeps a floor (1% of the mean, per unit area), because a program can light a
    // point the estimate missed and a zero weight would leave it to BSDF rays alone.
    bool powerWeighted = false;
    if (options.emitterPowerWeighting && !snap.emitterGroups.empty()) {
        std::vector<float> lum(snap.emitterGroups.size(), 0.0f);
        double litArea = 0.0;
        double litPower = 0.0;
        for (std::size_t gi = 0; gi < snap.emitterGroups.size(); ++gi) {
            const EmitterGroup& g = snap.emitterGroups[gi];
            const TriangleMesh& mesh = g.instanced ? snap.instanced[g.object].source : snap.meshes[g.object];
            const int k = g.instanced ? 4 : 16;
            double sum = 0.0;
            for (int i = 0; i < k; ++i) {
                const float u = (static_cast<float>(i) + 0.5f) / static_cast<float>(k);
                const auto tbegin = snap.emitterTriangles.begin() + g.triBegin;
                const auto tend = tbegin + g.triCount;
                auto it = std::lower_bound(tbegin, tend, u, [](const EmitterTriangle& t, float x) { return t.cdf < x; });
                if (it == tend) it = tend - 1;
                const std::size_t t = static_cast<std::size_t>(it->prim) * 3;
                ShadingPoint p;
                p.instanced = g.instanced;
                p.object = g.object;
                p.instance = g.instance;
                p.prim = it->prim;
                p.b0 = p.b1 = p.b2 = 1.0f / 3.0f;
                glm::vec3 pos = (mesh.positions[mesh.indices[t]] + mesh.positions[mesh.indices[t + 1]] +
                                 mesh.positions[mesh.indices[t + 2]]) / 3.0f;
                glm::vec3 nrm = mesh.normals[mesh.indices[t]] + mesh.normals[mesh.indices[t + 1]] +
                                mesh.normals[mesh.indices[t + 2]];
                if (g.instanced) {
                    const InstancedObject& obj = snap.instanced[g.object];
                    pos = glm::vec3(obj.transforms[g.instance] * glm::vec4(pos, 1.0f));
                    nrm = obj.normalMatrices[g.instance] * nrm;
                }
                const float nl = glm::length(nrm);
                p.position = pos;
                p.normal = nl > 1e-12f ? nrm / nl : glm::vec3(0.0f, 1.0f, 0.0f);
                const glm::vec3 e = shadeSurfaceMaterial(snap, p).emission;
                sum += 0.2126 * e.x + 0.7152 * e.y + 0.0722 * e.z;
            }
            lum[gi] = static_cast<float>(sum / k);
            if (lum[gi] > 0.0f) {
                litArea += g.weight;
                litPower += static_cast<double>(g.weight) * lum[gi];
            }
        }
        if (litPower > 0.0) {
            const float floorLum = static_cast<float>(0.01 * litPower / litArea);
            for (std::size_t gi = 0; gi < snap.emitterGroups.size(); ++gi) {
                snap.emitterGroups[gi].weight *= std::max(lum[gi], floorLum);
            }
            powerWeighted = true;
        }
    }
    for (const EmitterGroup& g : snap.emitterGroups) snap.totalEmitterWeight += g.weight;
    if (snap.totalEmitterWeight > 0.0f) {
        float running = 0.0f;
        for (EmitterGroup& g : snap.emitterGroups) {
            running += g.weight;
            g.cdf = running / snap.totalEmitterWeight;
        }
        snap.emitterGroups.back().cdf = 1.0f; // exact, so a u of 0.999999 cannot fall off the end
        snap.capabilities.note("emissive geometry", Support::Full,
                               fmt::format("{} emitting surfaces ({} triangles, {} instanced copies) chosen by {} and "
                                           "combined with BSDF sampling by MIS; emission evaluated at the sampled "
                                           "point (texture, program, instance lanes)",
                                           snap.emitterGroups.size(), emitterTriangleCount, emitterInstances,
                                           powerWeighted ? "estimated power (ADR-2253)" : "area"),
                               static_cast<int>(snap.emitterGroups.size()));
    }

    return snap;
}

} // namespace avgen::pathtrace
