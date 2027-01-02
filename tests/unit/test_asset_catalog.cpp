#include "assets/asset_catalog.hpp"
#include "assets/asset_registry.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
using namespace avgen;

TEST_CASE("asset catalog distinguishes built-in and project assets", "[assets][catalog]") {
    const fs::path root = fs::temp_directory_path() / "avgen_asset_catalog_test";
    fs::remove_all(root);
    fs::create_directories(root / "builtin" / "models");
    fs::create_directories(root / "project" / "assets" / "models");
    std::ofstream(root / "builtin" / "models" / "tree.glb") << "fixture";
    std::ofstream(root / "project" / "assets" / "models" / "custom.glb") << "fixture";
    std::ofstream(root / "project" / "assets" / "moon.hdr") << "fixture";
    fs::create_directories(root / "project" / "renders");
    std::ofstream(root / "project" / "renders" / "a.png.avgen-render.json") << "{}"; // the record of a render: no asset
    std::ofstream(root / "project" / "assets" / "manifest.json")
        << R"({"format":"avgen-project-assets","version":1,"assets":[{"id":"asset://project/models/custom-identity","type":"model","path":"assets/models/custom.glb","sha256":"fixture"}]})";

    const auto records = assets::catalogAssets({root / "builtin", root / "project"}, root / "project");
    REQUIRE(records.has_value());
    REQUIRE(records->size() == 3);
    const auto find = [&](const std::string& name) -> const assets::AssetRecord* {
        for (const auto& record : *records) {
            if (record.name == name) return &record;
        }
        return nullptr;
    };
    REQUIRE(find("tree") != nullptr);
    REQUIRE(find("custom") != nullptr);
    REQUIRE(find("moon") != nullptr);
    CHECK(find("tree")->source == assets::AssetSource::Builtin);
    CHECK(find("custom")->source == assets::AssetSource::Project);
    CHECK(find("moon")->type == "environment");
    // ADR-2156: one id. A project asset's is what its path says (a manifest's own spelling is not kept), and
    // a file outside the project's assets folder is named by its path, which every tool accepts.
    CHECK(find("custom")->id == "asset://project/models/custom.glb");
    CHECK(find("moon")->id == "asset://project/moon.hdr");
    CHECK(find("tree")->id == fs::weakly_canonical(root / "builtin" / "models" / "tree.glb").string());

    const auto matches = assets::searchAssets(*records, "custom");
    REQUIRE(matches.size() == 1);
    CHECK(matches.front().id == find("custom")->id);
    fs::remove_all(root);
}

TEST_CASE("asset catalog search is case-insensitive and bounded", "[assets][catalog]") {
    const fs::path root = fs::temp_directory_path() / "avgen_asset_catalog_search";
    fs::remove_all(root);
    fs::create_directories(root / "assets");
    for (const char* name : {"Fern.glb", "Rock.glb", "Fungus.png"}) {
        std::ofstream(root / "assets" / name) << "fixture";
    }
    const auto records = assets::catalogAssets({root / "assets"}, {}, 2);
    REQUIRE(records.has_value());
    CHECK(records->size() == 2);
    const auto matches = assets::searchAssets(*records, "FERN", 1);
    CHECK(matches.size() <= 1);
    fs::remove_all(root);
}

// ADR-2699: the walk stops at its limit, and Studio passes the project folder after thousands of shipped and external
// files. Walked last, the project's own assets were cut off and Inspect's "This project" listed nothing.
TEST_CASE("asset catalog keeps the project's own assets when the limit cuts the walk", "[assets][catalog]") {
    const fs::path root = fs::temp_directory_path() / "avgen_asset_catalog_project_first";
    fs::remove_all(root);
    fs::create_directories(root / "builtin" / "models");
    fs::create_directories(root / "project" / "assets" / "models");
    for (const char* name : {"a.glb", "b.glb", "c.glb", "d.glb"}) {
        std::ofstream(root / "builtin" / "models" / name) << "fixture";
    }
    std::ofstream(root / "project" / "assets" / "models" / "mine.glb") << "fixture";

    const auto records = assets::catalogAssets({root / "builtin", root / "project"}, root / "project", 3);
    REQUIRE(records.has_value());
    bool mine = false;
    for (const auto& r : *records) {
        mine = mine || (r.name == "mine" && r.source == assets::AssetSource::Project);
    }
    CHECK(mine);

    // Never wider than the roots given: a project folder no root covers is not walked.
    const auto unauthorised = assets::catalogAssets({root / "builtin"}, root / "project", 10);
    REQUIRE(unauthorised.has_value());
    for (const auto& r : *unauthorised) {
        CHECK(r.source != assets::AssetSource::Project);
    }
    fs::remove_all(root);
}

