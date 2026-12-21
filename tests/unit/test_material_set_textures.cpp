// material.set_textures: a model's material re-pointed at texture images in the project.
//
// The scene key (`materialTextures` on a gltf node) is read at the composition level: the maps reach the entities that
// carry the material, replace the slot's factor, pack separate channel maps, flip a DirectX normal and tile the UVs.
// The tool is held to the same contract as every scene edit: one answer of a few lines, the edit saves and reloads, one
// undo takes it back, a Save As copies the images into the project, a refusal teaches (didYouMean), a dry run changes
// nothing. Fixtures are generated: a two-material GLB and tiny PNGs.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "assets/image.hpp"
#include "core/time.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// Two materials: "Rock" (a textured plane, so the file carries UVs) and "Plain" (a box with no texture).
fs::path rockGlb(const std::string& name) {
    std::array<testsupport::GlbMesh, 2> meshes;
    meshes[0].node = "slab";
    meshes[0].material = "Rock";
    meshes[0].color = {0.5f, 0.5f, 0.5f};
    meshes[0].roughness = 0.4f;
    testsupport::appendPlane(meshes[0], {-1.0f, -1.0f}, {1.0f, 1.0f}, 0.0f);
    meshes[0].baseColorTexture.width = 2;
    meshes[0].baseColorTexture.height = 2;
    meshes[0].baseColorTexture.rgba = std::vector<std::uint8_t>(16, 200);
    meshes[1].node = "block";
    meshes[1].material = "Plain";
    meshes[1].color = {0.9f, 0.1f, 0.1f};
    testsupport::appendBox(meshes[1], {2.0f, 0.0f, 0.0f}, {3.0f, 1.0f, 1.0f});
    return testsupport::writeMeshesGlb(name, meshes);
}

// A w x h PNG, every pixel (r, g, b); `leftR` > 255 means "no split", otherwise the left half is `leftR` in red.
void writeFlat(const fs::path& file, std::uint32_t w, std::uint32_t h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    fs::create_directories(file.parent_path());
    std::vector<std::uint8_t> rgba;
    for (std::uint32_t i = 0; i < w * h; ++i) {
        rgba.insert(rgba.end(), {r, g, b, 255});
    }
    REQUIRE(assets::writePng(file, w, h, rgba).has_value());
}

const scene::Entity* entityOf(const scene::Scene& s, const std::string& material) {
    for (const scene::Entity& e : s.entities) {
        if (e.materialName == material) {
            return &e;
        }
    }
    return nullptr;
}

struct CompRig {
    fs::path dir = testsupport::processTempDir() / "mst_comp";
    assets::AssetRegistry registry{dir};
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> comp;
    fs::path glb;

    explicit CompRig(const json& materialTextures) {
        fs::create_directories(dir);
        glb = rockGlb("mst_comp_rock");
        fs::copy_file(glb, dir / "rock.glb", fs::copy_options::overwrite_existing);
        json node{{"name", "rock"}, {"kind", "gltf"}, {"asset", "rock.glb"}};
        if (!materialTextures.is_null()) {
            node["materialTextures"] = materialTextures;
        }
        const json doc{{"format", "avgen-scene"}, {"version", 1}, {"name", "t"}, {"nodes", {node}}};
        auto loaded = scene::Composition::fromJson(doc, registry);
        if (!loaded) {
            FAIL(loaded.error().message);
        }
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        for (int i = 0; i < 3; ++i) {
            params.resetFinals();
            FrameTime t{};
            t.renderTime = i / 30.0;
            comp->update(t);
        }
    }
    const scene::Scene& scene() const { return comp->scene(); }
};

json asset(const std::string& file) { return json{{"asset", file}}; }

} // namespace

