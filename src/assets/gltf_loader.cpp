#include "assets/gltf_loader.hpp"

#include "assets/image.hpp"
#include "assets/image_decode_cache.hpp"
#include "core/file_fence.hpp"
#include "core/log.hpp"

// fastgltf is a private dependency of avgen_core: its headers are included only here.
#include <nlohmann/json.hpp>
#include <iterator>
#include <fstream>
#include <cstring>
#include <array>
#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fastgltf/core.hpp>
#include <fastgltf/math.hpp>
#include <fastgltf/tools.hpp>
#include <fastgltf/types.hpp>
#include <simdjson.h>
#include <limits>
#include <memory>
#include <map>
#include <numbers>
#include <numeric>
#include <set>
#include <tuple>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace avgen::assets {

namespace {

using Clock = std::chrono::steady_clock;

glm::mat4 toGlm(const fastgltf::math::fmat4x4& m) {
    // Both libraries store column-major 4x4 matrices: column i, row j.
    glm::mat4 out(1.0f);
    for (std::size_t c = 0; c < 4; ++c) {
        for (std::size_t r = 0; r < 4; ++r) {
            out[static_cast<glm::length_t>(c)][static_cast<glm::length_t>(r)] = m.col(c)[r];
        }
    }
    return out;
}

glm::vec3 toGlm(const fastgltf::math::nvec3& v) {
    return {static_cast<float>(v.x()), static_cast<float>(v.y()), static_cast<float>(v.z())};
}

std::string toStd(std::string_view s) {
    return std::string(s);
}

// Returns the byte payload behind an image or buffer DataSource when it is already in memory.
std::span<const std::uint8_t> inMemoryBytes(const fastgltf::DataSource& source) {
    if (const auto* array = std::get_if<fastgltf::sources::Array>(&source)) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) std::byte -> uint8_t view
        return {reinterpret_cast<const std::uint8_t*>(array->bytes.data()), array->bytes.size()};
    }
    if (const auto* vector = std::get_if<fastgltf::sources::Vector>(&source)) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        return {reinterpret_cast<const std::uint8_t*>(vector->bytes.data()), vector->bytes.size()};
    }
    if (const auto* view = std::get_if<fastgltf::sources::ByteView>(&source)) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        return {reinterpret_cast<const std::uint8_t*>(view->bytes.data()), view->bytes.size()};
    }
    return {};
}

scene::WrapMode toWrap(fastgltf::Wrap wrap) {
    switch (wrap) {
    case fastgltf::Wrap::ClampToEdge:
        return scene::WrapMode::Clamp;
    case fastgltf::Wrap::MirroredRepeat:
        return scene::WrapMode::Mirror;
    case fastgltf::Wrap::Repeat:
        break;
    }
    return scene::WrapMode::Repeat;
}

scene::AlphaMode toAlphaMode(fastgltf::AlphaMode mode) {
    switch (mode) {
    case fastgltf::AlphaMode::Mask:
        return scene::AlphaMode::Mask;
    case fastgltf::AlphaMode::Blend:
        return scene::AlphaMode::Blend;
    case fastgltf::AlphaMode::Opaque:
        break;
    }
    return scene::AlphaMode::Opaque;
}

scene::PunctualLight::Type toLightType(fastgltf::LightType type) {
    switch (type) {
    case fastgltf::LightType::Point:
        return scene::PunctualLight::Type::Point;
    case fastgltf::LightType::Spot:
        return scene::PunctualLight::Type::Spot;
    case fastgltf::LightType::Directional:
        break;
    }
    return scene::PunctualLight::Type::Directional;
}

// ---- what an accessor says it holds (ADR-3524) ----

std::size_t bytesLoaded(const fastgltf::Buffer& buffer) {
    return std::visit(
        [](const auto& source) -> std::size_t {
            using Source = std::decay_t<decltype(source)>;
            if constexpr (std::is_same_v<Source, fastgltf::sources::Array> ||
                          std::is_same_v<Source, fastgltf::sources::Vector> ||
                          std::is_same_v<Source, fastgltf::sources::ByteView>) {
                return source.bytes.size();
            } else {
                return 0;
            }
        },
        buffer.data);
}

// Whether `count` elements of `size` bytes, each `stride` after the last, are in the view from `offset` on.
bool viewHolds(const fastgltf::Asset& asset, std::size_t viewIndex, std::size_t offset, std::size_t count,
               std::size_t size, std::size_t stride) {
    if (viewIndex >= asset.bufferViews.size()) {
        return false;
    }
    const auto& view = asset.bufferViews[viewIndex];
    if (view.bufferIndex >= asset.buffers.size()) {
        return false;
    }
    const std::size_t loaded = bytesLoaded(asset.buffers[view.bufferIndex]);
    if (view.byteOffset > loaded || view.byteLength > loaded - view.byteOffset || offset > view.byteLength ||
        size > view.byteLength - offset || stride == 0) {
        return false;
    }
    return count == 0 || count - 1 <= (view.byteLength - offset - size) / stride;
}

bool holdsWhatItSays(const fastgltf::Asset& asset, const fastgltf::Accessor& accessor, std::size_t longestWithBytes) {
    const std::size_t size = fastgltf::getElementByteSize(accessor.type, accessor.componentType);
    if (accessor.sparse.has_value() && accessor.sparse->count > 0) {
        const auto& sparse = *accessor.sparse;
        const std::size_t index = fastgltf::getElementByteSize(fastgltf::AccessorType::Scalar, sparse.indexComponentType);
        if (!viewHolds(asset, sparse.indicesBufferView, sparse.indicesByteOffset, sparse.count, index, index) ||
            !viewHolds(asset, sparse.valuesBufferView, sparse.valuesByteOffset, sparse.count, size, size)) {
            return false;
        }
    }
    if (!accessor.bufferViewIndex.has_value()) {
        return accessor.count <= longestWithBytes; // zeros, as a morph target's may be: as many as a mesh has vertices
    }
    const std::size_t view = *accessor.bufferViewIndex;
    return view < asset.bufferViews.size() &&
           viewHolds(asset, view, accessor.byteOffset, accessor.count, size,
                     asset.bufferViews[view].byteStride.value_or(size));
}

// The reader trusts every count: one larger than its bytes read past them, and one with no bytes at all could ask for
// any amount of memory. Such an accessor is made empty here, once; everything that reads one already leaves an empty one
// out and says so.
std::vector<std::string> emptyWhatIsNotThere(fastgltf::Asset& asset) {
    std::vector<std::string> said;
    std::size_t longest = 0;
    for (const bool withBytes : {true, false}) {
        for (std::size_t i = 0; i < asset.accessors.size(); ++i) {
            fastgltf::Accessor& accessor = asset.accessors[i];
            if (accessor.bufferViewIndex.has_value() != withBytes) {
                continue;
            }
            if (!holdsWhatItSays(asset, accessor, longest)) {
                said.push_back(fmt::format("accessor {} says it holds {} values, which are not in the file; it is read as "
                                           "empty",
                                           i, accessor.count));
                accessor.count = 0;
                accessor.sparse.reset();
            }
            if (withBytes) {
                longest = std::max(longest, accessor.count);
            }
        }
    }
    return said;
}

// All import state for one loadGltf call. Builds into `local`; the caller merges on success.
class Importer {
public:
    Importer(const fastgltf::Asset& asset, std::filesystem::path directory, const GltfLoadOptions& options,
             std::string fileLabel, std::map<std::size_t, std::vector<std::string>> targetNames = {})
        : asset_(asset)
        , directory_(std::move(directory))
        , options_(options)
        , fileLabel_(std::move(fileLabel))
        , targetNames_(std::move(targetNames)) {}

    void run() {
        noteUnsupportedTopLevel();
        importRigs();
        if (!asset_.scenes.empty()) {
            std::size_t sceneIndex = 0;
            if (asset_.defaultScene.has_value() && *asset_.defaultScene < asset_.scenes.size()) {
                sceneIndex = *asset_.defaultScene;
            }
            fastgltf::iterateSceneNodes(
                asset_, sceneIndex, fastgltf::math::fmat4x4(),
                [this](const fastgltf::Node& node, const fastgltf::math::fmat4x4& matrix) {
                    visitNode(node, toGlm(matrix));
                });
        } else {
            // No scenes: treat every node that is nobody's child as a root.
            std::vector<bool> isChild(asset_.nodes.size(), false);
            for (const auto& node : asset_.nodes) {
                for (const std::size_t child : node.children) {
                    if (child < isChild.size()) {
                        isChild[child] = true;
                    }
                }
            }
            for (std::size_t i = 0; i < asset_.nodes.size(); ++i) {
                if (!isChild[i]) {
                    walk(i, fastgltf::math::fmat4x4(), 0);
                }
            }
        }
    }

    scene::Scene& local() { return local_; }
    std::vector<std::string>& warnings() { return warnings_; }
    [[nodiscard]] std::size_t materialCount() const { return materialsUsed_.size(); }

private:
    static constexpr std::size_t kMaxDepth = 256;

    void warn(std::string message) {
        if (std::find(warnings_.begin(), warnings_.end(), message) == warnings_.end()) {
            warnings_.push_back(std::move(message));
        }
    }

    void noteUnsupportedTopLevel() {
        // ADR-086 replaced the two warnings that used to live here ("animations ignored", "skins
        // ignored"). An animation that targets no joint of any skin is still dropped, and says so
        // per animation in importRigs(), because this engine animates rigs and nothing else yet.
    }

    // Fallback traversal for assets without a scene list; mirrors fastgltf::iterateSceneNodes.
    void walk(std::size_t nodeIndex, const fastgltf::math::fmat4x4& parent, std::size_t depth) {
        if (nodeIndex >= asset_.nodes.size() || depth > kMaxDepth) {
            warn("node hierarchy too deep or malformed; subtree skipped");
            return;
        }
        const auto& node = asset_.nodes[nodeIndex];
        const fastgltf::math::fmat4x4 world = fastgltf::getTransformMatrix(node, parent);
        visitNode(node, toGlm(world));
        for (const std::size_t child : node.children) {
            walk(child, world, depth + 1);
        }
    }

