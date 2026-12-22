#include "scene/camera_route_scene.hpp"

#include "scene/composition.hpp"
#include "scene/procedural.hpp"
#include "scene/procedural_detail.hpp"

#include <fmt/format.h>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <limits>
#include <span>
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

// How much travel a skinned model is allowed when nothing says how it moves: none. A rig with no clip and no limbs block
// is not driven by anything the check can see, so it stays where its pose at the moment of the check puts it.
constexpr float kLimbBendSafety = 1.25f;  // the springs are held to the bend limit; this covers float and rest-pivot error
constexpr float kSwayPadMetres = 0.02f;   // added to every measured travel
constexpr float kSwayPadFraction = 0.10f; // and a tenth of it again
constexpr int kSwayBins = 16;
constexpr std::size_t kSkinnedTriangleBudget = 3000000; // models past this are tested as one box, with a note

glm::vec3 skinVertex(const MeshData& mesh, std::size_t i, std::span<const glm::mat4> palette) {
    const glm::vec3 bind = mesh.vertices[i].position;
    if (i >= mesh.skin.size() || palette.empty()) {
        return bind;
    }
    glm::vec3 sum(0.0f);
    float weights = 0.0f;
    const SkinInfluence& influence = mesh.skin[i];
    for (std::size_t j = 0; j < kJointInfluences; ++j) {
        const float w = influence.weights[j];
        if (w <= 0.0f || influence.joints[j] >= palette.size()) {
            continue;
        }
        sum += glm::vec3(palette[influence.joints[j]] * glm::vec4(bind, 1.0f)) * w;
        weights += w;
    }
    return weights > 1e-6f ? sum / weights : bind;
}

struct SkinnedShape {
    std::shared_ptr<const route::TriBvh> tree;
    glm::vec3 lo{0.0f}, hi{0.0f};
    std::shared_ptr<const route::SwayProfile> profile; // null: the model does not move
    float reach = 0.0f;                                // the most the profile allows anywhere
    std::string how;                                   // what the travel was measured from, for the report
};