TEST_CASE("a node's materialTextures replace the named material's maps and factors, and only that material's",
          "[composition][gltf][material-textures]") {
    const fs::path dir = testsupport::processTempDir() / "mst_comp";
    writeFlat(dir / "art/base.png", 4, 4, 10, 200, 30);
    writeFlat(dir / "art/orm.png", 4, 4, 255, 128, 64);
    writeFlat(dir / "art/n.png", 4, 4, 128, 128, 255);
    writeFlat(dir / "art/e.png", 4, 4, 255, 0, 0);
    CompRig rig(json{{"Rock", {{"baseColor", asset("art/base.png")},
                               {"orm", asset("art/orm.png")},
                               {"normal", asset("art/n.png")},
                               {"emissive", asset("art/e.png")}}}});
    const scene::Entity* rock = entityOf(rig.scene(), "Rock");
    const scene::Entity* plain = entityOf(rig.scene(), "Plain");
    REQUIRE(rock != nullptr);
    REQUIRE(plain != nullptr);
    const scene::Material& m = rock->material;
    REQUIRE(m.baseColorTexture.valid());
    REQUIRE(m.metallicRoughnessTexture.valid());
    REQUIRE(m.normalTexture.valid());
    REQUIRE(m.emissiveTexture.valid());
    CHECK(m.occlusionTexture.texture == m.metallicRoughnessTexture.texture); // one packed map, read for R as well
    const scene::TextureData& base = rig.scene().textures[m.baseColorTexture.texture];
    CHECK(base.format == scene::TextureFormat::Rgba8Srgb);
    CHECK(base.data[0] == 10);
    CHECK(base.data[1] == 200);
    CHECK(rig.scene().textures[m.metallicRoughnessTexture.texture].format == scene::TextureFormat::Rgba8Unorm);
    CHECK(m.baseColor == glm::vec3(1.0f)); // the image is the colour, not a tint under the old factor
    CHECK(m.roughness == 1.0f);
    CHECK(m.metallic == 1.0f);
    CHECK(m.emissiveColor == glm::vec3(1.0f));
    CHECK(m.emissiveIntensity == 1.0f);
    // The other material keeps what the asset gave it.
    CHECK_FALSE(plain->material.normalTexture.valid());
    CHECK_FALSE(plain->material.metallicRoughnessTexture.valid());
    CHECK(plain->material.baseColor.x == 0.9f);
    // It saves as written and reads back as the same maps.
    const json written = rig.comp->toJson();
    REQUIRE(written["nodes"][0].contains("materialTextures"));
    CHECK(written["nodes"][0]["materialTextures"]["Rock"]["orm"]["asset"] == "art/orm.png");
    CHECK(rig.comp->materialTexturesJson().contains("rock"));
}

TEST_CASE("separate occlusion, roughness and metallic maps are packed R, G, B; a DirectX normal is flipped; uvScale tiles",
          "[composition][gltf][material-textures]") {
    const fs::path dir = testsupport::processTempDir() / "mst_comp";
    writeFlat(dir / "art/o.png", 4, 4, 250, 250, 250);
    writeFlat(dir / "art/r.png", 4, 4, 100, 100, 100);
    writeFlat(dir / "art/m.png", 4, 4, 30, 30, 30);
    writeFlat(dir / "art/dx.png", 4, 4, 128, 40, 255);
    CompRig rig(json{{"Rock", {{"occlusion", asset("art/o.png")},
                               {"roughness", asset("art/r.png")},
                               {"metallic", asset("art/m.png")},
                               {"normal", asset("art/dx.png")},
                               {"normalConvention", "directx"},
                               {"uvScale", {3.0, 2.0}}}}});
    const scene::Entity* rock = entityOf(rig.scene(), "Rock");
    REQUIRE(rock != nullptr);
    const scene::TextureData& orm = rig.scene().textures[rock->material.metallicRoughnessTexture.texture];
    CHECK(orm.data[0] == 250);
    CHECK(orm.data[1] == 100);
    CHECK(orm.data[2] == 30);
    const scene::TextureData& normal = rig.scene().textures[rock->material.normalTexture.texture];
    CHECK(normal.data[0] == 128);
    CHECK(normal.data[1] == 255 - 40); // green flipped to OpenGL
    // The tiled mesh is a copy with scaled UVs; the model's own mesh is not touched.
    REQUIRE(rock->mesh < rig.scene().meshes.size());
    const scene::MeshData& tiled = rig.scene().meshes[rock->mesh];
    const scene::Entity* plain = entityOf(rig.scene(), "Plain");
    REQUIRE(plain != nullptr);
    float maxU = 0.0f, maxV = 0.0f;
    for (const scene::Vertex& v : tiled.vertices) {
        maxU = std::max(maxU, v.uv.x);
        maxV = std::max(maxV, v.uv.y);
    }
    CHECK(maxU == 3.0f);
    CHECK(maxV == 2.0f);
}

TEST_CASE("a materialTextures key the loader cannot use is refused, or said", "[composition][gltf][material-textures]") {
    const fs::path dir = testsupport::processTempDir() / "mst_comp";
    fs::create_directories(dir);
    const fs::path glb = rockGlb("mst_refuse_rock");
    fs::copy_file(glb, dir / "rock.glb", fs::copy_options::overwrite_existing);
    assets::AssetRegistry registry{dir};
    const auto load = [&](const json& block) {
        json node{{"name", "rock"}, {"kind", "gltf"}, {"asset", "rock.glb"}, {"materialTextures", block}};
        return scene::Composition::fromJson(json{{"format", "avgen-scene"}, {"version", 1}, {"name", "t"}, {"nodes", {node}}},
                                            registry);
    };
    const auto unknown = load(json{{"Rock", {{"baseColour", asset("x.png")}}}});
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().message.find("baseColour") != std::string::npos);
    const auto conflict = load(json{{"Rock", {{"orm", asset("x.png")}, {"roughness", asset("y.png")}}}});
    REQUIRE_FALSE(conflict.has_value());
    CHECK(conflict.error().message.find("orm") != std::string::npos);
    const auto badScale = load(json{{"Rock", {{"uvScale", 0}}}});
    REQUIRE_FALSE(badScale.has_value());
    // A material the model does not have loads, and is reported with what it has.
    auto ghost = load(json{{"Rok", {{"baseColor", asset("x.png")}}}});
    REQUIRE(ghost.has_value());
    const auto problems = (*ghost)->waterMaterialProblems();
    REQUIRE(problems.size() == 1);
    CHECK(problems[0].find("Rock") != std::string::npos);
    CHECK(problems[0].find("Plain") != std::string::npos);
}