    [[nodiscard]] std::string nodeLabel(const fastgltf::Node& node) const {
        if (!node.name.empty()) {
            return toStd(node.name);
        }
        const auto index = static_cast<std::size_t>(&node - asset_.nodes.data());
        return fmt::format("node{}", index);
    }

    void visitNode(const fastgltf::Node& node, const glm::mat4& world) {
        const std::string label = nodeLabel(node);
        if (node.meshIndex.has_value()) {
            importMeshNode(node, label, world);
        }
        if (node.lightIndex.has_value()) {
            importLight(node, label, world);
        }
        if (node.cameraIndex.has_value()) {
            importCamera(node, label, world);
        }
        if (!node.instancingAttributes.empty()) {
            warn(fmt::format("node '{}': EXT_mesh_gpu_instancing ignored", label));
        }
    }

    // ---- skins and animations (ADR-086) ---------------------------------------------------------

    // A rig per skin. The joints a skin names are not the whole hierarchy that drives it: their
    // ancestors carry transforms too, and an exporter that wraps a Mixamo skeleton in an armature
    // node animates *that* node's translation. Keeping only the skin's own joints would import a
    // character whose limbs move and whose body never leaves the origin, silently.
    void importRigs() {
        parent_.assign(asset_.nodes.size(), -1);
        for (std::size_t i = 0; i < asset_.nodes.size(); ++i) {
            for (const std::size_t child : asset_.nodes[i].children) {
                if (child < parent_.size()) {
                    parent_[child] = static_cast<int>(i);
                }
            }
        }
        nodeToJoint_.assign(asset_.skins.size(), {});
        for (std::size_t s = 0; s < asset_.skins.size(); ++s) {
            auto rig = buildRig(s, parent_);
            if (!rig) {
                rigForSkin_.push_back(-1);
                continue;
            }
            rigForSkin_.push_back(static_cast<int>(local_.rigs.size()));
            local_.rigs.push_back(std::move(*rig));
        }
        // ADR-3159: plain node animation, as one more rig after the skins' (its index is `skins.size()` in the two
        // per-skin tables, which no node's skin index can name).
        if (auto rig = buildNodeRig()) {
            rigForSkin_.push_back(static_cast<int>(local_.rigs.size()));
            nodeRig_ = rigForSkin_.back();
            local_.rigs.push_back(std::move(*rig));
        }
        planMorphs();
        if (local_.rigs.empty()) {
            if (!asset_.animations.empty()) {
                warn(fmt::format("{} animation(s) ignored: no skin and no mesh node for them to move",
                                 asset_.animations.size()));
            }
            return;
        }
        importClips();
        for (scene::SkinnedRig& rig : local_.rigs) {
            rig.addDefaultStates();
            // ADR-821: one cache per loaded rig, so every node instancing this asset shares the one
            // measurement, taken when first asked for.
            rig.semanticsCache = std::make_shared<scene::ClipSemanticsCache>();
        }
    }

    // Depth-first from the roots, in index order, so a parent always precedes its children and two loads of the same
    // file produce the same joint order. Fills `order` (node -> joint, -1 for a node left out) and the rig's joints.
    void orderJoints(const std::vector<bool>& needed, const std::vector<int>& parent, std::vector<int>& order,
                     scene::SkinnedRig& rig) const {
        order.assign(asset_.nodes.size(), -1);
        std::vector<std::size_t> stack;
        for (std::size_t i = asset_.nodes.size(); i-- > 0;) {
            if (parent[i] < 0) {
                stack.push_back(i);
            }
        }
        while (!stack.empty()) {
            const std::size_t node = stack.back();
            stack.pop_back();
            if (needed[node]) {
                scene::Joint joint;
                joint.name = nodeLabel(asset_.nodes[node]);
                joint.parent = parent[node] >= 0 ? order[static_cast<std::size_t>(parent[node])] : -1;
                joint.rest = restTransform(asset_.nodes[node]);
                order[node] = static_cast<int>(rig.skeleton.joints.size());
                rig.skeleton.joints.push_back(std::move(joint));
            }
            const auto& children = asset_.nodes[node].children;
            for (std::size_t c = children.size(); c-- > 0;) {
                if (children[c] < asset_.nodes.size()) {
                    stack.push_back(children[c]);
                }
            }
        }
    }

    // ADR-3159: a rig for the nodes an animation moves that carry a plain (unskinned) mesh, or sit above one. A mesh
    // node the animation moves, or whose ancestor it moves, becomes a joint; each of its primitives is bound wholly to
    // that joint (see importMeshNode), with an identity inverse bind, so the joint's model matrix is the node's world
    // matrix at the clip's time and the mesh (in its node's own space) is drawn where the file puts it. A node that no
    // animation moves, and a mesh below none that does, stay baked into world space as they always were.
    std::optional<scene::SkinnedRig> buildNodeRig() {
        std::vector<bool> moved(asset_.nodes.size(), false);
        bool any = false;
        for (const auto& animation : asset_.animations) {
            for (const auto& channel : animation.channels) {
                const bool transformPath = channel.path == fastgltf::AnimationPath::Translation ||
                                           channel.path == fastgltf::AnimationPath::Rotation ||
                                           channel.path == fastgltf::AnimationPath::Scale;
                if (transformPath && channel.nodeIndex.has_value() && *channel.nodeIndex < moved.size()) {
                    moved[*channel.nodeIndex] = true;
                    any = true;
                }
            }
        }
        if (!any) {
            return std::nullopt;
        }
        // A node is affected when it or an ancestor is moved.
        std::vector<signed char> affected(asset_.nodes.size(), -1); // -1 unknown, 0 no, 1 yes
        const auto isAffected = [&](std::size_t node) {
            std::vector<std::size_t> chain;
            int n = static_cast<int>(node);
            signed char known = 0;
            while (n >= 0) {
                const auto u = static_cast<std::size_t>(n);
                if (affected[u] >= 0) {
                    known = affected[u];
                    break;
                }
                if (moved[u]) {
                    known = 1;
                    affected[u] = 1;
                    break;
                }
                chain.push_back(u);
                n = parent_[u];
            }
            for (const std::size_t u : chain) {
                affected[u] = known;
            }
            return known == 1;
        };
        std::vector<std::size_t> meshNodes;
        for (std::size_t i = 0; i < asset_.nodes.size(); ++i) {
            const auto& node = asset_.nodes[i];
            if (node.meshIndex.has_value() && !node.skinIndex.has_value() && isAffected(i)) {
                meshNodes.push_back(i);
            }
        }
        if (meshNodes.empty()) {
            return std::nullopt;
        }
        if (meshNodes.size() > scene::kMaxPaletteJoints) {
            warn(fmt::format("{} animated mesh nodes exceed the {} the palette holds; the node animation is not played "
                             "(export fewer, or join the parts that move together)",
                             meshNodes.size(), scene::kMaxPaletteJoints));
            return std::nullopt;
        }
        std::vector<bool> needed(asset_.nodes.size(), false);
        for (const std::size_t mesh : meshNodes) {
            for (int n = static_cast<int>(mesh); n >= 0 && !needed[static_cast<std::size_t>(n)];
                 n = parent_[static_cast<std::size_t>(n)]) {
                needed[static_cast<std::size_t>(n)] = true;
            }
        }
        scene::SkinnedRig rig;
        rig.name = options_.namePrefix + "nodes";
        rig.nodeAnimation = true;
        std::vector<int> order;
        orderJoints(needed, parent_, order, rig);
        rig.skeleton.name = "nodes";
        nodePalette_.assign(asset_.nodes.size(), -1);
        for (const std::size_t mesh : meshNodes) {
            nodePalette_[mesh] = static_cast<int>(rig.skeleton.palette.size());
            rig.skeleton.palette.push_back(static_cast<std::uint32_t>(order[mesh]));
        }
        rig.skeleton.inverseBind.assign(rig.skeleton.palette.size(), glm::mat4(1.0f));
        if (!rig.skeleton.valid()) {
            warn("the node animation's hierarchy could not be ordered; it is not played");
            nodePalette_.clear();
            return std::nullopt;
        }
        nodeToJoint_.push_back(std::move(order));
        rig.pose = scene::restPose(rig.skeleton);
        scene::skinningPalette(rig.skeleton, rig.pose, rig.scratchModel, rig.palette);
        rig.previousPalette = rig.palette;
        return rig;
    }

    // ---- morph targets ---------------------------------------------------------------------------
    //
    // Each mesh node with morph targets gets a run of morph weights in a rig, which plays its `weights` channels: the
    // node's skin's rig when it is skinned (a character's face), otherwise the file's morph rig, a single identity
    // joint every unskinned morphing mesh is bound to wholly. A morph mesh is therefore always drawn by the skinned
    // path, and the rig is its clip player: states, cues, speed, seek and cross-fades come with it.
    struct MorphRun {
        int rig = -1;
        std::uint32_t first = 0;
        std::uint32_t count = 0;
        int palette = -1;       // >= 0: the mesh is bound wholly to this palette entry (it has no skin of its own)
        bool keepWorld = false; // the entity keeps the node's world transform (the rig's joint is the identity)
    };

    int morphRig() {
        if (morphRig_ >= 0) {
            return morphRig_;
        }
        scene::SkinnedRig rig;
        rig.name = options_.namePrefix + "morph";
        // Like the node rig: its joint is no limb (a limb tree must not take it over) and it moves nothing rigidly.
        rig.nodeAnimation = true;
        rig.skeleton.name = "morph";
        scene::Joint joint;
        joint.name = "morph";
        rig.skeleton.joints.push_back(std::move(joint));
        rig.skeleton.palette = {0};
        rig.skeleton.inverseBind = {glm::mat4(1.0f)};
        rig.pose = scene::restPose(rig.skeleton);
        scene::skinningPalette(rig.skeleton, rig.pose, rig.scratchModel, rig.palette);
        rig.previousPalette = rig.palette;
        morphRig_ = static_cast<int>(local_.rigs.size());
        local_.rigs.push_back(std::move(rig));
        return morphRig_;
    }

