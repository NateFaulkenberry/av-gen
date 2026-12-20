#pragma once

// A small tree as a GLB, for the tree-wind tests: a trunk of three stacked boxes, one limb of two boxes leaving it
// sideways at 2.3 m, a clump of leaves at the limb's tip and a crown on top. Bark and leaves are two materials, so a
// scatter of it draws as two parts and a model node holds two meshes.
//
// `skinned` adds an armature the way Blender exports one: joints trunk_0 -> trunk_1 -> trunk_2 up the trunk, and
// limb_0 -> limb_1 along the limb, whose bones turn their frames so local +Y points along the limb (a rest rotation
// that is not the identity, which the limb physics must respect). Every box is weighted wholly to the joint that
// carries it. Written to the per-process temp directory; nothing binary lives in the repository.

#include "support/gltf_fixture.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace avgen::testsupport {

struct TreeBox {
    glm::vec3 lo;
    glm::vec3 hi;
    bool leaves = false;
    std::uint8_t joint = 0;
};

inline std::vector<TreeBox> windTreeBoxes() {
    return {
        {{-0.25f, 0.0f, -0.25f}, {0.25f, 2.0f, 0.25f}, false, 0},  // trunk, low
        {{-0.22f, 2.0f, -0.22f}, {0.22f, 4.0f, 0.22f}, false, 1},  // trunk, middle
        {{-0.18f, 4.0f, -0.18f}, {0.18f, 6.0f, 0.18f}, false, 2},  // trunk, top
        {{0.2f, 2.2f, -0.12f}, {1.8f, 2.45f, 0.12f}, false, 3},    // limb, inner
        {{1.8f, 2.25f, -0.1f}, {3.3f, 2.45f, 0.1f}, false, 4},     // limb, outer
        {{2.6f, 2.2f, -0.6f}, {3.9f, 3.4f, 0.6f}, true, 4},        // leaves at the limb's tip
        {{-1.1f, 5.0f, -1.1f}, {1.1f, 6.6f, 1.1f}, true, 2},       // the crown
    };
}

// Static: two meshes (bark, leaves), one node each.
inline std::filesystem::path writeWindTreeGlb(const std::string& name) {
    GlbMesh bark;
    bark.node = "bark";
    bark.material = "bark";
    bark.color = glm::vec3(0.45f, 0.28f, 0.14f);
    GlbMesh leaves;
    leaves.node = "leaves";
    leaves.material = "leaves";
    leaves.color = glm::vec3(0.2f, 0.75f, 0.2f);
    for (const TreeBox& b : windTreeBoxes()) {
        appendBox(b.leaves ? leaves : bark, b.lo, b.hi);
    }
    const std::array<GlbMesh, 2> meshes{bark, leaves};
    return writeMeshesGlb(name, meshes);
}

