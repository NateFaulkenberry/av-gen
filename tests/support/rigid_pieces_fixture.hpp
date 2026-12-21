#pragma once

// ADR-3149: a rigid-pieces model as Blender's avgen_import_pieces writes one, built in memory for the tests: two unit
// boxes, each skinned wholly to its own joint, and one clip. Written to the per-process temp directory; nothing binary
// lives in the repository.

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace avgen::testsupport {

// Two unit boxes, piece_0 at x = -1 and piece_1 at x = +1, each skinned wholly to its own joint (joints at their
// pivots, children of an armature root, as Blender exports a rig). One clip, "Play", 1 s at 4 keys: piece_1 falls 2 m
// and turns a quarter turn about Z; piece_0 stays.
inline std::filesystem::path writePiecesGlb(const std::filesystem::path& file) {
    std::vector<float> pos;
    std::vector<float> nrm;
    std::vector<std::uint16_t> joints;
    std::vector<float> weights;
    std::vector<std::uint16_t> indices;
    auto box = [&](glm::vec3 c, std::uint16_t joint) {
        const glm::vec3 n[6] = {{0, 0, 1}, {0, 0, -1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
        for (const glm::vec3 normal : n) {
            const glm::vec3 u = std::abs(normal.y) > 0.5f ? glm::vec3(1, 0, 0) : glm::cross(glm::vec3(0, 1, 0), normal);
            const glm::vec3 v = glm::cross(normal, u);
            const auto base = static_cast<std::uint16_t>(pos.size() / 3);
            for (const glm::vec2 k : {glm::vec2(-1, -1), glm::vec2(1, -1), glm::vec2(1, 1), glm::vec2(-1, 1)}) {
                const glm::vec3 p = c + 0.5f * (normal + k.x * u + k.y * v);
                pos.insert(pos.end(), {p.x, p.y, p.z});
                nrm.insert(nrm.end(), {normal.x, normal.y, normal.z});
                joints.insert(joints.end(), {joint, 0, 0, 0});
                weights.insert(weights.end(), {1.0f, 0.0f, 0.0f, 0.0f});
            }
            indices.insert(indices.end(), {base, static_cast<std::uint16_t>(base + 1), static_cast<std::uint16_t>(base + 2),
                                           base, static_cast<std::uint16_t>(base + 2), static_cast<std::uint16_t>(base + 3)});
        }
    };
    box({-1, 0, 0}, 0);
    box({1, 0, 0}, 1);
    // Inverse binds: joint j sits at its pivot with no rotation.
    const float ibm[32] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1,    // piece_0 at (-1, 0, 0)
                           1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -1, 0, 0, 1};  // piece_1 at (1, 0, 0)
    const float times[4] = {0.0f, 1.0f / 3.0f, 2.0f / 3.0f, 1.0f};
    std::vector<float> fall;  // piece_1's translation (its rest is (1, 0, 0) relative to the root)
    std::vector<float> turn;  // piece_1's rotation, x y z w
    for (int k = 0; k < 4; ++k) {
        const float s = static_cast<float>(k) / 3.0f;
        fall.insert(fall.end(), {1.0f, -2.0f * s * s, 0.0f});
        const glm::quat q = glm::angleAxis(1.5707963f * s, glm::vec3(0, 0, 1));
        turn.insert(turn.end(), {q.x, q.y, q.z, q.w});
    }
    std::vector<std::uint8_t> bin;
    std::vector<std::pair<std::size_t, std::size_t>> views; // offset, length
    auto append = [&](const void* data, std::size_t bytes) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        views.emplace_back(bin.size(), bytes);
        bin.insert(bin.end(), p, p + bytes);
        while (bin.size() % 4 != 0) {
            bin.push_back(0);
        }
    };
    append(pos.data(), pos.size() * 4);         // 0
    append(nrm.data(), nrm.size() * 4);         // 1
    append(joints.data(), joints.size() * 2);   // 2
    append(weights.data(), weights.size() * 4); // 3
    append(indices.data(), indices.size() * 2); // 4
    append(ibm, sizeof(ibm));                   // 5
    append(times, sizeof(times));               // 6
    append(fall.data(), fall.size() * 4);       // 7
    append(turn.data(), turn.size() * 4);       // 8
    nlohmann::json bufferViews = nlohmann::json::array();
    for (const auto& [offset, length] : views) {
        bufferViews.push_back({{"buffer", 0}, {"byteOffset", offset}, {"byteLength", length}});
    }
    const std::size_t verts = pos.size() / 3;
    const nlohmann::json doc = {
        {"asset", {{"version", "2.0"}}},
        {"scene", 0},
        {"scenes", {{{"nodes", {0, 3}}}}},
        {"nodes",
         {{{"name", "rubble_rig"}, {"children", {1, 2}}},
          {{"name", "piece_0"}, {"translation", {-1.0, 0.0, 0.0}}},
          {{"name", "piece_1"}, {"translation", {1.0, 0.0, 0.0}}},
          {{"name", "rubble"}, {"mesh", 0}, {"skin", 0}}}},
        {"skins", {{{"joints", {1, 2}}, {"inverseBindMatrices", 5}, {"skeleton", 0}}}},
        {"meshes",
         {{{"primitives",
            {{{"attributes", {{"POSITION", 0}, {"NORMAL", 1}, {"JOINTS_0", 2}, {"WEIGHTS_0", 3}}}, {"indices", 4}}}}}}},
        {"animations",
         {{{"name", "Play"},
           {"samplers",
            {{{"input", 6}, {"output", 7}, {"interpolation", "LINEAR"}}, {{"input", 6}, {"output", 8}, {"interpolation", "LINEAR"}}}},
           {"channels",
            {{{"sampler", 0}, {"target", {{"node", 2}, {"path", "translation"}}}},
             {{"sampler", 1}, {"target", {{"node", 2}, {"path", "rotation"}}}}}}}}},
        {"buffers", {{{"byteLength", bin.size()}}}},
        {"bufferViews", bufferViews},
        {"accessors",
         {{{"bufferView", 0}, {"componentType", 5126}, {"count", verts}, {"type", "VEC3"},
           {"min", {-1.5, -0.5, -0.5}}, {"max", {1.5, 0.5, 0.5}}},
          {{"bufferView", 1}, {"componentType", 5126}, {"count", verts}, {"type", "VEC3"}},
          {{"bufferView", 2}, {"componentType", 5123}, {"count", verts}, {"type", "VEC4"}},
          {{"bufferView", 3}, {"componentType", 5126}, {"count", verts}, {"type", "VEC4"}},
          {{"bufferView", 4}, {"componentType", 5123}, {"count", indices.size()}, {"type", "SCALAR"}},
          {{"bufferView", 5}, {"componentType", 5126}, {"count", 2}, {"type", "MAT4"}},
          {{"bufferView", 6}, {"componentType", 5126}, {"count", 4}, {"type", "SCALAR"}, {"min", {0.0}}, {"max", {1.0}}},
          {{"bufferView", 7}, {"componentType", 5126}, {"count", 4}, {"type", "VEC3"}},
          {{"bufferView", 8}, {"componentType", 5126}, {"count", 4}, {"type", "VEC4"}}}},
    };
    std::string text = doc.dump();
    while (text.size() % 4 != 0) {
        text.push_back(' ');
    }
    std::vector<std::uint8_t> glb;
    auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            glb.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
        }
    };
    u32(0x46546C67u);
    u32(2);
    u32(static_cast<std::uint32_t>(12 + 8 + text.size() + 8 + bin.size()));
    u32(static_cast<std::uint32_t>(text.size()));
    u32(0x4E4F534Au);
    glb.insert(glb.end(), text.begin(), text.end());
    u32(static_cast<std::uint32_t>(bin.size()));
    u32(0x004E4942u);
    glb.insert(glb.end(), bin.begin(), bin.end());
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(glb.data()),
                                                static_cast<std::streamsize>(glb.size()));
    return file;
}

} // namespace avgen::testsupport
