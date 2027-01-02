// ADR-3278: a model brings every file it names. Two models that name one picture each look for it from their own folder, so
// a copy of a project has it for both; and a Save As that would leave a model without a file it has now is refused. The same
// holds for an exported copy, and for a model that scene.create_node brings into the project.

#include "export_copy.hpp"

#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <vector>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

void put(const fs::path& file, const std::string& bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

// A one-triangle model whose picture, and unless `embedded` its geometry too, are files of their own. The uris are as the
// file spells them; `colour` makes each picture a different one.
struct Model {
    std::string file;
    std::string picture; // uri
    std::string geometry; // uri; empty: inside the .glb
};

std::string bytesOfTriangle() {
    const float p[] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    const std::uint32_t i[] = {0, 1, 2};
    return std::string(reinterpret_cast<const char*>(p), sizeof p) + std::string(reinterpret_cast<const char*>(i), sizeof i);
}

std::string modelText(const Model& m) {
    json buffer{{"byteLength", 48}};
    if (!m.geometry.empty()) {
        buffer["uri"] = m.geometry;
    }
    return json{{"asset", {{"version", "2.0"}}},
                {"scene", 0},
                {"scenes", json::array({json{{"nodes", {0}}}})},
                {"nodes", json::array({json{{"mesh", 0}}})},
                {"meshes", json::array({json{{"primitives", json::array({json{{"attributes", {{"POSITION", 0}}}, {"indices", 1}, {"material", 0}}})}}})},
                {"materials", json::array({json{{"pbrMetallicRoughness", {{"baseColorTexture", {{"index", 0}}}}}}})},
                {"textures", json::array({json{{"source", 0}}})},
                {"images", json::array({json{{"uri", m.picture}}})},
                {"accessors", json::array({json{{"bufferView", 0}, {"componentType", 5126}, {"count", 3}, {"type", "VEC3"}, {"min", {0, 0, 0}}, {"max", {1, 1, 0}}},
                                           json{{"bufferView", 1}, {"componentType", 5125}, {"count", 3}, {"type", "SCALAR"}}})},
                {"bufferViews", json::array({json{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", 36}}, json{{"buffer", 0}, {"byteOffset", 36}, {"byteLength", 12}}})},
                {"buffers", json::array({buffer})}}
        .dump();
}

void writeModel(const fs::path& folder, const Model& m) {
    std::string text = modelText(m);
    if (!m.geometry.empty()) {
        put(folder / m.file, text);
        return;
    }
    text.resize((text.size() + 3) / 4 * 4, ' ');
    const std::string bin = bytesOfTriangle();
    const auto u32 = [](std::uint32_t v) { return std::string(reinterpret_cast<const char*>(&v), 4); };
    put(folder / m.file, u32(0x46546C67) + u32(2) + u32(static_cast<std::uint32_t>(12 + 8 + text.size() + 8 + bin.size())) +
                             u32(static_cast<std::uint32_t>(text.size())) + u32(0x4E4F534A) + text +
                             u32(static_cast<std::uint32_t>(bin.size())) + u32(0x004E4942) + bin);
}

// A picture of one colour.
void picture(const fs::path& file, unsigned char shade) {
    std::vector<std::uint8_t> rgba(2 * 2 * 4, 255);
    for (std::size_t i = 0; i < rgba.size(); ++i) {
        rgba[i] = i % 4 == 3 ? 255 : shade;
    }
    fs::create_directories(file.parent_path());
    REQUIRE(assets::writePng(file, 2, 2, rgba).has_value());
}

std::map<std::string, std::string> tree(const fs::path& dir) {
    std::map<std::string, std::string> out;
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        std::ifstream in(e.path(), std::ios::binary);
        out[e.path().lexically_relative(dir).generic_string()] =
            e.is_directory() ? "/" : std::string(std::istreambuf_iterator<char>(in), {});
    }
    return out;
}

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    explicit Rig(const std::string& name) {
        root = fs::temp_directory_path() / ("avgen_saveas_models_" + name + "_" + std::to_string(getpid()));
        fs::remove_all(root);
        fs::create_directories(root / "work" / "piece");
        root = fs::weakly_canonical(root);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root / "work"};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    // Opens a project in work/piece with a node for each of these models, named from the project's folder.
    void open(const std::map<std::string, std::string>& models) {
        json nodes = json::array();
        for (const auto& [name, file] : models) {
            nodes.push_back(json{{"name", name}, {"kind", "gltf"}, {"asset", file}});
        }
        put(root / "work" / "piece" / "piece.scene.json", json{{"format", "avgen-scene"}, {"version", 1}, {"nodes", nodes}}.dump());
        put(root / "work" / "piece" / "piece.json",
            json{{"format", "avgen-project"}, {"version", 1}, {"assets", {{"scene", {{"kind", "composition"}, {"path", "piece.scene.json"}}}}}}.dump());
        ok("project.open", json{{"path", (root / "work" / "piece" / "piece.json").string()}});
        REQUIRE(engine.composition()->nodes().size() == models.size());
    }
    api::CallResult ok(const std::string& tool, const json& args) {
        auto r = s->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE(r.success);
        return r;
    }
    api::CallResult saveAs() { return s->call("project.save_as", json{{"path", (root / "work" / "copy" / "copy.json").string()}}); }
};

// What each model of a project has when it is opened afresh: how many pictures, and what is in them.
std::map<std::string, std::string> whatModelsHave(const fs::path& project) {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(project).has_value());
    std::map<std::string, std::string> out;
    for (const auto& node : engine.composition()->nodes()) {
        std::string& has = out[node->name];
        if (!node->sceneAsset) {
            has = "no model";
            continue;
        }
        has = fmt::format("{} meshes", node->sceneAsset->scene.meshes.size());
        for (const auto& texture : node->sceneAsset->scene.textures) {
            has += fmt::format(", a picture of {}x{}", texture.width, texture.height);
            for (std::size_t i = 0; i < 3 && i < texture.data.size(); ++i) {
                has += fmt::format(" {}", static_cast<int>(texture.data[i]));
            }
        }
    }
    return out;
}

// Models that name their files in every way there is, some sharing them, and different pictures of one name.
void openEveryKind(Rig& rig) {
    const fs::path lib = rig.root / "library";
    // two that share a picture, and one in another folder with another picture of that name
    for (const char* name : {"first", "second"}) {
        writeModel(lib / "pack", {std::string(name) + ".gltf", "shared.png", std::string(name) + ".bin"});
        put(lib / "pack" / (std::string(name) + ".bin"), bytesOfTriangle());
    }
    picture(lib / "pack" / "shared.png", 10);
    writeModel(lib / "other", {"third.gltf", "shared.png", "third.bin"});
    put(lib / "other" / "third.bin", bytesOfTriangle());
    picture(lib / "other" / "shared.png", 20);
    // names with a space, as a glTF spells them
    writeModel(lib / "spaced", {"spaced.gltf", "my%20tex.png", "geo%20data.bin"});
    put(lib / "spaced" / "geo data.bin", bytesOfTriangle());
    picture(lib / "spaced" / "my tex.png", 30);
    // folders below the model's, shared
    for (const char* name : {"deep1", "deep2"}) {
        writeModel(lib / "deep", {std::string(name) + ".gltf", "textures/far/t.png", "geometry/g.bin"});
    }
    put(lib / "deep" / "geometry" / "g.bin", bytesOfTriangle());
    picture(lib / "deep" / "textures" / "far" / "t.png", 40);
    // folders beside the model's, shared
    for (const char* name : {"up1", "up2"}) {
        writeModel(lib / "up" / "models", {std::string(name) + ".gltf", "../pictures/u.png", "../geometry/u.bin"});
    }
    put(lib / "up" / "geometry" / "u.bin", bytesOfTriangle());
    picture(lib / "up" / "pictures" / "u.png", 50);
    // .glb files that keep their picture outside, shared
    for (const char* name : {"packed1", "packed2"}) {
        writeModel(lib / "packed", {std::string(name) + ".glb", "skin.png", ""});
    }
    picture(lib / "packed" / "skin.png", 60);
    // in the project's own folder, and one there that names a picture outside it
    const fs::path own = rig.root / "work" / "piece";
    for (const char* name : {"own1", "own2"}) {
        writeModel(own / "models", {std::string(name) + ".glb", "../pictures/own.png", ""});
    }
    picture(own / "pictures" / "own.png", 70);
    writeModel(own / "models", {"reaches.glb", "../../../library/pack/shared.png", ""});

    rig.open({{"first", "../../library/pack/first.gltf"}, {"second", "../../library/pack/second.gltf"},
              {"third", "../../library/other/third.gltf"}, {"spaced", "../../library/spaced/spaced.gltf"},
              {"deep1", "../../library/deep/deep1.gltf"}, {"deep2", "../../library/deep/deep2.gltf"},
              {"up1", "../../library/up/models/up1.gltf"}, {"up2", "../../library/up/models/up2.gltf"},
              {"packed1", "../../library/packed/packed1.glb"}, {"packed2", "../../library/packed/packed2.glb"},
              {"own1", "models/own1.glb"}, {"own2", "models/own2.glb"}, {"reaches", "models/reaches.glb"}});
}

} // namespace

TEST_CASE("Two models that share a picture both have it in a saved copy", "[saveas][references][adr3278]") {
    Rig rig("shared");
    const fs::path lib = rig.root / "library";
    for (const char* name : {"first", "second"}) {
        writeModel(lib, {std::string(name) + ".gltf", "shared.png", std::string(name) + ".bin"});
        put(lib / (std::string(name) + ".bin"), bytesOfTriangle());
    }
    picture(lib / "shared.png", 10);
    rig.open({{"first", "../../library/first.gltf"}, {"second", "../../library/second.gltf"}});
    const auto before = whatModelsHave(rig.engine.projectPath());
    REQUIRE(before.at("second").find("a picture of 2x2") != std::string::npos);
    REQUIRE(rig.saveAs().success);
    CHECK(whatModelsHave(rig.root / "work" / "copy" / "copy.json") == before);
}

TEST_CASE("A saved copy scatters and colors its ground as the original does", "[saveas][references][scatter]") {
    Rig rig("scatter");
    const fs::path lib = rig.root / "library";
    for (const char* name : {"first", "second"}) {
        writeModel(lib, {std::string(name) + ".gltf", "shared.png", std::string(name) + ".bin"});
        put(lib / (std::string(name) + ".bin"), bytesOfTriangle());
    }
    picture(lib / "shared.png", 10);
    json layers = json::array();
    for (const char* name : {"first", "second"}) {
        layers.push_back(json{{"name", name}, {"asset", std::string("../../library/") + name + ".gltf"},
                              {"densities", {{"meadow", 0.05}}}, {"hueRandom", 0.2}, {"emissiveRandom", 0.5}});
    }
    const json land{{"name", "land"}, {"kind", "terrain"}, {"world", {{"size", {64.0, 64.0}}}}, {"scatter", layers}};
    const fs::path own = rig.root / "work" / "piece";
    put(own / "piece.scene.json",
        json{{"format", "avgen-scene"}, {"version", 1}, {"nodes", json::array({land})}}.dump());
    put(own / "piece.json",
        json{{"format", "avgen-project"}, {"version", 1}, {"assets", {{"scene", {{"kind", "composition"}, {"path", "piece.scene.json"}}}}}}.dump());
    rig.ok("project.open", json{{"path", (own / "piece.json").string()}});

    // What decides each instance's place and color, and how many pictures were loaded for it.
    const auto made = [](app::Engine& engine) {
        std::map<std::string, std::string> out;
        for (const auto& object : engine.composition()->scene().procedurals) {
            out[object.name] = fmt::format("variation {} scatter {}", object.variation.seed, object.distribution.scatterHash);
        }
        out["pictures"] = std::to_string(engine.composition()->scene().textures.size());
        return out;
    };
    const auto loaded = [&](const fs::path& project) {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(project).has_value());
        return made(engine);
    };
    const auto before = loaded(own / "piece.json");
    REQUIRE(before.size() == 3);
    REQUIRE(rig.saveAs().success);
    const fs::path copy = rig.root / "work" / "copy" / "copy.json";
    CHECK(loaded(copy) == before);
    CHECK(made(rig.engine) == before); // the session that saved goes on as it was

    // And a copy of the copy.
    rig.ok("project.open", json{{"path", copy.string()}});
    rig.ok("project.save_as", json{{"path", (rig.root / "work" / "again" / "again.json").string()}});
    CHECK(loaded(rig.root / "work" / "again" / "again.json") == before);
}