// Skinned: one mesh node with two primitives over a five-joint skin.
inline std::filesystem::path writeSkinnedWindTreeGlb(const std::string& name) {
    // Joint locals: translation, rotation. The limb's bones turn local +Y onto world +X (-90 degrees about Z).
    const glm::quat alongX = glm::angleAxis(glm::radians(-90.0f), glm::vec3(0.0f, 0.0f, 1.0f));
    struct J {
        const char* name;
        int parent;
        glm::vec3 t;
        glm::quat r;
    };
    const std::array<J, 5> joints{{
        {"trunk_0", -1, {0.0f, 0.0f, 0.0f}, glm::quat(1.0f, 0.0f, 0.0f, 0.0f)},
        {"trunk_1", 0, {0.0f, 2.0f, 0.0f}, glm::quat(1.0f, 0.0f, 0.0f, 0.0f)},
        {"trunk_2", 1, {0.0f, 2.0f, 0.0f}, glm::quat(1.0f, 0.0f, 0.0f, 0.0f)},
        {"limb_0", 1, {0.2f, 0.3f, 0.0f}, alongX},                         // at (0.2, 2.3, 0)
        {"limb_1", 3, {0.0f, 1.6f, 0.0f}, glm::quat(1.0f, 0.0f, 0.0f, 0.0f)}, // 1.6 m along the limb
    }};
    std::array<glm::mat4, 5> model{};
    for (std::size_t j = 0; j < joints.size(); ++j) {
        const glm::mat4 local = glm::translate(glm::mat4(1.0f), joints[j].t) * glm::mat4_cast(joints[j].r);
        model[j] = joints[j].parent < 0 ? local : model[static_cast<std::size_t>(joints[j].parent)] * local;
    }

    std::vector<std::uint8_t> bin;
    nlohmann::json views = nlohmann::json::array();
    nlohmann::json accessors = nlohmann::json::array();
    const auto append = [&](const void* data, std::size_t bytes) {
        const auto offset = bin.size();
        const auto* p = static_cast<const std::uint8_t*>(data);
        bin.insert(bin.end(), p, p + bytes);
        while (bin.size() % 4 != 0) {
            bin.push_back(0);
        }
        views.push_back({{"buffer", 0}, {"byteOffset", offset}, {"byteLength", bytes}});
        return views.size() - 1;
    };
    nlohmann::json primitives = nlohmann::json::array();
    for (int part = 0; part < 2; ++part) {
        GlbMesh m;
        std::vector<std::uint8_t> jointIds;
        for (const TreeBox& b : windTreeBoxes()) {
            if (b.leaves != (part == 1)) {
                continue;
            }
            const std::size_t before = m.positions.size();
            appendBox(m, b.lo, b.hi);
            for (std::size_t v = before; v < m.positions.size(); ++v) {
                jointIds.insert(jointIds.end(), {b.joint, 0, 0, 0});
            }
        }
        const auto count = m.positions.size();
        std::vector<float> weights(count * 4, 0.0f);
        for (std::size_t v = 0; v < count; ++v) {
            weights[v * 4] = 1.0f;
        }
        glm::vec3 lo(1e30f);
        glm::vec3 hi(-1e30f);
        for (const glm::vec3& p : m.positions) {
            lo = glm::min(lo, p);
            hi = glm::max(hi, p);
        }
        accessors.push_back({{"bufferView", append(m.positions.data(), count * sizeof(glm::vec3))},
                             {"componentType", 5126}, {"count", count}, {"type", "VEC3"},
                             {"min", {lo.x, lo.y, lo.z}}, {"max", {hi.x, hi.y, hi.z}}});
        const auto pos = accessors.size() - 1;
        accessors.push_back({{"bufferView", append(m.normals.data(), count * sizeof(glm::vec3))},
                             {"componentType", 5126}, {"count", count}, {"type", "VEC3"}});
        const auto nrm = accessors.size() - 1;
        accessors.push_back({{"bufferView", append(jointIds.data(), jointIds.size())},
                             {"componentType", 5121}, {"count", count}, {"type", "VEC4"}});
        const auto jnt = accessors.size() - 1;
        accessors.push_back({{"bufferView", append(weights.data(), weights.size() * 4)},
                             {"componentType", 5126}, {"count", count}, {"type", "VEC4"}});
        const auto wgt = accessors.size() - 1;
        accessors.push_back({{"bufferView", append(m.indices.data(), m.indices.size() * 4)},
                             {"componentType", 5125}, {"count", m.indices.size()}, {"type", "SCALAR"}});
        const auto idx = accessors.size() - 1;
        primitives.push_back({{"attributes", {{"POSITION", pos}, {"NORMAL", nrm}, {"JOINTS_0", jnt}, {"WEIGHTS_0", wgt}}},
                              {"indices", idx},
                              {"material", part}});
    }
    std::vector<float> inverseBind;
    for (const glm::mat4& m : model) {
        const glm::mat4 inv = glm::inverse(m);
        const float* f = glm::value_ptr(inv);
        inverseBind.insert(inverseBind.end(), f, f + 16);
    }
    accessors.push_back({{"bufferView", append(inverseBind.data(), inverseBind.size() * 4)},
                         {"componentType", 5126}, {"count", joints.size()}, {"type", "MAT4"}});
    const auto ibm = accessors.size() - 1;

    nlohmann::json nodes = nlohmann::json::array();
    for (std::size_t j = 0; j < joints.size(); ++j) {
        nlohmann::json n{{"name", joints[j].name},
                         {"translation", {joints[j].t.x, joints[j].t.y, joints[j].t.z}},
                         {"rotation", {joints[j].r.x, joints[j].r.y, joints[j].r.z, joints[j].r.w}}};
        nlohmann::json kids = nlohmann::json::array();
        for (std::size_t c = 0; c < joints.size(); ++c) {
            if (joints[c].parent == static_cast<int>(j)) {
                kids.push_back(c);
            }
        }
        if (!kids.empty()) {
            n["children"] = kids;
        }
        nodes.push_back(std::move(n));
    }
    nodes.push_back({{"name", "tree"}, {"mesh", 0}, {"skin", 0}});
    const nlohmann::json materials = nlohmann::json::array(
        {{{"name", "bark"}, {"pbrMetallicRoughness", {{"baseColorFactor", {0.45, 0.28, 0.14, 1.0}}, {"metallicFactor", 0.0}, {"roughnessFactor", 0.8}}}},
         {{"name", "leaves"}, {"pbrMetallicRoughness", {{"baseColorFactor", {0.2, 0.75, 0.2, 1.0}}, {"metallicFactor", 0.0}, {"roughnessFactor", 0.7}}}}});
    nlohmann::json doc{{"asset", {{"version", "2.0"}}},
                       {"scene", 0},
                       {"scenes", {{{"nodes", {0, joints.size()}}}}},
                       {"nodes", nodes},
                       {"meshes", {{{"primitives", primitives}}}},
                       {"materials", materials},
                       {"skins", {{{"joints", {0, 1, 2, 3, 4}}, {"inverseBindMatrices", ibm}, {"skeleton", 0}}}},
                       {"buffers", {{{"byteLength", bin.size()}}}},
                       {"bufferViews", views},
                       {"accessors", accessors}};
    std::string json = doc.dump();
    while (json.size() % 4 != 0) {
        json.push_back(' ');
    }
    std::vector<std::uint8_t> glb;
    const auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            glb.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
        }
    };
    u32(0x46546C67u);
    u32(2);
    u32(static_cast<std::uint32_t>(12 + 8 + json.size() + 8 + bin.size()));
    u32(static_cast<std::uint32_t>(json.size()));
    u32(0x4E4F534Au);
    glb.insert(glb.end(), json.begin(), json.end());
    u32(static_cast<std::uint32_t>(bin.size()));
    u32(0x004E4942u);
    glb.insert(glb.end(), bin.begin(), bin.end());
    const auto path = processTempDir() / ("avgen_" + name + ".glb");
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(glb.data()), static_cast<std::streamsize>(glb.size()));
    return path;
}

} // namespace avgen::testsupport
