#pragma once

// ADR-3159: a model animated by plain glTF nodes (no skin), written by a small glTF writer so the tests need no binary
// asset. Five nodes, one unit box on each, and four animations:
//
//   node 0 "arm"    at the origin, a unit box; turns 90 degrees about Z over 1 s (LINEAR rotation)  -- "Swing"
//   node 1 "tip"    a child of "arm" at (2, 0, 0), a unit box (it rides the arm's turn)
//   node 2 "blink"  at (0, 0, -3), a unit box; rises to y = 1 at 0.5 s and is back at y = 0 at 1 s (STEP translation)
//                                                                                              -- "Blink"
//   node 3 "glide"  at (0, 0, 3), a unit box; rises 2 m over 1 s on a CUBICSPLINE translation with zero tangents and
//                   doubles in size over the same second (LINEAR scale)                       -- "Glide"
//   node 4 "post"   at (5, 0, 0), a unit box that no animation touches
//
// The palette of the node rig is arm, tip, blink, glide (post is not animated, so it is a plain entity).

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace avgen::testsupport {

// A minimal glTF document under construction: raw data goes in as buffer views, accessors point at them.
class GltfWriter {
public:
    int accessor(const void* data, std::size_t bytes, int componentType, std::size_t count, const char* type,
                 bool withBounds = false, float lo = 0.0f, float hi = 0.0f) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        const std::size_t offset = bin_.size();
        bin_.insert(bin_.end(), p, p + bytes);
        while (bin_.size() % 4 != 0) {
            bin_.push_back(0);
        }
        views_.push_back({{"buffer", 0}, {"byteOffset", offset}, {"byteLength", bytes}});
        nlohmann::json a = {{"bufferView", views_.size() - 1}, {"componentType", componentType}, {"count", count},
                            {"type", type}};
        if (withBounds) {
            a["min"] = {lo};
            a["max"] = {hi};
        }
        accessors_.push_back(a);
        return static_cast<int>(accessors_.size() - 1);
    }
    int floats(const std::vector<float>& v, std::size_t count, const char* type) {
        return accessor(v.data(), v.size() * 4, 5126, count, type);
    }
    int times(const std::vector<float>& t) { return accessor(t.data(), t.size() * 4, 5126, t.size(), "SCALAR", true, t.front(), t.back()); }

    // A unit box centred on its node's origin: one mesh with POSITION, NORMAL and indices. Returns the mesh index.
    int boxMesh() {
        std::vector<float> pos;
        std::vector<float> nrm;
        std::vector<std::uint16_t> idx;
        const glm::vec3 n[6] = {{0, 0, 1}, {0, 0, -1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
        for (const glm::vec3 normal : n) {
            const glm::vec3 u = std::abs(normal.y) > 0.5f ? glm::vec3(1, 0, 0) : glm::cross(glm::vec3(0, 1, 0), normal);
            const glm::vec3 v = glm::cross(normal, u);
            const auto base = static_cast<std::uint16_t>(pos.size() / 3);
            for (const glm::vec2 k : {glm::vec2(-1, -1), glm::vec2(1, -1), glm::vec2(1, 1), glm::vec2(-1, 1)}) {
                const glm::vec3 p = 0.5f * (normal + k.x * u + k.y * v);
                pos.insert(pos.end(), {p.x, p.y, p.z});
                nrm.insert(nrm.end(), {normal.x, normal.y, normal.z});
            }
            idx.insert(idx.end(), {base, static_cast<std::uint16_t>(base + 1), static_cast<std::uint16_t>(base + 2), base,
                                   static_cast<std::uint16_t>(base + 2), static_cast<std::uint16_t>(base + 3)});
        }
        const int p = accessor(pos.data(), pos.size() * 4, 5126, pos.size() / 3, "VEC3");
        accessors_[static_cast<std::size_t>(p)]["min"] = {-0.5, -0.5, -0.5};
        accessors_[static_cast<std::size_t>(p)]["max"] = {0.5, 0.5, 0.5};
        const int nn = accessor(nrm.data(), nrm.size() * 4, 5126, nrm.size() / 3, "VEC3");
        const int ii = accessor(idx.data(), idx.size() * 2, 5123, idx.size(), "SCALAR");
        meshes_.push_back({{"primitives", {{{"attributes", {{"POSITION", p}, {"NORMAL", nn}}}, {"indices", ii}}}}});
        return static_cast<int>(meshes_.size() - 1);
    }

    nlohmann::json nodes = nlohmann::json::array();
    nlohmann::json scenes = nlohmann::json::array();
    nlohmann::json animations = nlohmann::json::array();
    nlohmann::json skins = nlohmann::json::array();

    // Writes the GLB.
    std::filesystem::path write(const std::filesystem::path& file) const {
        nlohmann::json doc = {{"asset", {{"version", "2.0"}}}, {"scene", 0}, {"scenes", scenes}, {"nodes", nodes},
                              {"meshes", meshes_}, {"buffers", {{{"byteLength", bin_.size()}}}},
                              {"bufferViews", views_}, {"accessors", accessors_}};
        if (!animations.empty()) {
            doc["animations"] = animations;
        }
        if (!skins.empty()) {
            doc["skins"] = skins;
        }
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
        u32(static_cast<std::uint32_t>(12 + 8 + text.size() + 8 + bin_.size()));
        u32(static_cast<std::uint32_t>(text.size()));
        u32(0x4E4F534Au);
        glb.insert(glb.end(), text.begin(), text.end());
        u32(static_cast<std::uint32_t>(bin_.size()));
        u32(0x004E4942u);
        glb.insert(glb.end(), bin_.begin(), bin_.end());
        std::filesystem::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(glb.data()),
                                                    static_cast<std::streamsize>(glb.size()));
        return file;
    }

private:
    std::vector<std::uint8_t> bin_;
    nlohmann::json views_ = nlohmann::json::array();
    nlohmann::json accessors_ = nlohmann::json::array();
    nlohmann::json meshes_ = nlohmann::json::array();
};

inline nlohmann::json animationChannel(int sampler, int node, const char* path) {
    return {{"sampler", sampler}, {"target", {{"node", node}, {"path", path}}}};
}

// `interpolation` for the arm's turn ("LINEAR" by default).
inline std::filesystem::path writeNodeAnimationGlb(const std::filesystem::path& file) {
    GltfWriter w;
    const int box = w.boxMesh();
    w.nodes = {{{"name", "arm"}, {"mesh", box}, {"children", {1}}},
               {{"name", "tip"}, {"mesh", box}, {"translation", {2.0, 0.0, 0.0}}},
               {{"name", "blink"}, {"mesh", box}, {"translation", {0.0, 0.0, -3.0}}},
               {{"name", "glide"}, {"mesh", box}, {"translation", {0.0, 0.0, 3.0}}},
               {{"name", "post"}, {"mesh", box}, {"translation", {5.0, 0.0, 0.0}}}};
    w.scenes = {{{"nodes", {0, 2, 3, 4}}}};

    // Swing: the arm turns 90 degrees about Z over 1 s.
    const glm::quat q = glm::angleAxis(1.5707963f, glm::vec3(0, 0, 1));
    const int swingT = w.times({0.0f, 1.0f});
    const int swingR = w.floats({0, 0, 0, 1, q.x, q.y, q.z, q.w}, 2, "VEC4");
    // Blink: a STEP translation, (0,0,-3) then (0,1,-3) from 0.5 s then back at 1 s.
    const int blinkT = w.times({0.0f, 0.5f, 1.0f});
    const int blinkV = w.floats({0, 0, -3, 0, 1, -3, 0, 0, -3}, 3, "VEC3");
    // Glide: CUBICSPLINE translation, in-tangent / value / out-tangent per key, tangents zero; and a LINEAR scale.
    const int glideT = w.times({0.0f, 1.0f});
    const int glideV = w.floats({0, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 2, 3, 0, 0, 0}, 6, "VEC3");
    const int glideS = w.floats({1, 1, 1, 2, 2, 2}, 2, "VEC3");

    w.animations = {
        {{"name", "Swing"},
         {"samplers", {{{"input", swingT}, {"output", swingR}, {"interpolation", "LINEAR"}}}},
         {"channels", {animationChannel(0, 0, "rotation")}}},
        {{"name", "Blink"},
         {"samplers", {{{"input", blinkT}, {"output", blinkV}, {"interpolation", "STEP"}}}},
         {"channels", {animationChannel(0, 2, "translation")}}},
        {{"name", "Glide"},
         {"samplers",
          {{{"input", glideT}, {"output", glideV}, {"interpolation", "CUBICSPLINE"}},
           {{"input", glideT}, {"output", glideS}, {"interpolation", "LINEAR"}}}},
         {"channels", {animationChannel(0, 3, "translation"), animationChannel(1, 3, "scale")}}}};
    return w.write(file);
}

} // namespace avgen::testsupport
