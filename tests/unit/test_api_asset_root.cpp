// ADR-2208 (contract 4.1 §2, §4): the asset root as session.info.project and project.get_state report it.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

TEST_CASE("the asset root: reported in session.info and project.get_state, missing and degraded honestly",
          "[api][assets][adr2208]") {
    const fs::path root = testsupport::processTempDir() / "asset_root_report";
    fs::remove_all(root);
    fs::create_directories(root);
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.readRoots = {root};
    o.permissions.writeRoots = {root};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& s = *made;
    s->pump();

    // no project: nulls and "none", not degraded
    auto info = s->call("session.info", json::object());
    REQUIRE(info.success);
    CHECK(info.result.at("project").at("assetRoot").is_null());
    CHECK(info.result.at("project").at("assetRootState") == "none");
    CHECK(info.result.at("project").at("degraded") == false);

    REQUIRE(s->call("project.create", json{{"path", "P/P.json"}, {"scene", "empty"}}).success);
    const fs::path folder = fs::weakly_canonical(root / "P");
    const auto canon = [](const json& v) { return fs::weakly_canonical(fs::path(v.get<std::string>())); };
    info = s->call("session.info", json::object());
    const json& p = info.result.at("project");
    CHECK(canon(p.at("projectFolder")) == folder);
    CHECK(canon(p.at("assetRoot")) == folder / "assets");
    CHECK(p.at("assetRootState") == "ok"); // project.create writes assets/manifest.json
    CHECK(p.at("degraded") == false);
    CHECK(p.at("unresolvedCount") == 0);

    // project.get_state carries the same object
    const auto state = s->call("project.get_state", json::object());
    REQUIRE(state.success);
    CHECK(state.result.at("assetRoot") == p.at("assetRoot"));
    CHECK(state.result.at("assetRootState") == "ok");

    // the store gone: missing, and the project is degraded
    fs::remove_all(folder / "assets");
    info = s->call("session.info", json::object());
    CHECK(info.result.at("project").at("assetRootState") == "missing");
    CHECK(info.result.at("project").at("degraded") == true);
    s->close();
    fs::remove_all(root);
}

TEST_CASE("an older project with no asset manifest still opens and imports; the first import starts the store",
          "[api][assets][adr2208]") {
    const fs::path root = testsupport::processTempDir() / "asset_root_legacy";
    fs::remove_all(root);
    fs::create_directories(root / "in");
    const fs::path glb = testsupport::writeTriangleGlb("asset_root_legacy");
    fs::copy_file(glb, root / "in" / "tree.glb", fs::copy_options::overwrite_existing);
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.readRoots = {root};
    o.permissions.writeRoots = {root};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& s = *made;
    s->pump();
    REQUIRE(s->call("project.create", json{{"path", "Old/Old.json"}, {"scene", "empty"}}).success);
    const fs::path folder = root / "Old";
    // what a project made before ADR-2208 looks like: no assets/ at all
    fs::remove_all(folder / "assets");
    REQUIRE(s->call("project.close", json{{"ifDirty", "discard"}}).success);

    const auto opened = s->call("project.open", json{{"path", (folder / "Old.json").string()}});
    INFO(opened.toWire().dump());
    REQUIRE(opened.success);
    auto info = s->call("session.info", json::object());
    CHECK(info.result.at("project").at("assetRootState") == "missing");
    CHECK(info.result.at("project").at("degraded") == true);
    CHECK_FALSE(fs::exists(folder / "assets")); // opening never writes

    const auto imported = s->call("asset.import", json{{"file", (root / "in" / "tree.glb").string()}});
    INFO(imported.toWire().dump());
    REQUIRE(imported.success);
    CHECK(fs::exists(folder / "assets" / "models" / "tree.glb"));
    CHECK(fs::exists(folder / "assets" / "manifest.json"));
    info = s->call("session.info", json::object());
    CHECK(info.result.at("project").at("assetRootState") == "ok");
    CHECK(info.result.at("project").at("degraded") == false);
    s->close();
    fs::remove(glb);
    fs::remove_all(root);
}
