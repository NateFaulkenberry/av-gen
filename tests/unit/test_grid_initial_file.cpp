// A grid's starting values from a file (`initialFile`): how a volume made in an art application (Houdini's
// avgen_export_volume) reaches the engine. The file is raw little-endian float32, `components()` per cell in the grid's
// own storage order (x fastest, then y, then z). A static scalar grid holding it is sampled by a Grid field, and a Grid
// field can be the fog's density (`environment.volumeDensityField`), so the volume renders through the existing march.
//
// Held to the usual contract: the values load exactly; the scene keeps the reference, never the values; save, reopen and
// Save As keep it working; what cannot be loaded is refused with the file named.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "scene/composition.hpp"
#include "spatial/grid_field.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

void writeFloats(const fs::path& file, const std::vector<float>& values) {
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(values.data()), static_cast<std::streamsize>(values.size() * sizeof(float)));
}

// 4 x 3 x 2 cells, cell (i, j, k) = i + 10 j + 100 k.
std::vector<float> ramp() {
    std::vector<float> v;
    for (int k = 0; k < 2; ++k) {
        for (int j = 0; j < 3; ++j) {
            for (int i = 0; i < 4; ++i) {
                v.push_back(static_cast<float>(i + 10 * j + 100 * k));
            }
        }
    }
    return v;
}

json gridJson(const std::string& file) {
    return json{{"name", "cloud"},          {"mode", "scalar"},
                {"resolution", {4, 3, 2}},  {"boundsMin", {-2.0, 0.0, -1.0}},
                {"boundsMax", {2.0, 3.0, 1.0}}, {"initialFile", file}};
}

json sceneWith(const json& grid) {
    return json{{"format", "avgen-scene"}, {"version", 1}, {"name", "vol"}, {"nodes", json::array()},
                {"grids", json::array({grid})}};
}

} // namespace

TEST_CASE("A grid's initialFile fills its starting values, cell for cell", "[spatial][grid-file][adr3145]") {
    const fs::path dir = testsupport::processTempDir() / "grid_file_load";
    fs::remove_all(dir);
    writeFloats(dir / "art/out/cloud.density.f32", ramp());
    assets::AssetRegistry registry{dir};
    auto comp = scene::Composition::fromJson(sceneWith(gridJson("art/out/cloud.density.f32")), registry);
    INFO((comp ? std::string() : comp.error().message));
    REQUIRE(comp.has_value());
    REQUIRE((*comp)->grids().size() == 1);
    const spatial::GridField& g = (*comp)->grids()[0];
    REQUIRE(g.initial.size() == 24);
    CHECK(g.initial[g.index(3, 2, 1)] == 123.0f);
    CHECK(g.initial[g.index(1, 2, 0)] == 21.0f);
    // Sampled as a field would sample it: the centre of cell (3, 2, 1) reads that cell's value.
    spatial::GridField loaded = g;
    loaded.reset();
    CHECK(loaded.sampleScalar(loaded.cellCenter(3, 2, 1)) == 123.0f);
    // The scene keeps the reference, never the values.
    const json saved = (*comp)->toJson();
    const json& gj = saved.at("grids").at(0);
    CHECK(gj.at("initialFile") == "art/out/cloud.density.f32");
    CHECK_FALSE(gj.contains("initial"));
}

TEST_CASE("A grid's initialFile that cannot be loaded is refused, naming the file", "[spatial][grid-file][adr3145]") {
    const fs::path dir = testsupport::processTempDir() / "grid_file_refuse";
    fs::remove_all(dir);
    assets::AssetRegistry registry{dir};
    SECTION("missing") {
        auto comp = scene::Composition::fromJson(sceneWith(gridJson("art/out/none.density.f32")), registry);
        REQUIRE_FALSE(comp.has_value());
        CHECK(comp.error().message.find("none.density.f32") != std::string::npos);
    }
    SECTION("the wrong size for the resolution") {
        std::vector<float> short_ = ramp();
        short_.pop_back();
        writeFloats(dir / "art/out/short.density.f32", short_);
        auto comp = scene::Composition::fromJson(sceneWith(gridJson("art/out/short.density.f32")), registry);
        REQUIRE_FALSE(comp.has_value());
        CHECK(comp.error().message.find("short.density.f32") != std::string::npos);
        CHECK(comp.error().message.find("24") != std::string::npos);
    }
    SECTION("a value that is not a number") {
        std::vector<float> bad = ramp();
        bad[5] = std::numeric_limits<float>::quiet_NaN();
        writeFloats(dir / "art/out/nan.density.f32", bad);
        auto comp = scene::Composition::fromJson(sceneWith(gridJson("art/out/nan.density.f32")), registry);
        REQUIRE_FALSE(comp.has_value());
        CHECK(comp.error().message.find("nan.density.f32") != std::string::npos);
    }
    SECTION("both initial and initialFile") {
        json grid = gridJson("art/out/cloud.density.f32");
        grid["initial"] = ramp();
        auto g = spatial::GridField::fromJson(grid);
        REQUIRE_FALSE(g.has_value());
        CHECK(g.error().message.find("initialFile") != std::string::npos);
    }
}

TEST_CASE("A volume grid survives save, reopen and Save As, with its file carried", "[api][grid-file][adr3145][self-contained]") {
    const fs::path root = fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_gridfile_" + std::to_string(::getpid()));
    fs::remove_all(root);
    const fs::path work = root / "work";
    fs::create_directories(work);
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.writeRoots = {work};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& s = *made;
    s->pump();
    const auto created = s->call("project.create", json{{"path", "vol/"}, {"scene", "empty"}});
    REQUIRE(created.success);
    const fs::path folder = created.result.at("folder").get<std::string>();
    const fs::path project = created.result.at("file").get<std::string>();
    writeFloats(folder / "art/out/cloud.density.f32", ramp());
    const auto patched = s->call(
        "document.patch",
        json{{"document", "scene"},
             {"patch", json::array({{{"op", "add"}, {"path", "/grids"}, {"value", json::array({gridJson("art/out/cloud.density.f32")})}}})}});
    INFO((patched.error ? patched.error->message : std::string()));
    REQUIRE(patched.success);
    const auto grids = [&] { return engine.composition()->grids(); };
    REQUIRE(grids().size() == 1);
    REQUIRE(grids()[0].initial.size() == 24);
    REQUIRE(s->call("project.save", json::object()).success);
    const auto reopened = s->call("project.open", json{{"path", project.string()}, {"ifDirty", "discard"}});
    INFO((reopened.error ? reopened.error->message : std::string()));
    REQUIRE(reopened.success);
    REQUIRE(grids().size() == 1);
    CHECK(grids()[0].initial[grids()[0].index(3, 2, 1)] == 123.0f);
    const fs::path fork = work / "Fork";
    const auto forked = s->call("project.save_as", json{{"path", fork.string() + "/"}});
    INFO((forked.error ? forked.error->message : std::string()));
    REQUIRE(forked.success);
    std::ifstream in(fork / "Fork.scene.json");
    const json scene = json::parse(in);
    const std::string file = scene.at("grids").at(0).at("initialFile").get<std::string>();
    INFO(file);
    CHECK(fs::exists(fork / file));
    const auto openFork =
        s->call("project.open", json{{"path", forked.result.at("file").get<std::string>()}, {"ifDirty", "discard"}});
    INFO((openFork.error ? openFork.error->message : std::string()));
    REQUIRE(openFork.success);
    REQUIRE(grids().size() == 1);
    REQUIRE(grids()[0].initial.size() == 24);
    s.reset();
    fs::remove_all(root);
}
