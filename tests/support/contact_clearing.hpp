#pragma once

// A small scene for the contact tests: imported ground, imported plants and three characters who walk among them.

#include "support/tiny_gltf.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <unistd.h>

namespace avgen::test::contacts {

inline std::filesystem::path scratch() {
    static const std::filesystem::path dir = [] {
        std::filesystem::path d = std::filesystem::temp_directory_path() / ("avgen_contacts_" + std::to_string(::getpid()));
        std::filesystem::create_directories(d);
        // A ground as another program would export it: two materials, a deck above part of it, and a plant that is
        // part of the same file.
        test::writeTinyGltf(d / "clearing.gltf",
                            {test::tinyQuad("Plane.003", "M_Moss.001", {-30.0f, 0.0f, -30.0f}, {0.0f, 0.0f, 30.0f}),
                             test::tinyQuad("Plane.004", "Snow_Fresh", {0.0f, 0.0f, -30.0f}, {30.0f, 0.0f, 30.0f}),
                             test::tinyBox("Deck", "Old Planks", {-29.0f, 4.0f, -29.0f}, {29.0f, 4.2f, 29.0f}),
                             test::tinyBox("Fern_012", "Leaf", {-1.4f, 0.0f, 1.0f}, {-0.6f, 0.7f, 1.8f})});
        return d;
    }();
    return dir;
}

inline std::string imported(const char* name) { return (std::filesystem::path(AVGEN_SOURCE_DIR) / "assets" / name).string(); }

inline nlohmann::json walker(const char* name, glm::vec3 at) {
    return {{"name", name},
            {"kind", "gltf"},
            {"asset", imported("imported/alien.gltf")},
            {"position", {at.x, at.y, at.z}},
            {"scale", {0.02, 0.02, 0.02}},
            {"animation", {{"state", "Idle"}, {"blend", 0.25}, {"cullDistance", 0.0}}}};
}

inline nlohmann::json mind(const char* name, unsigned seed) {
    return {{"name", name},
            {"node", name},
            {"seed", seed},
            {"clips", {{"idle", "Idle"}, {"walk", "Walk"}, {"run", "Run"}, {"turn", "Idle"}}},
            {"gait", {{"walkSpeed", 1.06}, {"runSpeed", 2.3}, {"accel", 2.0}, {"decel", 3.0}, {"matchRate", true},
                      {"rateMin", 0.5}, {"rateMax", 1.6}, {"blend", 0.25}}},
            {"behaviors", {{{"kind", "wander"}, {"speed", 1.2}, {"minRange", 2.0}, {"maxRange", 5.0}, {"pauseMin", 0.4},
                            {"pauseMax", 0.8}, {"homeRadius", 6.0}, {"maxSlope", 45.0}}}}};
}

// Imported ground, imported plants (one alone, one inside the ground's file, a field of copies), and three who walk
// about among them. No contact block, no terrain, nothing prepared.
inline nlohmann::json clearing(bool terrain = false) {
    nlohmann::json doc{{"format", "avgen-scene"}, {"version", 1}, {"name", "clearing"},
             {"nodes", nlohmann::json::array()}, {"entities", nlohmann::json::array()}};
    if (terrain) {
        doc["nodes"].push_back(
            {{"name", "land"},
             {"kind", "terrain"},
             {"terrain", {{"chunkSize", 32.0}, {"resolution", 16}, {"lodLevels", 1}, {"viewDistance", 200.0}}},
             {"world", {{"name", "land"}, {"seed", 7u}, {"size", {120.0, 120.0}}, {"baseHeight", 0.0}, {"erosion", 0.0},
                        {"seaLevel", -1000.0}, {"layers", {{{"frequency", 0.05}, {"amplitude", 1.5}}}}, {"features", nlohmann::json::array()}}}});
    } else {
        doc["nodes"].push_back({{"name", "clearing"}, {"kind", "gltf"}, {"asset", (scratch() / "clearing.gltf").string()}});
    }
    doc["nodes"].push_back({{"name", "bush"}, {"kind", "gltf"}, {"asset", imported("kenney/plant_bushLarge.glb")},
                            {"position", {2.0, 0.0, 0.0}}, {"scale", {2.0, 2.0, 2.0}}});
    doc["nodes"].push_back(
        {{"name", "field"},
         {"kind", "procedural"},
         {"procedural",
          {{"source", {{"kind", "mesh"}, {"asset", imported("kenney/grass_large.glb")}}},
           {"distribution", {{"kind", "grid"}, {"gridCount", {16, 1, 16}}, {"gridSpacing", {1.0, 1.0, 1.0}}}}}}});
    int i = 0;
    for (const char* name : {"ash", "birch", "cedar"}) {
        doc["nodes"].push_back(walker(name, {-3.0f + 3.0f * static_cast<float>(i), 0.0f, 0.5f}));
        doc["entities"].push_back(mind(name, 91u + static_cast<unsigned>(i)));
        ++i;
    }
    if (terrain) {
        for (nlohmann::json& e : doc["entities"]) {
            e["behaviors"].push_back({{"kind", "ground"}, {"slopeAlign", 0.3}, {"bodyRadius", 0.4}});
        }
    }
    doc["entities"][2]["proceduralMotion"] = true; // posed by its motion provider rather than the clip player
    return doc;
}

} // namespace avgen::test::contacts
