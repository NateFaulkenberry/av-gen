// The round-trip template for a new scene block (115 Agent 4; Stage A report section 3.4).
//
// One function, `checkSceneBlockRoundTrip`, holds what every new block owes before it merges, so Agent 2's and
// Agent 3's blocks are checked by the same rules rather than by whatever each author thought to test:
//
//   1. the block is in the generated scene schema (`schemas/avgen-scene.schema.json`), or the case SKIPS saying so --
//      which is how the templates for blocks that have not landed are written down now and start running the day the
//      key appears, with no edit here;
//   2. a scene carrying the block loads, and saving it writes the block;
//   3. a save is a fixed point: load, save, load, save -- the two saves are equal byte for byte;
//   4. every authored non-default value the caller names survives, at its JSON pointer (a block that saves only its
//      defaults passes 2 and 3 and loses the scene);
//   5. a scene WITHOUT the block saves no such key: absent is not "empty" and not zero (the class of the "a save
//      drops 94 parameters" and "an app save removed two keys" defects, found by diffing top-level keys).
//
// Engine round-trips through `Engine::saveProject` (parameters, routes) are the owning agent's tests; this is the scene
// document's half, through `Composition::toJson`, the code every save goes through.

#include "assets/asset_registry.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

json readJson(const fs::path& p) {
    std::ifstream in(p);
    REQUIRE(in.good());
    return json::parse(in);
}

// Whether the generated scene schema mentions the block's name at all. A text test on purpose: a top-level key, a key
// inside `environment` and an effect kind in the effect library's enum are all "landed" the same way -- the schema is
// generated from the parsers' key tables (ADR-2152), so a name in it is a name a parser reads.
bool schemaMentions(const std::string& name) {
    static const std::string schema = [] {
        std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "schemas/avgen-scene.schema.json");
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }();
    return schema.find("\"" + name + "\"") != std::string::npos;
}

json saveOf(const json& doc, const fs::path& base) {
    assets::AssetRegistry registry{base};
    auto loaded = scene::Composition::fromJson(doc, registry);
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded.has_value());
    return (*loaded)->toJson();
}

// `block`: the JSON pointer of the block in the scene document ("/crowd", "/environment/volumetricLight", or one
// element of an array, "/effects/0"); `name`: what the schema must mention. `values`: (pointer inside the block, the
// authored value it must still hold after a save).
void checkSceneBlockRoundTrip(const std::string& name, const std::string& block, const json& sceneWithBlock,
                              const fs::path& base, const std::vector<std::pair<std::string, json>>& values) {
    if (!schemaMentions(name)) {
        SKIP("the scene block '" << name << "' is not on main yet (not in schemas/avgen-scene.schema.json); this "
                                     "template runs the day it lands");
    }
    const json::json_pointer at(block);
    REQUIRE(sceneWithBlock.contains(at));
    const json first = saveOf(sceneWithBlock, base);
    INFO("saved top-level keys: " << [&] {
        std::string k;
        for (const auto& [key, v] : first.items()) {
            k += key + " ";
        }
        return k;
    }());
    REQUIRE(first.contains(at));
    const json second = saveOf(first, base);
    CHECK(second.dump() == first.dump());
    for (const auto& [pointer, expected] : values) {
        INFO(block << pointer);
        const json::json_pointer p(pointer);
        REQUIRE(first.at(at).contains(p));
        CHECK(first.at(at).at(p) == expected);
    }
    json without = sceneWithBlock;
    without.at(at.parent_pointer()).erase(at.back());
    const json bare = saveOf(without, base);
    CHECK_FALSE(bare.contains(at));
}

} // namespace

TEST_CASE("scene block round trip: crowd (the Integration Lab's e01 block)", "[scene][roundtrip][crowd][adr2230]") {
    const fs::path dir = fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/labs/integration";
    json doc = readJson(dir / "e01-crowd-in-light.scene.json");
    checkSceneBlockRoundTrip("crowd", "/crowd", doc, dir,
                             {{"/groups/0/name", "north"},
                              {"/groups/1/seed", 2302},
                              {"/walls/0/height", 4.0},
                              {"/schedule/1/at", 3.0}});
}

TEST_CASE("scene block round trip: environment.volumetricLight (volumetrics B0/B1, ADR-2210)",
          "[scene][roundtrip][volumetrics][adr2230]") {
    // The committed Volumetric Lighting Lab's first environment, as authored: its block must survive a save untouched.
    const fs::path dir = fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/labs/volumetric";
    const json doc = readJson(dir / "e01-light-shafts.scene.json");
    checkSceneBlockRoundTrip("volumetricLight", "/environment/volumetricLight", doc, dir,
                             {{"/enabled", true}, {"/distance", 160.0}});
}

// DORMANT, hidden: it would skip on every run until the scene schema names the fogVolume effect kind, and a case that
// always skips is what the gate's skip-count rule exists to catch, so it is hidden rather than budgeted for
// (orchestrator, 2026-11-28). The commit that lands fogVolume (volumetrics B3) removes `[.dormant]` and makes it a
// normal case; until then `avgen_tests "[.dormant]"` runs it and reports the skip with its reason.
TEST_CASE("scene block round trip: a fogVolume effect (Agent 2; dormant until the kind lands)",
          "[scene][roundtrip][volumetrics][adr2230][.dormant]") {
    // A local volume is an effect-library kind (report section 6.4), so its block is one element of `effects`.
    json doc = {{"format", "avgen-scene"}, {"version", 1}, {"name", "rt"}, {"nodes", json::array()},
                {"effects", json::array({{{"kind", "fogVolume"}, {"shape", "box"}, {"size", {8, 4, 8}},
                                          {"density", 0.1}}})}};
    checkSceneBlockRoundTrip("fogVolume", "/effects/0", doc, fs::path(AVGEN_SOURCE_DIR), {{"/density", 0.1}});
}