    void planMorphs() {
        for (std::size_t i = 0; i < asset_.nodes.size(); ++i) {
            const auto& node = asset_.nodes[i];
            if (!node.meshIndex.has_value() || *node.meshIndex >= asset_.meshes.size()) {
                continue;
            }
            const auto& mesh = asset_.meshes[*node.meshIndex];
            const std::size_t count = mesh.primitives.empty() ? 0 : mesh.primitives.front().targets.size();
            if (count == 0) {
                continue;
            }
            const std::string label = nodeLabel(node);
            if (count > scene::kMaxMorphTargets) {
                warn(fmt::format("node '{}': {} morph targets, more than the {} a mesh may carry; drawn without them "
                                 "(export fewer shape keys, or key a long simulation at fewer frames)",
                                 label, count, scene::kMaxMorphTargets));
                continue;
            }
            MorphRun run;
            run.count = static_cast<std::uint32_t>(count);
            const scene::RigId skinned = rigFor(node);
            if (skinned != scene::kInvalidRig) {
                run.rig = static_cast<int>(skinned);
            } else if (nodeRig_ >= 0 && i < nodePalette_.size() && nodePalette_[i] >= 0) {
                // A mesh the file's node animation also moves: its weights play on that rig, beside its joint.
                run.rig = nodeRig_;
                run.palette = nodePalette_[i];
            } else {
                run.rig = morphRig();
                run.palette = 0;
                run.keepWorld = true;
            }
            scene::Skeleton& skeleton = local_.rigs[static_cast<std::size_t>(run.rig)].skeleton;
            run.first = static_cast<std::uint32_t>(skeleton.morphRest.size());
            // The default weights: the node's own, else the mesh's, else zero (glTF 2.0, "Morph Targets").
            std::vector<float> defaults(count, 0.0f);
            if (node.weights.size() == count) {
                std::transform(node.weights.begin(), node.weights.end(), defaults.begin(),
                               [](auto w) { return static_cast<float>(w); });
            } else if (mesh.weights.size() == count) {
                std::transform(mesh.weights.begin(), mesh.weights.end(), defaults.begin(),
                               [](auto w) { return static_cast<float>(w); });
            } else if (!node.weights.empty() || !mesh.weights.empty()) {
                warn(fmt::format("node '{}': default weights do not match its {} morph targets; zero used", label,
                                 count));
            }
            const auto names = targetNames_.find(*node.meshIndex);
            for (std::size_t t = 0; t < count; ++t) {
                skeleton.morphRest.push_back(defaults[t]);
                skeleton.morphNames.push_back(names != targetNames_.end() && names->second.size() == count
                                                  ? names->second[t]
                                                  : std::string());
            }
            skeleton.morphRuns.emplace_back(run.first, run.count);
            morphRuns_.emplace(i, run);
        }
        // The rest pose now carries the default weights.
        for (scene::SkinnedRig& rig : local_.rigs) {
            if (!rig.skeleton.morphRest.empty()) {
                rig.pose = scene::restPose(rig.skeleton);
                rig.previousWeights = rig.pose.weights;
            }
        }
    }

    std::optional<scene::SkinnedRig> buildRig(std::size_t skinIndex, const std::vector<int>& parent) {
        const auto& skin = asset_.skins[skinIndex];
        const std::string label = skin.name.empty() ? fmt::format("skin{}", skinIndex) : toStd(skin.name);
        if (skin.joints.empty()) {
            warn(fmt::format("skin '{}': no joints; skin skipped", label));
            return std::nullopt;
        }
        if (skin.joints.size() > scene::kMaxPaletteJoints) {
            warn(fmt::format("skin '{}': {} joints exceeds the {} the palette holds; skin skipped", label,
                             skin.joints.size(), scene::kMaxPaletteJoints));
            return std::nullopt;
        }
        // Every joint, and every ancestor of one, up to the root.
        std::vector<bool> needed(asset_.nodes.size(), false);
        for (const std::size_t joint : skin.joints) {
            if (joint >= asset_.nodes.size()) {
                warn(fmt::format("skin '{}': joint index {} out of range; skin skipped", label, joint));
                return std::nullopt;
            }
            for (int n = static_cast<int>(joint); n >= 0; n = parent[static_cast<std::size_t>(n)]) {
                if (needed[static_cast<std::size_t>(n)]) {
                    break; // this branch is already marked all the way up
                }
                needed[static_cast<std::size_t>(n)] = true;
            }
        }
        std::vector<int>& order = nodeToJoint_[skinIndex];
        scene::SkinnedRig rig;
        rig.name = options_.namePrefix + label;
        orderJoints(needed, parent, order, rig);
        rig.skeleton.name = label;
        rig.skeleton.palette.reserve(skin.joints.size());
        for (const std::size_t joint : skin.joints) {
            rig.skeleton.palette.push_back(static_cast<std::uint32_t>(order[joint]));
        }
        rig.skeleton.inverseBind.assign(skin.joints.size(), glm::mat4(1.0f));
        if (skin.inverseBindMatrices.has_value() && *skin.inverseBindMatrices < asset_.accessors.size()) {
            const auto& accessor = asset_.accessors[*skin.inverseBindMatrices];
            if (accessor.type == fastgltf::AccessorType::Mat4 && accessor.count >= skin.joints.size()) {
                fastgltf::iterateAccessorWithIndex<fastgltf::math::fmat4x4>(
                    asset_, accessor, [&](fastgltf::math::fmat4x4 m, std::size_t i) {
                        if (i < rig.skeleton.inverseBind.size()) {
                            rig.skeleton.inverseBind[i] = toGlm(m);
                        }
                    });
            } else {
                warn(fmt::format("skin '{}': inverseBindMatrices malformed; identity binds used", label));
            }
        }
        if (!rig.skeleton.valid()) {
            warn(fmt::format("skin '{}': hierarchy could not be ordered; skin skipped", label));
            return std::nullopt;
        }
        rig.pose = scene::restPose(rig.skeleton);
        scene::skinningPalette(rig.skeleton, rig.pose, rig.scratchModel, rig.palette);
        rig.previousPalette = rig.palette;
        return rig;
    }

    static scene::Transform restTransform(const fastgltf::Node& node) {
        scene::Transform out;
        // Options::DecomposeNodeMatrices guarantees TRS; the matrix branch is the belt and braces.
        if (const auto* trs = std::get_if<fastgltf::TRS>(&node.transform)) {
            out.position = {trs->translation.x(), trs->translation.y(), trs->translation.z()};
            out.rotation = glm::quat(trs->rotation.w(), trs->rotation.x(), trs->rotation.y(), trs->rotation.z());
            out.scale = {trs->scale.x(), trs->scale.y(), trs->scale.z()};
            return out;
        }
        if (const auto* m = std::get_if<fastgltf::math::fmat4x4>(&node.transform)) {
            return scene::Transform::fromMatrix(toGlm(*m));
        }
        return out;
    }

    void importClips() {
        for (std::size_t a = 0; a < asset_.animations.size(); ++a) {
            const auto& animation = asset_.animations[a];
            const std::string name =
                animation.name.empty() ? fmt::format("animation{}", a) : toStd(animation.name);
            std::size_t placed = 0;
            for (std::size_t s = 0; s < rigForSkin_.size(); ++s) {
                if (rigForSkin_[s] < 0) {
                    continue;
                }
                scene::AnimationClip clip = buildClip(animation, name, &nodeToJoint_[s], rigForSkin_[s]);
                if (clip.channels.empty() && clip.morph.empty()) {
                    continue;
                }
                local_.rigs[static_cast<std::size_t>(rigForSkin_[s])].clips.push_back(std::move(clip));
                ++placed;
            }
            if (morphRig_ >= 0) {
                scene::AnimationClip clip = buildClip(animation, name, nullptr, morphRig_);
                if (!clip.morph.empty()) {
                    local_.rigs[static_cast<std::size_t>(morphRig_)].clips.push_back(std::move(clip));
                    ++placed;
                }
            }
            if (placed == 0) {
                warn(fmt::format("animation '{}': no channel moves a joint of a skin or a node that carries a mesh; clip dropped",
                                 name));
            }
        }
    }

    // One morph `weights` channel, when its node's run is in rig `rigIndex`.
    std::optional<scene::MorphChannel> buildMorphChannel(const fastgltf::Animation& animation,
                                                         const fastgltf::AnimationChannel& channel,
                                                         const std::string& name, int rigIndex) {
        const auto run = morphRuns_.find(*channel.nodeIndex);
        if (run == morphRuns_.end()) {
            warn(fmt::format("animation '{}': a weights channel moves a node with no morph targets; channel dropped",
                             name));
            return std::nullopt;
        }
        if (run->second.rig != rigIndex || channel.samplerIndex >= animation.samplers.size()) {
            return std::nullopt;
        }
        const auto& sampler = animation.samplers[channel.samplerIndex];
        if (sampler.inputAccessor >= asset_.accessors.size() || sampler.outputAccessor >= asset_.accessors.size()) {
            return std::nullopt;
        }
        const auto& input = asset_.accessors[sampler.inputAccessor];
        const auto& output = asset_.accessors[sampler.outputAccessor];
        if (input.type != fastgltf::AccessorType::Scalar || input.count == 0 ||
            output.type != fastgltf::AccessorType::Scalar) {
            warn(fmt::format("animation '{}': a weights sampler is not scalar keys and scalar weights; channel dropped",
                             name));
            return std::nullopt;
        }
        scene::MorphChannel out;
        out.first = run->second.first;
        out.count = run->second.count;
        switch (sampler.interpolation) {
        case fastgltf::AnimationInterpolation::Step:
            out.interpolation = scene::Interpolation::Step;
            break;
        case fastgltf::AnimationInterpolation::CubicSpline:
            out.interpolation = scene::Interpolation::CubicSpline;
            break;
        case fastgltf::AnimationInterpolation::Linear:
            out.interpolation = scene::Interpolation::Linear;
            break;
        }
        const std::size_t perKey = (out.interpolation == scene::Interpolation::CubicSpline ? 3 : 1) * out.count;
        if (output.count != input.count * perKey) {
            warn(fmt::format("animation '{}': a weights sampler has {} values for {} keys of {} targets; channel "
                             "dropped",
                             name, output.count, input.count, out.count));
            return std::nullopt;
        }
        out.times.resize(input.count);
        fastgltf::iterateAccessorWithIndex<float>(asset_, input, [&](float t, std::size_t i) { out.times[i] = t; });
        out.values.resize(output.count);
        fastgltf::iterateAccessorWithIndex<float>(asset_, output, [&](float v, std::size_t i) { out.values[i] = v; });
        if (!out.valid()) {
            warn(fmt::format("animation '{}': keyframe times are not ascending; channel dropped", name));
            return std::nullopt;
        }
        return out;
    }

