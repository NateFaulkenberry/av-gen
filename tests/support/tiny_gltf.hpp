#pragma once

// Writes a small .gltf with named, materialled meshes, so that a test has a model from "another program" without a
// file in the repository.

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace avgen::test {

struct TinyMesh {
    std::string name;     // the glTF node's
    std::string material;
    std::vector<glm::vec3> positions;
    std::vector<std::uint32_t> indices;
};

inline TinyMesh tinyQuad(std::string name, std::string material, glm::vec3 lo, glm::vec3 hi) {
    return {std::move(name),
            std::move(material),
            {{lo.x, lo.y, lo.z}, {hi.x, lo.y, lo.z}, {hi.x, hi.y, hi.z}, {lo.x, hi.y, hi.z}},
            {0, 2, 1, 0, 3, 2}};
}

inline TinyMesh tinyBox(std::string name, std::string material, glm::vec3 lo, glm::vec3 hi) {
    TinyMesh m{std::move(name), std::move(material), {}, {}};
    for (int k = 0; k < 8; ++k) {
        m.positions.emplace_back((k & 1) != 0 ? hi.x : lo.x, (k & 2) != 0 ? hi.y : lo.y, (k & 4) != 0 ? hi.z : lo.z);
    }
    m.indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
    return m;
}

inline void writeTinyGltf(const std::filesystem::path& file, const std::vector<TinyMesh>& meshes) {
    using nlohmann::json;
    std::vector<unsigned char> bytes;
    json doc{{"asset", {{"version", "2.0"}}}, {"scene", 0}, {"scenes", {{{"nodes", json::array()}}}},
             {"nodes", json::array()}, {"meshes", json::array()}, {"materials", json::array()},
             {"accessors", json::array()}, {"bufferViews", json::array()}};
    const auto view = [&](const void* data, std::size_t size) {
        doc["bufferViews"].push_back({{"buffer", 0}, {"byteOffset", bytes.size()}, {"byteLength", size}});
        const auto* p = static_cast<const unsigned char*>(data);
        bytes.insert(bytes.end(), p, p + size);
        return doc["bufferViews"].size() - 1;
    };
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        const TinyMesh& m = meshes[i];
        glm::vec3 lo = m.positions.front();
        glm::vec3 hi = lo;
        for (const glm::vec3& p : m.positions) {
            lo = glm::min(lo, p);
            hi = glm::max(hi, p);
        }
        doc["accessors"].push_back({{"bufferView", view(m.positions.data(), m.positions.size() * sizeof(glm::vec3))},
                                    {"componentType", 5126}, {"count", m.positions.size()}, {"type", "VEC3"},
                                    {"min", {lo.x, lo.y, lo.z}}, {"max", {hi.x, hi.y, hi.z}}});
        doc["accessors"].push_back({{"bufferView", view(m.indices.data(), m.indices.size() * sizeof(std::uint32_t))},
                                    {"componentType", 5125}, {"count", m.indices.size()}, {"type", "SCALAR"}});
        doc["materials"].push_back({{"name", m.material}});
        doc["meshes"].push_back({{"name", m.name},
                                 {"primitives", {{{"attributes", {{"POSITION", 2 * i}}}, {"indices", 2 * i + 1}, {"material", i}}}}});
        doc["nodes"].push_back({{"name", m.name}, {"mesh", i}});
        doc["scenes"][0]["nodes"].push_back(i);
    }
    const std::filesystem::path bin = file.parent_path() / (file.stem().string() + ".bin");
    doc["buffers"] = {{{"uri", bin.filename().string()}, {"byteLength", bytes.size()}}};
    std::ofstream(bin, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    std::ofstream(file) << doc.dump(1);
}

} // namespace avgen::test
