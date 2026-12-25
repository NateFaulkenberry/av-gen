#pragma once

// Morph targets: a sheet (a flag) with blend shapes, written as a GLB in memory for the tests, the way Blender's glTF
// exporter writes shape keys: POSITION (and by default NORMAL) offsets per target, the target names in
// `mesh.extras.targetNames`, the default weights in `mesh.weights`, and a `weights` channel per clip. Nothing binary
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

struct MorphSheet {
    int cols = 8;          // quads across (x)
    int rows = 4;          // quads down (y)
    float width = 2.0f;    // metres, x from 0 (the pole) to width
    float height = 1.0f;   // metres, y from 0 to height
    int targets = 2;       // shapes: target t pushes the sheet along +z by (t + 1) * depth * x / width, waved
    bool normals = true;   // write NORMAL offsets (false: the importer derives them)
    glm::vec3 restNormal{0.0f, 0.0f, 1.0f}; // the NORMAL every vertex rests with (another one than the sheet's own: made by hand, as fur's is)
    float movesFrom = -1.0f; // no target moves a vertex with x up to this
    bool names = true;     // write extras.targetNames ("Wave", "Billow", "Shape2", ...)
    bool clip = true;      // one clip, "Play": `times` and `keys` (one weight per target per key)
    bool skinned = false;  // skinned to one joint at the origin, and "Play" turns it a quarter about Y over the clip
    bool noTargets = false; // the same sheet with no morph targets at all (and no clip)
    std::string interpolation = "LINEAR";
    std::vector<float> times = {0.0f, 1.0f, 2.0f};
    std::vector<std::vector<float>> keys = {{0.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, 1.0f}};
    std::vector<float> defaults;     // mesh.weights (empty: none written)
    std::vector<float> nodeDefaults; // the sheet node's own weights, which win over the mesh's (empty: none written)
    bool twin = false;               // a second node, "twin", 5 m along +x, with the same mesh and no weights of its own
    float depth = 0.5f;              // metres: how far a target pushes the sheet (target t by (t + 1) * depth)
    bool liftFoot = false;           // the targets raise the bottom row by (t + 1) * depth along +y, and nothing else
    glm::vec3 translation{0.0f};     // the mesh node's own translation
    int positionCountOverride = -1;  // >= 0: target 0's POSITION accessor claims this many (a malformed file)
    int weightsWidthOverride = -1;   // >= 0: the weights channel carries this many values per key (malformed)
    bool weightsOnPlainNode = false; // the weights channel targets a second node with no morph targets
    bool moveNode = false;           // "Play" also moves the sheet's node 1 m along +x (plain node animation)
};

[[nodiscard]] inline std::string morphTargetName(int t) {
    return t == 0 ? "Wave" : t == 1 ? "Billow" : "Shape" + std::to_string(t);
}

// Target t's offset for a rest vertex at (x, y, 0).
[[nodiscard]] inline glm::vec3 morphOffset(const MorphSheet& s, int t, float x, float y) {
    if (s.liftFoot) {
        return glm::vec3(0.0f, y < 1e-4f ? (static_cast<float>(t) + 1.0f) * s.depth : 0.0f, 0.0f);
    }
    const float along = x > s.movesFrom ? x / s.width : 0.0f;
    return glm::vec3(0.0f, 0.0f,
                     (static_cast<float>(t) + 1.0f) * s.depth * along *
                         std::cos(3.14159265f * along * static_cast<float>(t + 1) + y));
}

