#include "scene/lit_foreseen.hpp"

#include "scene/reflection_bands.hpp"
#include "scene/scene.hpp"
#include "world/effects/effect_instance.hpp"
#include "world/effects/effect_registry.hpp"

#include <algorithm>
#include <string_view>

namespace avgen::rendering {

std::uint32_t foreseenLitFeatures(const scene::Scene& scene, std::span<const world::EffectInstance> effects,
                                  std::span<const std::string> driven) {
    const auto drives = [&](std::string_view end) {
        return std::any_of(driven.begin(), driven.end(), [&](const std::string& p) { return p.ends_with(end); });
    };
    std::uint32_t mask = 0;
    if (scene.environment.stylized || drives("scene/stylized")) mask |= kLitStyled;
    if (scene::packReflectionBands(scene.environment.bands).soft2.w > 0.5f) mask |= kLitBands;
    // A hidden entity's surface counts when anything drives a visibility: which entity it is cannot be told from here.
    const bool mayShow = drives("/visible");
    for (const scene::Entity& e : scene.entities) {
        if (!e.visible && !mayShow) {
            continue;
        }
        const scene::Material& m = e.material;
        // Only a program the scene carries is ever drawn (a water surface names one it does not).
        if (!m.program.empty() && std::ranges::any_of(scene.materialPrograms, [&](const scene::MaterialProgram& p) {
                return p.name == m.program;
            })) {
            mask |= kLitPrograms;
        }
        if (m.toon.enabled()) mask |= kLitToon;
        if (m.thinFilm.enabled() || m.anisotropy.enabled()) mask |= kLitOptics;
        if (m.heightTexture.valid()) mask |= kLitHeight;
    }
    for (const scene::PunctualLight& l : scene.lights) {
        const bool area = l.type == scene::PunctualLight::Type::Rect || l.type == scene::PunctualLight::Type::Disk ||
                          l.type == scene::PunctualLight::Type::Tube || l.type == scene::PunctualLight::Type::Sphere;
        if (area && (l.enabled || drives(l.name + "/enabled"))) {
            mask |= kLitAreaLights;
        }
    }
    for (const world::EffectInstance& e : effects) {
        const std::string prefix = "fx/" + e.id + "/";
        const world::EffectSchema* schema = world::effectSchema(e.kind);
        if (schema == nullptr || (!e.enabled && !drives(prefix + "enabled"))) {
            continue;
        }
        const bool lanes = schema->resolve.bucket == world::EffectBucket::EntityLanes || schema->resolve.lanes != nullptr;
        if (lanes) {
            mask |= kLitFx;
        } else if (schema->stage == world::RenderStage::Material) {
            mask |= kLitWaves;
        }
        const bool lightsGround = schema->resolve.bucket == world::EffectBucket::Comet ||
                                  schema->resolve.bucket == world::EffectBucket::Aurora;
        if (lightsGround && e.ground.mode != world::GroundGlow::Off &&
            (e.ground.intensity > 0.0f || drives(prefix + "ground/intensity"))) {
            mask |= kLitAtmosGround;
        }
    }
    return mask;
}

} // namespace avgen::rendering