// A skinned model by its real surface (ADR-3179): every vertex skinned by the pose the rig holds now, every triangle
// labelled by the joint that moves it most (the limb's name, in `set.parts`), and the travel the model can have from
// that pose measured per vertex and kept by height:
//   * from the clips the rig carries (rest pose and up to 128 poses spread over them), or
//   * from a hero tree's limbs block: each joint on a vertex's chain can bend by the node's bend limit, and a bend of
//     theta about a pivot at distance r moves a point by at most r * theta, so the chain's sum is a bound.
// Both can apply; the larger wins. Neither: the model is where it is.
std::optional<SkinnedShape> skinnedShape(const Scene& scene, const Entity& entity, route::ObstacleSet& set,
                                         const std::string& partBase, float limbBendRadians) {
    const MeshData& mesh = scene.meshes[entity.mesh];
    const SkinnedRig& rig = scene.rigs[entity.rig];
    if (!mesh.skinned() || !rig.skeleton.valid() || mesh.vertices.empty()) {
        return std::nullopt;
    }
    const std::span<const glm::mat4> palette(rig.palette);
    const std::size_t n = mesh.vertices.size();
    std::vector<glm::vec3> pos(n);
    for (std::size_t i = 0; i < n; ++i) {
        pos[i] = skinVertex(mesh, i, palette);
    }

    // The limb of each triangle: the joint with the most weight over its three corners.
    std::unordered_map<std::uint32_t, std::uint32_t> partOfJoint;
    std::vector<std::uint32_t> labels;
    labels.reserve(mesh.indices.size() / 3);
    for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        std::uint32_t joint = 0;
        float best = -1.0f;
        std::array<std::pair<std::uint32_t, float>, 3 * kJointInfluences> acc{};
        std::size_t used = 0;
        for (std::size_t c = 0; c < 3; ++c) {
            const std::uint32_t vi = mesh.indices[t + c];
            if (vi >= mesh.skin.size()) {
                continue;
            }
            for (std::size_t j = 0; j < kJointInfluences; ++j) {
                const float w = mesh.skin[vi].weights[j];
                if (w <= 0.0f) {
                    continue;
                }
                const std::uint32_t k = mesh.skin[vi].joints[j];
                std::size_t slot = 0;
                while (slot < used && acc[slot].first != k) {
                    ++slot;
                }
                if (slot == used) {
                    acc[used++] = {k, 0.0f};
                }
                acc[slot].second += w;
            }
        }
        for (std::size_t a = 0; a < used; ++a) {
            if (acc[a].second > best || (acc[a].second == best && acc[a].first < joint)) {
                best = acc[a].second;
                joint = acc[a].first;
            }
        }
        std::uint32_t label = route::TriBvh::kNoLabel;
        if (best > 0.0f) {
            auto it = partOfJoint.find(joint);
            if (it == partOfJoint.end()) {
                std::string name;
                if (joint < rig.skeleton.palette.size() && rig.skeleton.palette[joint] < rig.skeleton.joints.size()) {
                    name = rig.skeleton.joints[rig.skeleton.palette[joint]].name;
                }
                if (name.empty()) {
                    name = fmt::format("joint {}", joint);
                }
                if (!partBase.empty()) {
                    name = partBase + "/" + name;
                }
                it = partOfJoint.emplace(joint, static_cast<std::uint32_t>(set.parts.size())).first;
                set.parts.push_back(std::move(name));
            }
            label = it->second;
        }
        labels.push_back(label);
    }
    SkinnedShape shape;
    shape.tree = std::make_shared<const route::TriBvh>(pos, mesh.indices, labels);
    if (shape.tree->triangles() == 0) {
        return std::nullopt;
    }
    shape.lo = shape.tree->boundsMin();
    shape.hi = shape.tree->boundsMax();

    // The most each vertex can move from the pose above, in model space.
    std::vector<float> travel(n, 0.0f);
    bool any = false;
    std::string how;
    if (limbBendRadians > 0.0f) {
        Pose rest;
        setRestPose(rig.skeleton, rest);
        std::vector<glm::mat4> model;
        poseToModel(rig.skeleton, rest, model);
        const float theta = limbBendRadians * kLimbBendSafety;
        for (std::size_t i = 0; i < n && i < mesh.skin.size(); ++i) {
            const glm::vec3 bind = mesh.vertices[i].position;
            float worst = 0.0f;
            for (std::size_t j = 0; j < kJointInfluences; ++j) {
                if (mesh.skin[i].weights[j] <= 0.0f || mesh.skin[i].joints[j] >= rig.skeleton.palette.size()) {
                    continue;
                }
                float sum = 0.0f;
                int joint = static_cast<int>(rig.skeleton.palette[mesh.skin[i].joints[j]]);
                for (int guard = 0; joint >= 0 && guard < 512; ++guard) {
                    sum += glm::length(bind - glm::vec3(model[static_cast<std::size_t>(joint)][3])) * theta;
                    joint = rig.skeleton.joints[static_cast<std::size_t>(joint)].parent;
                }
                worst = std::max(worst, sum);
            }
            travel[i] = std::max(travel[i], worst);
        }
        any = true;
        how = fmt::format("its limbs bend up to {:.1f} degrees a joint", glm::degrees(limbBendRadians));
    }
    if (!rig.clips.empty() && !rig.nodeAnimation) {
        const auto& clips = rig.clips.get();
        std::vector<std::pair<const AnimationClip*, float>> samples;
        const std::size_t budget = std::clamp<std::size_t>(200000000ull / std::max<std::size_t>(n, 1), 8, 128);
        const std::size_t each = std::max<std::size_t>(budget / std::max<std::size_t>(clips.size(), 1), 4);
        for (const AnimationClip& clip : clips) {
            if (clip.length() <= 0.0f) {
                continue;
            }
            for (std::size_t s = 0; s <= each; ++s) {
                samples.emplace_back(&clip, clip.start + clip.length() * static_cast<float>(s) / static_cast<float>(each));
            }
        }
        if (!samples.empty()) {
            Pose pose;
            std::vector<glm::mat4> scratch, pal;
            for (const auto& [clip, time] : samples) {
                setRestPose(rig.skeleton, pose);
                sampleClip(*clip, time, pose);
                skinningPalette(rig.skeleton, pose, scratch, pal);
                for (std::size_t i = 0; i < n; ++i) {
                    travel[i] = std::max(travel[i], glm::length(skinVertex(mesh, i, pal) - pos[i]));
                }
            }
            any = true;
            how = how.empty() ? fmt::format("its {} clips", clips.size()) : how + " and its clips";
        }
    }
    if (!any) {
        return shape;
    }
    // By world height, scaled by the entity's own scale (the largest axis never understates it).
    const glm::quat q = entity.transform.rotation;
    const glm::vec3 scale = entity.transform.scale;
    const float maxScale = std::max({std::abs(scale.x), std::abs(scale.y), std::abs(scale.z)});
    float yLo = std::numeric_limits<float>::max(), yHi = std::numeric_limits<float>::lowest();
    std::vector<float> worldY(n);
    for (std::size_t i = 0; i < n; ++i) {
        worldY[i] = (entity.transform.position + q * (pos[i] * scale)).y;
        yLo = std::min(yLo, worldY[i]);
        yHi = std::max(yHi, worldY[i]);
    }
    auto profile = std::make_shared<route::SwayProfile>();
    profile->y0 = yLo;
    profile->dy = std::max((yHi - yLo) / static_cast<float>(kSwayBins), 1e-3f);
    profile->bins.assign(kSwayBins, 0.0f);
    for (std::size_t i = 0; i < n; ++i) {
        const auto b = std::clamp(static_cast<int>((worldY[i] - yLo) / profile->dy), 0, kSwayBins - 1);
        profile->bins[static_cast<std::size_t>(b)] = std::max(profile->bins[static_cast<std::size_t>(b)], travel[i] * maxScale);
    }
    for (float& b : profile->bins) {
        b = b > 0.0f ? b * (1.0f + kSwayPadFraction) + kSwayPadMetres : 0.0f;
        shape.reach = std::max(shape.reach, b);
    }
    if (shape.reach > 0.0f) {
        shape.profile = std::move(profile);
        shape.how = how;
    }
    return shape;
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
    bool skinnedNoted = false, skinnedStillNoted = false, windNoted = false, movedNoted = false;
    std::size_t skinnedTriangles = 0;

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
        const bool moved = skinned && entity.rig < scene.rigs.size() && scene.rigs[entity.rig].nodeAnimation;
        std::string part = entity.name;
        if (part.size() > label.size() && part.compare(0, label.size(), label) == 0 && part[label.size()] == '/') {
            part.erase(0, label.size() + 1);
        }
        // ADR-3179: a skinned model (not plain node animation) is tested by its triangles in its pose now.
        std::optional<SkinnedShape> shape;
        if (skinned && !moved && entity.rig < scene.rigs.size() && scene.meshValid(entity.mesh) &&
            scene.meshes[entity.mesh].skinned() && skinnedTriangles < kSkinnedTriangleBudget) {
            float bend = 0.0f;
            if (node != nullptr && node->limbsAuthored) {
                const float strength = node->limbStrengthParam != nullptr ? node->limbStrengthParam->value() : node->limbs.strength;
                const float degrees = node->limbMaxBendParam != nullptr ? node->limbMaxBendParam->value() : node->limbs.maxBend;
                bend = strength > 0.0f ? glm::radians(std::max(degrees, 0.0f)) : 0.0f;
            }
            shape = skinnedShape(scene, entity, set, part == label || part == entity.name ? std::string() : part, bend);
            if (shape) {
                skinnedTriangles += shape->tree->triangles();
            }
        }
        std::pair<glm::vec3, glm::vec3> box = scene.meshBounds(entity.mesh);
        if (shape) {
            box = {shape->lo, shape->hi};
        } else if (moved) {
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
        o.part = static_cast<std::uint32_t>(set.parts.size());
        set.parts.push_back(std::move(part));
        if (shape) {
            set.meshes.push_back(shape->tree);
            o.mesh = static_cast<std::int32_t>(set.meshes.size() - 1);
            o.origin = entity.transform.position;
            o.scale = entity.transform.scale;
            if (shape->profile) {
                o.swayProfile = shape->profile;
                o.swayReach = shape->reach;
                o.swayHeight = 0.0f; // the profile, not the curve
                if (std::find(set.notes.begin(), set.notes.end(), shape->how) == set.notes.end()) {
                    set.notes.push_back(shape->how);
                }
            } else if (!skinnedStillNoted) {
                skinnedStillNoted = true;
                set.skipped.push_back("a skinned model with no clip and no limbs block is tested in the pose it has at the "
                                      "moment of the check, with no allowance for movement");
            }
        } else if (moved) {
            if (!movedNoted) {
                movedNoted = true;
                set.skipped.push_back("a part moved by node animation is tested as one box around everything its clips "
                                      "sweep it through, not by its triangles");
            }
        } else if (skinned) {
            if (!skinnedNoted) {
                skinnedNoted = true;
                set.skipped.push_back("a skinned model that could not be cut into triangles is tested as one box around its "
                                      "pose at the moment of the check");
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
