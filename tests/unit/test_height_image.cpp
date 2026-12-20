// A terrain's `heightImage` is the ground (ADR-3143). `world.heightImage` was parsed, saved and blended in
// `WorldMap::height` for a long time while nothing ever read the file: a scene that named one got the noise layers and
// no complaint. These cases hold the whole path from the scene file to every reader of the ground:
//
//   1. a 16-bit PNG in the project becomes the terrain's height, at the formula the picture says (the picture is a
//      known tilted plane, so every height is arithmetic), with row 0 at -Z and column 0 at -X;
//   2. the readers the brief named all see it: the terrain query (camera `followClearance`, placement, crowd grid),
//      the slope the materials blend on, the normalised altitude biomes and ecology select by (which needs the map
//      measured again with the image in place), and the height bake the fog follows;
//   3. an EXR (float) carries the same heights exactly; the file is read relative to the project;
//   4. a file that cannot be read refuses the load, naming the file, instead of falling back to the noise;
//   5. a save keeps the keys and a reload gives the same ground;
//   6. `document.schema` lists the keys, with their ranges and the orientation.

#include "api/describe.hpp"
#include "assets/asset_registry.hpp"
#include "assets/exr.hpp"
#include "core/time.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "support/height_png.hpp"
#include "support/temp_dir.hpp"
#include "world/terrain_query.hpp"
#include "world/world_map.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kSide = 64;
constexpr float kBase = 5.0f;
constexpr float kRange = 40.0f;
constexpr float kHalf = 100.0f; // the world is 200 m square

// The picture: half the value from west to east (column), half from north to south (row). Row 0 is -Z.
double tilt(std::uint32_t x, std::uint32_t y) {
    return 0.5 * (static_cast<double>(x) / (kSide - 1)) + 0.5 * (static_cast<double>(y) / (kSide - 1));
}
float expectedHeight(float x, float z) {
    return kBase + kRange * (0.5f * (x + kHalf) / (2.0f * kHalf) + 0.5f * (z + kHalf) / (2.0f * kHalf));
}

json sceneWith(const std::string& image, bool withImage = true) {
    json world{{"name", "hf"}, {"seed", 1u}, {"size", {2 * kHalf, 2 * kHalf}}, {"baseHeight", kBase}, {"layers", json::array()},
               {"features", json::array()}};
    if (withImage) {
        world["heightImage"] = image;
        world["imageHeight"] = kRange;
        world["imageBlend"] = 1.0;
    }
    return json{{"format", "avgen-scene"},
                {"version", 1},
                {"name", "hf"},
                {"nodes", json::array({json{{"name", "ground"},
                                            {"kind", "terrain"},
                                            {"terrain", {{"chunkSize", 50.0}, {"resolution", 8}, {"lodLevels", 1}}},
                                            {"world", world}}})}};
}

struct Loaded {
    assets::AssetRegistry registry;
    std::unique_ptr<scene::Composition> comp;
    params::ParameterSet params;
    params::Modulator modulator;
    explicit Loaded(const fs::path& dir) : registry(dir) {}
};

std::unique_ptr<Loaded> load(const fs::path& dir, const json& doc) {
    auto out = std::make_unique<Loaded>(dir);
    auto comp = scene::Composition::fromJson(doc, out->registry);
    const std::string why = comp.has_value() ? std::string() : comp.error().message;
    INFO(why);
    REQUIRE(comp.has_value());
    out->comp = std::move(*comp);
    out->comp->attach(out->params, out->modulator);
    FrameTime t;
    t.renderTime = 0.0;
    out->comp->update(t);
    return out;
}

fs::path projectDir(const char* name) {
    const fs::path dir = testsupport::processTempDir() / name;
    fs::remove_all(dir);
    fs::create_directories(dir / "art");
    return dir;
}

} // namespace