// The project's song is in <project>/audio/, outside assets/: the limit must not cut that either.
TEST_CASE("asset catalog keeps all of the project's own files when the limit cuts the walk", "[assets][catalog]") {
    const fs::path root = fs::temp_directory_path() / "avgen_asset_catalog_project_whole";
    fs::remove_all(root);
    fs::create_directories(root / "builtin" / "models");
    fs::create_directories(root / "project" / "assets" / "models");
    fs::create_directories(root / "project" / "audio");
    for (const char* name : {"a.glb", "b.glb", "c.glb", "d.glb"}) {
        std::ofstream(root / "builtin" / "models" / name) << "fixture";
    }
    std::ofstream(root / "project" / "assets" / "models" / "mine.glb") << "fixture";
    std::ofstream(root / "project" / "audio" / "song.wav") << "fixture";

    bool cut = false;
    const auto records = assets::catalogAssets({root / "builtin", root / "project"}, root / "project", 3, &cut);
    REQUIRE(records.has_value());
    CHECK(cut);
    CHECK(records->size() == 3); // the two of the project, and one of the rest: nothing is counted twice
    bool song = false;
    for (const auto& r : *records) {
        song = song || (r.name == "song" && r.source == assets::AssetSource::Project);
    }
    CHECK(song);
    REQUIRE(assets::catalogAssets({root / "builtin", root / "project"}, root / "project", 100, &cut).has_value());
    CHECK_FALSE(cut);
    fs::remove_all(root);
}

TEST_CASE("asset registry resolves stable project and builtin IDs", "[assets][registry]") {
    assets::AssetRegistry registry("/tmp/avgen-registry-root");
    CHECK(registry.resolve("asset://project/models/tree.glb") ==
        std::filesystem::path("/tmp/avgen-registry-root/assets/models/tree.glb"));
    CHECK(registry.resolve("asset://builtin/models/tree.glb") ==
        std::filesystem::path("/tmp/avgen-registry-root/models/tree.glb"));
    CHECK(registry.resolve("models/tree.glb") ==
        std::filesystem::path("/tmp/avgen-registry-root/models/tree.glb"));
        CHECK(registry.assetId("/tmp/avgen-registry-root/assets/models/tree.glb") ==
            "asset://project/models/tree.glb");
        CHECK(registry.assetId("/tmp/avgen-registry-root/models/tree.glb").empty());
}

TEST_CASE("asset catalog leaves autosave's recovery copies and earlier versions out", "[assets][catalog][autosave]") {
    const fs::path root = fs::temp_directory_path() / "avgen_asset_catalog_recovery";
    fs::remove_all(root);
    fs::create_directories(root / ".avgen" / "history" / "2026-12-26 10.00.00 saved");
    std::ofstream(root / "show.scene.json") << "{}";
    std::ofstream(root / "show.recovery.json") << "{}";
    std::ofstream(root / ".avgen" / "history" / "2026-12-26 10.00.00 saved" / "show.scene.json") << "{}";
    const auto records = assets::catalogAssets({root}, root);
    REQUIRE(records.has_value());
    REQUIRE(records->size() == 1);
    CHECK(records->front().name.find("recovery") == std::string::npos);
    CHECK_FALSE(assets::recordForFile(root / "show.recovery.json", root, nullptr).has_value());
    fs::remove_all(root);
}
