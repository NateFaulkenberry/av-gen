#include "scene/scene.hpp"

#include <cstring>

#include <atomic>

#include "core/log.hpp"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/matrix_decompose.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace avgen::scene {
namespace {

// glm has no `isfinite` for vectors in this build, and the component-wise question is the only one
// worth asking here.
[[nodiscard]] bool finite(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

} // namespace

glm::mat4 Transform::matrix() const {
    return glm::translate(glm::mat4(1.0f), position) * glm::mat4_cast(rotation) *
           glm::scale(glm::mat4(1.0f), scale);
}

Transform Transform::fromMatrix(const glm::mat4& m) {
    Transform t;
    glm::vec3 skew;
    glm::vec4 perspective;
    if (glm::decompose(m, t.scale, t.rotation, t.position, skew, perspective)) {
        return t;
    }
    // glm::decompose refuses a matrix whose determinant is under float epsilon -- a uniform scale below about
    // 0.005 -- and this used to fall back to the identity, so an object shrunk toward zero by a route or a track
    // popped back to full size, unrotated, at the bottom (the parameters' hard minimum, 0.001, is exactly there).
    // An affine matrix is decomposed directly instead: the column lengths are the scale (one negated for a
    // mirror), the normalised columns the rotation, re-orthogonalised so a degenerate axis cannot break it.
    t = Transform{};
    t.position = glm::vec3(m[3]);
    glm::vec3 c[3] = {glm::vec3(m[0]), glm::vec3(m[1]), glm::vec3(m[2])};
    for (int i = 0; i < 3; ++i) {
        t.scale[i] = glm::length(c[i]);
    }
    if (glm::determinant(glm::mat3(m)) < 0.0f) {
        t.scale.x = -t.scale.x;
        c[0] = -c[0];
    }
    constexpr float kTiny = 1e-30f;
    if (t.scale.x * t.scale.x < kTiny && t.scale.y * t.scale.y < kTiny && t.scale.z * t.scale.z < kTiny) {
        return t; // no direction left to recover: keep the identity rotation
    }
    // Gram-Schmidt from the longest axis, completing any degenerate one with a cross product.
    int a = 0;
    for (int i = 1; i < 3; ++i) {
        if (std::abs(t.scale[i]) > std::abs(t.scale[a])) {
            a = i;
        }
    }
    const int b = (a + 1) % 3;
    const int d = (a + 2) % 3;
    glm::vec3 axes[3];
    axes[a] = c[a] / glm::length(c[a]);
    glm::vec3 vb = c[b] - axes[a] * glm::dot(axes[a], c[b]);
    if (glm::dot(vb, vb) < kTiny * 1e6f) {
        vb = std::abs(axes[a].x) < 0.9f ? glm::vec3(1.0f, 0.0f, 0.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
        vb = vb - axes[a] * glm::dot(axes[a], vb);
    }
    axes[b] = glm::normalize(vb);
    axes[d] = glm::cross(axes[a], axes[b]); // (a, b, d) is cyclic, so this is right-handed
    // Keep the third axis pointing where the matrix's own does, when it has one.
    if (glm::dot(c[d], c[d]) > kTiny && glm::dot(axes[d], c[d]) < 0.0f) {
        axes[d] = -axes[d];
        axes[b] = -axes[b];
    }
    t.rotation = glm::normalize(glm::quat_cast(glm::mat3(axes[0], axes[1], axes[2])));
    return t;
}

glm::mat4 Camera::view() const {
    const glm::vec3 forward = target - position;
    glm::vec3 viewUp = up;
    if (glm::dot(forward, forward) > 1e-12f && glm::dot(viewUp, viewUp) > 1e-12f) {
        const glm::vec3 direction = glm::normalize(forward);
        if (std::abs(glm::dot(direction, glm::normalize(viewUp))) > 0.999f) {
            viewUp = std::abs(direction.y) < 0.999f ? glm::vec3(0.0f, 1.0f, 0.0f)
                                                    : glm::vec3(0.0f, 0.0f, 1.0f);
        }
    }
    return glm::lookAtRH(position, target, viewUp);
}

glm::mat4 Camera::projection(float aspect) const {
    return glm::perspectiveRH_ZO(effectiveFovY(), aspect, nearPlane, farPlane);
}

bool TextureData::valid() const {
    return width > 0 && height > 0 && data.size() == static_cast<std::size_t>(width) * height * bytesPerPixel();
}

std::uint32_t activeMorphTargets(std::span<const float> weights, std::span<ActiveMorph> out) {
    std::uint32_t n = 0;
    const auto limit = static_cast<std::uint32_t>(std::min<std::size_t>(out.size(), kMaxActiveMorphTargets));
    if (limit == 0) {
        return 0;
    }
    // An insertion into a short list kept sorted by |weight| descending, then target ascending: O(targets x 8).
    for (std::size_t t = 0; t < weights.size(); ++t) {
        const float w = weights[t];
        if (w == 0.0f || !std::isfinite(w)) {
            continue;
        }
        const float a = std::abs(w);
        std::uint32_t at = n;
        while (at > 0 && std::abs(out[at - 1].weight) < a) {
            --at;
        }
        if (at >= limit) {
            continue;
        }
        const std::uint32_t last = std::min(n, limit - 1);
        for (std::uint32_t k = last; k > at; --k) {
            out[k] = out[k - 1];
        }
        out[at] = ActiveMorph{static_cast<std::uint32_t>(t), w};
        n = std::min(n + 1, limit);
    }
    return n;
}

void morphVertex(const MeshData& mesh, std::span<const ActiveMorph> active, std::size_t index, glm::vec3& position,
                 glm::vec3& normal) {
    const MorphTargets& morph = mesh.morph;
    const std::size_t vertices = mesh.vertices.size();
    if (morph.empty() || active.empty() || index >= vertices || !morph.valid(vertices)) {
        return;
    }
    for (const ActiveMorph& a : active) {
        if (a.target >= morph.count) {
            continue;
        }
        const std::size_t at = std::size_t{a.target} * vertices + index;
        position += a.weight * morph.positions[at];
        normal += a.weight * morph.normals[at];
    }
    const float len = glm::length(normal);
    normal = len > 1e-12f ? normal / len : mesh.vertices[index].normal;
}

bool MeshData::valid() const {
    if (vertices.empty() || indices.empty() || indices.size() % 3 != 0) {
        return false;
    }
    if (!morph.valid(vertices.size())) {
        return false;
    }
    const auto count = static_cast<std::uint32_t>(vertices.size());
    for (const std::uint32_t index : indices) {
        if (index >= count) {
            return false;
        }
    }
    return true;
}

std::pair<glm::vec3, glm::vec3> MeshData::bounds() const {
    if (vertices.empty()) {
        return {glm::vec3(0.0f), glm::vec3(0.0f)};
    }
    glm::vec3 lo(std::numeric_limits<float>::max());
    glm::vec3 hi(std::numeric_limits<float>::lowest());
    std::size_t dropped = 0;
    for (const auto& v : vertices) {
        // Counted, because the fold cannot report it. `glm::min`/`glm::max` are `(y<x)?y:x`, and a
        // NaN loses every comparison -- so a non-finite vertex is silently *discarded* and the box
        // comes out finite and too small. A mesh with a corrupt vertex then looks like a mesh with
        // a modelling mistake, and the number that would have said otherwise never existed.
        if (!finite(v.position)) {
            ++dropped;
            continue;
        }
        lo = glm::min(lo, v.position);
        hi = glm::max(hi, v.position);
    }
    if (dropped > 0) {
        log::warn("mesh '{}': {} of {} vertices are not finite and are not in its bounds", name,
                  dropped, vertices.size());
    }
    if (!glm::all(glm::lessThanEqual(lo, hi))) {
        // Every vertex was refused. Zero rather than the inverted seed: a caller testing a box it
        // was handed should see an empty one, not `FLT_MAX .. lowest()` masquerading as finite.
        return {glm::vec3(0.0f), glm::vec3(0.0f)};
    }
    return {lo, hi};
}

void MeshData::computeNormals() {
    for (auto& v : vertices) {
        v.normal = glm::vec3(0.0f);
    }
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        const std::uint32_t a = indices[i];
        const std::uint32_t b = indices[i + 1];
        const std::uint32_t c = indices[i + 2];
        if (a >= vertices.size() || b >= vertices.size() || c >= vertices.size()) {
            continue;
        }
        const glm::vec3 n = glm::cross(vertices[b].position - vertices[a].position,
                                       vertices[c].position - vertices[a].position); // area-weighted
        vertices[a].normal += n;
        vertices[b].normal += n;
        vertices[c].normal += n;
    }
    for (auto& v : vertices) {
        const float len = glm::length(v.normal);
        v.normal = len > 1e-12f ? v.normal / len : glm::vec3(0.0f, 1.0f, 0.0f);
    }
}

MeshId Scene::addMesh(MeshData mesh) {
    const auto id = static_cast<MeshId>(meshes.size());
    meshes.push_back(std::move(mesh));
    ++meshVersion;
    return id;
}

TextureId Scene::addTexture(TextureData texture) {
    const auto id = static_cast<TextureId>(textures.size());
    textures.push_back(std::move(texture));
    ++textureVersion;
    return id;
}

Entity& Scene::addEntity(std::string name, MeshId mesh) {
    Entity entity;
    entity.name = std::move(name);
    entity.mesh = mesh;
    entities.push_back(std::move(entity));
    return entities.back();
}

PunctualLight& Scene::addLight(PunctualLight light) {
    lights.push_back(std::move(light));
    return lights.back();
}

namespace {
bool fingerprintMatches(const MeshData& m, std::size_t vertexCount, std::size_t indexCount, const void* vertexData,
                        const void* indexData) {
    return m.vertices.size() == vertexCount && m.indices.size() == indexCount && m.vertices.data() == vertexData &&
           m.indices.data() == indexData;
}
} // namespace

const Scene::MeshCacheEntry& Scene::meshCacheEntry(MeshId mesh) const {
    const auto fill = [](MeshCacheEntry& e, const MeshData& m) {
        e.bounds = m.bounds();
        e.valid = m.valid();
        e.vertexCount = m.vertices.size();
        e.indexCount = m.indices.size();
        e.vertexData = m.vertices.data();
        e.indexData = m.indices.data();
    };
    if (meshBoundsVersion_ != meshVersion || meshBoundsCache_.size() != meshes.size()) {
        meshBoundsCache_.resize(meshes.size());
        for (std::size_t i = 0; i < meshes.size(); ++i) {
            fill(meshBoundsCache_[i], meshes[i]);
        }
        meshBoundsVersion_ = meshVersion;
        ++meshBoundsRebuilds_;
    }
    MeshCacheEntry& e = meshBoundsCache_[mesh];
    const MeshData& m = meshes[mesh];
    if (!fingerprintMatches(m, e.vertexCount, e.indexCount, e.vertexData, e.indexData)) {
        fill(e, m); // edited without a meshVersion bump: recompute this one mesh
        ++meshBoundsRebuilds_;
    }
    return e;
}

const std::pair<glm::vec3, glm::vec3>& Scene::meshBounds(MeshId mesh) const {
    static const std::pair<glm::vec3, glm::vec3> empty{glm::vec3(0.0f), glm::vec3(0.0f)};
    if (mesh >= meshes.size()) {
        return empty;
    }
    return meshCacheEntry(mesh).bounds;
}

bool Scene::meshValid(MeshId mesh) const {
    if (mesh >= meshes.size()) {
        return false;
    }
    return meshCacheEntry(mesh).valid;
}

std::optional<Scene::PosedBox> Scene::posedMeshBounds(MeshId meshId, RigId rigId) const {
    if (meshId >= meshes.size() || rigId >= rigs.size()) {
        return std::nullopt;
    }
    const MeshData& mesh = meshes[meshId];
    const SkinnedRig& rig = rigs[rigId];
    if (!mesh.skinned() || rig.palette.empty() || rig.skeleton.palette.empty()) {
        return std::nullopt;
    }
    PosedBoundsEntry& entry = posedBoundsCache_[(static_cast<std::uint64_t>(rigId) << 32) | meshId];
    const std::size_t bytes = rig.palette.size() * sizeof(glm::mat4);
    if (entry.meshVersion == meshVersion && entry.palette.size() == rig.palette.size() &&
        std::memcmp(entry.palette.data(), rig.palette.data(), bytes) == 0) {
        return entry.box;
    }
    ++posedBoundsComputes_;
    // ADR-2136: each influencing joint's box, carried by its palette matrix, unioned. The carried box
    // is the exact axis-aligned box of the joint's oriented box (centre moved, half extents through
    // the absolute rotation-scale), so this is the box of a union of boxes that each contain every
    // posed position of their joint's vertices -- and a skinned vertex is a weighted average of
    // those positions, which no union of boxes can lose.
    const JointBoxTable& table = jointBoxes(meshId, rig);
    glm::vec3 posedLo(std::numeric_limits<float>::max());
    glm::vec3 posedHi(std::numeric_limits<float>::lowest());
    bool any = false;
    for (const JointBox& box : table.boxes) {
        if (box.joint >= rig.palette.size()) {
            continue; // the skin skips an out-of-range joint, so its vertices are not posed by it
        }
        const glm::mat4& m = rig.palette[box.joint];
        const glm::vec3 centre = glm::vec3(m * glm::vec4(box.centre, 1.0f));
        const glm::mat3 a = glm::mat3(m) * box.frame;
        const glm::vec3 half = glm::abs(a[0]) * box.half.x + glm::abs(a[1]) * box.half.y + glm::abs(a[2]) * box.half.z;
        const glm::mat3 b = glm::mat3(m);
        const glm::vec3 modelCentre = glm::vec3(m * glm::vec4(box.modelCentre, 1.0f));
        const glm::vec3 modelHalf =
            glm::abs(b[0]) * box.modelHalf.x + glm::abs(b[1]) * box.modelHalf.y + glm::abs(b[2]) * box.modelHalf.z;
        // Both carried boxes hold every posed position of this joint's vertices, so their overlap does.
        posedLo = glm::min(posedLo, glm::max(centre - half, modelCentre - modelHalf));
        posedHi = glm::max(posedHi, glm::min(centre + half, modelCentre + modelHalf));
        any = true;
    }
    if (any) {
        // A few float ulps of the box's magnitude: the exact skin rounds too (and the frame is an
        // inverse computed in float), and "never smaller" has to survive both.
        const float scale = std::max({std::abs(posedLo.x), std::abs(posedLo.y), std::abs(posedLo.z),
                                      std::abs(posedHi.x), std::abs(posedHi.y), std::abs(posedHi.z)});
        const glm::vec3 pad(scale * 1e-5f + 1e-6f);
        posedLo -= pad;
        posedHi += pad;
    }
    entry.meshVersion = meshVersion;
    entry.palette = rig.palette;
    entry.box = any ? std::optional<PosedBox>(PosedBox{posedLo, posedHi}) : std::nullopt;
    return entry.box;
}

const Scene::JointBoxTable& Scene::jointBoxes(MeshId meshId, const SkinnedRig& rig) const {
    if (jointBoxCache_.size() < meshes.size()) {
        jointBoxCache_.resize(meshes.size());
    }
    JointBoxTable& table = jointBoxCache_[meshId];
    const MeshData& mesh = meshes[meshId];
    if (table.meshVersion == meshVersion && table.vertexCount == mesh.vertices.size() &&
        table.skinCount == mesh.skin.size() && table.vertexData == mesh.vertices.data() &&
        table.skinData == mesh.skin.data()) {
        return table;
    }
    ++jointBoxBuilds_;
    table.meshVersion = meshVersion;
    table.vertexCount = mesh.vertices.size();
    table.skinCount = mesh.skin.size();
    table.vertexData = mesh.vertices.data();
    table.skinData = mesh.skin.data();
    table.boxes.clear();

    // The frame each joint's box is held in: its bind matrix (the inverse of its inverse bind), so
    // a forearm's box is long and thin along the forearm rather than whatever the bone's diagonal
    // makes of an axis-aligned one. Any frame is correct (see `JointBox`); one that is not finite
    // or not invertible falls back to model space.
    std::size_t joints = 0;
    for (std::size_t i = 0; i < mesh.vertices.size() && i < mesh.skin.size(); ++i) {
        for (std::size_t j = 0; j < kJointInfluences; ++j) {
            joints = std::max(joints, static_cast<std::size_t>(mesh.skin[i].joints[j]) + 1);
        }
    }
    struct Accum {
        glm::mat4 toFrame{1.0f};
        glm::mat4 fromFrame{1.0f};
        glm::vec3 lo{std::numeric_limits<float>::max()};
        glm::vec3 hi{std::numeric_limits<float>::lowest()};
        glm::vec3 modelLo{std::numeric_limits<float>::max()};
        glm::vec3 modelHi{std::numeric_limits<float>::lowest()};
        bool used = false;
    };
    std::vector<Accum> accum(joints);
    for (std::size_t k = 0; k < joints; ++k) {
        if (k >= rig.skeleton.inverseBind.size()) {
            continue;
        }
        const glm::mat4& inverseBind = rig.skeleton.inverseBind[k];
        const glm::mat4 bind = glm::inverse(inverseBind);
        bool finiteBind = std::abs(glm::determinant(glm::mat3(inverseBind))) > 1e-12f;
        for (int c = 0; c < 4 && finiteBind; ++c) {
            finiteBind = finite(glm::vec3(bind[c])) && finite(glm::vec3(inverseBind[c]));
        }
        if (finiteBind) {
            accum[k].toFrame = inverseBind;
            accum[k].fromFrame = bind;
        }
    }
    for (std::size_t i = 0; i < mesh.vertices.size() && i < mesh.skin.size(); ++i) {
        const SkinInfluence& influence = mesh.skin[i];
        float weightSum = 0.0f;
        for (std::size_t j = 0; j < kJointInfluences; ++j) {
            weightSum += std::max(influence.weights[j], 0.0f);
        }
        if (weightSum <= 1e-6f) {
            continue; // the skin leaves an unweighted vertex out of the posed box, and so does this
        }
        for (std::size_t j = 0; j < kJointInfluences; ++j) {
            if (influence.weights[j] <= 0.0f) {
                continue;
            }
            Accum& a = accum[influence.joints[j]];
            const glm::vec3 local = glm::vec3(a.toFrame * glm::vec4(mesh.vertices[i].position, 1.0f));
            a.lo = glm::min(a.lo, local);
            a.hi = glm::max(a.hi, local);
            a.modelLo = glm::min(a.modelLo, mesh.vertices[i].position);
            a.modelHi = glm::max(a.modelHi, mesh.vertices[i].position);
            a.used = true;
        }
    }
    for (std::size_t k = 0; k < joints; ++k) {
        const Accum& a = accum[k];
        if (!a.used) {
            continue;
        }
        JointBox box;
        box.joint = static_cast<std::uint32_t>(k);
        box.frame = glm::mat3(a.fromFrame);
        box.centre = glm::vec3(a.fromFrame * glm::vec4((a.lo + a.hi) * 0.5f, 1.0f));
        box.half = (a.hi - a.lo) * 0.5f;
        box.modelCentre = (a.modelLo + a.modelHi) * 0.5f;
        box.modelHalf = (a.modelHi - a.modelLo) * 0.5f;
        table.boxes.push_back(box);
    }
    return table;
}

std::optional<Scene::PosedBox> skinnedVertexBounds(const MeshData& mesh, std::span<const glm::mat4> palette) {
    // Every vertex is transformed by its own weighted joints -- the same arithmetic the skinning
    // shader does -- so the box is the geometry the frame will actually draw rather than the
    // geometry the asset was authored in.
    glm::vec3 posedLo(std::numeric_limits<float>::max());
    glm::vec3 posedHi(std::numeric_limits<float>::lowest());
    bool any = false;
    for (std::size_t i = 0; i < mesh.vertices.size() && i < mesh.skin.size(); ++i) {
        glm::vec3 position(0.0f);
        float weightSum = 0.0f;
        const SkinInfluence& influence = mesh.skin[i];
        for (std::size_t j = 0; j < kJointInfluences; ++j) {
            const float weight = influence.weights[j];
            if (weight <= 0.0f || influence.joints[j] >= palette.size()) {
                continue;
            }
            position += glm::vec3(palette[influence.joints[j]] * glm::vec4(mesh.vertices[i].position, 1.0f)) * weight;
            weightSum += weight;
        }
        if (weightSum <= 1e-6f) {
            continue; // an unweighted vertex is not posed by anything; the bind box covers it
        }
        position /= weightSum;
        posedLo = glm::min(posedLo, position);
        posedHi = glm::max(posedHi, position);
        any = true;
    }
    return any ? std::optional<Scene::PosedBox>(Scene::PosedBox{posedLo, posedHi}) : std::nullopt;
}

std::pair<glm::vec3, glm::vec3> Scene::bounds() const {
    glm::vec3 lo(std::numeric_limits<float>::max());
    glm::vec3 hi(std::numeric_limits<float>::lowest());
    bool any = false;
    for (const auto& e : entities) {
        if (!e.visible || e.style != MeshStyle::Lit || !meshValid(e.mesh)) { // ADR-1806: cached
            continue;
        }
        const auto& [mlo, mhi] = meshBounds(e.mesh);
        const glm::mat4 m = e.transform.matrix();
        for (int corner = 0; corner < 8; ++corner) {
            const glm::vec3 p((corner & 1) ? mhi.x : mlo.x, (corner & 2) ? mhi.y : mlo.y, (corner & 4) ? mhi.z : mlo.z);
            const glm::vec3 w = glm::vec3(m * glm::vec4(p, 1.0f));
            lo = glm::min(lo, w);
            hi = glm::max(hi, w);
            any = true;
        }
    }
    for (const auto& pg : procedurals) {
        if (!pg.visible || pg.instances.empty()) {
            continue;
        }
        lo = glm::min(lo, pg.boundsMin);
        hi = glm::max(hi, pg.boundsMax);
        any = true;
    }
    if (!any) {
        return {glm::vec3(0.0f), glm::vec3(0.0f)};
    }
    return {lo, hi};
}

std::uint64_t mintSceneIdentity() noexcept {
    // Free-running and never reused, starting at 1 so that 0 stays available as "no scene yet".
    // 2^64 scenes is not a number this process reaches.
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

void Scene::clear() {
    cameras.clear();
    lights.clear();
    meshes.clear();
    meshLods.clear();
    textures.clear();
    entities.clear();
    particles.clear();
    procedurals.clear();
    rigs.clear();
    waters.clear();
    terrainGround = world::TerrainGround{};
    ++meshVersion;
    ++textureVersion;
    // Emptied and about to be refilled: a different scene in the same object, and anything keyed
    // on this one's identity must be told so rather than inferring it from a counter that also
    // moves for an ordinary edit.
    identity = mintSceneIdentity();
    posedBoundsCache_.clear(); // ADR-1082: content-keyed, so this is memory, not correctness
    jointBoxCache_.clear();    // ADR-2136: fingerprinted, the same
}

CullBounds entityCullBounds(const Scene& scene, const Entity& entity, float padFraction,
                            float padAbsolute) {
    CullBounds out;
    if (entity.mesh == kInvalidMesh || entity.mesh >= scene.meshes.size()) {
        return out;
    }
    const MeshData& mesh = scene.meshes[entity.mesh];
    // `scene.meshBounds`, not `mesh.bounds()`. The two return the same pair; the difference is that
    // one of them scans every vertex of the mesh and the other remembers the answer against
    // `meshVersion`, which is what that cache was added for.
    //
    // This function is called for every entity, every frame, by `Composition::cullEntityNodes`.
    // With the uncached call the Tree of Life spent **91 ms of a 91.5 ms scene update** here: 45
    // entities over meshes carrying 39.9 million vertices between them, rescanned sixty times a
    // second to recompute a number that had not changed since the asset was loaded. That was 90 ms
    // of a 204 ms CPU frame against a 22 ms GPU frame -- the whole reason the scene ran at about
    // five frames a second while every GPU measurement of it looked healthy.
    //
    // The amplification is worth naming because it is not the tree's fault either: those 39.9M
    // vertices are 4.4M distinct ones, duplicated ninefold because a multi-material glTF shares one
    // POSITION accessor between its primitives and the importer copies it per primitive (ADR-348).
    // Fixing that would make this loop nine times cheaper; caching it makes it free.
    auto [lo, hi] = scene.meshBounds(entity.mesh);

    // The posed box, when there is a palette to pose with (ADR-1082: once per pose, cached on the
    // scene; see `Scene::posedMeshBounds`).
    if (entity.rig != kInvalidRig && entity.rig < scene.rigs.size() && mesh.skinned()) {
        if (const auto posed = scene.posedMeshBounds(entity.mesh, entity.rig); posed.has_value()) {
            lo = posed->min;
            hi = posed->max;
            out.posed = true;
        }
    }
    // A morphing mesh reaches past its rest box by at most each target's longest offset times its weight's size. Every
    // weight rather than only the drawn ones: a superset is still a bound, and this is a handful of multiplies.
    if (mesh.morphed() && entity.morphFirst != Entity::kNoMorph && entity.rig < scene.rigs.size()) {
        const std::vector<float>& weights = scene.rigs[entity.rig].pose.weights;
        if (std::size_t{entity.morphFirst} + mesh.morph.count <= weights.size() &&
            mesh.morph.reach.size() == mesh.morph.count) {
            float grow = 0.0f;
            for (std::uint32_t t = 0; t < mesh.morph.count; ++t) {
                grow += std::abs(weights[entity.morphFirst + t]) * mesh.morph.reach[t];
            }
            if (std::isfinite(grow) && grow > 0.0f) {
                lo -= glm::vec3(grow);
                hi += glm::vec3(grow);
            }
        }
    }

    const glm::vec3 pad = (hi - lo) * padFraction + glm::vec3(padAbsolute);
    const glm::mat4 model = entity.transform.matrix();
    glm::vec3 worldLo(std::numeric_limits<float>::max());
    glm::vec3 worldHi(std::numeric_limits<float>::lowest());
    for (int corner = 0; corner < 8; ++corner) {
        const glm::vec3 local((corner & 1) ? hi.x + pad.x : lo.x - pad.x,
                              (corner & 2) ? hi.y + pad.y : lo.y - pad.y,
                              (corner & 4) ? hi.z + pad.z : lo.z - pad.z);
        const glm::vec3 world = glm::vec3(model * glm::vec4(local, 1.0f));
        worldLo = glm::min(worldLo, world);
        worldHi = glm::max(worldHi, world);
    }
    // A box that contains nothing, reported as one.
    //
    // The fold above is `glm::min`/`glm::max`, which are `(y<x)?y:x` -- so a NaN corner loses every
    // comparison and is *discarded* rather than propagated. A transform carrying an infinity makes
    // `glm::scale` compute `0 * inf`, every corner comes out NaN, every fold is refused, and the
    // result is the untouched seed: `min = FLT_MAX`, `max = lowest()`. That box is **finite**, so a
    // `isfinite` guard downstream can never fire, and it is inverted, so every frustum test rejects
    // it: the object vanishes and nothing anywhere says why. It is the exact shape of the reports
    // this investigation started from.
    //
    // The repair is to fail visibly and safely: say which entity and what its transform was, and
    // hand back the *unposed* world position as a minimal box so the object is drawn rather than
    // silently culled. A thing in the wrong place can be seen and chased; a thing that is not there
    // cannot.
    if (!glm::all(glm::lessThanEqual(worldLo, worldHi))) {
        log::warn("cull bounds: entity '{}' (mesh {}) produced no valid box -- position ({}, {}, {}) "
                  "scale ({}, {}, {}); drawing it unculled",
                  entity.name, entity.mesh, entity.transform.position.x, entity.transform.position.y,
                  entity.transform.position.z, entity.transform.scale.x, entity.transform.scale.y,
                  entity.transform.scale.z);
        const glm::vec3 at = entity.transform.position;
        const glm::vec3 fallback = finite(at) ? at : glm::vec3(0.0f);
        out.min = fallback - glm::vec3(padAbsolute);
        out.max = fallback + glm::vec3(padAbsolute);
        return out;
    }
    out.min = worldLo;
    out.max = worldHi;
    return out;
}


std::vector<std::string> danglingMaterialPrograms(const Scene& scene) {
    const auto carried = [&](const std::string& name) {
        return std::any_of(scene.materialPrograms.begin(), scene.materialPrograms.end(),
                           [&](const MaterialProgram& p) { return p.name == name; });
    };
    std::vector<std::string> out;
    const auto note = [&](const std::string& name) {
        if (name.empty() || carried(name)) {
            return;
        }
        // Water surfaces find their settings by program name (ADR-099), so a name that matches a
        // water is doing its job and is not dangling.
        if (std::any_of(scene.waters.begin(), scene.waters.end(),
                        [&](const WaterSurface& w) { return w.program == name; })) {
            return;
        }
        out.push_back(name);
    };
    for (const Entity& e : scene.entities) {
        note(e.material.program);
    }
    for (const ProceduralGeometry& p : scene.procedurals) {
        note(p.material.program);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// ---- surface classes (ADR-256) -----------------------------------------------------------------

const char* surfaceClassName(SurfaceClass c) {
    switch (c) {
    case SurfaceClass::Vegetation: return "vegetation";
    case SurfaceClass::Terrain: return "terrain";
    case SurfaceClass::Water: return "water";
    case SurfaceClass::Rock: return "rock";
    case SurfaceClass::Architecture: return "architecture";
    case SurfaceClass::Character: return "character";
    case SurfaceClass::Effect: return "effect";
    case SurfaceClass::Unclassified: break;
    }
    return "unclassified";
}

std::optional<SurfaceClass> surfaceClassFromName(std::string_view name) {
    for (const SurfaceClass c :
         {SurfaceClass::Unclassified, SurfaceClass::Vegetation, SurfaceClass::Terrain,
          SurfaceClass::Water, SurfaceClass::Rock, SurfaceClass::Architecture,
          SurfaceClass::Character, SurfaceClass::Effect}) {
        if (name == surfaceClassName(c)) {
            return c;
        }
    }
    return std::nullopt;
}

} // namespace avgen::scene

namespace avgen::scene {

// ADR-1097.
const char* importanceName(Importance importance) {
    switch (importance) {
    case Importance::Hero: return "hero";
    case Importance::Foreground: return "foreground";
    case Importance::Normal: return "normal";
    case Importance::Background: return "background";
    case Importance::Ambient: return "ambient";
    }
    return "normal";
}

std::span<const Importance> allImportances() {
    static constexpr Importance kAll[] = {Importance::Hero, Importance::Foreground, Importance::Normal,
                                          Importance::Background, Importance::Ambient};
    return kAll;
}

bool importanceFromName(std::string_view name, Importance& out) {
    for (const auto i : allImportances()) {
        if (name == importanceName(i)) {
            out = i;
            return true;
        }
    }
    return false;
}

float importanceLeverWeight(Importance importance) {
    switch (importance) {
    case Importance::Hero: return 0.0f;       // exempt
    case Importance::Foreground: return 0.5f; // half as hard
    case Importance::Normal: return 1.0f;
    case Importance::Background: return 1.5f;
    case Importance::Ambient: return 2.0f;
    }
    return 1.0f;
}

} // namespace avgen::scene