TEST_CASE("a terrain's 16-bit height image is the ground every reader sees", "[terrain][height-image][composition]") {
    const fs::path dir = projectDir("height_image_png");
    testsupport::writeHeightPng16(dir / "art/hf.png", kSide, kSide, tilt);
    auto s = load(dir, sceneWith("art/hf.png"));
    const scene::CompositionNode* node = s->comp->findNode("ground");
    REQUIRE(node != nullptr);
    REQUIRE(node->worldMap.image != nullptr);
    CHECK(node->worldMap.image->width == kSide);

    const world::TerrainQuery q = s->comp->terrainQuery();
    REQUIRE(q.valid());
    for (const glm::vec2 p : {glm::vec2(-100.0f, -100.0f), glm::vec2(100.0f, -100.0f), glm::vec2(-100.0f, 100.0f),
                              glm::vec2(100.0f, 100.0f), glm::vec2(0.0f, 0.0f), glm::vec2(-63.0f, 41.0f),
                              glm::vec2(77.0f, -12.5f)}) {
        INFO("at " << p.x << ", " << p.y);
        // Heights, the query (camera floor, placement, crowd grid read it): the picture's arithmetic to a few mm
        // (a 64-pixel picture is bilinear, and a tilted plane is exactly linear).
        CHECK(q.heightAt(p) == Approx(expectedHeight(p.x, p.y)).margin(0.02));
        CHECK(q.surfaceAt(p) == Approx(expectedHeight(p.x, p.y)).margin(0.02));
    }
    // West is low and north is low: row 0 is -Z, column 0 is -X.
    CHECK(q.heightAt({-100.0f, -100.0f}) < q.heightAt({100.0f, -100.0f}));
    CHECK(q.heightAt({-100.0f, -100.0f}) < q.heightAt({-100.0f, 100.0f}));

    // Materials blend on slope and biomes on altitude, from the same sample.
    const world::Sample low = node->worldMap.sample({-95.0f, -95.0f});
    const world::Sample high = node->worldMap.sample({95.0f, 95.0f});
    const float slope = 1.0f - 1.0f / std::sqrt(1.0f + 2.0f * 0.1f * 0.1f); // 40 m * 0.5 over 200 m, on both axes
    CHECK(low.slope == Approx(slope).margin(2e-3));
    CHECK(high.slope == Approx(slope).margin(2e-3));
    CHECK(low.altitude < 0.1f);   // the height range was measured with the image in place
    CHECK(high.altitude > 0.9f);
    CHECK(node->worldMap.sampledMaxHeight > 40.0f);
    CHECK(node->worldMap.sampledMinHeight < 8.0f);

    // The fog follows the ground: the bake the scene carries is the image.
    const world::TerrainGround& ground = s->comp->scene().terrainGround;
    REQUIRE(ground.valid());
    CHECK(ground.groundAt({-60.0f, 30.0f}) == Approx(expectedHeight(-60.0f, 30.0f)).margin(0.05));
    CHECK(ground.groundAt({90.0f, 90.0f}) == Approx(expectedHeight(90.0f, 90.0f)).margin(0.05));
}

TEST_CASE("a terrain's float EXR height image carries the heights exactly", "[terrain][height-image][composition]") {
    const fs::path dir = projectDir("height_image_exr");
    std::vector<float> rgba;
    for (std::uint32_t y = 0; y < kSide; ++y) {
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const auto v = static_cast<float>(tilt(x, y));
            rgba.insert(rgba.end(), {v, v, v, 1.0f});
        }
    }
    REQUIRE(assets::writeExr(dir / "art/hf.exr", kSide, kSide, rgba, false).has_value());
    auto s = load(dir, sceneWith("art/hf.exr"));
    const world::TerrainQuery q = s->comp->terrainQuery();
    REQUIRE(q.valid());
    CHECK(q.heightAt({-63.0f, 41.0f}) == Approx(expectedHeight(-63.0f, 41.0f)).margin(1e-3));
    CHECK(q.heightAt({100.0f, 100.0f}) == Approx(kBase + kRange).margin(1e-3));
}

TEST_CASE("a height image that cannot be read refuses the load and names the file", "[terrain][height-image][composition]") {
    const fs::path dir = projectDir("height_image_missing");
    assets::AssetRegistry registry(dir);
    auto missing = scene::Composition::fromJson(sceneWith("art/nope.png"), registry);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().message.find("nope.png") != std::string::npos);
    CHECK(missing.error().message.find("heightImage") != std::string::npos);

    std::ofstream(dir / "art/junk.png") << "this is not a picture";
    auto junk = scene::Composition::fromJson(sceneWith("art/junk.png"), registry);
    REQUIRE_FALSE(junk.has_value());
    CHECK(junk.error().message.find("junk.png") != std::string::npos);
}

TEST_CASE("a saved terrain keeps its height image keys and reloads to the same ground", "[terrain][height-image][composition]") {
    const fs::path dir = projectDir("height_image_save");
    testsupport::writeHeightPng16(dir / "art/hf.png", kSide, kSide, tilt);
    auto first = load(dir, sceneWith("art/hf.png"));
    const json saved = first->comp->toJson();
    const json& world = saved.at("nodes").at(0).at("world");
    CHECK(world.at("heightImage") == "art/hf.png");
    CHECK(world.at("imageHeight").get<float>() == Approx(kRange));
    CHECK(world.at("imageBlend").get<float>() == Approx(1.0f));
    CHECK(world.at("baseHeight").get<float>() == Approx(kBase));
    auto second = load(dir, saved);
    CHECK(second->comp->terrainQuery().heightAt({33.0f, -71.0f}) ==
          first->comp->terrainQuery().heightAt({33.0f, -71.0f}));
    // With the image off the same node falls back to its noise layers (none here): flat at the base.
    auto flat = load(dir, sceneWith("", false));
    CHECK(flat->comp->terrainQuery().heightAt({33.0f, -71.0f}) == Approx(kBase).margin(1e-3));
}

TEST_CASE("document.schema describes a terrain's height image keys", "[terrain][height-image][api][schema]") {
    const json schema = api::sceneSchema();
    const json defs = schema.at("$defs");
    json world;
    for (const json& form : defs.at("node").at("anyOf")) {
        if (form.at("properties").contains("world")) {
            world = form.at("properties").at("world");
        }
    }
    REQUIRE_FALSE(world.is_null());
    const json& props = world.at("properties");
    for (const char* key : {"heightImage", "imageHeight", "imageBlend", "baseHeight", "size"}) {
        CHECK(props.contains(key));
    }
    CHECK(props.at("heightImage").at("description").get<std::string>().find("-Z") != std::string::npos);
    CHECK(props.at("imageBlend").at("maximum").get<double>() == 1.0);
}
