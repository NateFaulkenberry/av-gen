#include "scene/camera_route_scene.hpp"

#include "scene/composition.hpp"
#include "scene/procedural.hpp"
#include "scene/procedural_detail.hpp"

#include <fmt/format.h>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <unordered_map>

namespace avgen::scene {

route::ObstacleSet collectRouteObstacles(const Composition& composition, const std::vector<std::string>& ignore) {
    route::ObstacleSet set;
    const Scene& scene = composition.scene();
    const auto ignored = [&](const std::string& name) { return std::find(ignore.begin(), ignore.end(), name) != ignore.end(); };
    std::unordered_map<std::string, std::uint32_t> groupOf;
    const auto group = [&](const std::string& name) {
        const auto [it, inserted] = groupOf.emplace(name, static_cast<std::uint32_t>(set.groups.size()));
        if (inserted) {
            set.groups.push_back(name);
        }
        return it->second;
    };

    // Model parts: one box per drawn entity, through the entity's own transform.
    std::unordered_map<std::string, std::uint32_t> perNode;
    for (std::size_t e = 0; e < scene.entities.size(); ++e) {
        const Entity& entity = scene.entities[e];
        if (!entity.visible || entity.mesh >= scene.meshes.size()) {
            continue;
        }
        const CompositionNode* node = composition.nodeForEntity(e);
        if (node != nullptr && node->kind == NodeKind::Terrain) {
            continue;
        }
        const std::string label = node != nullptr ? node->name : entity.name;
        if (ignored(label) || ignored(entity.name)) {
            continue;
        }
        const auto& [lo, hi] = scene.meshBounds(entity.mesh);
        if (!(lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z) || lo == hi) {
            continue;
        }
        route::Obstacle o;
        const glm::quat q = entity.transform.rotation;
        o.axes = glm::mat3_cast(q);
        o.half = (hi - lo) * 0.5f * glm::abs(entity.transform.scale);
        o.centre = entity.transform.position + q * (((lo + hi) * 0.5f) * entity.transform.scale);
        o.group = group(label);
        o.instance = perNode[label]++;
        set.items.push_back(o);
    }

    // Scatter and generated layers: one box per instance record.
    const GenerationContext ctx{&scene.procedurals, &scene.splines, 0};
    for (const ProceduralGeometry& pg : scene.procedurals) {
        if (!pg.visible || ignored(pg.name)) {
            continue;
        }
        if (pg.isGenerator()) {
            set.skipped.push_back(fmt::format("{}: its instances are made on the GPU and are not checked", pg.name));
            continue;
        }
        glm::vec3 centre(0.0f), half(0.0f);
        detail::sourceBox(pg, ctx, centre, half);
        centre *= pg.sourceTransform.scale;
        half *= glm::abs(pg.sourceTransform.scale);
        const glm::vec3 sourcePosition = pg.sourceTransform.position;
        const std::uint32_t g = group(pg.name);
        set.items.reserve(set.items.size() + pg.instances.size());
        for (std::size_t i = 0; i < pg.instances.size(); ++i) {
            const auto& r = pg.instances[i];
            const glm::vec3 scale(r.scale);
            const glm::quat q(r.rotation.w, r.rotation.x, r.rotation.y, r.rotation.z);
            route::Obstacle o;
            o.axes = glm::mat3_cast(q);
            o.half = half * glm::abs(scale);
            o.centre = glm::vec3(r.position) + q * (sourcePosition * scale) + q * (centre * scale);
            o.group = g;
            o.instance = static_cast<std::uint32_t>(i);
            set.items.push_back(o);
        }
    }
    return set;
}

} // namespace avgen::scene