    // The clip of `animation` for rig `rigIndex`: its joint channels through `order` (node -> joint; null for a rig
    // with no joints of the file's), and its morph weights channels for the meshes whose runs the rig holds.
    scene::AnimationClip buildClip(const fastgltf::Animation& animation, const std::string& name,
                                   const std::vector<int>* order, int rigIndex) {
        scene::AnimationClip clip;
        clip.name = name;
        bool keyed = false;
        const auto cover = [&](const std::vector<float>& times) {
            clip.start = keyed ? std::min(clip.start, times.front()) : times.front();
            clip.duration = std::max(clip.duration, times.back());
            keyed = true;
        };
        for (const auto& channel : animation.channels) {
            if (channel.path == fastgltf::AnimationPath::Weights && channel.nodeIndex.has_value() &&
                *channel.nodeIndex < asset_.nodes.size()) {
                if (auto morph = buildMorphChannel(animation, channel, name, rigIndex)) {
                    cover(morph->times);
                    clip.morph.push_back(std::move(*morph));
                }
                continue;
            }
            if (order == nullptr || !channel.nodeIndex.has_value() || *channel.nodeIndex >= order->size()) {
                continue;
            }
            const int joint = (*order)[*channel.nodeIndex];
            if (joint < 0 || channel.samplerIndex >= animation.samplers.size()) {
                continue;
            }
            const auto& sampler = animation.samplers[channel.samplerIndex];
            if (sampler.inputAccessor >= asset_.accessors.size() ||
                sampler.outputAccessor >= asset_.accessors.size()) {
                continue;
            }
            const auto& input = asset_.accessors[sampler.inputAccessor];
            const auto& output = asset_.accessors[sampler.outputAccessor];
            if (input.type != fastgltf::AccessorType::Scalar || input.count == 0) {
                warn(fmt::format("animation '{}': sampler input is not a scalar keyframe list; channel dropped",
                                 name));
                continue;
            }
            scene::AnimationChannel out;
            out.joint = static_cast<std::uint32_t>(joint);
            switch (channel.path) {
            case fastgltf::AnimationPath::Rotation:
                out.path = scene::AnimationPath::Rotation;
                break;
            case fastgltf::AnimationPath::Scale:
                out.path = scene::AnimationPath::Scale;
                break;
            case fastgltf::AnimationPath::Translation:
                out.path = scene::AnimationPath::Translation;
                break;
            default:
                continue; // weights channels are read above
            }
            switch (sampler.interpolation) {
            case fastgltf::AnimationInterpolation::Step:
                out.interpolation = scene::Interpolation::Step;
                break;
            case fastgltf::AnimationInterpolation::CubicSpline:
                out.interpolation = scene::Interpolation::CubicSpline;
                break;
            case fastgltf::AnimationInterpolation::Linear:
                out.interpolation = scene::Interpolation::Linear;
                break;
            }
            out.times.resize(input.count);
            fastgltf::iterateAccessorWithIndex<float>(asset_, input,
                                                      [&](float t, std::size_t i) { out.times[i] = t; });
            const std::size_t perKey = out.interpolation == scene::Interpolation::CubicSpline ? 3 : 1;
            const std::size_t expected = input.count * perKey;
            if (output.count != expected) {
                warn(fmt::format("animation '{}': sampler output has {} values for {} keys; channel dropped",
                                 name, output.count, input.count));
                continue;
            }
            out.values.assign(expected, glm::vec4(0.0f));
            if (out.path == scene::AnimationPath::Rotation) {
                if (output.type != fastgltf::AccessorType::Vec4) {
                    warn(fmt::format("animation '{}': rotation sampler is not vec4; channel dropped", name));
                    continue;
                }
                fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec4>(
                    asset_, output, [&](fastgltf::math::fvec4 v, std::size_t i) {
                        out.values[i] = {v.x(), v.y(), v.z(), v.w()};
                    });
            } else {
                if (output.type != fastgltf::AccessorType::Vec3) {
                    warn(fmt::format("animation '{}': {} sampler is not vec3; channel dropped", name,
                                     scene::animationPathName(out.path)));
                    continue;
                }
                fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec3>(
                    asset_, output, [&](fastgltf::math::fvec3 v, std::size_t i) {
                        out.values[i] = {v.x(), v.y(), v.z(), 0.0f};
                    });
            }
            if (!out.valid()) {
                warn(fmt::format("animation '{}': keyframe times are not ascending; channel dropped", name));
                continue;
            }
            // Both ends of the range the keys cover. `start` is what Blender's exporter leaves at
            // 1/30 s on a take authored from frame 1, and it is the clip's loop origin.
            cover(out.times);
            clip.channels.push_back(std::move(out));
        }
        return clip;
    }

    // ---- meshes --------------------------------------------------------------------------------

    // The rig a mesh node's skin resolves to, or kInvalidRig when it has none (or its skin was
    // rejected, in which case the mesh is still imported and simply renders in its bind pose).
    [[nodiscard]] scene::RigId rigFor(const fastgltf::Node& node) const {
        if (!node.skinIndex.has_value() || *node.skinIndex >= rigForSkin_.size()) {
            return scene::kInvalidRig;
        }
        const int rig = rigForSkin_[*node.skinIndex];
        return rig < 0 ? scene::kInvalidRig : static_cast<scene::RigId>(rig);
    }

    void importMeshNode(const fastgltf::Node& node, const std::string& label, const glm::mat4& world) {
        const std::size_t meshIndex = *node.meshIndex;
        if (meshIndex >= asset_.meshes.size()) {
            warn(fmt::format("node '{}': mesh index {} out of range", label, meshIndex));
            return;
        }
        const auto& mesh = asset_.meshes[meshIndex];
        // ADR-086 / glTF 2.0 "Skins": a skinned mesh node's own transform is ignored. The joint
        // matrices already carry the chain from the file's scene root, so applying the node
        // transform as well would apply it twice; the entity's transform is left identity for
        // whatever places the character in the world.
        scene::RigId rig = rigFor(node);
        // A morphing mesh plays its weights through a rig (see planMorphs); an unskinned one keeps its node's world
        // transform, its rig's one joint being the identity.
        const auto nodeIndex = static_cast<std::size_t>(&node - asset_.nodes.data());
        const auto run = morphRuns_.find(nodeIndex);
        int palette = -1;
        bool keepWorld = rig == scene::kInvalidRig;
        // ADR-3159: a plain mesh the file's animation moves is bound wholly to its own joint of the node rig, which
        // carries the node's whole chain from the scene root, so the entity's own transform is left identity too.
        if (rig == scene::kInvalidRig && !node.skinIndex.has_value() && nodeRig_ >= 0 &&
            nodeIndex < nodePalette_.size() && nodePalette_[nodeIndex] >= 0) {
            palette = nodePalette_[nodeIndex];
            rig = static_cast<scene::RigId>(nodeRig_);
            keepWorld = false;
        }
        if (run != morphRuns_.end()) {
            rig = static_cast<scene::RigId>(run->second.rig);
            palette = run->second.palette;
            keepWorld = run->second.keepWorld;
        }
        const scene::Transform transform = keepWorld ? scene::Transform::fromMatrix(world) : scene::Transform{};
        const bool multi = mesh.primitives.size() > 1;
        for (std::size_t p = 0; p < mesh.primitives.size(); ++p) {
            const auto& primitive = mesh.primitives[p];
            const scene::MeshId meshId = meshFor(meshIndex, p, label, palette);
            if (meshId == scene::kInvalidMesh) {
                continue;
            }
            std::string entityName = options_.namePrefix + label;
            if (multi) {
                entityName += fmt::format("/prim{}", p);
            }
            scene::Entity& entity = local_.addEntity(std::move(entityName), meshId);
            entity.transform = transform;
            entity.rig = rig;
            if (run != morphRuns_.end() && local_.meshes[meshId].morph.count == run->second.count) {
                entity.morphFirst = run->second.first;
            }
            entity.material = materialFor(primitive, label, &entity.materialName);
        }
    }

    scene::MeshId meshFor(std::size_t meshIndex, std::size_t primitiveIndex, const std::string& label,
                          int palette = -1) {
        const auto key = std::make_tuple(meshIndex, primitiveIndex, palette);
        if (const auto it = meshCache_.find(key); it != meshCache_.end()) {
            return it->second;
        }
        scene::MeshId id = scene::kInvalidMesh;
        if (auto data = convertPrimitive(asset_.meshes[meshIndex].primitives[primitiveIndex], label,
                                         primitiveIndex)) {
            if (const auto names = targetNames_.find(meshIndex);
                names != targetNames_.end() && names->second.size() == data->morph.count) {
                data->morph.names = names->second;
            }
            if (palette >= 0) { // every vertex follows its one joint, whole
                scene::SkinInfluence whole;
                whole.joints[0] = static_cast<std::uint16_t>(palette);
                whole.weights = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
                data->skin.assign(data->vertices.size(), whole);
            }
            id = local_.addMesh(std::move(*data));
        }
        meshCache_.emplace(key, id);
        return id;
    }