inline std::filesystem::path writeMorphGlb(const std::filesystem::path& file, const MorphSheet& s = {}) {
    std::vector<float> pos;
    std::vector<float> nrm;
    std::vector<std::uint16_t> joints;
    std::vector<float> weights;
    std::vector<std::uint32_t> indices;
    for (int r = 0; r <= s.rows; ++r) {
        for (int c = 0; c <= s.cols; ++c) {
            const float x = s.width * static_cast<float>(c) / static_cast<float>(s.cols);
            const float y = s.height * static_cast<float>(r) / static_cast<float>(s.rows);
            pos.insert(pos.end(), {x, y, 0.0f});
            nrm.insert(nrm.end(), {s.restNormal.x, s.restNormal.y, s.restNormal.z});
            joints.insert(joints.end(), {0, 0, 0, 0});
            weights.insert(weights.end(), {1.0f, 0.0f, 0.0f, 0.0f});
        }
    }
    const auto at = [&](int r, int c) { return static_cast<std::uint32_t>(r * (s.cols + 1) + c); };
    for (int r = 0; r < s.rows; ++r) {
        for (int c = 0; c < s.cols; ++c) {
            indices.insert(indices.end(), {at(r, c), at(r, c + 1), at(r + 1, c + 1), at(r, c), at(r + 1, c + 1),
                                           at(r + 1, c)});
        }
    }
    const std::size_t verts = pos.size() / 3;
    const int targets = s.noTargets ? 0 : s.targets;

    std::vector<std::uint8_t> bin;
    std::vector<std::pair<std::size_t, std::size_t>> views;
    const auto append = [&](const void* data, std::size_t bytes) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        views.emplace_back(bin.size(), bytes);
        bin.insert(bin.end(), p, p + bytes);
        while (bin.size() % 4 != 0) {
            bin.push_back(0);
        }
        return views.size() - 1;
    };
    nlohmann::json accessors = nlohmann::json::array();
    const auto accessor = [&](std::size_t view, int component, std::size_t count, const char* type) {
        accessors.push_back({{"bufferView", view}, {"componentType", component}, {"count", count}, {"type", type}});
        return accessors.size() - 1;
    };
    const auto aPos = accessor(append(pos.data(), pos.size() * 4), 5126, verts, "VEC3");
    accessors[aPos]["min"] = {0.0, 0.0, 0.0};
    accessors[aPos]["max"] = {s.width, s.height, 0.0};
    const auto aNrm = accessor(append(nrm.data(), nrm.size() * 4), 5126, verts, "VEC3");
    const auto aIdx = accessor(append(indices.data(), indices.size() * 4), 5125, indices.size(), "SCALAR");
    nlohmann::json attributes = {{"POSITION", aPos}, {"NORMAL", aNrm}};
    if (s.skinned) {
        attributes["JOINTS_0"] = accessor(append(joints.data(), joints.size() * 2), 5123, verts, "VEC4");
        attributes["WEIGHTS_0"] = accessor(append(weights.data(), weights.size() * 4), 5126, verts, "VEC4");
    }
    nlohmann::json targetList = nlohmann::json::array();
    for (int t = 0; t < targets; ++t) {
        std::vector<float> dp;
        std::vector<float> dn;
        for (std::size_t v = 0; v < verts; ++v) {
            const glm::vec3 d = morphOffset(s, t, pos[v * 3], pos[v * 3 + 1]);
            dp.insert(dp.end(), {d.x, d.y, d.z});
            // The offset surface's normal, less the rest normal (0, 0, 1): z = f(x, y) has normal (-fx, -fy, 1).
            const float e = 1e-3f;
            const float fx = (morphOffset(s, t, pos[v * 3] + e, pos[v * 3 + 1]).z -
                              morphOffset(s, t, pos[v * 3] - e, pos[v * 3 + 1]).z) / (2 * e);
            const float fy = (morphOffset(s, t, pos[v * 3], pos[v * 3 + 1] + e).z -
                              morphOffset(s, t, pos[v * 3], pos[v * 3 + 1] - e).z) / (2 * e);
            const glm::vec3 n = glm::normalize(glm::vec3(-fx, -fy, 1.0f)) - glm::vec3(0.0f, 0.0f, 1.0f);
            dn.insert(dn.end(), {n.x, n.y, n.z});
        }
        const std::size_t claimed = t == 0 && s.positionCountOverride >= 0
                                        ? static_cast<std::size_t>(s.positionCountOverride)
                                        : verts;
        nlohmann::json target = {{"POSITION", accessor(append(dp.data(), dp.size() * 4), 5126, claimed, "VEC3")}};
        if (s.normals) {
            target["NORMAL"] = accessor(append(dn.data(), dn.size() * 4), 5126, verts, "VEC3");
        }
        targetList.push_back(target);
    }
    nlohmann::json primitive = {{"attributes", attributes}, {"indices", aIdx}};
    if (targets > 0) {
        primitive["targets"] = targetList;
    }
    nlohmann::json mesh = {{"name", "sheet"}, {"primitives", {primitive}}};
    if (targets > 0 && s.names) {
        nlohmann::json names = nlohmann::json::array();
        for (int t = 0; t < targets; ++t) {
            names.push_back(morphTargetName(t));
        }
        mesh["extras"] = {{"targetNames", names}};
    }
    if (!s.defaults.empty()) {
        mesh["weights"] = s.defaults;
    }
    nlohmann::json meshes = nlohmann::json::array({mesh});

    nlohmann::json sheetNode = {{"name", "sheet"}, {"mesh", 0}};
    if (s.translation != glm::vec3(0.0f)) {
        sheetNode["translation"] = {s.translation.x, s.translation.y, s.translation.z};
    }
    if (!s.nodeDefaults.empty()) {
        sheetNode["weights"] = s.nodeDefaults;
    }
    nlohmann::json nodes = nlohmann::json::array();
    nlohmann::json sceneNodes = nlohmann::json::array();
    nlohmann::json skins = nlohmann::json::array();
    int jointNode = -1;
    if (s.skinned) {
        nodes.push_back({{"name", "pole"}});
        jointNode = 0;
        const float ibm[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        const auto aIbm = accessor(append(ibm, sizeof(ibm)), 5126, 1, "MAT4");
        skins.push_back({{"joints", {0}}, {"inverseBindMatrices", aIbm}});
        sheetNode["skin"] = 0;
        sceneNodes.push_back(0);
    }
    const auto sheetIndex = nodes.size();
    nodes.push_back(sheetNode);
    sceneNodes.push_back(sheetIndex);
    if (s.twin) {
        sceneNodes.push_back(nodes.size());
        nodes.push_back({{"name", "twin"}, {"mesh", 0}, {"translation", {5.0, 0.0, 0.0}}});
    }
    std::size_t plainIndex = 0;
    if (s.weightsOnPlainNode) {
        // A second, ordinary mesh with no targets: a box-free copy of the sheet's mesh would carry targets, so a mesh
        // of its own (the first triangle only).
        nlohmann::json plain = {{"name", "plain"}, {"primitives", {{{"attributes", {{"POSITION", aPos}}}, {"indices", aIdx}}}}};
        meshes.push_back(plain);
        plainIndex = nodes.size();
        nodes.push_back({{"name", "plain"}, {"mesh", 1}});
        sceneNodes.push_back(plainIndex);
    }

    nlohmann::json animations = nlohmann::json::array();
    if (s.clip && targets > 0) {
        const bool cubic = s.interpolation == "CUBICSPLINE";
        std::vector<float> values;
        const int width = s.weightsWidthOverride >= 0 ? s.weightsWidthOverride : targets;
        for (const std::vector<float>& key : s.keys) {
            for (int part = 0; part < (cubic ? 3 : 1); ++part) {
                for (int t = 0; t < width; ++t) {
                    const bool value = !cubic || part == 1;
                    values.push_back(value && t < static_cast<int>(key.size()) ? key[static_cast<std::size_t>(t)] : 0.0f);
                }
            }
        }
        const auto aTimes = accessor(append(s.times.data(), s.times.size() * 4), 5126, s.times.size(), "SCALAR");
        accessors[aTimes]["min"] = {s.times.front()};
        accessors[aTimes]["max"] = {s.times.back()};
        const auto aValues = accessor(append(values.data(), values.size() * 4), 5126, values.size(), "SCALAR");
        nlohmann::json samplers = {{{"input", aTimes}, {"output", aValues}, {"interpolation", s.interpolation}}};
        nlohmann::json channels = {
            {{"sampler", 0}, {"target", {{"node", s.weightsOnPlainNode ? plainIndex : sheetIndex}, {"path", "weights"}}}}};
        if (s.moveNode) {
            std::vector<float> slide;
            for (std::size_t k = 0; k < s.times.size(); ++k) {
                const float u = s.times.size() > 1 ? static_cast<float>(k) / static_cast<float>(s.times.size() - 1) : 0.0f;
                slide.insert(slide.end(), {s.translation.x + u, s.translation.y, s.translation.z});
            }
            const auto aSlide = accessor(append(slide.data(), slide.size() * 4), 5126, s.times.size(), "VEC3");
            samplers.push_back({{"input", aTimes}, {"output", aSlide}, {"interpolation", "LINEAR"}});
            channels.push_back(
                {{"sampler", samplers.size() - 1}, {"target", {{"node", sheetIndex}, {"path", "translation"}}}});
        }
        if (s.skinned) {
            std::vector<float> turn;
            for (std::size_t k = 0; k < s.times.size(); ++k) {
                const float u = s.times.size() > 1 ? static_cast<float>(k) / static_cast<float>(s.times.size() - 1) : 0.0f;
                const glm::quat q = glm::angleAxis(1.5707963f * u, glm::vec3(0, 1, 0));
                turn.insert(turn.end(), {q.x, q.y, q.z, q.w});
            }
            const auto aTurn = accessor(append(turn.data(), turn.size() * 4), 5126, s.times.size(), "VEC4");
            samplers.push_back({{"input", aTimes}, {"output", aTurn}, {"interpolation", "LINEAR"}});
            channels.push_back(
                {{"sampler", samplers.size() - 1}, {"target", {{"node", jointNode}, {"path", "rotation"}}}});
        }
        animations.push_back({{"name", "Play"}, {"samplers", samplers}, {"channels", channels}});
    }

    nlohmann::json bufferViews = nlohmann::json::array();
    for (const auto& [offset, length] : views) {
        bufferViews.push_back({{"buffer", 0}, {"byteOffset", offset}, {"byteLength", length}});
    }
    nlohmann::json doc = {
        {"asset", {{"version", "2.0"}}},
        {"scene", 0},
        {"scenes", {{{"nodes", sceneNodes}}}},
        {"nodes", nodes},
        {"meshes", meshes},
        {"buffers", {{{"byteLength", bin.size()}}}},
        {"bufferViews", bufferViews},
        {"accessors", accessors},
    };
    if (!skins.empty()) {
        doc["skins"] = skins;
    }
    if (!animations.empty()) {
        doc["animations"] = animations;
    }
    std::string text = doc.dump();
    while (text.size() % 4 != 0) {
        text.push_back(' ');
    }
    std::vector<std::uint8_t> glb;
    const auto u32 = [&](std::uint32_t v) {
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
    std::ofstream(file, std::ios::binary)
        .write(reinterpret_cast<const char*>(glb.data()), static_cast<std::streamsize>(glb.size()));
    return file;
}

} // namespace avgen::testsupport