// ---- the tool ----------------------------------------------------------------------------------------------------

namespace {

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message << " / " << r.error->recovery);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

struct ToolRig {
    fs::path root;
    fs::path work;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path folder;
    fs::path project;

    explicit ToolRig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_mst_" + name + "_" + std::to_string(getpid()))) {
        fs::remove_all(root);
        work = root / "work";
        fs::create_directories(work);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.writeRoots = {work};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        const auto r = s->call("project.create", json{{"path", "slab"}, {"scene", "empty"}});
        INFO(code(r));
        REQUIRE(r.success);
        folder = fs::path(r.result.at("folder").get<std::string>());
        project = fs::path(r.result.at("file").get<std::string>());
        fs::create_directories(folder / "assets/models");
        const fs::path glb = rockGlb("mst_tool_rock");
        fs::copy_file(glb, folder / "assets/models/rock.glb", fs::copy_options::overwrite_existing);
        const auto node = s->call("scene.create_node", json{{"name", "rock"}, {"asset", "asset://project/models/rock.glb"}});
        INFO(code(node));
        REQUIRE(node.success);
        writeFlat(folder / "art/materials/rock/rock_baseColor.png", 8, 4, 20, 180, 40);
        writeFlat(folder / "art/materials/rock/rock_orm.png", 8, 4, 255, 120, 10);
        writeFlat(folder / "art/materials/rock/rock_normal.png", 8, 4, 128, 128, 255);
    }
    ~ToolRig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult set(json args) { return s->call("material.set_textures", std::move(args)); }
    const scene::CompositionNode* node() { return engine.composition()->findNode("rock"); }
    void frames() {
        for (int i = 0; i < 3; ++i) {
            engine.settle();
        }
    }
};

json goodArgs() {
    return json{{"node", "rock"},
                {"material", "Rock"},
                {"maps", {{"baseColor", "art/materials/rock/rock_baseColor.png"},
                          {"orm", "art/materials/rock/rock_orm.png"},
                          {"normal", "art/materials/rock/rock_normal.png"}}}};
}

} // namespace

TEST_CASE("material.set_textures sets the maps, answers in a few lines, and the scene draws with them",
          "[api][material-textures]") {
    ToolRig rig("set");
    const auto r = rig.set(goodArgs());
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("changed").get<bool>());
    CHECK_FALSE(r.result.at("dryRun").get<bool>());
    CHECK(r.result.at("set").at("baseColor").get<std::string>() == "art/materials/rock/rock_baseColor.png 8x4");
    CHECK(r.result.at("textures") == json::array({"baseColor", "normal", "orm"}));
    CHECK(r.result.dump().size() < 700); // a few lines, never an echo of the scene
    REQUIRE(rig.node() != nullptr);
    REQUIRE(rig.node()->materialTextures.size() == 1);
    rig.frames();
    const scene::Entity* rock = entityOf(rig.engine.scene(), "Rock");
    REQUIRE(rock != nullptr);
    CHECK(rock->material.baseColorTexture.valid());
    CHECK(rig.engine.scene().textures[rock->material.baseColorTexture.texture].data[1] == 180);
    // The read: the node lists its materials with the maps they take.
    const auto got = rig.s->call("scene.get_node", json{{"name", "rock"}});
    REQUIRE(got.success);
    bool seen = false;
    for (const json& m : got.result.at("materials")) {
        if (m.at("name") == "Rock") {
            seen = true;
            CHECK(m.at("textures").at("orm") == "art/materials/rock/rock_orm.png");
        } else {
            CHECK_FALSE(m.contains("textures"));
        }
    }
    CHECK(seen);
    const auto list = rig.s->call("material.list", json::object());
    REQUIRE(list.success);
    REQUIRE(list.result.contains("textureOverrides"));
    CHECK(list.result.at("textureOverrides").at(0).at("material") == "Rock");
}

TEST_CASE("the override is saved with the project and read back when it is opened", "[api][material-textures]") {
    ToolRig rig("save");
    REQUIRE(rig.set(goodArgs()).success);
    REQUIRE(rig.s->call("project.save", json::object()).success);
    const auto reopened = rig.s->call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}});
    INFO(code(reopened));
    REQUIRE(reopened.success);
    REQUIRE(rig.node() != nullptr);
    REQUIRE(rig.node()->materialTextures.size() == 1);
    CHECK(rig.node()->materialTextures[0].orm == "art/materials/rock/rock_orm.png");
    rig.frames();
    const scene::Entity* rock = entityOf(rig.engine.scene(), "Rock");
    REQUIRE(rock != nullptr);
    CHECK(rock->material.metallicRoughnessTexture.valid());
}

