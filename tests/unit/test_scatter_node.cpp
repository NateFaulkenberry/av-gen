// scene.create_node {kind: "scatter"} (ADR-3123): a model copied to many placements, from a placements file an art
// application wrote ({"points": [[px, py, pz, qx, qy, qz, qw, sx, sy, sz], ...]}).
//
// It becomes the engine's existing instancing path: one procedural node with the model as its mesh source and a Points
// distribution (ADR-1118) holding the placements inline, culled per instance, one object per material over the same
// placements. The tool is held to the usual contract: a short answer (never an echo of the placements), the edit
// saves, reloads and survives Save As, one undo takes it back, and what it cannot place is refused with a reason.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "scene/procedural.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// Two materials, so the scatter has two parts over one set of placements.
fs::path twoMaterialRock(const std::string& name) {
    std::array<testsupport::GlbMesh, 2> meshes;
    meshes[0].node = "body";
    meshes[0].material = "Stone";
    meshes[0].color = {0.5f, 0.5f, 0.5f};
    testsupport::appendBox(meshes[0], {-0.5f, 0.0f, -0.5f}, {0.5f, 1.0f, 0.5f});
    meshes[1].node = "moss";
    meshes[1].material = "Moss";
    meshes[1].color = {0.2f, 0.6f, 0.2f};
    testsupport::appendBox(meshes[1], {-0.4f, 1.0f, -0.4f}, {0.4f, 1.1f, 0.4f});
    return testsupport::writeMeshesGlb(name, meshes);
}

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message << " / " << r.error->recovery);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

json placement(float x, float z, float s) { return json::array({x, 0.0f, z, 0.0f, 0.0f, 0.0f, 1.0f, s, s, s}); }

void writePoints(const fs::path& file, const json& points) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << json{{"points", points}, {"instance", "rock"}, {"units", "metres"}, {"upAxis", "Y"}}.dump();
}

struct Rig {
    fs::path root;
    fs::path work;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path folder;
    fs::path project;

    explicit Rig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_scatter_" + name + "_" + std::to_string(getpid()))) {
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
        const auto r = s->call("project.create", json{{"path", "field/"}, {"scene", "empty"}});
        INFO(code(r));
        REQUIRE(r.success);
        folder = fs::path(r.result.at("folder").get<std::string>());
        project = fs::path(r.result.at("file").get<std::string>());
        fs::create_directories(folder / "assets/models");
        fs::copy_file(twoMaterialRock("scatter_rock_" + name), folder / "assets/models/rock.glb",
                      fs::copy_options::overwrite_existing);
        writePoints(folder / "art/out/rock.points.json",
                    json::array({placement(0, 0, 1), placement(4, 0, 2), placement(0, 6, 0.5f)}));
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult scatter(json extra = json::object()) {
        json args{{"name", "boulders"},
                  {"kind", "scatter"},
                  {"asset", "asset://project/models/rock.glb"},
                  {"points", "art/out/rock.points.json"}};
        args.update(extra);
        return s->call("scene.create_node", args);
    }
    const scene::CompositionNode* node() { return engine.composition()->findNode("boulders"); }
    void frames() {
        for (int i = 0; i < 3; ++i) {
            engine.settle();
        }
    }
    // The drawn objects of the node: part 0 and the other materials' parts.
    std::vector<const scene::ProceduralGeometry*> drawn() {
        std::vector<const scene::ProceduralGeometry*> out;
        for (const scene::ProceduralGeometry& p : engine.scene().procedurals) {
            if (p.name.find("boulders") != std::string::npos) {
                out.push_back(&p);
            }
        }
        return out;
    }
};

} // namespace

TEST_CASE("scene.create_node scatter: a placements file becomes one instanced, culled procedural with the model as its "
          "source, every material drawn over the same placements",
          "[api][scatter][adr3123]") {
    Rig rig("make");
    const auto r = rig.scatter(json{{"position", {10.0, 0.0, 0.0}}});
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("kind") == "scatter");
    CHECK(r.result.at("instances") == 3);
    CHECK(r.result.at("points") == "art/out/rock.points.json");
    CHECK(r.result.dump().size() < 900); // a few lines, never the placements
    const scene::CompositionNode* node = rig.node();
    REQUIRE(node != nullptr);
    CHECK(node->kind == scene::NodeKind::Procedural);
    CHECK(node->procedural.source.kind == scene::PrimitiveKind::Mesh);
    REQUIRE(node->procedural.distribution.kind == scene::DistributionKind::Points);
    REQUIRE(node->procedural.distribution.points != nullptr);
    REQUIRE(node->procedural.distribution.points->size() == 3);
    const scene::Transform& second = (*node->procedural.distribution.points)[1];
    CHECK(second.position.x == 4.0f);
    CHECK(second.scale.y == 2.0f);
    CHECK(node->procedural.lod.cull);
    rig.frames();
    const auto drawn = rig.drawn();
    REQUIRE(drawn.size() == 2); // Stone and Moss
    for (const scene::ProceduralGeometry* p : drawn) {
        CHECK(p->instances.size() == 3);
    }
    CHECK(r.result.at("parts") == 2);
    // The node reads back as what it is.
    const auto got = rig.s->call("scene.get_node", json{{"name", "boulders"}});
    INFO(code(got));
    REQUIRE(got.success);
    CHECK(got.result.at("kind") == "procedural");
}