TEST_CASE("Every model in a saved copy has every file it had", "[saveas][references][adr3278]") {
    Rig rig("every");
    openEveryKind(rig);
    const fs::path lib = rig.root / "library";
    const fs::path own = rig.root / "work" / "piece";
    const auto before = whatModelsHave(own / "piece.json");
    for (const auto& [name, has] : before) {
        INFO(name);
        REQUIRE(has.find("a picture of 2x2") != std::string::npos);
    }

    const auto saved = rig.saveAs();
    INFO(saved.toWire().dump());
    REQUIRE(saved.success);
    CHECK(saved.result.at("missing").empty());
    const auto after = whatModelsHave(rig.root / "work" / "copy" / "copy.json");
    CHECK(after == before);
    CHECK(whatModelsHave(own / "piece.json") == before);

    // The copy stands by itself.
    fs::remove_all(lib);
    fs::remove_all(own);
    CHECK(whatModelsHave(rig.root / "work" / "copy" / "copy.json") == before);
}

TEST_CASE("Save As is refused when a file that a model has cannot be copied", "[saveas][references][adr3278]") {
    Rig rig("unreadable");
    const fs::path lib = rig.root / "library";
    for (const char* name : {"first", "second"}) {
        writeModel(lib, {std::string(name) + ".glb", "skin.png", ""});
    }
    picture(lib / "skin.png", 60);
    rig.open({{"first", "../../library/first.glb"}, {"second", "../../library/second.glb"}});
    const auto files = tree(rig.root);
    const fs::path project = rig.engine.projectPath();
    const json scene = rig.engine.composition()->toJson();
    fs::permissions(lib / "skin.png", fs::perms::none);
    const auto saved = rig.saveAs();
    fs::permissions(lib / "skin.png", fs::perms::owner_read | fs::perms::owner_write);
    REQUIRE_FALSE(saved.success);
    INFO(saved.error->message);
    CHECK(saved.error->message.find("skin.png") != std::string::npos);
    CHECK(tree(rig.root) == files);
    CHECK(rig.engine.projectPath() == project);
    CHECK(rig.engine.composition()->toJson() == scene);
}