TEST_CASE("one undo takes the override back, and redo puts it back", "[api][material-textures]") {
    ToolRig rig("undo");
    ui::EditHistory history;
    app::EditCapture capture;
    capture.begin(rig.engine);
    REQUIRE(rig.set(goodArgs()).success);
    history.push(capture.finish(rig.engine, "Set textures"));
    REQUIRE(history.undoSize() == 1);
    REQUIRE(rig.node()->materialTextures.size() == 1);
    const ui::EditApply undone = history.undo(rig.engine);
    INFO((undone.problems.empty() ? std::string() : undone.problems.front()));
    CHECK(undone.ok());
    CHECK(rig.node()->materialTextures.empty());
    rig.frames();
    CHECK_FALSE(entityOf(rig.engine.scene(), "Rock")->material.normalTexture.valid());
    const ui::EditApply redone = history.redo(rig.engine);
    CHECK(redone.ok());
    CHECK(rig.node()->materialTextures.size() == 1);
}

TEST_CASE("Save As copies the override's images into the new project and points the scene at the copies",
          "[api][material-textures][self-contained]") {
    ToolRig rig("saveas");
    REQUIRE(rig.set(goodArgs()).success);
    const fs::path fork = rig.work / "Fork";
    const auto r = rig.s->call("project.save_as", json{{"path", fork.string()}});
    INFO(code(r));
    REQUIRE(r.success);
    std::ifstream in(fork / "Fork.scene.json");
    const json scene = json::parse(in);
    const json& block = scene.at("nodes").at(0).at("materialTextures").at("Rock");
    for (const char* slot : {"baseColor", "orm", "normal"}) {
        const std::string written = block.at(slot).at("asset").get<std::string>();
        INFO(slot << " -> " << written);
        CHECK(written.rfind("assets/textures/", 0) == 0);
        CHECK(fs::exists(fork / written));
    }
    CHECK(fs::exists(rig.folder / "art/materials/rock/rock_orm.png")); // copied, not moved
}

TEST_CASE("material.set_textures refuses what it cannot apply, and says what was meant", "[api][material-textures]") {
    ToolRig rig("refuse");
    SECTION("a material the model does not have") {
        json args = goodArgs();
        args["material"] = "Rok";
        const auto r = rig.set(args);
        REQUIRE_FALSE(r.success);
        CHECK(code(r) == "INVALID_ARGUMENTS");
        CHECK(r.error->details.at("didYouMean") == json::array({"Rock"}));
        CHECK(r.error->message.find("Plain") != std::string::npos);
    }
    SECTION("a slot that does not exist") {
        json args = goodArgs();
        args["maps"] = json{{"basecolour", "art/materials/rock/rock_baseColor.png"}};
        const auto r = rig.set(args);
        REQUIRE_FALSE(r.success);
        CHECK(code(r) == "INVALID_ARGUMENTS");
        CHECK(r.error->details.at("didYouMean") == json::array({"baseColor"}));
    }
    SECTION("a node that is not there") {
        json args = goodArgs();
        args["node"] = "rok";
        const auto r = rig.set(args);
        REQUIRE_FALSE(r.success);
        CHECK(code(r) == "NOT_FOUND");
        CHECK(r.error->details.at("didYouMean") == json::array({"rock"}));
    }
    SECTION("an image outside the project") {
        writeFlat(rig.work / "elsewhere.png", 4, 4, 1, 2, 3);
        json args = goodArgs();
        args["maps"] = json{{"baseColor", (rig.work / "elsewhere.png").string()}};
        const auto r = rig.set(args);
        REQUIRE_FALSE(r.success);
        CHECK(code(r) == "PERMISSION_DENIED");
    }
    SECTION("a file that is not an image") {
        std::ofstream(rig.folder / "art/not.png") << "this is not a png";
        json args = goodArgs();
        args["maps"] = json{{"baseColor", "art/not.png"}};
        const auto r = rig.set(args);
        REQUIRE_FALSE(r.success);
        CHECK(code(r) == "INVALID_ARGUMENTS");
    }
    SECTION("an image kind that is not 8-bit LDR") {
        std::ofstream(rig.folder / "art/map.exr") << "x";
        json args = goodArgs();
        args["maps"] = json{{"baseColor", "art/map.exr"}};
        CHECK(code(rig.set(args)) == "INVALID_ARGUMENTS");
    }
    CHECK(rig.node()->materialTextures.empty()); // every refusal changed nothing
}