TEST_CASE("a scatter is saved inline with the scene, reopens, and survives Save As", "[api][scatter][adr3123][self-contained]") {
    Rig rig("save");
    REQUIRE(rig.scatter().success);
    REQUIRE(rig.s->call("project.save", json::object()).success);
    const auto reopened = rig.s->call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}});
    INFO(code(reopened));
    REQUIRE(reopened.success);
    REQUIRE(rig.node() != nullptr);
    REQUIRE(rig.node()->procedural.distribution.points != nullptr);
    CHECK(rig.node()->procedural.distribution.points->size() == 3);
    const fs::path fork = rig.work / "Fork";
    const auto saved = rig.s->call("project.save_as", json{{"path", fork.string() + "/"}});
    INFO(code(saved));
    REQUIRE(saved.success);
    std::ifstream in(fork / "Fork.scene.json");
    const json scene = json::parse(in);
    bool found = false;
    for (const json& n : scene.at("nodes")) {
        if (n.value("name", "") == "boulders") {
            found = true;
            CHECK(n.at("procedural").at("distribution").at("points").size() == 3);
            const std::string asset = n.at("procedural").at("source").at("asset").get<std::string>();
            INFO(asset);
            CHECK(asset == "asset://project/models/rock.glb"); // the id means the new project's own copy
            CHECK(fs::exists(fork / "assets/models/rock.glb"));
        }
    }
    CHECK(found);
}

TEST_CASE("one undo takes a scatter away", "[api][scatter][adr3123]") {
    Rig rig("undo");
    ui::EditHistory history;
    app::EditCapture capture;
    capture.begin(rig.engine);
    REQUIRE(rig.scatter().success);
    history.push(capture.finish(rig.engine, "Scatter"));
    REQUIRE(rig.node() != nullptr);
    const ui::EditApply undone = history.undo(rig.engine);
    INFO((undone.problems.empty() ? std::string() : undone.problems.front()));
    CHECK(undone.ok());
    CHECK(rig.node() == nullptr);
    rig.frames();
    CHECK(rig.drawn().empty());
}