TEST_CASE("A picture that a model was already without does not stop a Save As, and is named", "[saveas][references][adr3278]") {
    Rig rig("without");
    const fs::path lib = rig.root / "library";
    writeModel(lib, {"whole.glb", "skin.png", ""});
    writeModel(lib, {"bare.glb", "lost.png", ""});
    picture(lib / "skin.png", 60);
    rig.open({{"whole", "../../library/whole.glb"}, {"bare", "../../library/bare.glb"}});
    const auto before = whatModelsHave(rig.engine.projectPath());
    const auto saved = rig.saveAs();
    INFO(saved.toWire().dump());
    REQUIRE(saved.success);
    REQUIRE(saved.result.contains("missing"));
    CHECK(saved.result.at("missing").dump().find("lost.png") != std::string::npos);
    CHECK(saved.result.at("missing").dump().find("skin.png") == std::string::npos);
    CHECK(whatModelsHave(rig.root / "work" / "copy" / "copy.json") == before);
}

TEST_CASE("Every model in an exported copy has every file it had", "[export][references][adr3278]") {
    Rig rig("export_every");
    openEveryKind(rig);
    const fs::path own = rig.root / "work" / "piece";
    const auto before = whatModelsHave(own / "piece.json");
    const fs::path copy = rig.root / "work" / "Shared.avgen";
    const auto made = exportCopy(rig.engine, copy);
    INFO((made ? std::string("ok") : made.error().message));
    REQUIRE(made.has_value());
    CHECK(whatModelsHave(copy / "Shared.json") == before);
    // It stands by itself, wherever it is.
    fs::remove_all(rig.root / "library");
    fs::remove_all(own);
    fs::rename(copy, rig.root / "elsewhere");
    CHECK(whatModelsHave(rig.root / "elsewhere" / "Shared.json") == before);
}