TEST_CASE("a dry run reports and changes nothing; clear puts the model's own material back", "[api][material-textures]") {
    ToolRig rig("dry");
    const json before = rig.engine.composition()->toJson();
    json dry = goodArgs();
    dry["dryRun"] = true;
    const auto d = rig.set(dry);
    INFO(code(d));
    REQUIRE(d.success);
    CHECK(d.result.at("dryRun").get<bool>());
    CHECK_FALSE(d.result.at("changed").get<bool>());
    CHECK(rig.engine.composition()->toJson() == before);
    CHECK(rig.node()->materialTextures.empty());

    REQUIRE(rig.set(goodArgs()).success);
    CHECK(rig.set(json{{"node", "rock"}, {"material", "Rock"}, {"maps", {{"orm", nullptr}}}}).success);
    REQUIRE(rig.node()->materialTextures.size() == 1);
    CHECK(rig.node()->materialTextures[0].orm.empty());
    CHECK_FALSE(rig.node()->materialTextures[0].baseColor.empty()); // slots not named are kept
    const auto cleared = rig.set(json{{"node", "rock"}, {"material", "Rock"}, {"clear", true}});
    REQUIRE(cleared.success);
    CHECK(rig.node()->materialTextures.empty());
    CHECK(rig.engine.composition()->toJson() == before);
}

// ---- E3: tileable maps on terrain ---------------------------------------------------------------------------------