    [[nodiscard]] const fastgltf::Accessor* accessorFor(const fastgltf::Primitive& primitive,
                                                        std::string_view name,
                                                        fastgltf::AccessorType expected) const {
        const auto it = primitive.findAttribute(name);
        if (it == primitive.attributes.cend()) {
            return nullptr;
        }
        if (it->accessorIndex >= asset_.accessors.size()) {
            return nullptr;
        }
        const auto& accessor = asset_.accessors[it->accessorIndex];
        return accessor.type == expected ? &accessor : nullptr;
    }

    std::optional<scene::MeshData> convertPrimitive(const fastgltf::Primitive& primitive,
                                                    const std::string& label, std::size_t primitiveIndex) {
        const std::string where = fmt::format("{}/prim{}", label, primitiveIndex);
        if (primitive.type != fastgltf::PrimitiveType::Triangles) {
            warn(fmt::format("{}: non-triangle-list primitive skipped", where));
            return std::nullopt;
        }
        if (primitive.dracoCompression) {
            warn(fmt::format("{}: KHR_draco_mesh_compression not supported; primitive skipped", where));
            return std::nullopt;
        }
        const auto* positions = accessorFor(primitive, "POSITION", fastgltf::AccessorType::Vec3);
        if (positions == nullptr) {
            warn(fmt::format("{}: missing or malformed POSITION attribute; primitive skipped", where));
            return std::nullopt;
        }
        if (positions->count == 0 || positions->count > std::numeric_limits<std::uint32_t>::max()) {
            warn(fmt::format("{}: unsupported vertex count {}; primitive skipped", where, positions->count));
            return std::nullopt;
        }

        scene::MeshData data;
        data.name = where;
        data.vertices.resize(positions->count);
        fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec3>(
            asset_, *positions, [&](fastgltf::math::fvec3 v, std::size_t i) {
                data.vertices[i].position = {v.x(), v.y(), v.z()};
                data.vertices[i].normal = glm::vec3(0.0f);
                data.vertices[i].uv = glm::vec2(0.0f);
            });

        bool haveNormals = false;
        if (const auto* normals = accessorFor(primitive, "NORMAL", fastgltf::AccessorType::Vec3);
            normals != nullptr && normals->count == positions->count) {
            fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec3>(
                asset_, *normals, [&](fastgltf::math::fvec3 n, std::size_t i) {
                    data.vertices[i].normal = {n.x(), n.y(), n.z()};
                });
            haveNormals = true;
        } else if (primitive.findAttribute("NORMAL") != primitive.attributes.cend()) {
            warn(fmt::format("{}: NORMAL attribute malformed; normals regenerated", where));
        }

        // ADR-2177: the UV set the material's textures name, through their KHR_texture_transform.
        const UvChannel channel =
            primitive.materialIndex.has_value() ? uvChannelFor(*primitive.materialIndex) : UvChannel{};
        const std::string uvName = fmt::format("TEXCOORD_{}", channel.set);
        const auto* uvs = accessorFor(primitive, uvName, fastgltf::AccessorType::Vec2);
        if ((uvs == nullptr || uvs->count != positions->count) && channel.set != 0) {
            warn(fmt::format("{}: its material's textures use {}, which the primitive does not have; TEXCOORD_0 used",
                             where, uvName));
            uvs = accessorFor(primitive, "TEXCOORD_0", fastgltf::AccessorType::Vec2);
        }
        if (uvs != nullptr && uvs->count == positions->count) {
            fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec2>(
                asset_, *uvs, [&](fastgltf::math::fvec2 uv, std::size_t i) {
                    const glm::vec2 raw(uv.x(), uv.y());
                    data.vertices[i].uv = channel.transformed ? glm::vec2(channel.transform * glm::vec3(raw, 1.0f)) : raw;
                });
        }

        const auto vertexCount = static_cast<std::uint32_t>(data.vertices.size());
        bool indexOutOfRange = false;
        if (!primitive.indicesAccessor.has_value()) {
            // The vertices in order. Made here and not by the parser (Options::GenerateMeshIndices), which makes them for
            // whatever number of vertices the file states, before that is checked (ADR-3524).
            if (vertexCount % 3 != 0) {
                warn(fmt::format("{}: its vertices are not a triangle list; primitive skipped", where));
                return std::nullopt;
            }
            data.indices.resize(vertexCount);
            std::iota(data.indices.begin(), data.indices.end(), 0u);
        } else if (*primitive.indicesAccessor >= asset_.accessors.size()) {
            warn(fmt::format("{}: missing index accessor; primitive skipped", where));
            return std::nullopt;
        } else {
            const auto& indices = asset_.accessors[*primitive.indicesAccessor];
            if (indices.type != fastgltf::AccessorType::Scalar || indices.count % 3 != 0 || indices.count == 0) {
                warn(fmt::format("{}: index accessor is not a triangle list; primitive skipped", where));
                return std::nullopt;
            }
            data.indices.resize(indices.count);
            fastgltf::iterateAccessorWithIndex<std::uint32_t>(
                asset_, indices, [&](std::uint32_t index, std::size_t i) {
                    data.indices[i] = index;
                    indexOutOfRange = indexOutOfRange || index >= vertexCount;
                });
        }
        if (indexOutOfRange) {
            warn(fmt::format("{}: index out of range; primitive skipped", where));
            return std::nullopt;
        }

        if (!haveNormals) {
            if (options_.generateNormals) {
                data.computeNormals();
            } else {
                warn(fmt::format("{}: no normals and generateNormals is off", where));
            }
        }
        readSkinInfluences(primitive, data, where);
        readMorphTargets(primitive, data, where);
        return data;
    }

    // The file's own normal once the surface under it has turned from `rest` to `now`. A surface that has not turned keeps it exactly; one whose own
    // normal is the smooth one gets the new smooth one; fur, or a hard edge, whose normals were made by hand turns them along (ADR-3290).
    static glm::vec3 turned(const glm::vec3& own, const glm::vec3& rest, const glm::vec3& now) {
        if (now == rest) {
            return own;
        }
        const float c = glm::dot(rest, now);
        if (glm::dot(own, rest) > 0.9999f || c < -0.999f) {
            return now;
        }
        const glm::vec3 k = glm::cross(rest, now);
        return own + glm::cross(k, own) + (glm::cross(k, glm::cross(k, own)) / (1.0f + c));
    }

    // POSITION and NORMAL offsets per target (TANGENT is not read: this engine's vertex has no tangent to move). A
    // target with no NORMAL offsets gets them from its own shape: how its smooth normals have turned, exact at weight 1,
    // which is how a keyed simulation plays each key; what does not move keeps its shading (ADR-3290). A malformed target drops them all: a mesh that morphs
    // some of the way is worse than one that does not.
    void readMorphTargets(const fastgltf::Primitive& primitive, scene::MeshData& data, const std::string& where) {
        const std::size_t count = primitive.targets.size();
        if (count == 0) {
            return;
        }
        if (count > scene::kMaxMorphTargets) {
            return; // planMorphs said so, per node
        }
        const std::size_t vertices = data.vertices.size();
        scene::MorphTargets morph;
        morph.count = static_cast<std::uint32_t>(count);
        morph.positions.assign(count * vertices, glm::vec3(0.0f));
        morph.normals.assign(count * vertices, glm::vec3(0.0f));
        morph.reach.assign(count, 0.0f);
        std::size_t derived = 0;
        for (std::size_t t = 0; t < count; ++t) {
            const auto read = [&](std::string_view attribute, std::vector<glm::vec3>& into) -> int {
                const auto it = primitive.findTargetAttribute(t, attribute);
                if (it == primitive.targets[t].cend()) {
                    return 0;
                }
                if (it->accessorIndex >= asset_.accessors.size() ||
                    asset_.accessors[it->accessorIndex].type != fastgltf::AccessorType::Vec3 ||
                    asset_.accessors[it->accessorIndex].count != vertices) {
                    return -1;
                }
                fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec3>(
                    asset_, asset_.accessors[it->accessorIndex], [&](fastgltf::math::fvec3 v, std::size_t i) {
                        into[t * vertices + i] = {v.x(), v.y(), v.z()};
                    });
                return 1;
            };
            const int positions = read("POSITION", morph.positions);
            const int normals = read("NORMAL", morph.normals);
            if (positions < 0 || normals < 0) {
                warn(fmt::format("{}: morph target {} has a POSITION or NORMAL offset that is not one vec3 per vertex; "
                                 "drawn without its morph targets",
                                 where, t));
                return;
            }
            if (normals == 0 && positions == 1) {
                scene::MeshData shape;
                shape.vertices = data.vertices;
                shape.indices = data.indices;
                shape.computeNormals();
                std::vector<glm::vec3> rest(vertices); // the smooth normals of the shape it rests in
                for (std::size_t v = 0; v < vertices; ++v) {
                    rest[v] = shape.vertices[v].normal;
                    shape.vertices[v].position += morph.positions[t * vertices + v];
                }
                shape.computeNormals();
                for (std::size_t v = 0; v < vertices; ++v) {
                    morph.normals[t * vertices + v] = turned(data.vertices[v].normal, rest[v], shape.vertices[v].normal) - data.vertices[v].normal;
                }
                ++derived;
            }
            float reach = 0.0f;
            for (std::size_t v = 0; v < vertices; ++v) {
                const glm::vec3& d = morph.positions[t * vertices + v];
                if (!std::isfinite(d.x) || !std::isfinite(d.y) || !std::isfinite(d.z)) {
                    warn(fmt::format("{}: morph target {} has a non-finite offset; drawn without its morph targets",
                                     where, t));
                    return;
                }
                reach = std::max(reach, glm::length(d));
            }
            morph.reach[t] = reach;
        }
        if (derived > 0) {
            log::debug("{}: {} morph target(s) carry no NORMAL offsets; derived from each target's shape", where,
                       derived);
        }
        data.morph = std::move(morph);
    }