TEST_CASE("An export that would lose a file is refused and leaves nothing behind", "[export][references][adr3278]") {
    Rig rig("export_refused");
    const fs::path lib = rig.root / "library";
    writeModel(lib, {"first.glb", "skin.png", ""});
    picture(lib / "skin.png", 60);
    rig.open({{"first", "../../library/first.glb"}});
    std::string named;
    SECTION("a picture that cannot be read") {
        fs::permissions(lib / "skin.png", fs::perms::none);
        named = "skin.png";
    }
    SECTION("a model that is gone") {
        fs::remove(lib / "first.glb");
        named = "first.glb";
    }
    const fs::path copy = rig.root / "work" / "Shared.avgen";
    const auto made = exportCopy(rig.engine, copy);
    std::error_code ec;
    fs::permissions(lib / "skin.png", fs::perms::owner_read | fs::perms::owner_write, ec);
    REQUIRE_FALSE(made.has_value());
    INFO(made.error().message);
    CHECK(made.error().message.find(named) != std::string::npos);
    CHECK(made.error().message.find("copy") != std::string::npos);
    CHECK_FALSE(fs::exists(copy));
    CHECK(tree(rig.root / "work").size() == tree(rig.root / "work" / "piece").size() + 1); // no hidden folder either
}

TEST_CASE("An export takes what is open, unsaved edits included, and leaves the session as it was", "[export][adr3278]") {
    Rig rig("export_session");
    const fs::path lib = rig.root / "library";
    writeModel(lib, {"first.glb", "skin.png", ""});
    picture(lib / "skin.png", 60);
    rig.open({{"first", "../../library/first.glb"}});
    rig.ok("scene.create_node", json{{"name", "added"}, {"kind", "group"}});
    const fs::path project = rig.engine.projectPath();
    const fs::path scene = rig.engine.compositionPath();
    const json was = rig.engine.composition()->toJson();
    const bool unsaved = rig.engine.revisions().dirty();
    REQUIRE(unsaved);
    const scene::Composition* open = rig.engine.composition();
    const auto files = tree(rig.root / "work" / "piece");
    const fs::path copy = rig.root / "work" / "Shared.avgen";
    REQUIRE(exportCopy(rig.engine, copy).has_value());
    CHECK(rig.engine.projectPath() == project);
    CHECK(rig.engine.compositionPath() == scene);
    CHECK(rig.engine.composition() == open);
    CHECK(rig.engine.composition()->toJson() == was);
    CHECK(rig.engine.revisions().dirty() == unsaved);
    CHECK(tree(rig.root / "work" / "piece") == files);
    CHECK(whatModelsHave(copy / "Shared.json").contains("added"));
    // and again: over the first one only when that was said
    CHECK_FALSE(exportCopy(rig.engine, copy).has_value());
    REQUIRE(exportCopy(rig.engine, copy, {}, true).has_value());
    CHECK(whatModelsHave(copy / "Shared.json").size() == 2);
}

