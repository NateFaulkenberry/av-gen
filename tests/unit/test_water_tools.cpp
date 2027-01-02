// scene.create_water and scene.set_water (ADR-3171): the engine's water, placed by an agent.
//
// Two layers. The sheet maker (scene/water_sheet.hpp) is held on its geometry: the area a ring encloses is the area its
// triangles fill, whichever way round the ring runs and however concave it is; a ring that crosses itself or a bend that
// folds a channel over itself is refused; the GLB it writes loads as a node whose one material is drawn as water. The
// tools are held to the contract of every scene edit: a few lines of answer, the node and its water in the scene, saved
// and read back, one undo, a Save As that carries the sheet, refusals that say what was meant.

#include "ai/tool_api.hpp"
#include "api/describe.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "scene/composition.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/water_plunge.hpp"
#include "scene/water_sheet.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

using namespace avgen;
using nlohmann::json;
using Catch::Approx;
namespace fs = std::filesystem;

namespace {

float trianglesArea(std::span<const glm::vec3> ring, const std::vector<std::uint32_t>& tris) {
    double sum = 0.0;
    for (std::size_t i = 0; i + 2 < tris.size(); i += 3) {
        const glm::vec3 &a = ring[tris[i]], &b = ring[tris[i + 1]], &c = ring[tris[i + 2]];
        const double cross = (static_cast<double>(b.z) - a.z) * (static_cast<double>(c.x) - a.x) -
                             (static_cast<double>(b.x) - a.x) * (static_cast<double>(c.z) - a.z);
        CHECK(cross > 0.0); // every triangle faces +Y
        sum += 0.5 * cross;
    }
    return static_cast<float>(sum);
}

std::vector<glm::vec3> lShape(float level) {
    return {{0, level, 0}, {6, level, 0}, {6, level, 2}, {2, level, 2}, {2, level, 6}, {0, level, 6}};
}

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message << " / " << r.error->recovery);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

} // namespace

TEST_CASE("a water ring's triangles fill exactly the area it encloses, either way round", "[water-tools][geometry]") {
    SECTION("an ellipse") {
        const auto ring = scene::waterEllipseRing({3.0f, -2.0f}, {10.0f, 6.0f}, 0.5f, 64);
        REQUIRE(ring.has_value());
        const auto tris = scene::triangulateWaterRing(*ring);
        REQUIRE(tris.has_value());
        CHECK(tris->size() == (ring->size() - 2) * 3);
        // pi a b, with a polygon's small shortfall
        CHECK(trianglesArea(*ring, *tris) == Approx(std::numbers::pi_v<float> * 5.0f * 3.0f).epsilon(0.01));
        CHECK(scene::waterRingArea2(*ring) > 0.0f);
    }
    SECTION("a concave L, counter-clockwise and clockwise") {
        auto ring = lShape(0.0f);
        const auto ccw = scene::triangulateWaterRing(ring);
        REQUIRE(ccw.has_value());
        const float area = 6 * 2 + 2 * 4; // the L's two arms
        CHECK(std::abs(scene::waterRingArea2(ring)) * 0.5f == Approx(area));
        // every triangle faces +Y whichever way the ring runs
        CHECK(trianglesArea(ring, *ccw) == Approx(area));
        std::reverse(ring.begin(), ring.end());
        const auto cw = scene::triangulateWaterRing(ring);
        REQUIRE(cw.has_value());
        CHECK(trianglesArea(ring, *cw) == Approx(area));
    }
}

TEST_CASE("a ring that is not a simple loop is refused with a reason", "[water-tools][geometry]") {
    const std::vector<glm::vec3> bowtie{{0, 0, 0}, {4, 0, 4}, {4, 0, 0}, {0, 0, 4}};
    const auto crossed = scene::checkWaterRing(bowtie, "the outline");
    REQUIRE_FALSE(crossed.has_value());
    CHECK(crossed.error().message.find("crosses itself") != std::string::npos);
    const std::vector<glm::vec3> line{{0, 0, 0}, {4, 0, 0}, {8, 0, 0}};
    CHECK_FALSE(scene::checkWaterRing(line, "the outline").has_value());
    const std::vector<glm::vec3> two{{0, 0, 0}, {4, 0, 0}};
    CHECK_FALSE(scene::checkWaterRing(two, "the outline").has_value());
    const std::vector<glm::vec3> far{{0, 0, 0}, {40000, 0, 0}, {40000, 0, 5}};
    CHECK_FALSE(scene::checkWaterRing(far, "the outline").has_value());
}