    // ADR-086: JOINTS_0 / WEIGHTS_0 into MeshData::skin. Only the first influence set is read;
    // JOINTS_1 and beyond are warned about and dropped, which costs a vertex its fifth-heaviest
    // influence and never its heaviest, because glTF orders them by weight.
    void readSkinInfluences(const fastgltf::Primitive& primitive, scene::MeshData& data,
                            const std::string& where) {
        const auto* joints = accessorFor(primitive, "JOINTS_0", fastgltf::AccessorType::Vec4);
        const auto* weights = accessorFor(primitive, "WEIGHTS_0", fastgltf::AccessorType::Vec4);
        if (joints == nullptr || weights == nullptr) {
            if (joints != nullptr || weights != nullptr) {
                warn(fmt::format("{}: JOINTS_0 without WEIGHTS_0 (or the reverse); mesh left unskinned",
                                 where));
            }
            return;
        }
        if (joints->count != data.vertices.size() || weights->count != data.vertices.size()) {
            warn(fmt::format("{}: skin attributes do not match the vertex count; mesh left unskinned", where));
            return;
        }
        if (primitive.findAttribute("JOINTS_1") != primitive.attributes.cend()) {
            warn(fmt::format("{}: more than four influences per vertex; JOINTS_1 and beyond ignored", where));
        }
        data.skin.assign(data.vertices.size(), scene::SkinInfluence{});
        bool clamped = false;
        fastgltf::iterateAccessorWithIndex<fastgltf::math::u32vec4>(
            asset_, *joints, [&](fastgltf::math::u32vec4 j, std::size_t i) {
                for (std::size_t k = 0; k < 4; ++k) {
                    const std::uint32_t index = j[k];
                    clamped = clamped || index >= scene::kMaxPaletteJoints;
                    data.skin[i].joints[k] =
                        static_cast<std::uint16_t>(std::min<std::uint32_t>(index, scene::kMaxPaletteJoints - 1));
                }
            });
        fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec4>(
            asset_, *weights, [&](fastgltf::math::fvec4 w, std::size_t i) {
                glm::vec4 v(w.x(), w.y(), w.z(), w.w());
                v = glm::max(v, glm::vec4(0.0f));
                const float sum = v.x + v.y + v.z + v.w;
                // Exporters drift, and an unnormalised weight shrinks or inflates the whole
                // vertex rather than distorting it locally, which reads as the mesh collapsing.
                data.skin[i].weights = sum > 1e-6f ? v / sum : glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
            });
        if (clamped) {
            warn(fmt::format("{}: joint index beyond the {}-joint palette; clamped", where,
                             scene::kMaxPaletteJoints));
        }
    }

    // ---- materials -----------------------------------------------------------------------------

    scene::Material materialFor(const fastgltf::Primitive& primitive, const std::string& label,
                                std::string* nameOut = nullptr) {
        scene::Material material;
        // Defaults for primitives without a material: glTF's white, rough dielectric.
        material.baseColor = glm::vec3(1.0f);
        material.opacity = 1.0f;
        material.emissiveColor = glm::vec3(0.0f);
        material.emissiveIntensity = 0.0f;
        material.roughness = 0.5f;
        material.metallic = 0.0f;
        if (!primitive.materialIndex.has_value()) {
            return material;
        }
        const std::size_t index = *primitive.materialIndex;
        if (index >= asset_.materials.size()) {
            warn(fmt::format("{}: material index {} out of range; default material used", label, index));
            return material;
        }
        materialsUsed_.insert(index);
        const auto& src = asset_.materials[index];
        const auto& pbr = src.pbrData;
        material.baseColor = {static_cast<float>(pbr.baseColorFactor.x()),
                              static_cast<float>(pbr.baseColorFactor.y()),
                              static_cast<float>(pbr.baseColorFactor.z())};
        material.opacity = static_cast<float>(pbr.baseColorFactor.w());
        material.metallic = static_cast<float>(pbr.metallicFactor);
        material.roughness = static_cast<float>(pbr.roughnessFactor);
        material.emissiveColor = toGlm(src.emissiveFactor);
        const bool emissiveFactorZero = material.emissiveColor == glm::vec3(0.0f);
        material.emissiveIntensity = (emissiveFactorZero && !src.emissiveTexture.has_value())
                                         ? 0.0f
                                         : static_cast<float>(src.emissiveStrength);
        material.alphaMode = toAlphaMode(src.alphaMode);
        material.alphaCutoff = static_cast<float>(src.alphaCutoff);
        material.doubleSided = src.doubleSided;
        material.unlit = src.unlit;
        if (src.normalTexture.has_value()) {
            material.normalScale = static_cast<float>(src.normalTexture->scale);
        }
        if (src.occlusionTexture.has_value()) {
            material.occlusionStrength = static_cast<float>(src.occlusionTexture->strength);
        }

        const std::string materialLabel =
            src.name.empty() ? fmt::format("material{}", index) : toStd(src.name);
        if (nameOut != nullptr) {
            *nameOut = materialLabel;
        }
        if (pbr.baseColorTexture.has_value()) {
            material.baseColorTexture = textureRef(*pbr.baseColorTexture, true, materialLabel, "baseColor");
        }
        if (pbr.metallicRoughnessTexture.has_value()) {
            material.metallicRoughnessTexture =
                textureRef(*pbr.metallicRoughnessTexture, false, materialLabel, "metallicRoughness");
        }
        if (src.normalTexture.has_value()) {
            material.normalTexture = textureRef(*src.normalTexture, false, materialLabel, "normal");
        }
        if (src.emissiveTexture.has_value()) {
            material.emissiveTexture = textureRef(*src.emissiveTexture, true, materialLabel, "emissive");
        }
        if (src.occlusionTexture.has_value()) {
            material.occlusionTexture = textureRef(*src.occlusionTexture, false, materialLabel, "occlusion");
        }
        // ADR-1819: glass. KHR_materials_transmission's factor, KHR_materials_ior's index and KHR_materials_volume's
        // thickness and attenuation, drawn after the refraction copy (ADR-1603's phase), as glTF defines them:
        //   no volume (or thicknessFactor 0): thin-walled -- the view passes straight through, unbent (the spec's
        //     thin-walled case; Filament's solid-sphere model moves nothing at thickness 0 either);
        //   a volume: the view bends by the ior across thicknessFactor (scene units), the exit point projected;
        //   absorption = -ln(attenuationColor) / attenuationDistance per channel, over that path (none at infinity);
        //   transmission is kept, so the diffuse gives way to what is transmitted (ADR-1819's glass mode).
        // A transmission texture is not read (the factor stands for the whole surface). The alpha mode is left as
        // exported: a BLEND glass (Blender writes BLEND as the fallback for viewers without the extension) refracts
        // where the ladder has refraction and falls back to its blend where it does not (SceneRenderer decides).
        if (options_.importTransmission && src.transmission && src.transmission->transmissionFactor > 0.0f) {
            scene::Refraction& r = material.refraction;
            r.transmission = std::clamp(static_cast<float>(src.transmission->transmissionFactor), 0.0f, 1.0f);
            r.ior = std::clamp(static_cast<float>(src.ior), 1.0f, 3.0f);
            r.strength = 0.0f;
            r.opacity = 0.0f;
            r.thickness = 0.0f;
            r.absorption = glm::vec3(0.0f);
            if (src.volume) {
                r.thickness = std::max(static_cast<float>(src.volume->thicknessFactor), 0.0f);
                const float distance = static_cast<float>(src.volume->attenuationDistance);
                if (std::isfinite(distance) && distance > 0.0f) {
                    for (int c = 0; c < 3; ++c) {
                        const float colour = std::clamp(static_cast<float>(src.volume->attenuationColor[c]), 1e-4f, 1.0f);
                        r.absorption[c] = -std::log(colour) / distance;
                    }
                }
            }
            if (src.transmission->transmissionTexture.has_value()) {
                warn(fmt::format("material '{}': the transmission texture is ignored (its factor is used)", materialLabel));
            }
        }
        const bool transmissionUsed = options_.importTransmission && src.transmission;
        if ((src.transmission && !transmissionUsed) || (src.volume && !transmissionUsed) || src.clearcoat ||
            src.sheen || src.specular || src.iridescence || src.anisotropy) {
            warn(fmt::format("material '{}': advanced KHR_materials_* extensions ignored", materialLabel));
        }
        return material;
    }

    // ---- textures ------------------------------------------------------------------------------

    scene::TextureRef textureRef(const fastgltf::TextureInfo& info, bool srgb,
                                 const std::string& materialLabel, const char* slot) {
        scene::TextureRef ref;
        if (!options_.loadImages) {
            return ref;
        }
        if (info.textureIndex >= asset_.textures.size()) {
            warn(fmt::format("material '{}': {} texture index {} out of range", materialLabel, slot,
                             info.textureIndex));
            return ref;
        }
        const auto& texture = asset_.textures[info.textureIndex];
        if (!texture.imageIndex.has_value()) {
            warn(fmt::format("material '{}': {} texture has no supported image source (KTX2/WebP/DDS only)",
                             materialLabel, slot));
            return ref;
        }
        // The set and the transform are not per texture here: the primitive's one UV channel carries them
        // (uvChannelFor, ADR-2177), which reads this texture's own set when its material's textures agree.
        ref.texture = textureFor(*texture.imageIndex, srgb);
        ref.uvSet = 0; // the vertex's one UV, which uvChannelFor filled from the set this texture names
        if (texture.samplerIndex.has_value() && *texture.samplerIndex < asset_.samplers.size()) {
            const auto& sampler = asset_.samplers[*texture.samplerIndex];
            ref.wrapU = toWrap(sampler.wrapS);
            ref.wrapV = toWrap(sampler.wrapT);
            ref.linearFilter =
                !(sampler.magFilter.has_value() && sampler.magFilter.value() == fastgltf::Filter::Nearest);
        }
        return ref;
    }

    // ---- ADR-2177: the UV channel ----------------------------------------------------------------
    //
    // A vertex carries one UV. glTF lets each texture of a material name its own TEXCOORD set and its
    // own KHR_texture_transform; when every texture of a material names the same set and the same
    // transform -- every real export we have, and the case an emissive-only material always is -- that
    // set is read into the vertex UV and the transform baked into it here, once, for all of the
    // material's textures alike, so the shader pays nothing and samples every slot through `uv`.
    // Textures that disagree cannot share one channel: TEXCOORD_0 untransformed is used for all of
    // them (the behaviour before ADR-2177), with a warning naming the slots.
    struct UvChannel {
        std::size_t set = 0;
        glm::mat3 transform{1.0f}; // uv' = transform * (u, v, 1)
        bool transformed = false;
    };