namespace {

json terrainNode(const json& materialTextures) {
    json node{{"name", "ground"}, {"kind", "terrain"}, {"world", {{"name", "small"}, {"size", {40, 40}}}},
              {"terrain", {{"chunkSize", 20.0}, {"resolution", 4}, {"lodLevels", 1}}}};
    if (!materialTextures.is_null()) {
        node["materialTextures"] = materialTextures;
    }
    return node;
}

Result<std::unique_ptr<scene::Composition>> loadTerrain(const json& materialTextures) {
    static assets::AssetRegistry registry{testsupport::processTempDir() / "mst_terrain"};
    const json doc{{"format", "avgen-scene"}, {"version", 1}, {"name", "t"}, {"nodes", {terrainNode(materialTextures)}}};
    return scene::Composition::fromJson(doc, registry);
}

const scene::MaterialProgram* groundProgram(const scene::Scene& s) {
    for (const scene::MaterialProgram& p : s.materialPrograms) {
        if (p.name.size() >= 7 && p.name.compare(p.name.size() - 7, 7, "_ground") == 0) {
            return &p;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("a terrain's ground and rock maps become its textured ground material, triplanar, by slope",
          "[composition][terrain][material-textures]") {
    auto comp = loadTerrain(json{{"ground", {{"baseColor", asset("art/g.png")}, {"normal", asset("art/gn.png")},
                                              {"orm", asset("art/go.png")}, {"tileMetres", 2.0}}},
                                 {"rock", {{"baseColor", asset("art/r.png")}, {"slope", {0.3, 0.6}}}}});
    REQUIRE(comp.has_value());
    params::ParameterSet params;
    params::Modulator modulator;
    (*comp)->attach(params, modulator);
    FrameTime t{};
    (*comp)->update(t);
    const scene::MaterialProgram* program = groundProgram((*comp)->scene());
    REQUIRE(program != nullptr); // the biome-less terrain had no ground program at all before
    CHECK(program->validate().has_value());
    REQUIRE(program->textures.size() == 4);
    CHECK(program->textures[0].path == "art/g.png");
    CHECK(program->textures[0].srgb);
    CHECK_FALSE(program->textures[0].resolvedPath.empty()); // kept in the composition's own program, so a frame's copy keeps it
    CHECK(program->textures[1].path == "art/r.png"); // the rock colour, sampled with the ground colour
    CHECK_FALSE(program->textures[2].srgb);           // the ground normal: linear
    CHECK(program->roughnessRegister == 7);
    CHECK(program->occlusionRegister == 0);
    CHECK(program->normalRegister == 1);
    int texOps = 0;
    for (const scene::MaterialOp& op : program->ops) {
        if (op.kind == scene::MaterialOpKind::TextureTriplanar || op.kind == scene::MaterialOpKind::TextureTriplanarNormal) {
            ++texOps;
            if (op.texture == program->textures[0].name) {
                CHECK(op.value == 0.5f); // 2 m tiles
            }
        }
    }
    CHECK(texOps == 4);
    bool chunkUsesIt = false;
    for (const scene::Entity& e : (*comp)->scene().entities) {
        chunkUsesIt = chunkUsesIt || e.material.program == program->name;
    }
    CHECK(chunkUsesIt);
    // and it is written back as authored
    const json written = (*comp)->toJson().at("nodes").at(0).at("materialTextures");
    CHECK(written.at("rock").at("slope").at(0).get<float>() == Catch::Approx(0.3f));
    CHECK(written.at("rock").at("slope").at(1).get<float>() == Catch::Approx(0.6f));
    CHECK(written.at("ground").at("tileMetres") == 2.0);
}

TEST_CASE("a terrain's materialTextures the loader cannot use are refused", "[composition][terrain][material-textures]") {
    CHECK_FALSE(loadTerrain(json{{"gravel", {{"baseColor", asset("a.png")}}}}).has_value());
    CHECK_FALSE(loadTerrain(json{{"ground", {{"emissive", asset("a.png")}}}}).has_value());
    CHECK_FALSE(loadTerrain(json{{"ground", {{"uvScale", 2}}}}).has_value());
    CHECK_FALSE(loadTerrain(json{{"ground", {{"baseColor", asset("a.png")}, {"slope", {0.3, 0.6}}}}}).has_value()); // rock only
    const auto five = loadTerrain(json{{"ground", {{"baseColor", asset("a.png")}, {"normal", asset("b.png")}, {"orm", asset("c.png")}}},
                                       {"rock", {{"baseColor", asset("d.png")}, {"normal", asset("e.png")}}}});
    REQUIRE_FALSE(five.has_value());
    CHECK(five.error().message.find("5 maps") != std::string::npos);
    // a model node takes no terrain keys
    CHECK_FALSE(scene::Composition::fromJson(
                    json{{"format", "avgen-scene"}, {"version", 1}, {"name", "t"},
                         {"nodes", {json{{"name", "rock"}, {"kind", "gltf"}, {"asset", "rock.glb"},
                                         {"materialTextures", {{"Rock", {{"tileMetres", 2}}}}}}}}},
                    *std::make_unique<assets::AssetRegistry>(testsupport::processTempDir() / "mst_comp"))
                    .has_value());
}

namespace {

void addTerrain(ToolRig& rig) {
    const auto r = rig.s->call("document.patch", json{{"document", "scene"}, {"patch", json::array({json{{"op", "add"}, {"path", "/nodes/-"}, {"value", terrainNode(json())}}})}});
    INFO(code(r));
    REQUIRE(r.success);
    rig.frames();
    writeFlat(rig.folder / "art/materials/wet/wet_baseColor.png", 8, 8, 60, 60, 70);
    writeFlat(rig.folder / "art/materials/wet/wet_orm.png", 8, 8, 255, 100, 0);
    writeFlat(rig.folder / "art/materials/wet/wet_normal.png", 8, 8, 128, 128, 255);
    writeFlat(rig.folder / "art/materials/cliff/cliff_baseColor.png", 8, 8, 120, 110, 100);
    writeFlat(rig.folder / "art/materials/cliff/cliff_normal.png", 8, 8, 128, 128, 255);
}

const scene::CompositionNode* terrainOf(ToolRig& rig) { return rig.engine.composition()->findNode("ground"); }

json terrainArgs() {
    return json{{"node", "ground"}, {"material", "ground"},
                {"maps", {{"baseColor", "art/materials/wet/wet_baseColor.png"}, {"orm", "art/materials/wet/wet_orm.png"},
                          {"normal", "art/materials/wet/wet_normal.png"}}},
                {"tileMetres", 3}};
}

} // namespace

TEST_CASE("material.set_textures sets a terrain's ground and rock, saves, undoes in one step and Save As copies",
          "[api][terrain][material-textures][self-contained]") {
    ToolRig rig("terrain");
    addTerrain(rig);
    ui::EditHistory history;
    app::EditCapture capture;
    capture.begin(rig.engine);
    const auto r = rig.set(terrainArgs());
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("tileMetres") == 3);
    CHECK(r.result.at("textures") == json::array({"baseColor", "normal", "orm"}));
    const auto rock = rig.set(json{{"node", "ground"}, {"material", "rock"},
                                   {"maps", {{"baseColor", "art/materials/cliff/cliff_baseColor.png"}}},
                                   {"slope", {0.3, 0.6}}});
    INFO(code(rock));
    REQUIRE(rock.success);
    history.push(capture.finish(rig.engine, "Set terrain materials"));
    REQUIRE(history.undoSize() == 1);
    REQUIRE(terrainOf(rig)->materialTextures.size() == 2);
    rig.frames();
    const scene::MaterialProgram* program = groundProgram(rig.engine.scene());
    REQUIRE(program != nullptr);
    CHECK(program->textures.size() == 4);
    const auto got = rig.s->call("scene.get_node", json{{"name", "ground"}});
    REQUIRE(got.success);
    CHECK(got.result.at("materials").size() == 2);
    // Save As: both sets' images are copied and the scene points at the copies.
    const fs::path fork = rig.work / "Fork";
    REQUIRE(rig.s->call("project.save_as", json{{"path", fork.string()}}).success);
    std::ifstream in(fork / "Fork.scene.json");
    const json scene = json::parse(in);
    const json& block = scene.at("nodes").at(scene.at("nodes").size() - 1).at("materialTextures");
    for (const char* set : {"ground", "rock"}) {
        for (const auto& [slot, v] : block.at(set).items()) {
            if (v.is_object() && v.contains("asset")) {
                const std::string written = v.at("asset").get<std::string>();
                INFO(set << "." << slot << " -> " << written);
                CHECK(written.rfind("assets/textures/", 0) == 0);
                CHECK(fs::exists(fork / written));
            }
        }
    }
    // One undo takes both back.
    const ui::EditApply undone = history.undo(rig.engine);
    CHECK(undone.ok());
    CHECK(terrainOf(rig)->materialTextures.empty());
}

TEST_CASE("material.set_textures on a terrain refuses what the ground cannot take, and says what was meant",
          "[api][terrain][material-textures]") {
    ToolRig rig("terrain_refuse");
    addTerrain(rig);
    REQUIRE(rig.set(terrainArgs()).success);
    auto args = terrainArgs();
    args["material"] = "grond";
    auto r = rig.set(args);
    CHECK(code(r) == "INVALID_ARGUMENTS");
    CHECK(r.error->message.find("ground") != std::string::npos);
    r = rig.set(json{{"node", "ground"}, {"material", "ground"}, {"uvScale", 2}});
    CHECK(code(r) == "INVALID_ARGUMENTS");
    r = rig.set(json{{"node", "ground"}, {"material", "ground"}, {"maps", {{"emissive", "art/materials/wet/wet_baseColor.png"}}}});
    CHECK(code(r) == "INVALID_ARGUMENTS");
    r = rig.set(json{{"node", "ground"}, {"material", "ground"}, {"slope", {0.3, 0.6}}});
    CHECK(code(r) == "INVALID_ARGUMENTS"); // slope is rock's
    r = rig.set(json{{"node", "ground"}, {"material", "ground"}, {"tileMetres", 0}});
    CHECK(code(r) == "OUT_OF_RANGE");
    // ground is already 3 maps: rock may add one, not two
    r = rig.set(json{{"node", "ground"}, {"material", "rock"},
                     {"maps", {{"baseColor", "art/materials/cliff/cliff_baseColor.png"}, {"normal", "art/materials/cliff/cliff_normal.png"}}}});
    CHECK(code(r) == "OUT_OF_RANGE");
    CHECK(r.error->message.find("5 maps") != std::string::npos);
    // a model's material takes no terrain keys
    r = rig.set(json{{"node", "rock"}, {"material", "Rock"}, {"tileMetres", 2}});
    CHECK(code(r) == "INVALID_ARGUMENTS");
    // dry run changes nothing
    const auto dry = rig.set(json{{"node", "ground"}, {"material", "rock"}, {"maps", {{"baseColor", "art/materials/cliff/cliff_baseColor.png"}}}, {"dryRun", true}});
    REQUIRE(dry.success);
    CHECK(terrainOf(rig)->materialTextures.size() == 1);
}

// ---- ADR-3147: height maps ----------------------------------------------------------------------------------------
//
// A model's material takes a height map (`height`) and its depth in metres (`heightDepth`, default 0.02). The loader
// puts both on the material, linear; the tool sets them like any other slot; a terrain refuses them in plain words; the
// renderer's lane packs them only where the march can be right (an opaque, lit material at a tier that marches).

TEST_CASE("a model's height map reaches its material, linear, with its depth in metres", "[composition][gltf][material-textures][height-maps]") {
    const fs::path dir = testsupport::processTempDir() / "mst_comp";
    writeFlat(dir / "art/h.png", 4, 4, 90, 90, 90);
    SECTION("with a depth") {
        CompRig rig(json{{"Rock", {{"height", asset("art/h.png")}, {"heightDepth", 0.035}}}});
        const scene::Entity* rock = entityOf(rig.scene(), "Rock");
        REQUIRE(rock != nullptr);
        REQUIRE(rock->material.heightTexture.valid());
        CHECK(rock->material.heightDepth == Catch::Approx(0.035f));
        const scene::TextureData& h = rig.scene().textures[rock->material.heightTexture.texture];
        CHECK(h.format == scene::TextureFormat::Rgba8Unorm); // data, not colour
        CHECK(h.data[0] == 90);
        CHECK_FALSE(entityOf(rig.scene(), "Plain")->material.heightTexture.valid());
        // written back as given
        const json written = rig.comp->toJson().at("nodes").at(0).at("materialTextures").at("Rock");
        CHECK(written.at("height").at("asset") == "art/h.png");
        CHECK(written.at("heightDepth").get<double>() == Catch::Approx(0.035));
    }
    SECTION("without one: 2 cm, and no depth written back") {
        CompRig rig(json{{"Rock", {{"height", asset("art/h.png")}}}});
        const scene::Entity* rock = entityOf(rig.scene(), "Rock");
        REQUIRE(rock != nullptr);
        CHECK(rock->material.heightDepth == Catch::Approx(scene::kDefaultHeightDepth));
        CHECK(scene::kDefaultHeightDepth == Catch::Approx(0.02f));
        CHECK_FALSE(rig.comp->toJson().at("nodes").at(0).at("materialTextures").at("Rock").contains("heightDepth"));
    }
}

TEST_CASE("a height key the loader cannot use is refused in plain words", "[composition][gltf][material-textures][height-maps]") {
    const fs::path dir = testsupport::processTempDir() / "mst_comp";
    fs::create_directories(dir);
    const fs::path glb = rockGlb("mst_height_refuse_rock");
    fs::copy_file(glb, dir / "rock.glb", fs::copy_options::overwrite_existing);
    assets::AssetRegistry registry{dir};
    const auto load = [&](const json& block) {
        json node{{"name", "rock"}, {"kind", "gltf"}, {"asset", "rock.glb"}, {"materialTextures", block}};
        return scene::Composition::fromJson(json{{"format", "avgen-scene"}, {"version", 1}, {"name", "t"}, {"nodes", {node}}},
                                            registry);
    };
    const auto deep = load(json{{"Rock", {{"height", asset("h.png")}, {"heightDepth", 0.6}}}});
    REQUIRE_FALSE(deep.has_value());
    CHECK(deep.error().message.find("heightDepth") != std::string::npos);
    CHECK_FALSE(load(json{{"Rock", {{"heightDepth", -0.01}}}}).has_value());
    CHECK_FALSE(load(json{{"Rock", {{"heightDepth", "2cm"}}}}).has_value());
    CHECK_FALSE(load(json{{"Rock", {{"height", "h.png"}}}}).has_value()); // a file is {"asset": ...}
    // a terrain's ground does not read one yet, and says so
    const auto terrain = loadTerrain(json{{"ground", {{"baseColor", asset("a.png")}, {"height", asset("h.png")}}}});
    REQUIRE_FALSE(terrain.has_value());
    CHECK(terrain.error().message.find("height map") != std::string::npos);
}

TEST_CASE("material.set_textures sets a height map and its depth, and a terrain refuses one", "[api][material-textures][height-maps]") {
    ToolRig rig("height");
    writeFlat(rig.folder / "art/materials/rock/rock_height.png", 8, 4, 128, 128, 128);
    json args = goodArgs();
    args["maps"]["height"] = "art/materials/rock/rock_height.png";
    args["heightDepth"] = 0.03;
    const auto r = rig.set(args);
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("set").at("height").get<std::string>() == "art/materials/rock/rock_height.png 8x4");
    CHECK(r.result.at("textures") == json::array({"baseColor", "normal", "orm", "height"}));
    CHECK(r.result.at("heightDepth").get<double>() == Catch::Approx(0.03));
    REQUIRE(rig.node()->materialTextures.size() == 1);
    CHECK(rig.node()->materialTextures[0].height == "art/materials/rock/rock_height.png");
    rig.frames();
    const scene::Entity* rock = entityOf(rig.engine.scene(), "Rock");
    REQUIRE(rock != nullptr);
    CHECK(rock->material.heightTexture.valid());
    CHECK(rock->material.heightDepth == Catch::Approx(0.03f));
    // the reads say so
    const auto got = rig.s->call("scene.get_node", json{{"name", "rock"}});
    REQUIRE(got.success);
    for (const json& m : got.result.at("materials")) {
        if (m.at("name") == "Rock") {
            CHECK(m.at("textures").at("height") == "art/materials/rock/rock_height.png");
            CHECK(m.at("heightDepth").get<double>() == Catch::Approx(0.03));
        }
    }
    // depth alone changes the depth and keeps the map
    REQUIRE(rig.set(json{{"node", "rock"}, {"material", "Rock"}, {"heightDepth", 0.01}}).success);
    CHECK(rig.node()->materialTextures[0].heightDepth == Catch::Approx(0.01f));
    CHECK_FALSE(rig.node()->materialTextures[0].height.empty());
    // refusals
    auto bad = rig.set(json{{"node", "rock"}, {"material", "Rock"}, {"heightDepth", 2}});
    CHECK(code(bad) == "OUT_OF_RANGE");
    bad = rig.set(json{{"node", "rock"}, {"material", "Rock"}, {"maps", {{"hieght", "art/materials/rock/rock_height.png"}}}});
    CHECK(code(bad) == "INVALID_ARGUMENTS");
    CHECK(bad.error->details.at("didYouMean") == json::array({"height"}));
    addTerrain(rig);
    writeFlat(rig.folder / "art/materials/wet/wet_height.png", 8, 8, 128, 128, 128);
    bad = rig.set(json{{"node", "ground"}, {"material", "ground"}, {"maps", {{"height", "art/materials/wet/wet_height.png"}}}});
    CHECK(code(bad) == "INVALID_ARGUMENTS");
    CHECK(bad.error->message.find("height map") != std::string::npos);
    CHECK(terrainOf(rig)->materialTextures.empty());
}