TEST_CASE("a channel ring follows its centreline, keeps each point's height and refuses a fold", "[water-tools][geometry]") {
    SECTION("a bending stream steps down along its run") {
        const std::vector<glm::vec3> line{{0, 1.0f, 0}, {10, 0.8f, 4}, {20, 0.5f, 0}, {30, 0.2f, -5}};
        const auto ring = scene::waterChannelRing(line, 3.0f);
        REQUIRE(ring.has_value());
        CHECK(scene::checkWaterRing(*ring, "the channel").has_value());
        float lo = 1e9f, hi = -1e9f;
        for (const glm::vec3& p : *ring) {
            lo = std::min(lo, p.y);
            hi = std::max(hi, p.y);
        }
        CHECK(hi == Approx(1.0f));
        CHECK(lo == Approx(0.2f));
        // Roughly width x length of water
        const float length = 32.0f;
        CHECK(std::abs(scene::waterRingArea2(*ring)) * 0.5f == Approx(3.0f * length).epsilon(0.1));
        const auto tris = scene::triangulateWaterRing(*ring);
        REQUIRE(tris.has_value());
        CHECK(trianglesArea(*ring, *tris) == Approx(std::abs(scene::waterRingArea2(*ring)) * 0.5f).epsilon(0.001));
    }
    SECTION("a hairpin tighter than the width folds the bank over itself") {
        const std::vector<glm::vec3> line{{0, 0, 0}, {10, 0, 0}, {10, 0, 1}, {0, 0, 1}};
        const auto ring = scene::waterChannelRing(line, 4.0f);
        REQUIRE_FALSE(ring.has_value());
        CHECK(ring.error().message.find("tighter") != std::string::npos);
    }
}

TEST_CASE("the sheet's GLB loads as a node whose material is drawn as water", "[water-tools][geometry]") {
    const auto ring = scene::waterEllipseRing({0.0f, 0.0f}, {8.0f, 8.0f}, 2.0f, 24);
    REQUIRE(ring.has_value());
    const auto glb = scene::buildWaterSheetGlb(*ring, glm::vec3(0.0f, 2.0f, 0.0f));
    REQUIRE(glb.has_value());
    const fs::path dir = testsupport::processTempDir() / "water_sheet_glb";
    fs::create_directories(dir);
    {
        std::ofstream f(dir / "pond.glb", std::ios::binary);
        f.write(reinterpret_cast<const char*>(glb->data()), static_cast<std::streamsize>(glb->size()));
    }
    assets::AssetRegistry registry{dir};
    const json node{{"name", "pond"}, {"kind", "gltf"}, {"asset", "pond.glb"}, {"position", {0.0, 2.0, 0.0}},
                    {"waterMaterials", {{scene::kWaterSheetMaterial, {{"clarity", 2.0}}}}}};
    auto comp = scene::Composition::fromJson(
        json{{"format", "avgen-scene"}, {"version", 1}, {"name", "t"}, {"nodes", {node}}}, registry);
    REQUIRE(comp.has_value());
    const scene::WorldBounds b = (*comp)->nodeBounds("pond");
    REQUIRE(b.valid);
    CHECK(b.min.y == Approx(2.0f));
    CHECK(b.max.y == Approx(2.0f));
    CHECK(b.size().x == Approx(8.0f).epsilon(0.01));
    CHECK((*comp)->waterMaterialProblems().empty());
}

// ---- the tools ---------------------------------------------------------------------------------------------------

namespace {

struct Rig {
    fs::path root;
    fs::path work;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path folder;
    fs::path project;