    static std::size_t uvSetOf(const fastgltf::TextureInfo& info) {
        // KHR_texture_transform's own texCoord overrides the textureInfo's.
        if (info.transform && info.transform->texCoordIndex.has_value()) {
            return *info.transform->texCoordIndex;
        }
        return info.texCoordIndex;
    }

    // KHR_texture_transform: T * R * S, as the extension's specification writes it (column-major).
    static UvChannel channelOf(const fastgltf::TextureInfo& info) {
        UvChannel c;
        c.set = uvSetOf(info);
        if (info.transform) {
            const auto& t = *info.transform;
            const float cs = std::cos(static_cast<float>(t.rotation));
            const float sn = std::sin(static_cast<float>(t.rotation));
            const glm::mat3 translation(glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f),
                                        glm::vec3(static_cast<float>(t.uvOffset.x()), static_cast<float>(t.uvOffset.y()), 1.0f));
            const glm::mat3 rotation(glm::vec3(cs, -sn, 0.0f), glm::vec3(sn, cs, 0.0f), glm::vec3(0.0f, 0.0f, 1.0f));
            const glm::mat3 scale(glm::vec3(static_cast<float>(t.uvScale.x()), 0.0f, 0.0f),
                                  glm::vec3(0.0f, static_cast<float>(t.uvScale.y()), 0.0f), glm::vec3(0.0f, 0.0f, 1.0f));
            c.transform = translation * rotation * scale;
            c.transformed = c.transform != glm::mat3(1.0f);
        }
        return c;
    }

    UvChannel uvChannelFor(std::size_t materialIndex) {
        if (const auto it = uvChannels_.find(materialIndex); it != uvChannels_.end()) {
            return it->second;
        }
        UvChannel chosen;
        if (materialIndex < asset_.materials.size()) {
            const auto& m = asset_.materials[materialIndex];
            std::vector<std::pair<const char*, const fastgltf::TextureInfo*>> slots;
            if (m.pbrData.baseColorTexture) slots.emplace_back("baseColor", &*m.pbrData.baseColorTexture);
            if (m.pbrData.metallicRoughnessTexture)
                slots.emplace_back("metallicRoughness", &*m.pbrData.metallicRoughnessTexture);
            if (m.normalTexture) slots.emplace_back("normal", &*m.normalTexture);
            if (m.occlusionTexture) slots.emplace_back("occlusion", &*m.occlusionTexture);
            if (m.emissiveTexture) slots.emplace_back("emissive", &*m.emissiveTexture);
            bool agree = true;
            std::string described;
            for (std::size_t i = 0; i < slots.size(); ++i) {
                const UvChannel c = channelOf(*slots[i].second);
                if (i == 0) {
                    chosen = c;
                } else if (c.set != chosen.set || c.transform != chosen.transform) {
                    agree = false;
                }
                described += fmt::format("{}{} TEXCOORD_{}{}", i == 0 ? "" : ", ", slots[i].first, c.set,
                                         c.transformed ? " transformed" : "");
            }
            if (!agree) {
                const std::string label =
                    m.name.empty() ? fmt::format("material{}", materialIndex) : toStd(m.name);
                warn(fmt::format("material '{}': its textures use different UV sets or transforms ({}); one UV "
                                 "channel per material is supported, so all of them use TEXCOORD_0 untransformed",
                                 label, described));
                chosen = UvChannel{};
            }
        }
        uvChannels_.emplace(materialIndex, chosen);
        return chosen;
    }

    scene::TextureId textureFor(std::size_t imageIndex, bool srgb) {
        const auto key = std::make_pair(imageIndex, srgb);
        if (const auto it = textureCache_.find(key); it != textureCache_.end()) {
            return it->second;
        }
        scene::TextureId id = scene::kInvalidTexture;
        if (auto decoded = decodeImage(imageIndex, srgb)) {
            id = local_.addTexture(std::move(*decoded));
        }
        textureCache_.emplace(key, id);
        return id;
    }

    std::optional<scene::TextureData> decodeImage(std::size_t imageIndex, bool srgb) {
        if (imageIndex >= asset_.images.size()) {
            warn(fmt::format("image index {} out of range", imageIndex));
            return std::nullopt;
        }
        const auto& image = asset_.images[imageIndex];
        const std::string name =
            image.name.empty() ? fmt::format("{}/image{}", fileLabel_, imageIndex) : toStd(image.name);

        Result<scene::TextureData> result = fail("");
        if (const auto* bufferView = std::get_if<fastgltf::sources::BufferView>(&image.data)) {
            result = decodeFromBufferView(*bufferView, srgb, name);
        } else if (const auto* uri = std::get_if<fastgltf::sources::URI>(&image.data)) {
            if (uri->fileByteOffset != 0) {
                warn(fmt::format("image '{}': URI byte offsets are not supported", name));
                return std::nullopt;
            }
            const std::filesystem::path file = directory_ / uri->uri.fspath();
            if (auto may = fence::admitFrom(directory_, file); !may) { // ADR-3500
                warn(fmt::format("image '{}': {}; texture skipped", name, may.error().message));
                return std::nullopt;
            }
            result = options_.images != nullptr
                         ? options_.images->fromFile(file, srgb, [&] { return loadImage(file, srgb); })
                         : loadImage(file, srgb);
            if (result) {
                result->name = name;
                // ADR-2110: by resolved path, so assets that reference one image file can share its texture
                std::error_code ec;
                const auto canonical = std::filesystem::weakly_canonical(file, ec);
                result->source = (ec ? file.lexically_normal() : canonical).string();
            }
        } else if (const auto bytes = inMemoryBytes(image.data); !bytes.empty()) {
            result = decodeBytes(bytes, srgb, name);
        } else {
            warn(fmt::format("image '{}': unsupported image source; texture skipped", name));
            return std::nullopt;
        }
        if (!result) {
            warn(fmt::format("image '{}' could not be decoded ({}); texture skipped", name,
                             result.error().message));
            return std::nullopt;
        }
        if (result->isHdr()) {
            warn(fmt::format("image '{}': HDR material textures are not supported; texture skipped", name));
            return std::nullopt;
        }
        return std::move(*result);
    }

    Result<scene::TextureData> decodeFromBufferView(const fastgltf::sources::BufferView& source, bool srgb,
                                                    const std::string& name) {
        if (source.bufferViewIndex >= asset_.bufferViews.size()) {
            return fail("bufferView index {} out of range", source.bufferViewIndex);
        }
        const auto& view = asset_.bufferViews[source.bufferViewIndex];
        if (view.bufferIndex >= asset_.buffers.size()) {
            return fail("buffer index {} out of range", view.bufferIndex);
        }
        const auto bytes = inMemoryBytes(asset_.buffers[view.bufferIndex].data);
        if (bytes.empty()) {
            return fail("buffer {} is not resident in memory", view.bufferIndex);
        }
        if (view.byteOffset > bytes.size() || view.byteLength > bytes.size() - view.byteOffset) {
            return fail("bufferView {} exceeds buffer {} ({} bytes)", source.bufferViewIndex,
                        view.bufferIndex, bytes.size());
        }
        return decodeBytes(bytes.subspan(view.byteOffset, view.byteLength), srgb, name);
    }

    // ADR-3065: bytes inside the file, through the load's decode cache when there is one. The name is the asking
    // file's own either way (a hit carries the name of whichever file decoded it first).
    Result<scene::TextureData> decodeBytes(std::span<const std::uint8_t> bytes, bool srgb, const std::string& name) {
        if (options_.images == nullptr) {
            return loadImageFromMemory(bytes, srgb, name);
        }
        auto result = options_.images->fromBytes(bytes, srgb, [&] { return loadImageFromMemory(bytes, srgb, name); });
        if (result) {
            result->name = name;
        }
        return result;
    }

    // ---- lights and cameras --------------------------------------------------------------------

    void importLight(const fastgltf::Node& node, const std::string& label, const glm::mat4& world) {
        const std::size_t index = *node.lightIndex;
        if (index >= asset_.lights.size()) {
            warn(fmt::format("node '{}': light index {} out of range", label, index));
            return;
        }
        const auto& src = asset_.lights[index];
        scene::PunctualLight light;
        light.name = src.name.empty() ? label : toStd(src.name);
        light.type = toLightType(src.type);
        light.position = glm::vec3(world * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
        light.direction = safeNormalize(glm::vec3(world * glm::vec4(0.0f, 0.0f, -1.0f, 0.0f)),
                                        glm::vec3(0.0f, 0.0f, -1.0f));
        light.color = toGlm(src.color);
        light.intensity = static_cast<float>(src.intensity);
        light.range = static_cast<float>(src.range.value_or(0.0f));
        light.innerConeAngle = static_cast<float>(src.innerConeAngle.value_or(0.0f));
        light.outerConeAngle =
            static_cast<float>(src.outerConeAngle.value_or(std::numbers::pi_v<float> / 4.0f));
        local_.addLight(std::move(light));
    }

    void importCamera(const fastgltf::Node& node, const std::string& label, const glm::mat4& world) {
        const std::size_t index = *node.cameraIndex;
        if (index >= asset_.cameras.size()) {
            warn(fmt::format("node '{}': camera index {} out of range", label, index));
            return;
        }
        const auto& src = asset_.cameras[index];
        const auto* perspective = std::get_if<fastgltf::Camera::Perspective>(&src.camera);
        if (perspective == nullptr) {
            warn(fmt::format("node '{}': orthographic camera ignored", label));
            return;
        }
        scene::Camera camera;
        camera.name = src.name.empty() ? label : toStd(src.name);
        camera.position = glm::vec3(world * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
        const glm::vec3 forward = safeNormalize(glm::vec3(world * glm::vec4(0.0f, 0.0f, -1.0f, 0.0f)),
                                                glm::vec3(0.0f, 0.0f, -1.0f));
        camera.target = camera.position + forward;
        camera.up =
            safeNormalize(glm::vec3(world * glm::vec4(0.0f, 1.0f, 0.0f, 0.0f)), glm::vec3(0.0f, 1.0f, 0.0f));
        camera.fovYRadians = static_cast<float>(perspective->yfov);
        camera.nearPlane = static_cast<float>(perspective->znear);
        camera.farPlane = static_cast<float>(perspective->zfar.value_or(200.0f));
        local_.cameras.push_back(std::move(camera));
    }

    static glm::vec3 safeNormalize(const glm::vec3& v, const glm::vec3& fallback) {
        const float len = glm::length(v);
        return len > 1e-12f ? v / len : fallback;
    }

    const fastgltf::Asset& asset_;
    std::filesystem::path directory_;
    const GltfLoadOptions& options_;
    std::string fileLabel_;
    scene::Scene local_;
    std::vector<std::string> warnings_;
    std::map<std::tuple<std::size_t, std::size_t, int>, scene::MeshId> meshCache_;
    std::map<std::pair<std::size_t, bool>, scene::TextureId> textureCache_;
    std::set<std::size_t> materialsUsed_;
    std::map<std::size_t, UvChannel> uvChannels_; // ADR-2177, by material index
    // ADR-086: skin index -> rig index in `local_`, and per skin, node index -> joint index.
    std::vector<int> rigForSkin_;
    std::vector<std::vector<int>> nodeToJoint_;
    // ADR-3159: node -> parent node, the node animation's rig (-1: none) and node -> its palette entry in that rig.
    std::vector<int> parent_;
    int nodeRig_ = -1;
    std::vector<int> nodePalette_;
    // Morph targets: node index -> its run of weights, the file's morph rig (-1: none yet), and mesh index -> the
    // target names the file gives (`extras.targetNames`, which Blender writes from the shape key names).
    std::map<std::size_t, MorphRun> morphRuns_;
    int morphRig_ = -1;
    std::map<std::size_t, std::vector<std::string>> targetNames_;
};

// Appends everything from `from` into `into`, offsetting mesh and texture ids.
void merge(scene::Scene& from, scene::Scene& into) {
    const auto meshOffset = static_cast<scene::MeshId>(into.meshes.size());
    const auto textureOffset = static_cast<scene::TextureId>(into.textures.size());
    const auto rigOffset = static_cast<scene::RigId>(into.rigs.size());
    const auto offsetRef = [textureOffset](scene::TextureRef& ref) {
        if (ref.valid()) {
            ref.texture += textureOffset;
        }
    };
    for (auto& entity : from.entities) {
        if (entity.mesh != scene::kInvalidMesh) {
            entity.mesh += meshOffset;
        }
        if (entity.rig != scene::kInvalidRig) {
            entity.rig += rigOffset;
        }
        offsetRef(entity.material.baseColorTexture);
        offsetRef(entity.material.metallicRoughnessTexture);
        offsetRef(entity.material.normalTexture);
        offsetRef(entity.material.emissiveTexture);
        offsetRef(entity.material.occlusionTexture);
        offsetRef(entity.material.heightTexture);
    }
    for (auto& mesh : from.meshes) {
        into.addMesh(std::move(mesh));
    }
    for (auto& texture : from.textures) {
        into.addTexture(std::move(texture));
    }
    for (auto& entity : from.entities) {
        into.entities.push_back(std::move(entity));
    }
    for (auto& light : from.lights) {
        into.addLight(std::move(light));
    }
    for (auto& camera : from.cameras) {
        into.cameras.push_back(std::move(camera));
    }
    for (auto& rig : from.rigs) {
        into.rigs.push_back(std::move(rig));
    }
}

} // namespace