TEST_CASE("An export of a project that is one model brings the model and its files", "[export][references][adr3278]") {
    Rig rig("export_model");
    const fs::path lib = rig.root / "library";
    writeModel(lib, {"alone.gltf", "textures/skin.png", "alone.bin"});
    put(lib / "alone.bin", bytesOfTriangle());
    picture(lib / "textures" / "skin.png", 60);
    REQUIRE(rig.engine.loadScene(lib / "alone.gltf").has_value());
    const fs::path copy = rig.root / "work" / "Shared.avgen";
    const auto made = exportCopy(rig.engine, copy);
    INFO((made ? std::string("ok") : made.error().message));
    REQUIRE(made.has_value());
    CHECK(rig.engine.gltfScene()->path() == lib / "alone.gltf");
    fs::remove_all(lib);
    app::Engine other(app::EngineMode::Offline);
    REQUIRE(other.loadProject(copy / "Shared.json").has_value());
    REQUIRE(other.gltfScene() != nullptr);
    CHECK(other.gltfScene()->scene().textures.size() == 1);
    CHECK(other.projectWarnings().empty());
}

TEST_CASE("A model brought in from outside the project keeps its own pictures", "[references][adr3278]") {
    Rig rig("create");
    const fs::path lib = rig.root / "library";
    for (const auto& [name, shade] : {std::pair{"first", 10}, std::pair{"second", 20}}) {
        writeModel(lib / name, {std::string(name) + ".gltf", "skin.png", "data.bin"});
        put(lib / name / "data.bin", bytesOfTriangle());
        picture(lib / name / "skin.png", static_cast<unsigned char>(shade));
    }
    // one model file twice, over different pictures
    for (const auto& [name, shade] : {std::pair{"red", 30}, std::pair{"blue", 40}}) {
        writeModel(lib / name, {"ship.glb", "skin.png", ""});
        picture(lib / name / "skin.png", static_cast<unsigned char>(shade));
    }
    const std::map<std::string, fs::path> models{{"first", lib / "first" / "first.gltf"}, {"second", lib / "second" / "second.gltf"},
                                                 {"red", lib / "red" / "ship.glb"}, {"blue", lib / "blue" / "ship.glb"}};
    rig.open({});
    for (const char* name : {"first", "second", "red", "blue"}) {
        rig.ok("scene.create_node", json{{"name", name}, {"kind", "gltf"}, {"asset", models.at(name).string()}});
    }
    rig.ok("project.save", json::object());
    const fs::path own = rig.root / "work" / "piece";
    const auto count = tree(own).size();
    // the same model again uses the copy that is there
    rig.ok("scene.create_node", json{{"name", "again"}, {"kind", "gltf"}, {"asset", models.at("blue").string()}});
    CHECK(tree(own).size() == count);
    rig.ok("project.save", json::object());
    fs::remove_all(lib);
    const auto has = whatModelsHave(rig.engine.projectPath());
    CHECK(has.at("first") == "1 meshes, a picture of 2x2 10 10 10");
    CHECK(has.at("second") == "1 meshes, a picture of 2x2 20 20 20");
    CHECK(has.at("red") == "1 meshes, a picture of 2x2 30 30 30");
    CHECK(has.at("blue") == "1 meshes, a picture of 2x2 40 40 40");
    CHECK(has.at("again") == has.at("blue"));
}