    explicit Rig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_wt_" + name + "_" + std::to_string(getpid()))) {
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
        const auto r = s->call("project.create", json{{"path", "pond/"}, {"scene", "empty"}});
        INFO(code(r));
        REQUIRE(r.success);
        folder = fs::path(r.result.at("folder").get<std::string>());
        project = fs::path(r.result.at("file").get<std::string>());
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult call(const char* tool, json args) { return s->call(tool, std::move(args)); }
    const scene::CompositionNode* node(const std::string& name) { return engine.composition()->findNode(name); }
    void frames() {
        for (int i = 0; i < 3; ++i) {
            engine.settle();
        }
    }
};

json pondArgs() {
    return json{{"name", "pond"},
                {"ellipse", {{"center", {4.0, -3.0}}, {"size", {10.0, 6.0}}}},
                {"level", -0.4}};
}

} // namespace

TEST_CASE("scene.create_water puts real water in the scene, in a few lines", "[api][water-tools]") {
    Rig rig("create");
    const auto r = rig.call("scene.create_water", pondArgs());
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("changed").get<bool>());
    CHECK(r.result.at("look") == "pond");
    CHECK(r.result.at("level").get<float>() == Approx(-0.4f));
    CHECK(r.result.at("areaSquareMetres").get<float>() == Approx(std::numbers::pi_v<float> * 5.0f * 3.0f).epsilon(0.02));
    CHECK(r.result.dump().size() < 900);
    const scene::CompositionNode* node = rig.node("pond");
    REQUIRE(node != nullptr);
    CHECK(node->kind == scene::NodeKind::Gltf);
    REQUIRE(node->waterMaterials.size() == 1);
    CHECK(node->waterMaterials[0].material == "Water");
    CHECK(node->waterMaterials[0].settings.ssr > 0.0f);   // the scene reflections are on by default
    CHECK(node->waterMaterials[0].settings.clarity == Approx(1.0f)); // the pond look
    CHECK(fs::exists(rig.folder / "assets/water/pond.glb"));
    rig.frames();
    // It is drawn as the engine's water: one surface, and the sheet sits at the level, over the outline.
    CHECK(rig.engine.scene().waters.size() == 1);
    const scene::WorldBounds b = rig.engine.composition()->nodeBounds("pond");
    REQUIRE(b.valid);
    CHECK(b.min.y == Approx(-0.4f));
    CHECK(b.max.y == Approx(-0.4f));
    CHECK(b.min.x == Approx(-1.0f).margin(0.01));
    CHECK(b.max.x == Approx(9.0f).margin(0.01));
    CHECK(b.min.z == Approx(-6.0f).margin(0.01));
    CHECK(b.max.z == Approx(0.0f).margin(0.01));
    // scene.get_node says which material is water, and with what.
    const auto got = rig.call("scene.get_node", json{{"name", "pond"}});
    REQUIRE(got.success);
    CHECK(got.result.at("materials").at(0).at("water").contains("clarity"));
}

