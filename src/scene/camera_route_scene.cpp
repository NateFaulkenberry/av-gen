#include "scene/camera_route_scene.hpp"

#include "scene/composition.hpp"
#include "scene/procedural.hpp"
#include "scene/procedural_detail.hpp"

#include <fmt/format.h>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <limits>
#include <optional>
#include <unordered_map>

namespace avgen::scene {

namespace {

// ADR-3159: the box a mesh bound to one joint of a node-animation rig sweeps through over every clip the rig has, in the
// mesh's own model space (the rig's joint matrices carry the file's scene space, which is where the entity's transform
// puts it). Each clip is sampled at its own keys and on 128 even steps; the rest pose is included; the box is grown by a
// hundredth of its size, which is more than the arc between two samples of a 128-step turn can stand proud of the
// corners. A pose is a pure function of the clip, so the answer does not depend on the time of the check.
std::optional<std::pair<glm::vec3, glm::vec3>> nodeClipSweep(const Scene& scene, MeshId meshId, RigId rigId) {
    if (meshId >= scene.meshes.size() || rigId >= scene.rigs.size()) {
        return std::nullopt;
    }
    const MeshData& mesh = scene.meshes[meshId];
    const SkinnedRig& rig = scene.rigs[rigId];
    if (!mesh.skinned() || !rig.skeleton.valid()) {
        return std::nullopt;
    }
    const std::uint32_t k = mesh.skin.front().joints[0];
    if (k >= rig.skeleton.paletteSize()) {
        return std::nullopt;
    }
    const auto& [lo, hi] = scene.meshBounds(meshId);
    glm::vec3 sweepLo(std::numeric_limits<float>::max());
    glm::vec3 sweepHi(std::numeric_limits<float>::lowest());
    Pose pose;
    std::vector<glm::mat4> scratch;
    std::vector<glm::mat4> palette;
    const auto take = [&] {
        skinningPalette(rig.skeleton, pose, scratch, palette);
        for (int c = 0; c < 8; ++c) {
            const glm::vec3 corner((c & 1) != 0 ? hi.x : lo.x, (c & 2) != 0 ? hi.y : lo.y, (c & 4) != 0 ? hi.z : lo.z);
            const glm::vec3 p = glm::vec3(palette[k] * glm::vec4(corner, 1.0f));
            sweepLo = glm::min(sweepLo, p);
            sweepHi = glm::max(sweepHi, p);
        }
    };
    setRestPose(rig.skeleton, pose);
    take();
    for (const AnimationClip& clip : rig.clips) {
        std::vector<float> times;
        for (int i = 0; i <= 128; ++i) {
            times.push_back(clip.start + clip.length() * static_cast<float>(i) / 128.0f);
        }
        for (const AnimationChannel& channel : clip.channels) {
            times.insert(times.end(), channel.times.begin(), channel.times.end());
        }
        for (const float t : times) {
            setRestPose(rig.skeleton, pose);
            sampleClip(clip, t, pose);
            take();
        }
    }
    const glm::vec3 pad = (sweepHi - sweepLo) * 0.01f;
    return std::pair{sweepLo - pad, sweepHi + pad};
}

} // namespace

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

    // Triangle trees, one per mesh however many entities or instances place it.
    std::unordered_map<MeshId, std::int32_t> treeOfMesh;
    std::unordered_map<const MeshData*, std::int32_t> treeOfSource;
    const auto treeFor = [&](const MeshData& mesh) -> std::int32_t {
        std::vector<glm::vec3> positions;
        positions.reserve(mesh.vertices.size());
        for (const Vertex& v : mesh.vertices) {
            positions.push_back(v.position);
        }
        auto tree = std::make_shared<const route::TriBvh>(positions, mesh.indices);
        if (tree->triangles() == 0) {
            return -1;
        }
        set.meshes.push_back(std::move(tree));
        return static_cast<std::int32_t>(set.meshes.size() - 1);
    };
    bool skinnedNoted = false, windNoted = false, movedNoted = false;