namespace {

// ADR-3500: the parser opens the buffer files a model names as it reads it, so for a model that came with somebody
// else's project they are read here first. The model is JSON, or a GLB whose first chunk is.
Result<void> admitBuffers(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::array<std::uint8_t, 20> head{};
    in.read(reinterpret_cast<char*>(head.data()), head.size());
    std::string text;
    if (in && std::memcmp(head.data(), "glTF", 4) == 0) {
        std::uint32_t length = 0;
        std::memcpy(&length, head.data() + 12, sizeof length);
        std::error_code ec;
        if (length > std::filesystem::file_size(path, ec) || ec) {
            return fail("glTF '{}' is cut short", path.string());
        }
        text.resize(length);
        in.read(text.data(), static_cast<std::streamsize>(length));
    } else {
        in.clear();
        in.seekg(0);
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    const nlohmann::json model = nlohmann::json::parse(text, nullptr, false);
    const auto buffers = model.is_object() ? model.find("buffers") : model.end();
    if (buffers == model.end() || !buffers->is_array()) {
        return {}; // not one the parser reads either
    }
    for (const nlohmann::json& buffer : *buffers) {
        if (!buffer.is_object() || !buffer.contains("uri") || !buffer["uri"].is_string()) {
            continue;
        }
        const std::string& uri = buffer["uri"].get_ref<const std::string&>();
        if (uri.starts_with("data:")) {
            continue;
        }
        if (auto may = fence::admitFrom(path, path.parent_path() / fastgltf::URI(uri).fspath()); !may) {
            return may;
        }
    }
    return {};
}

} // namespace

Result<GltfLoadSummary> loadGltf(const std::filesystem::path& path, scene::Scene& into,
                                 const GltfLoadOptions& options) {
    if (auto may = fence::admit(path); !may) { // ADR-3500
        return std::unexpected(may.error());
    }
    const auto start = Clock::now();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return fail("glTF file not found: '{}'", path.string());
    }
    if (fence::fenced(path)) {
        if (auto may = admitBuffers(path); !may) {
            return std::unexpected(may.error());
        }
    }

    auto data = fastgltf::GltfDataBuffer::FromPath(path);
    if (data.error() != fastgltf::Error::None) {
        return fail("cannot read glTF '{}': {}", path.string(), fastgltf::getErrorMessage(data.error()));
    }

    fastgltf::Parser parser(
        fastgltf::Extensions::KHR_lights_punctual | fastgltf::Extensions::KHR_materials_emissive_strength |
        fastgltf::Extensions::KHR_texture_transform | fastgltf::Extensions::KHR_mesh_quantization |
        // ADR-1819: glass
        fastgltf::Extensions::KHR_materials_transmission | fastgltf::Extensions::KHR_materials_volume |
        fastgltf::Extensions::KHR_materials_ior);
    // ADR-2110: external images are NOT loaded by the parser: their URI survives, so decodeImage reads the file itself
    // and records which file it was (the key a flattened scene shares textures by)
    constexpr auto kOptions = fastgltf::Options::LoadExternalBuffers |
                              fastgltf::Options::DecomposeNodeMatrices | fastgltf::Options::AllowDouble;
    // A mesh's `extras.targetNames`: the names of its morph targets, as Blender's exporter writes them (the shape keys').
    std::map<std::size_t, std::vector<std::string>> targetNames;
    parser.setUserPointer(&targetNames);
    parser.setExtrasParseCallback([](simdjson::dom::object* extras, std::size_t index, fastgltf::Category category,
                                     void* user) {
        if (category != fastgltf::Category::Meshes || extras == nullptr || user == nullptr) {
            return;
        }
        simdjson::dom::array list;
        if ((*extras)["targetNames"].get_array().get(list) != simdjson::SUCCESS) {
            return;
        }
        std::vector<std::string> names;
        for (const simdjson::dom::element item : list) {
            std::string_view name;
            if (item.get_string().get(name) != simdjson::SUCCESS) {
                return;
            }
            names.emplace_back(name);
        }
        (*static_cast<std::map<std::size_t, std::vector<std::string>>*>(user))[index] = std::move(names);
    });
    auto asset = parser.loadGltf(data.get(), path.parent_path(), kOptions);
    if (asset.error() != fastgltf::Error::None) {
        return fail("failed to parse glTF '{}': {}", path.string(), fastgltf::getErrorMessage(asset.error()));
    }

    const std::vector<std::string> missing = emptyWhatIsNotThere(asset.get());
    Importer importer(asset.get(), path.parent_path(), options, path.stem().string(), std::move(targetNames));
    importer.run();

    scene::Scene& local = importer.local();
    GltfLoadSummary summary;
    summary.meshes = local.meshes.size();
    summary.entities = local.entities.size();
    summary.materials = importer.materialCount();
    summary.textures = local.textures.size();
    summary.lights = local.lights.size();
    summary.cameras = local.cameras.size();
    summary.rigs = local.rigs.size();
    for (const auto& rig : local.rigs) {
        summary.joints += rig.skeleton.jointCount();
        summary.clips += rig.clips.size();
    }
    std::tie(summary.boundsMin, summary.boundsMax) = local.bounds();
    summary.warnings = missing;
    summary.warnings.insert(summary.warnings.end(), importer.warnings().begin(), importer.warnings().end());

    merge(local, into);

    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    for (const auto& warning : summary.warnings) {
        log::warn("glTF '{}': {}", path.filename().string(), warning);
    }
    log::info(
        "loaded glTF '{}': {} meshes, {} entities, {} materials, {} textures, {} lights, {} cameras, "
        "{} rig(s)/{} joints/{} clips, bounds "
        "[{:.3f} {:.3f} {:.3f}]..[{:.3f} {:.3f} {:.3f}], {} warning(s), {:.1f} ms",
        path.filename().string(), summary.meshes, summary.entities, summary.materials, summary.textures,
        summary.lights, summary.cameras, summary.rigs, summary.joints, summary.clips,
        static_cast<double>(summary.boundsMin.x),
        static_cast<double>(summary.boundsMin.y), static_cast<double>(summary.boundsMin.z),
        static_cast<double>(summary.boundsMax.x), static_cast<double>(summary.boundsMax.y),
        static_cast<double>(summary.boundsMax.z), summary.warnings.size(), elapsed);
    return summary;
}

} // namespace avgen::assets