// Guard Malloc cannot be loaded over a sanitizer's allocator; a sanitizer build catches the read in the cases themselves.
#if defined(__APPLE__) && !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer)
// Adding water rebuilds the scene, so anything read from the scene before the rebuild is gone after it. Freed memory
// usually still reads as it did, and such a fault shows only now and then. The water tool cases are run again under
// macOS's Guard Malloc, which unmaps what is freed, so a read of the old scene crashes every time.
TEST_CASE("the water tools never read a scene the edit has already replaced", "[api][water-tools][freed-memory]") {
    std::array<char, 4096> self{};
    auto size = static_cast<std::uint32_t>(self.size());
    REQUIRE(_NSGetExecutablePath(self.data(), &size) == 0);
    const fs::path log = testsupport::processTempDir() / "water_freed_memory.log";
    // Set on the command itself: the shell that std::system starts drops inherited DYLD_ variables.
    const std::string command = std::string("DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib '") + self.data() +
                                "' '[api][water-tools]~[freed-memory]' > '" + log.string() + "' 2>&1";
    const int status = std::system(command.c_str());
    std::ifstream in(log);
    const std::string said((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    INFO(said.substr(said.size() > 3000 ? said.size() - 3000 : 0));
    CHECK(said.find("GuardMalloc") != std::string::npos); // it was loaded
    CHECK(status == 0);
}
#endif

TEST_CASE("an outline, a stream path and the look, reflections and water overrides all reach the surface", "[api][water-tools]") {
    Rig rig("shapes");
    SECTION("an outline with a look and an override") {
        const auto r = rig.call("scene.create_water",
                                json{{"name", "lake"},
                                     {"outline", {{0, 0}, {20, -2}, {26, 10}, {10, 16}, {-4, 8}}},
                                     {"level", 1.5},
                                     {"look", "lake"},
                                     {"reflections", "sky"},
                                     {"water", {{"clarity", 5.5}, {"ripple", 0.1}}}});
        INFO(code(r));
        REQUIRE(r.success);
        const scene::WaterSettings& w = rig.node("lake")->waterMaterials.at(0).settings;
        CHECK(w.clarity == Approx(5.5f));
        CHECK(w.ripple == Approx(0.1f));
        CHECK(w.ssr == 0.0f);        // reflections: sky
        CHECK(w.skyMirror == 0.0f);
        CHECK(w.rippleScale == Approx(0.35f)); // the lake look's
    }
    SECTION("a stream path with a y at each point") {
        const auto r = rig.call("scene.create_water",
                                json{{"name", "brook"},
                                     {"path", {{0, 0.6, 0}, {10, 0.4, 3}, {20, 0.1, 0}}},
                                     {"width", 2.5}});
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(r.result.at("look") == "stream"); // a path defaults to the stream look
        CHECK(r.result.at("level").get<float>() == Approx(0.1f));
        rig.frames();
        const scene::WorldBounds b = rig.engine.composition()->nodeBounds("brook");
        REQUIRE(b.valid);
        CHECK(b.max.y - b.min.y == Approx(0.5f).margin(0.01));
    }
}

TEST_CASE("scene.create_water refuses what it cannot make, and says what was meant", "[api][water-tools]") {
    Rig rig("refuse");
    SECTION("a name that is taken") {
        REQUIRE(rig.call("scene.create_water", pondArgs()).success);
        const auto r = rig.call("scene.create_water", pondArgs());
        REQUIRE_FALSE(r.success);
        CHECK(code(r) == "CONFLICT");
    }
    SECTION("no shape, and two shapes") {
        const auto none = rig.call("scene.create_water", json{{"name", "p"}, {"level", 0}});
        REQUIRE_FALSE(none.success);
        CHECK(code(none) == "INVALID_ARGUMENTS");
        json both = pondArgs();
        both["outline"] = json::array({{0, 0}, {4, 0}, {4, 4}});
        CHECK_FALSE(rig.call("scene.create_water", both).success);
    }
    SECTION("an outline with no level") {
        const auto r = rig.call("scene.create_water", json{{"name", "p"}, {"outline", {{0, 0}, {4, 0}, {4, 4}}}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->details.at("field") == "level");
    }
    SECTION("an outline that crosses itself") {
        const auto r = rig.call("scene.create_water",
                                json{{"name", "p"}, {"outline", {{0, 0}, {4, 4}, {4, 0}, {0, 4}}}, {"level", 0}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->message.find("crosses itself") != std::string::npos);
        CHECK(rig.node("p") == nullptr);
    }
    SECTION("a misspelt water setting is refused with the near names, not ignored") {
        json args = pondArgs();
        args["water"] = json{{"clarty", 2.0}};
        const auto r = rig.call("scene.create_water", args);
        REQUIRE_FALSE(r.success);
        CHECK(r.error->details.at("didYouMean") == json::array({"clarity"}));
        CHECK(rig.node("pond") == nullptr);
        CHECK_FALSE(fs::exists(rig.folder / "assets/water/pond.glb"));
    }
    SECTION("a value the scene reader refuses is refused, and leaves no node or file") {
        json args = pondArgs();
        args["water"] = json{{"clarity", "very"}};
        const auto r = rig.call("scene.create_water", args);
        REQUIRE_FALSE(r.success);
        CHECK(rig.node("pond") == nullptr);
    }
    SECTION("a ninth surface") {
        for (int i = 0; i < 8; ++i) {
            json a = pondArgs();
            a["name"] = "pond" + std::to_string(i);
            REQUIRE(rig.call("scene.create_water", a).success);
        }
        json a = pondArgs();
        a["name"] = "ninth";
        const auto r = rig.call("scene.create_water", a);
        REQUIRE_FALSE(r.success);
        CHECK(code(r) == "OUT_OF_RANGE");
    }
    SECTION("a dry run writes nothing") {
        json a = pondArgs();
        a["dryRun"] = true;
        const auto r = rig.call("scene.create_water", a);
        REQUIRE(r.success);
        CHECK_FALSE(r.result.at("changed").get<bool>());
        CHECK(rig.node("pond") == nullptr);
        CHECK_FALSE(fs::exists(rig.folder / "assets/water/pond.glb"));
    }
}

TEST_CASE("water is saved with the project, survives a reopen and a Save As, and one undo takes it back", "[api][water-tools]") {
    Rig rig("save");
    REQUIRE(rig.call("scene.create_water", pondArgs()).success);
    REQUIRE(rig.call("project.save", json::object()).success);
    const auto reopened = rig.call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}});
    INFO(code(reopened));
    REQUIRE(reopened.success);
    REQUIRE(rig.node("pond") != nullptr);
    REQUIRE(rig.node("pond")->waterMaterials.size() == 1);
    rig.frames();
    CHECK(rig.engine.scene().waters.size() == 1);

    const fs::path fork = rig.work / "Fork" / "";
    const auto copy = rig.call("project.save_as", json{{"path", fork.string()}});
    INFO(code(copy));
    REQUIRE(copy.success);
    std::ifstream in(fork / "Fork.scene.json");
    const json scene = json::parse(in);
    const json& node = scene.at("nodes").at(0);
    CHECK(node.at("waterMaterials").contains("Water"));
    const std::string asset = node.at("asset").get<std::string>();
    INFO(asset);
    CHECK(fs::exists(fork / "assets/water/pond.glb"));
}

TEST_CASE("one undo removes a pond made in a request", "[api][water-tools]") {
    Rig rig("undo");
    ui::EditHistory history;
    app::EditCapture capture;
    capture.begin(rig.engine);
    REQUIRE(rig.call("scene.create_water", pondArgs()).success);
    history.push(capture.finish(rig.engine, "Add water"));
    REQUIRE(history.undoSize() == 1);
    REQUIRE(rig.node("pond") != nullptr);
    const ui::EditApply undone = history.undo(rig.engine);
    INFO((undone.problems.empty() ? std::string() : undone.problems.front()));
    CHECK(undone.ok());
    CHECK(rig.node("pond") == nullptr);
    CHECK(history.redo(rig.engine).ok());
    CHECK(rig.node("pond") != nullptr);
}

TEST_CASE("scene.set_water changes the look and the level, and refuses what is not water", "[api][water-tools]") {
    Rig rig("set");
    REQUIRE(rig.call("scene.create_water", pondArgs()).success);
    SECTION("settings, one by one") {
        const auto r = rig.call("scene.set_water", json{{"name", "pond"}, {"water", {{"clarity", 3.5}, {"foam", 0.9}}}});
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(r.result.at("changed").get<bool>());
        const scene::WaterSettings& w = rig.node("pond")->waterMaterials.at(0).settings;
        CHECK(w.clarity == Approx(3.5f));
        CHECK(w.foam == Approx(0.9f));
        CHECK(w.rippleScale == Approx(0.8f)); // what was not named stayed
    }
    SECTION("the level moves the surface") {
        const auto r = rig.call("scene.set_water", json{{"name", "pond"}, {"level", 0.25}});
        REQUIRE(r.success);
        rig.frames();
        const scene::WorldBounds b = rig.engine.composition()->nodeBounds("pond");
        CHECK(b.min.y == Approx(0.25f));
        CHECK(b.min.x == Approx(-1.0f).margin(0.01)); // the shape did not move
    }
    SECTION("a look starts over, reflections sets the mode") {
        const auto r = rig.call("scene.set_water", json{{"name", "pond"}, {"look", "stream"}, {"reflections", "sky"}});
        REQUIRE(r.success);
        const scene::WaterSettings& w = rig.node("pond")->waterMaterials.at(0).settings;
        CHECK(w.rippleScale == Approx(1.4f));
        CHECK(w.ssr == 0.0f);
    }
    SECTION("a misspelt key, no change at all, a node that is not water") {
        const auto bad = rig.call("scene.set_water", json{{"name", "pond"}, {"water", {{"clarty", 1}}}});
        REQUIRE_FALSE(bad.success);
        CHECK(bad.error->details.at("didYouMean") == json::array({"clarity"}));
        CHECK_FALSE(rig.call("scene.set_water", json{{"name", "pond"}}).success);
        REQUIRE(rig.call("scene.create_node", json{{"name", "g"}, {"kind", "group"}}).success);
        const auto notWater = rig.call("scene.set_water", json{{"name", "g"}, {"water", {{"clarity", 1}}}});
        REQUIRE_FALSE(notWater.success);
        CHECK(code(notWater) == "INVALID_ARGUMENTS");
    }
}

TEST_CASE("scene.set_water turns an imported model's own water into the engine's", "[api][water-tools][model-water]") {
    Rig rig("model");
    std::array<testsupport::GlbMesh, 2> meshes;
    meshes[0].node = "falls";
    meshes[0].material = "River Water";
    meshes[0].color = {0.1f, 0.35f, 0.3f};
    meshes[0].roughness = 0.12f;
    // A curtain standing at z = 0, facing +Z, two metres tall.
    meshes[0].positions = {{-1, 0, 0}, {1, 0, 0}, {1, 2, 0}, {-1, 2, 0}};
    meshes[0].normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    meshes[0].indices = {0, 1, 2, 0, 2, 3};
    meshes[1].node = "rock";
    meshes[1].material = "Rock";
    testsupport::appendBox(meshes[1], {-1, 0, -2}, {1, 2, -1});
    const fs::path made = testsupport::writeMeshesGlb("set_water_model", meshes);
    fs::create_directories(rig.folder / "assets");
    fs::copy_file(made, rig.folder / "assets" / "falls.glb");
    const auto placed = rig.call("scene.create_node", json{{"name", "cliff"}, {"kind", "gltf"}, {"asset", "assets/falls.glb"}});
    INFO(code(placed));
    REQUIRE(placed.success);

    // It says which materials there are, and refuses one there is not.
    const auto unnamed = rig.call("scene.set_water", json{{"name", "cliff"}, {"look", "stream"}});
    REQUIRE_FALSE(unnamed.success);
    CHECK(unnamed.error->recovery.find("River Water") != std::string::npos);
    CHECK(code(rig.call("scene.set_water", json{{"name", "cliff"}, {"material", "Lake"}})) == "NOT_FOUND");
    CHECK(rig.node("cliff")->waterMaterials.empty());

    const auto dry = rig.call("scene.set_water", json{{"name", "cliff"}, {"material", "River Water"}, {"dryRun", true}});
    INFO(code(dry));
    REQUIRE(dry.success);
    CHECK(rig.node("cliff")->waterMaterials.empty());

    const auto r = rig.call("scene.set_water", json{{"name", "cliff"}, {"material", "River Water"}, {"look", "stream"},
                                                    {"flow", 0.8}, {"water", {{"foam", 0.7}}}});
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("fromModel") == json::array({"shallowColor", "deepColor", "roughness"}));
    REQUIRE(rig.node("cliff")->waterMaterials.size() == 1);
    const scene::WaterSettings& w = rig.node("cliff")->waterMaterials.at(0).settings;
    CHECK(w.shallowColor.g == Approx(0.35f));
    CHECK(w.roughness == Approx(0.12f));
    CHECK(w.splash == 1.0f); // the look's
    CHECK(w.foam == Approx(0.7f)); // and what was given over it
    CHECK(w.flow == Approx(0.8f));

    // It is drawn as water that falls: lanes at the sheet's own speed, and a foot.
    rig.frames();
    const scene::Scene& s = rig.engine.scene();
    REQUIRE(s.waters.size() == 1);
    std::size_t sheets = 0;
    for (const scene::Entity& e : s.entities) {
        if (e.style != scene::MeshStyle::Water) {
            continue;
        }
        ++sheets;
        for (const scene::Vertex& v : s.meshes[e.mesh].vertices) {
            CHECK(v.normal.y == 1.0f);
            CHECK(v.normal.z == Approx(1.0f));
        }
    }
    CHECK(sheets == 1);
    scene::WaterPlungeFinder finder;
    REQUIRE(finder.update(s).size() == 1);

    // From here it is edited as any water is, and the model's colour is not laid on again.
    const auto again = rig.call("scene.set_water", json{{"name", "cliff"}, {"water", {{"shallowColor", {0.2, 0.2, 0.2}}}}});
    REQUIRE(again.success);
    CHECK_FALSE(again.result.contains("fromModel"));
    CHECK(rig.node("cliff")->waterMaterials.at(0).settings.shallowColor.g == Approx(0.2f));
    CHECK(rig.node("cliff")->waterMaterials.at(0).settings.foam == Approx(0.7f));
}