    // Model parts: each drawn entity is a part, tested by its own triangles through the entity's transform. A part
    // that is wide and mostly flat (a ground mesh) is ground: its flat faces are what the eye stands over.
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
        const bool skinned = entity.rig != kInvalidRig;
        std::pair<glm::vec3, glm::vec3> box = scene.meshBounds(entity.mesh);
        const bool moved = skinned && entity.rig < scene.rigs.size() && scene.rigs[entity.rig].nodeAnimation;
        if (moved) {
            if (const auto swept = nodeClipSweep(scene, entity.mesh, entity.rig)) {
                box = *swept;
            }
        } else if (skinned) {
            if (const auto posed = scene.posedMeshBounds(entity.mesh, entity.rig)) {
                box = {posed->min, posed->max};
            }
        }
        const auto& [lo, hi] = box;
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
        std::string part = entity.name;
        if (part.size() > label.size() && part.compare(0, label.size(), label) == 0 && part[label.size()] == '/') {
            part.erase(0, label.size() + 1);
        }
        o.part = static_cast<std::uint32_t>(set.parts.size());
        set.parts.push_back(std::move(part));
        if (moved) {
            if (!movedNoted) {
                movedNoted = true;
                set.skipped.push_back("a part moved by node animation is tested as one box around everything its clips "
                                      "sweep it through, not by its triangles");
            }
        } else if (skinned) {
            if (!skinnedNoted) {
                skinnedNoted = true;
                set.skipped.push_back("a skinned character is tested as one box around its pose at the moment of the check, "
                                      "not along its animation");
            }
        } else if (scene.meshValid(entity.mesh)) {
            auto it = treeOfMesh.find(entity.mesh);
            if (it == treeOfMesh.end()) {
                it = treeOfMesh.emplace(entity.mesh, treeFor(scene.meshes[entity.mesh])).first;
            }
            if (it->second >= 0) {
                o.mesh = it->second;
                o.origin = entity.transform.position;
                o.scale = entity.transform.scale;
                const route::TriBvh& tree = *set.meshes[static_cast<std::size_t>(it->second)];
                const glm::vec3 ext = (tree.boundsMax() - tree.boundsMin()) * glm::abs(entity.transform.scale);
                const float wide = std::max(ext.x, ext.z);
                o.ground = tree.flatAreaFraction() >= 0.7f && o.axes[1].y > 0.99f && wide >= 5.0f && ext.y <= 0.35f * wide;
            }
        }
        if (entity.sway.active && entity.sway.motion.active()) {
            o.swayReach = entity.sway.height * entity.sway.motion.bendLimit;
            o.swayRootY = entity.sway.root.y;
            o.swayHeight = entity.sway.height;
            o.swayCurve = entity.sway.motion.bendCurve;
        } else if (entity.wind.active() && !windNoted) {
            windNoted = true;
            set.skipped.push_back("a model that moves as a wind body is tested where it rests");
        }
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
        // A scatter of a model is tested by the model's own triangles once the eye is near an instance's box.
        std::int32_t meshIndex = -1;
        if (pg.source.kind == PrimitiveKind::Mesh && pg.source.assetMesh) {
            const MeshData* src = pg.source.assetMesh.get();
            auto it = treeOfSource.find(src);
            if (it == treeOfSource.end()) {
                it = treeOfSource.emplace(src, treeFor(*src)).first;
            }
            meshIndex = it->second;
        }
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
            if (meshIndex >= 0) {
                o.mesh = meshIndex;
                o.origin = glm::vec3(r.position) + q * (sourcePosition * scale);
                o.scale = scale * pg.sourceTransform.scale;
            }
            if (pg.motion.active()) {
                const glm::vec3 e = glm::abs(o.axes[0]) * o.half.x + glm::abs(o.axes[1]) * o.half.y + glm::abs(o.axes[2]) * o.half.z;
                o.swayReach = 2.0f * e.y * pg.motion.bendLimit;
                o.swayRootY = o.centre.y - e.y;
                o.swayHeight = 2.0f * e.y;
                o.swayCurve = pg.motion.bendCurve;
            }
            set.items.push_back(o);
        }
    }
    return set;
}

} // namespace avgen::scene