TEST_CASE("scene.create_node scatter refuses what it cannot place, and says why", "[api][scatter][adr3123]") {
    Rig rig("refuse");
    SECTION("no placements file") {
        json args{{"name", "boulders"}, {"kind", "scatter"}, {"asset", "asset://project/models/rock.glb"}};
        const auto r = rig.s->call("scene.create_node", args);
        REQUIRE_FALSE(r.success);
        CHECK(code(r) == "INVALID_ARGUMENTS");
    }
    SECTION("more placements than one object holds") {
        json many = json::array();
        for (int i = 0; i < 65537; ++i) {
            many.push_back(placement(static_cast<float>(i % 300), static_cast<float>(i / 300), 1));
        }
        writePoints(rig.folder / "art/out/many.points.json", many);
        const auto r = rig.scatter(json{{"points", "art/out/many.points.json"}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->message.find("65536") != std::string::npos);
        CHECK(rig.node() == nullptr);
    }
    SECTION("a malformed placement") {
        json bad = json::array({placement(0, 0, 1), json::array({1, 2, 3})});
        writePoints(rig.folder / "art/out/bad.points.json", bad);
        const auto r = rig.scatter(json{{"points", "art/out/bad.points.json"}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->message.find("bad.points.json") != std::string::npos);
        CHECK(rig.node() == nullptr);
    }
    SECTION("a zero scale or an empty list") {
        writePoints(rig.folder / "art/out/flat.points.json", json::array({placement(0, 0, 0)}));
        CHECK_FALSE(rig.scatter(json{{"points", "art/out/flat.points.json"}}).success);
        writePoints(rig.folder / "art/out/none.points.json", json::array());
        CHECK_FALSE(rig.scatter(json{{"points", "art/out/none.points.json"}}).success);
    }
    SECTION("a file this session may not read") {
        const auto r = rig.scatter(json{{"points", "/etc/hosts"}});
        REQUIRE_FALSE(r.success);
        CHECK(rig.node() == nullptr);
    }
    SECTION("not JSON") {
        fs::create_directories(rig.folder / "art/out");
        std::ofstream(rig.folder / "art/out/text.points.json") << "rock rock rock";
        CHECK_FALSE(rig.scatter(json{{"points", "art/out/text.points.json"}}).success);
    }
}

namespace {
// A tree of two parts whose leaves are a cutout and have the larger surface, so they are the part drawn first.
void writeCutoutTree(Rig& rig, const std::string& name) {
    std::array<testsupport::GlbMesh, 2> meshes;
    meshes[0].node = meshes[0].material = "bark";
    meshes[0].color = {0.45f, 0.28f, 0.14f};
    testsupport::appendBox(meshes[0], {-0.2f, 0.0f, -0.2f}, {0.2f, 2.0f, 0.2f});
    meshes[1].node = meshes[1].material = "leaves";
    meshes[1].color = {0.2f, 0.75f, 0.2f};
    meshes[1].mask = true;
    testsupport::appendBox(meshes[1], {-2.0f, 2.0f, -2.0f}, {2.0f, 5.0f, 2.0f});
    fs::copy_file(testsupport::writeMeshesGlb(name, meshes), rig.folder / "assets/models/rock.glb",
                  fs::copy_options::overwrite_existing);
}

bool near(const glm::vec3& a, const glm::vec3& b) {
    UNSCOPED_INFO("colour " << a.x << " " << a.y << " " << a.z);
    return glm::all(glm::lessThan(glm::abs(a - b), glm::vec3(1e-4f)));
}

// Another node comes and goes, so the scene is built again.
void editElsewhere(Rig& rig) {
    REQUIRE(rig.scatter(json{{"name", "elsewhere"}}).success);
    rig.frames();
    REQUIRE(rig.s->call("scene.delete_node", json{{"name", "elsewhere"}}).success);
}

json* boulders(json& scene) {
    for (json& n : scene.at("nodes")) {
        if (n.value("name", "") == "boulders") {
            return &n.at("procedural");
        }
    }
    return nullptr;
}
} // namespace

TEST_CASE("each part of a scattered model keeps its own material: after an edit elsewhere, and after a save and a reopen",
          "[api][scatter][adr3197]") {
    Rig rig("parts");
    writeCutoutTree(rig, "scatter_parts_tree");
    const auto check = [&](const char* when) {
        INFO(when);
        rig.frames();
        const auto drawn = rig.drawn();
        REQUIRE(drawn.size() == 2);
        CHECK(drawn[0]->material.alphaMode == scene::AlphaMode::Mask);
        CHECK(near(drawn[0]->material.baseColor, glm::vec3(0.2f, 0.75f, 0.2f)));
        CHECK(drawn[1]->material.alphaMode == scene::AlphaMode::Opaque);
        CHECK(near(drawn[1]->material.baseColor, glm::vec3(0.45f, 0.28f, 0.14f)));
    };
    REQUIRE(rig.scatter().success);
    check("as made");
    editElsewhere(rig);
    check("after an edit elsewhere");
    REQUIRE(rig.s->call("project.save", json::object()).success);
    REQUIRE(rig.s->call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}}).success);
    check("after a save and a reopen");
    editElsewhere(rig);
    check("after a reopen and an edit elsewhere");
}

TEST_CASE("a material somebody set on a scatter changes every part's colour, never gives one part's cutout to another, and "
          "is saved",
          "[api][scatter][adr3197]") {
    Rig rig("authored");
    writeCutoutTree(rig, "scatter_authored_tree");
    REQUIRE(rig.scatter().success);
    const fs::path fork = rig.work / "Fork"; // its scene file holds the node itself
    REQUIRE(rig.s->call("project.save_as", json{{"path", fork.string() + "/"}}).success);
    const fs::path file = fork / "Fork.scene.json";
    json scene;
    std::ifstream(file) >> scene;
    json* p = boulders(scene);
    REQUIRE(p != nullptr);
    // The engine's own default colour, chosen on purpose: a block in the file is somebody's, whatever it says.
    const bool chosenDefault = GENERATE(false, true);
    const glm::vec3 colour = chosenDefault ? scene::Material{}.baseColor : glm::vec3(0.25f, 0.5f, 0.75f);
    (*p)["material"] = json{{"baseColor", {colour.x, colour.y, colour.z}}};
    std::ofstream(file) << scene.dump(1);
    const auto open = [&] {
        REQUIRE(rig.s->call("project.open", json{{"path", (fork / "Fork.json").string()}, {"ifDirty", "discard"}}).success);
    };
    const auto check = [&](const char* when) {
        INFO(when);
        rig.frames();
        const auto drawn = rig.drawn();
        REQUIRE(drawn.size() == 2);
        CHECK(drawn[0]->material.alphaMode == scene::AlphaMode::Mask);
        CHECK(drawn[1]->material.alphaMode == scene::AlphaMode::Opaque);
        CHECK(near(drawn[0]->material.baseColor, colour));
        CHECK(near(drawn[1]->material.baseColor, colour));
    };
    open();
    check("as read");
    editElsewhere(rig);
    check("after an edit elsewhere");
    const fs::path second = rig.work / "Second";
    REQUIRE(rig.s->call("project.save_as", json{{"path", second.string() + "/"}}).success);
    REQUIRE(rig.s->call("project.open", json{{"path", (second / "Second.json").string()}, {"ifDirty", "discard"}}).success);
    check("after a save and a reopen");
    json saved;
    std::ifstream(second / "Second.scene.json") >> saved;
    REQUIRE(boulders(saved) != nullptr);
    CHECK(boulders(saved)->contains("material"));
}