TEST_CASE("only a modelled sheet that slopes is given lanes", "[scene][water][model-water]") {
    scene::MeshData level = scene::makePlane(2.0f, 1);
    CHECK_FALSE(scene::laneModelledSheet(level));
    scene::MeshData lanes = level;
    for (scene::Vertex& v : lanes.vertices) {
        v.normal = {0.6f, 1.5f, 0.8f}; // a path's own: a direction, and a speed
    }
    CHECK_FALSE(scene::laneModelledSheet(lanes));
    scene::MeshData slope = level;
    for (scene::Vertex& v : slope.vertices) {
        v.normal = {0.6f, 0.8f, 0.0f};
    }
    scene::MeshData insideOut = slope;
    for (scene::Vertex& v : insideOut.vertices) {
        v.normal = -v.normal;
    }
    CHECK(scene::laneModelledSheet(slope));
    CHECK(scene::laneModelledSheet(insideOut));
    CHECK(slope.vertices[0].normal == glm::vec3(1.0f, 1.0f, 0.0f));
    CHECK(insideOut.vertices[0].normal == glm::vec3(1.0f, 1.0f, 0.0f));
}

// ---- flow (ADR-3182) ---------------------------------------------------------------------------------------------

TEST_CASE("a stream made from a path flows: its lanes are on the sheet and its speed reaches the surface", "[api][water-flow]") {
    Rig rig("flow");
    const auto r = rig.call("scene.create_water", json{{"name", "brook"},
                                                       {"path", {{0, 0.6, 0}, {10, 0.4, 3}, {20, 0.2, 0}, {30, 0.0, -2}}},
                                                       {"width", 2.5},
                                                       {"flow", 0.8}});
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("flow").get<float>() == Approx(0.8f));
    REQUIRE(r.result.contains("speeds"));
    CHECK(r.result.at("speeds").at("ordinary").get<float>() == Approx(0.8f));
    CHECK(r.result.at("speeds").at("fastest").get<float>() >= 0.8f * 0.95f);
    const scene::CompositionNode* node = rig.node("brook");
    REQUIRE(node != nullptr);
    REQUIRE(node->waterMaterials.size() == 1);
    CHECK(node->waterMaterials[0].settings.flow == Approx(0.8f));
    rig.frames();
    REQUIRE(rig.engine.scene().waters.size() == 1);
    CHECK(rig.engine.scene().waters[0].fastestFlow == Approx(0.8f));
    // The sheet's vertices carry the current: a direction in xz (the still sheet's normals are straight up, with none)
    // pointing on average down the path, which runs toward +x.
    std::size_t waterMeshes = 0;
    glm::vec2 mean(0.0f);
    for (const scene::Entity& e : rig.engine.scene().entities) {
        if (e.style != scene::MeshStyle::Water || e.mesh == scene::kInvalidMesh) {
            continue;
        }
        ++waterMeshes;
        for (const scene::Vertex& v : rig.engine.scene().meshes[e.mesh].vertices) {
            CHECK(glm::length(glm::vec2(v.normal.x, v.normal.z)) == Approx(1.0f).margin(1e-3));
            CHECK(v.normal.y > 0.0f);
            mean += glm::vec2(v.normal.x, v.normal.z);
        }
    }
    REQUIRE(waterMeshes == 1);
    CHECK(glm::normalize(mean).x > 0.9f);
}

