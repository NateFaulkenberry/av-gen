// ADR-3278: every file a scene or a project can name is still there after a Save As into a folder that has nothing to do
// with the old one. One row per kind of reference, each tried with the file inside the project's folder and outside it;
// the original is then deleted and the new project opened on its own.
//
// Fixtures are small files made here; nothing reads a real or third-party asset.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "graph/graph.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"
#include "support/height_png.hpp"
#include "support/log_capture.hpp"
#include "support/tiny_gltf.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_refs_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

void put(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

std::string readText(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void floats(const fs::path& file, std::size_t n) {
    put(file, std::string(n * sizeof(float), '\0'));
}

// What an open said, but for the remark that a small terrain's ground is in two pieces.
std::string complaints(const test::LogCapture& log) {
    std::istringstream lines(log.str());
    std::string out;
    for (std::string line; std::getline(lines, line);) {
        if (line.find("nav grid: ") == std::string::npos) {
            out += line + "\n";
        }
    }
    return out;
}

json emptyScene() { return json{{"format", "avgen-scene"}, {"version", 1}, {"nodes", json::array()}}; }

json material(const std::string& texture) {
    return json{{"name", "stone"},
                {"ops", json::array({json{{"kind", "constant"}, {"dst", 0}, {"constant", {0.5, 0.5, 0.5, 1.0}}}})},
                {"baseColor", 0},
                {"textures", json::array({json{{"name", "grain"}, {"path", texture}, {"colorSpace", "srgb"}}})}};
}

// One of every file, in `dir`. Files that name others name them beside themselves.
void makeThings(const fs::path& dir) {
    fs::create_directories(dir / "deep");
    put(dir / "craft.profile.json", R"({"format": "avgen-entity-profile", "seed": 7})");
    put(dir / "cast.json", R"({"format": "avgen-entity-profile-library", "profiles": {"hoverer": {"seed": 9}}})");
    put(dir / "warm.rig.json", R"({"format": "avgen-lightrig", "version": 1, "name": "warm", "lights": [{"name": "key"}]})");
    const std::vector<float> sky(16 * 8 * 4, 0.5f);
    REQUIRE(assets::writeHdr(dir / "day.hdr", 16, 8, sky).has_value());
    REQUIRE(assets::writeHdr(dir / "night.hdr", 16, 8, sky).has_value());
    const std::vector<std::uint8_t> px(4 * 4 * 4, 200);
    REQUIRE(assets::writePng(dir / "grain.png", 4, 4, px).has_value());
    REQUIRE(assets::writePng(dir / "deep" / "grain2.png", 4, 4, px).has_value());
    testsupport::writeHeightPng16(dir / "hills.png", 9, 9, [](auto, auto) { return 0.5; });
    put(dir / "stone.material.json", material("deep/grain2.png").dump());
    fs::copy_file(testsupport::writeTriangleGlb("refs_tri_" + std::to_string(getpid())), dir / "tri.glb",
                  fs::copy_options::overwrite_existing);
    // a .gltf with its buffer in a folder of its own
    put(dir / "deep" / "tri.bin", std::string(36, '\0'));
    put(dir / "tri.gltf",
        json{{"asset", {{"version", "2.0"}}},
             {"buffers", json::array({{{"uri", "deep/tri.bin"}, {"byteLength", 36}}})},
             {"bufferViews", json::array({{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", 36}}})},
             {"accessors", json::array({{{"bufferView", 0}, {"componentType", 5126}, {"count", 3}, {"type", "VEC3"},
                                          {"min", {0, 0, 0}}, {"max", {1, 1, 0}}}})},
             {"meshes", json::array({{{"primitives", json::array({{{"attributes", {{"POSITION", 0}}}}})}}})},
             {"nodes", json::array({{{"mesh", 0}}})},
             {"scenes", json::array({{{"nodes", {0}}}})},
             {"scene", 0}}
            .dump());
    put(dir / "kit.json", json{{"assets", json::array({json{{"name", "block"}, {"file", "tri.glb"}, {"tags", {"road", "building"}}}})}}.dump());
    put(dir / "buds.json", R"({"points": [[0, 0, 0, 0.5, 0.5, 0.1]]})");
    put(dir / "lobes.json", R"([{"c": [0, 10, 0], "r": 4}])");
    floats(dir / "cloud.f32", 24);
    floats(dir / "smoke.f32", 24 * 3);
    // a nested scene with an entity profile beside it
    json inner = emptyScene();
    inner["nodes"] = json::array({json{{"name", "bud"}, {"kind", "group"}}});
    inner["entities"] = json::array({json{{"name", "bud"}, {"node", "bud"}, {"profile", "craft.profile.json"}}});
    put(dir / "inner.scene.json", inner.dump());
    graph::Graph leaf;
    leaf.name = "leaf";
    leaf.addNode("generators/primitive", "column");
    REQUIRE(leaf.saveFile(dir / "deep" / "leaf.graph.json").has_value());
    graph::Graph tree;
    tree.name = "tree";
    tree.addNode("subgraph/instance", "leaves").value()->subgraph = "deep/leaf.graph.json";
    REQUIRE(tree.saveFile(dir / "tree.graph.json").has_value());
}

struct Named {
    const char* pointer;     // in the saved scene
    bool besideTheScene;     // resolved like the entity profile; else by the asset registry (the same folder here)
};
struct Row {
    const char* name;
    std::function<json(const std::string&)> scene; // `at` + a file's name is that file's path, as the scene writes it
    std::vector<Named> named;
    const char* keeps = nullptr; // a pointer whose string must stay as it is
    bool stays = false;          // a save that moves it does not read the scene again
};

json with(json scene, const char* key, json value) {
    scene[key] = std::move(value);
    return scene;
}
json withNode(json node) { return with(emptyScene(), "nodes", json::array({std::move(node)})); }
json grid(const char* key, const std::string& file) {
    json g{{"name", "vol"},       {"mode", "scalar"},           {"resolution", {4, 3, 2}}, {"boundsMin", {-2.0, 0.0, -1.0}},
           {"boundsMax", {2.0, 3.0, 1.0}}, {key, file}};
    if (std::string(key) == "framesFile") {
        g["frameCount"] = 3;
        g["frameRate"] = 24.0;
    }
    return g;
}
json group(const char* name) { return json{{"name", name}, {"kind", "group"}}; }
json craft(const std::string& profile) { return json{{"name", "craft"}, {"node", "craft"}, {"profile", profile}}; }

const std::vector<Row>& rows() {
    static const std::vector<Row> kRows{
        {"an entity's profile file",
         [](const std::string& at) { return with(withNode(group("craft")), "entities", json::array({craft(at + "craft.profile.json")})); },
         {{"/entities/0/profile", true}}, nullptr, true},
        {"a profile library, and a name in it",
         [](const std::string& at) {
             return with(with(withNode(group("craft")), "entities", json::array({craft("hoverer")})), "entityProfiles", at + "cast.json");
         },
         {{"/entityProfiles", true}},
         "/entities/0/profile"},
        {"a light rig", [](const std::string& at) { return with(emptyScene(), "lightRig", at + "warm.rig.json"); },
         {{"/environment/lightRig", false}}, nullptr, true},
        {"an environment map", [](const std::string& at) { return with(emptyScene(), "environment", {{"map", at + "day.hdr"}}); },
         {{"/environment/map", false}}},
        {"the maps of day and night",
         [](const std::string& at) {
             return with(emptyScene(), "environment",
                         {{"dayNight", {{"enabled", true}, {"dayMap", at + "day.hdr"}, {"nightMap", at + "night.hdr"}}}});
         },
         {{"/environment/dayNight/dayMap", false}, {"/environment/dayNight/nightMap", false}}},
        {"a material file with an image of its own",
         [](const std::string& at) { return with(emptyScene(), "materialPrograms", json::array({at + "stone.material.json"})); },
         {{"/materialPrograms/0/textures/0/path", true}}},
        {"a material in the scene, with an image",
         [](const std::string& at) { return with(emptyScene(), "materialPrograms", json::array({material(at + "grain.png")})); },
         {{"/materialPrograms/0/textures/0/path", true}}},
        {"a model", [](const std::string& at) { return withNode({{"name", "tri"}, {"kind", "gltf"}, {"asset", at + "tri.glb"}}); },
         {{"/nodes/0/asset", false}}, nullptr, true},
        {"a model with files of its own",
         [](const std::string& at) { return withNode({{"name", "tri"}, {"kind", "gltf"}, {"asset", at + "tri.gltf"}}); },
         {{"/nodes/0/asset", false}}},
        {"images laid over a model",
         [](const std::string& at) {
             return withNode({{"name", "tri"},
                              {"kind", "gltf"},
                              {"asset", at + "tri.glb"},
                              {"materialTextures", {{"material0", {{"baseColor", {{"asset", at + "grain.png"}}}}}}}});
         },
         {{"/nodes/0/asset", false}, {"/nodes/0/materialTextures/material0/baseColor/asset", false}}},
        {"a scene in the scene",
         [](const std::string& at) { return withNode({{"name", "in"}, {"kind", "scene"}, {"asset", at + "inner.scene.json"}}); },
         {{"/nodes/0/asset", false}}},
        {"a procedural source",
         [](const std::string& at) {
             return withNode({{"name", "rock"},
                              {"kind", "procedural"},
                              {"procedural", {{"source", {{"kind", "mesh"}, {"asset", at + "tri.glb"}}},
                                              {"distribution", {{"kind", "single"}}}}}});
         },
         {{"/nodes/0/procedural/source/asset", false}}, nullptr, true},
        {"a terrain's height image and scattered models",
         [](const std::string& at) {
             return withNode({{"name", "land"},
                              {"kind", "terrain"},
                              {"world", {{"heightImage", at + "hills.png"}, {"size", {64.0, 64.0}}}},
                              {"scatter", json::array({json{{"name", "stones"}, {"asset", at + "tri.glb"}, {"densities", {{"meadow", 0.05}}}}})}});
         },
         {{"/nodes/0/world/heightImage", false}, {"/nodes/0/scatter/0/asset", false}}},
        {"scattered models",
         [](const std::string& at) {
             return withNode({{"name", "land"},
                              {"kind", "terrain"},
                              {"world", {{"size", {64.0, 64.0}}}},
                              {"scatter", json::array({json{{"name", "stones"}, {"asset", at + "tri.glb"}, {"densities", {{"meadow", 0.05}}}}})}});
         },
         {{"/nodes/0/scatter/0/asset", false}}, nullptr, true},
        {"a city's library of parts",
         [](const std::string& at) { return withNode({{"name", "town"}, {"kind", "city"}, {"cityLibrary", at + "kit.json"}}); },
         {{"/nodes/0/cityLibrary", false}}},
        {"an ecosystem's template",
         [](const std::string& at) {
             return with(emptyScene(), "ecosystem",
                         {{"enabled", true},
                          {"layers", json::array({json{{"name", "buds"}, {"hosts", {"rock"}}, {"template", at + "buds.json"}}})}});
         },
         {{"/ecosystem/layers/0/template", true}}},
        {"the world behind a portal",
         [](const std::string& at) {
             return with(emptyScene(), "portal",
                         {{"world", at + "inner.scene.json"}, {"exit", {0.0, 0.0, 0.0}}, {"flight", {{0.0, 2.0, 9.0, 0.0}, {0.0, 2.0, 0.0, 5.0}}}});
         },
         {{"/portal/world", true}}},
        {"a file of cloud lobes", [](const std::string& at) { return with(emptyScene(), "clouds", {{"lobes", at + "lobes.json"}}); },
         {{"/clouds/lobes", true}}},
        {"a graph file that names another",
         [](const std::string& at) { return with(emptyScene(), "graph", at + "tree.graph.json"); },
         {{"/graph/nodes/0/subgraph", true}}},
        {"a volume", [](const std::string& at) { return with(emptyScene(), "grids", json::array({grid("initialFile", at + "cloud.f32")})); },
         {{"/grids/0/initialFile", false}}},
        {"a volume's frames",
         [](const std::string& at) { return with(emptyScene(), "grids", json::array({grid("framesFile", at + "smoke.f32")})); },
         {{"/grids/0/framesFile", false}}},
    };
    return kRows;
}

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    explicit Rig(const fs::path& root) {
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    api::CallResult call(const std::string& tool, const json& args) { return s->call(tool, args); }
};

json projectNaming(const std::string& scene) {
    return json{{"format", "avgen-project"},
                {"version", 1},
                {"assets", {{"scene", {{"kind", "composition"}, {"path", scene}}}}}};
}

// A path as the new scene writes it, to the file it means.
fs::path meant(const std::string& written, const fs::path& folder) {
    constexpr std::string_view kId = "asset://project/";
    if (written.starts_with(kId)) {
        return folder / "assets" / written.substr(kId.size());
    }
    return (fs::path(written).is_absolute() ? fs::path(written) : folder / written).lexically_normal();
}

} // namespace

TEST_CASE("A Save As into another folder keeps every kind of file a scene names", "[saveas][references][adr3278]") {
    for (const Row& row : rows()) {
        for (const bool outside : {false, true}) {
            DYNAMIC_SECTION(row.name << (outside ? ", outside the project" : ", in the project's folder")) {
                const fs::path root = freshDir("row");
                const fs::path things = outside ? root / "shared" : root / "old" / "things";
                makeThings(things);
                put(root / "old" / "old.json", projectNaming("scenes/old.scene.json").dump(2));
                put(root / "old" / "scenes" / "old.scene.json", row.scene(outside ? "../../shared/" : "../things/").dump(2));
                {
                    Rig rig(root);
                    test::LogCapture log;
                    const auto opened = rig.call("project.open", json{{"path", (root / "old" / "old.json").string()}});
                    INFO(opened.toWire().dump() << "\n" << log.str());
                    REQUIRE(opened.success);
                    REQUIRE_FALSE(opened.result.contains("unresolved"));
                    CHECK(complaints(log) == ""); // the row itself is sound
                    // Stopped after the session took the new names: every one is as it was.
                    const json before = rig.engine.composition()->toJson();
                    app::Engine::SaveAsOptions stopped;
                    stopped.checkpoint = [](std::string_view step) { return step == "session" ? fail("stopped here") : Result<void>{}; };
                    REQUIRE_FALSE(rig.engine.saveProjectAs(root / "new" / "new.json", stopped).has_value());
                    CHECK(rig.engine.composition()->toJson() == before);
                    const scene::Composition* open = rig.engine.composition();
                    const auto saved = rig.call("project.save_as", json{{"path", (root / "new" / "new.json").string()}});
                    INFO(saved.toWire().dump());
                    REQUIRE(saved.success);
                    if (row.stays) { // reading it again would lose what runs in it
                        CHECK(rig.engine.composition() == open);
                    }
                    if (rig.engine.composition()->toJson().contains("graph")) { // the open graph finds its files from here on
                        CHECK(fs::weakly_canonical(graph::sourceDirectory()) == fs::weakly_canonical(root / "new"));
                    }
                }
                graph::setSourceDirectory({}); // as in a program that has just started
                fs::remove_all(root / "old");
                fs::remove_all(root / "shared");

                const json scene = json::parse(readText(root / "new" / "new.scene.json"));
                for (const Named& n : row.named) {
                    INFO(n.pointer);
                    const json::json_pointer at(n.pointer);
                    REQUIRE(scene.contains(at));
                    const std::string written = scene.at(at).get<std::string>();
                    INFO(written);
                    CHECK(fs::is_regular_file(meant(written, root / "new")));
                }
                if (row.keeps != nullptr) {
                    CHECK(scene.at(json::json_pointer(row.keeps)) == "hoverer");
                }
                CHECK(readText(root / "new" / "new.scene.json").find(root.string()) == std::string::npos);

                Rig rig(root);
                test::LogCapture log;
                const auto opened = rig.call("project.open", json{{"path", (root / "new" / "new.json").string()}});
                INFO(opened.toWire().dump() << "\n" << log.str());
                CHECK(opened.success);
                CHECK_FALSE(opened.result.contains("unresolved"));
                CHECK(complaints(log) == "");
                // And once more: a second save is of the same names.
                CHECK(rig.call("project.save", json::object()).success);
                fs::remove_all(root);
            }
        }
    }
}

TEST_CASE("A Save As into another folder keeps every kind of file a project names", "[saveas][references][adr3278]") {
    for (const bool outside : {false, true}) {
        DYNAMIC_SECTION((outside ? "outside the project" : "in the project's folder")) {
            const fs::path root = freshDir("project");
            const fs::path things = outside ? root / "shared" : root / "old" / "things";
            makeThings(things);
            const std::string at = outside ? "../shared/" : "things/";
            for (const char* song : {"song.wav", "second.wav", "kick.wav"}) {
                REQUIRE(audio::AudioFile::fromInterleaved(std::vector<float>(16000, 0.1f), 1, 16000).writeWav(things / song).has_value());
            }
            put(things / "tint.wgsl", R"(/*{ "NAME": "tint", "INPUTS": [] }*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return vec4<f32>(uv, 0.0, 1.0); }
)");
            json project = projectNaming("old.scene.json");
            project["assets"]["audioClips"] = json::array({json{{"file", at + "song.wav"}, {"start", 0.0}},
                                                           json{{"file", at + "second.wav"}, {"start", 1.0}}});
            project["assets"]["stems"] = json::array({json{{"key", "kick"}, {"label", "Kick"}, {"file", at + "kick.wav"}}});
            project["assets"]["environment"] = at + "day.hdr";
            project["shaders"] = json::array({json{{"name", "tint"}, {"path", at + "tint.wgsl"}}});
            put(root / "old" / "old.json", project.dump(2));
            put(root / "old" / "old.scene.json", emptyScene().dump(2));
            {
                Rig rig(root);
                const auto opened = rig.call("project.open", json{{"path", (root / "old" / "old.json").string()}});
                INFO(opened.toWire().dump());
                REQUIRE(opened.success);
                REQUIRE_FALSE(opened.result.contains("unresolved"));
                const auto saved = rig.call("project.save_as", json{{"path", (root / "new" / "new.json").string()}});
                INFO(saved.toWire().dump());
                REQUIRE(saved.success);
            }
            fs::remove_all(root / "old");
            fs::remove_all(root / "shared");
            Rig rig(root);
            const auto opened = rig.call("project.open", json{{"path", (root / "new" / "new.json").string()}});
            INFO(opened.toWire().dump());
            REQUIRE(opened.success);
            CHECK_FALSE(opened.result.contains("unresolved"));
            const auto files = rig.engine.fileReferences();
            CHECK(files.size() >= 5);
            for (const auto& f : files) {
                INFO(f.kind << " " << f.file);
                CHECK(fs::is_regular_file(f.file));
                CHECK(fs::weakly_canonical(f.file).string().starts_with((root / "new").string()));
            }
            fs::remove_all(root);
        }
    }
}