TEST_CASE("flow is set, changed and kept, and refused where there is no downstream", "[api][water-flow]") {
    Rig rig("flowset");
    SECTION("a path with no flow runs at the ordinary brook's speed; flow 0 is still") {
        REQUIRE(rig.call("scene.create_water", json{{"name", "a"}, {"path", {{0, 0}, {10, 0}}}, {"width", 2}, {"level", 0}}).success);
        CHECK(rig.node("a")->waterMaterials[0].settings.flow == Approx(0.5f));
        REQUIRE(rig.call("scene.create_water", json{{"name", "b"}, {"path", {{0, 5}, {10, 5}}}, {"width", 2}, {"level", 0}, {"flow", 0}}).success);
        CHECK(rig.node("b")->waterMaterials[0].settings.flow == 0.0f);
        rig.frames();
        CHECK(rig.engine.scene().waters[1].fastestFlow == Approx(0.05f)); // still water's drift
    }
    SECTION("set_water changes the speed, and a new look keeps it") {
        REQUIRE(rig.call("scene.create_water", json{{"name", "a"}, {"path", {{0, 0}, {10, 0}}}, {"width", 2}, {"level", 0}}).success);
        const auto set = rig.call("scene.set_water", json{{"name", "a"}, {"flow", 1.5}});
        INFO(code(set));
        REQUIRE(set.success);
        CHECK(rig.node("a")->waterMaterials[0].settings.flow == Approx(1.5f));
        REQUIRE(rig.call("scene.set_water", json{{"name", "a"}, {"look", "lake"}}).success);
        CHECK(rig.node("a")->waterMaterials[0].settings.flow == Approx(1.5f));
        REQUIRE(rig.call("scene.set_water", json{{"name", "a"}, {"water", {{"flow", 0.3}}}}).success);
        CHECK(rig.node("a")->waterMaterials[0].settings.flow == Approx(0.3f));
    }
    SECTION("each point may carry its own width") {
        const auto r = rig.call("scene.create_water",
                                json{{"name", "c"}, {"path", {{0, 0, 0, 4}, {10, 0, 0, 4}, {20, 0, 0, 2}, {30, 0, 0, 4}, {40, 0, 0, 4}}}});
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(r.result.at("speeds").at("fastest").get<float>() > 1.5f * r.result.at("speeds").at("ordinary").get<float>());
    }
    SECTION("refusals") {
        json pond = pondArgs();
        pond["flow"] = 1.0;
        const auto noPath = rig.call("scene.create_water", pond);
        REQUIRE_FALSE(noPath.success);
        CHECK(code(noPath) == "INVALID_ARGUMENTS");
        const auto tooFast = rig.call("scene.create_water", json{{"name", "a"}, {"path", {{0, 0}, {10, 0}}}, {"width", 2}, {"level", 0}, {"flow", 50}});
        REQUIRE_FALSE(tooFast.success);
        const auto noWidth = rig.call("scene.create_water", json{{"name", "a"}, {"path", {{0, 0, 0}, {10, 0, 0}}}});
        REQUIRE_FALSE(noWidth.success);
    }
    SECTION("a path given downstream first is reported") {
        const auto r = rig.call("scene.create_water", json{{"name", "up"}, {"path", {{0, 0, 0}, {10, 0.5, 0}}}, {"width", 2}});
        REQUIRE(r.success);
        CHECK(r.result.at("warnings").dump().find("upstream") != std::string::npos);
    }
}
