// The city lattice (ADR-100). Planning knows nothing about assets, which is the whole point of
// separating it: the properties that make a lattice a *street* rather than a pattern can be checked
// exhaustively here, with no library, no device and no mesh.

#include "world/city.hpp"
#include "core/time.hpp"
#include <unistd.h>
#include <fstream>
#include "scene/composition.hpp"
#include <cmath>
#include <filesystem>
#include <algorithm>
#include "assets/asset_library.hpp"
#include "assets/gltf_loader.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <map>
#include <set>

using namespace avgen;
using Catch::Matchers::WithinAbs;

namespace {

world::CityPlan planOrFail(const world::CitySettings& settings) {
    auto plan = world::planCity(settings);
    INFO((plan ? std::string{} : plan.error().message));
    REQUIRE(plan.has_value());
    return *plan;
}

} // namespace

TEST_CASE("A plan covers the extent its settings describe", "[world][city]") {
    world::CitySettings s;
    s.blocksX = 3;
    s.blocksZ = 2;
    s.blockCells = 4;
    s.roadCells = 1;
    s.moduleSize = 8.0f;
    const world::CityPlan plan = planOrFail(s);

    // A road on each side of every block, shared between neighbours: 3 blocks of 4 with 4 roads.
    CHECK(plan.width == 3 * 5 + 1);
    CHECK(plan.depth == 2 * 5 + 1);
    CHECK(plan.cells.size() == static_cast<std::size_t>(plan.width) * plan.depth);
    CHECK_THAT(s.extentX(), WithinAbs(static_cast<float>(plan.width) * 8.0f, 1e-3f));

    // The city is centred on the origin, so a shot framed at 0,0 is framed at the city.
    const glm::vec3 first = plan.centreOf({0, 0});
    const glm::vec3 last = plan.centreOf({plan.width - 1, plan.depth - 1});
    CHECK_THAT(first.x + last.x, WithinAbs(0.0f, 1e-3f));
    CHECK_THAT(first.z + last.z, WithinAbs(0.0f, 1e-3f));
    // Adjacent cells are exactly one module apart, which is what makes tiles adjoin rather than
    // overlap or leave a seam.
    CHECK_THAT(plan.centreOf({1, 0}).x - first.x, WithinAbs(8.0f, 1e-3f));
}

TEST_CASE("Every road runs unbroken from one edge of the city to the other", "[world][city]") {
    // The property that makes this a street network and not a texture. A road band that stopped
    // halfway would look plausible from above and be impossible to drive or walk along, which is
    // exactly the kind of wrong that survives until somebody follows it.
    world::CitySettings s;
    s.blocksX = 4;
    s.blocksZ = 3;
    s.blockCells = 3;
    const world::CityPlan plan = planOrFail(s);

    // Which rows and columns are roads has to be read from a line that crosses the *blocks*, not
    // from the edge: row 0 is itself a road, so every cell in it is carriageway and inferring road
    // columns from it would call every column a road. (That was this test's own first bug.)
    const int insideBlockZ = s.roadCells + 1;
    const int insideBlockX = s.roadCells + 1;
    std::size_t columns = 0;
    for (int x = 0; x < plan.width; ++x) {
        if (!plan.isCarriageway({x, insideBlockZ})) {
            continue;
        }
        ++columns;
        for (int z = 0; z < plan.depth; ++z) {
            INFO("column " << x << " breaks at z=" << z << " (" << world::cellKindName(plan.kindAt({x, z})) << ")");
            CHECK(plan.isCarriageway({x, z}));
        }
    }
    std::size_t rows = 0;
    for (int z = 0; z < plan.depth; ++z) {
        if (!plan.isCarriageway({insideBlockX, z})) {
            continue;
        }
        ++rows;
        for (int x = 0; x < plan.width; ++x) {
            INFO("row " << z << " breaks at x=" << x);
            CHECK(plan.isCarriageway({x, z}));
        }
    }
    // One road per block edge, shared, plus the far side.
    CHECK(columns == static_cast<std::size_t>(s.blocksX + 1));
    CHECK(rows == static_cast<std::size_t>(s.blocksZ + 1));
}

TEST_CASE("A building never stands in the road, and fronts it across a footway", "[world][city]") {
    // This test used to say "never flush against one", and a plot touching a carriageway failed it.
    // That was right while a block spent a whole cell on its pavement ring. It is wrong now: a
    // frontage plot *does* touch the carriageway, because it shares its cell with the footway and
    // the building on it is set back behind that. A building fronting a street across a pavement is
    // what a street is.
    //
    // What survives is the claim that actually matters: no building ever stands *in* the road. And
    // it gains one -- a plot beside a carriageway must be marked as frontage, since that flag is
    // what sets the building back. An unmarked plot there would be a house in the traffic.
    world::CitySettings s;
    s.blocksX = 3;
    s.blocksZ = 3;
    s.blockCells = 4;
    s.plazaFraction = 0.0f; // every block built on, so the check has the most to catch
    const world::CityPlan plan = planOrFail(s);

    std::size_t plots = 0;
    std::size_t fronting = 0;
    for (int z = 0; z < plan.depth; ++z) {
        for (int x = 0; x < plan.width; ++x) {
            if (plan.kindAt({x, z}) != world::CellKind::Plot) {
                continue;
            }
            ++plots;
            INFO("plot at " << x << "," << z);
            // Never in the road.
            CHECK_FALSE(plan.isCarriageway({x, z}));
            // And if it is beside one, it is frontage and therefore set back.
            const bool besideRoad =
                plan.isCarriageway({x - 1, z}) || plan.isCarriageway({x + 1, z}) ||
                plan.isCarriageway({x, z - 1}) || plan.isCarriageway({x, z + 1});
            if (besideRoad) {
                INFO("a plot beside a carriageway must carry the footway");
                CHECK(plan.at({x, z}).frontage);
                ++fronting;
            }
        }
    }
    CHECK(plots > 0);   // a city with no buildings would pass every check above
    CHECK(fronting > 0); // and one with no street frontage would pass the new half of it

    // The negative control for the whole arrangement: with the footway given a cell of its own, no
    // plot touches a carriageway at all, which is what this test asserted before.
    world::CitySettings ringed = s;
    ringed.footwayMetres = 0.0f;
    const world::CityPlan withRing = planOrFail(ringed);
    for (int z = 0; z < withRing.depth; ++z) {
        for (int x = 0; x < withRing.width; ++x) {
            if (withRing.kindAt({x, z}) != world::CellKind::Plot) {
                continue;
            }
            INFO("plot at " << x << "," << z << " with a pavement ring");
            CHECK_FALSE(withRing.isCarriageway({x - 1, z}));
            CHECK_FALSE(withRing.isCarriageway({x + 1, z}));
            CHECK_FALSE(withRing.isCarriageway({x, z - 1}));
            CHECK_FALSE(withRing.isCarriageway({x, z + 1}));
        }
    }
    CHECK(withRing.countOf(world::CellKind::Pavement) > 0);
}

TEST_CASE("Every carriageway has somewhere to walk beside it", "[world][city]") {
    // Where people walk. A road with no footway anywhere along it is a road nobody can use, and the
    // navigation work downstream has nothing to prefer.
    //
    // A footway is no longer always a cell of its own. It is either a `Pavement` cell -- a block that
    // spends a ring on it -- or a frontage plot, which carries the footway in front of its building.
    // The property is about walkable ground beside a road, so it asks for that, not for a cell kind.
    const auto walkable = [](const world::CityPlan& plan, glm::ivec2 c) {
        const world::CityCell cell = plan.at(c);
        return cell.kind == world::CellKind::Pavement ||
               (cell.kind == world::CellKind::Plot && cell.frontage) ||
               cell.kind == world::CellKind::Plaza;
    };

    for (const float footway : {2.48f, 0.0f}) {
        world::CitySettings s;
        s.plazaFraction = 0.0f;
        s.footwayMetres = footway;
        const world::CityPlan plan = planOrFail(s);
        INFO("footwayMetres = " << footway);

        // Every carriageway cell has walkable ground orthogonally beside it, or is a junction
        // hemmed in by other carriageway -- the middle of a crossroads has no kerb and wants none.
        std::size_t checked = 0;
        for (int z = 0; z < plan.depth; ++z) {
            for (int x = 0; x < plan.width; ++x) {
                if (!plan.isCarriageway({x, z})) {
                    continue;
                }
                bool beside = false;
                bool allRoad = true;
                for (const glm::ivec2 step : {glm::ivec2{1, 0}, glm::ivec2{-1, 0}, glm::ivec2{0, 1},
                                              glm::ivec2{0, -1}}) {
                    const glm::ivec2 c{x + step.x, z + step.y};
                    beside = beside || walkable(plan, c);
                    allRoad = allRoad && (plan.isCarriageway(c) || !plan.inBounds(c));
                }
                INFO("carriageway at " << x << "," << z);
                CHECK((beside || allRoad));
                ++checked;
            }
        }
        CHECK(checked > 0);

        // And walking out of a block reaches somewhere walkable before it reaches traffic, in every
        // direction. This is the property that made the pavement ring worth having, and it has to
        // survive the ring going away.
        std::size_t fromPlots = 0;
        for (int z = 0; z < plan.depth; ++z) {
            for (int x = 0; x < plan.width; ++x) {
                if (plan.kindAt({x, z}) != world::CellKind::Plot) {
                    continue;
                }
                for (const glm::ivec2 step : {glm::ivec2{1, 0}, glm::ivec2{-1, 0}, glm::ivec2{0, 1},
                                              glm::ivec2{0, -1}}) {
                    glm::ivec2 c{x, z};
                    bool sawWalkable = walkable(plan, c); // a frontage plot is its own footway
                    for (int i = 0; i < plan.width + plan.depth && !sawWalkable; ++i) {
                        c += step;
                        if (walkable(plan, c)) {
                            sawWalkable = true;
                            break;
                        }
                        if (plan.isCarriageway(c) || plan.kindAt(c) == world::CellKind::Empty) {
                            break;
                        }
                    }
                    INFO("from plot " << x << "," << z << " stepping " << step.x << "," << step.y);
                    CHECK(sawWalkable);
                }
                ++fromPlots;
            }
        }
        CHECK(fromPlots > 0);
    }
}

TEST_CASE("A junction is where two roads actually cross", "[world][city]") {
    world::CitySettings s;
    const world::CityPlan plan = planOrFail(s);
    std::size_t junctions = 0;
    for (int z = 0; z < plan.depth; ++z) {
        for (int x = 0; x < plan.width; ++x) {
            if (plan.kindAt({x, z}) != world::CellKind::Junction) {
                continue;
            }
            ++junctions;
            // Carriageway on both axes: otherwise it is a road that has been mislabelled, and a
            // placer would put a crossroads mesh in the middle of a straight.
            INFO("junction at " << x << "," << z);
            const bool alongX = plan.isCarriageway({x - 1, z}) || plan.isCarriageway({x + 1, z});
            const bool alongZ = plan.isCarriageway({x, z - 1}) || plan.isCarriageway({x, z + 1});
            CHECK(alongX);
            CHECK(alongZ);
        }
    }
    CHECK(junctions == static_cast<std::size_t>((s.blocksX + 1) * (s.blocksZ + 1)));
}

TEST_CASE("A crossing only appears on a road, next to a junction", "[world][city]") {
    world::CitySettings s;
    s.crossingFraction = 1.0f; // every eligible cell, so the rule has the most chance to be broken
    const world::CityPlan plan = planOrFail(s);
    std::size_t crossings = 0;
    for (int z = 0; z < plan.depth; ++z) {
        for (int x = 0; x < plan.width; ++x) {
            if (plan.kindAt({x, z}) != world::CellKind::Crossing) {
                continue;
            }
            ++crossings;
            INFO("crossing at " << x << "," << z);
            const bool nextToJunction = plan.kindAt({x - 1, z}) == world::CellKind::Junction ||
                                        plan.kindAt({x + 1, z}) == world::CellKind::Junction ||
                                        plan.kindAt({x, z - 1}) == world::CellKind::Junction ||
                                        plan.kindAt({x, z + 1}) == world::CellKind::Junction;
            CHECK(nextToJunction);
        }
    }
    CHECK(crossings > 0);

    world::CitySettings none = s;
    none.crossingFraction = 0.0f;
    CHECK(planOrFail(none).countOf(world::CellKind::Crossing) == 0);
}

TEST_CASE("The same settings plan the same city", "[world][city]") {
    // ADR-091. A world that is not reproducible cannot be rendered offline, and a city that shifted
    // between the preview and the render would be discovered at the worst possible moment.
    world::CitySettings s;
    s.seed = 4321;
    const world::CityPlan a = planOrFail(s);
    const world::CityPlan b = planOrFail(s);
    REQUIRE(a.cells.size() == b.cells.size());
    for (std::size_t i = 0; i < a.cells.size(); ++i) {
        INFO("cell " << i);
        CHECK(a.cells[i].kind == b.cells[i].kind);
        CHECK(a.cells[i].rotation == b.cells[i].rotation);
    }

    // ...and a different seed plans a different one, or the seed is decorative.
    world::CitySettings other = s;
    other.seed = 99;
    const world::CityPlan c = planOrFail(other);
    bool differs = false;
    for (std::size_t i = 0; i < a.cells.size() && !differs; ++i) {
        differs = a.cells[i].kind != c.cells[i].kind;
    }
    CHECK(differs);
}

TEST_CASE("A plaza is a whole block, not a block with holes in it", "[world][city]") {
    world::CitySettings s;
    s.plazaFraction = 1.0f; // every block open
    s.blocksX = 2;
    s.blocksZ = 2;
    const world::CityPlan plan = planOrFail(s);
    CHECK(plan.countOf(world::CellKind::Plot) == 0);
    CHECK(plan.countOf(world::CellKind::Plaza) > 0);

    // Every plaza cell of a block is a plaza: scattered open cells would be a block with holes,
    // which is not somewhere a stage or a crowd can go.
    std::set<std::pair<int, int>> plazaBlocks;
    for (const world::CityCell& cell : plan.cells) {
        if (cell.kind == world::CellKind::Plaza) {
            plazaBlocks.emplace(cell.block.x, cell.block.y);
        }
    }
    for (const world::CityCell& cell : plan.cells) {
        if (cell.block.x < 0) {
            continue;
        }
        if (plazaBlocks.count({cell.block.x, cell.block.y}) != 0) {
            INFO("block " << cell.block.x << "," << cell.block.y);
            CHECK(cell.kind == world::CellKind::Plaza);
        }
    }
}

TEST_CASE("A block too small to hold a building is refused", "[world][city]") {
    // The floor moved with the footway. A block spending a whole ring on pavement needs three cells
    // across or it is all ring; a block whose footway shares a cell with its frontage needs one.
    // A block is a ring of pavement round a core of plots. Two cells across is all ring: every cell
    // touches a road, so there is nowhere a building can stand that is not also the footway. The
    // first version of this planner accepted it and produced a city of roads and pavements with no
    // buildings in it -- a plan that passes every count and renders as an empty grid.
    for (int cells : {1, 2}) {
        world::CitySettings s;
        s.blockCells = cells;
        s.footwayMetres = 0.0f; // a ring of its own, so the block must be wide enough to hold one
        const auto r = world::planCity(s);
        INFO("blockCells " << cells << " with a pavement ring");
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().message.find("footway") != std::string::npos);
    }
    // Three is the smallest that works with a ring, and it must actually have both.
    world::CitySettings smallest;
    smallest.blockCells = 3;
    smallest.footwayMetres = 0.0f;
    smallest.plazaFraction = 0.0f;
    const world::CityPlan plan = planOrFail(smallest);
    CHECK(plan.countOf(world::CellKind::Plot) > 0);
    CHECK(plan.countOf(world::CellKind::Pavement) > 0);

    // A shared footway costs no cell, so one is enough -- and the refusal above must not fire, or
    // the floor is being applied to an arrangement it was never about.
    world::CitySettings shared;
    shared.blockCells = 1;
    shared.plazaFraction = 0.0f;
    const world::CityPlan tiny = planOrFail(shared);
    CHECK(tiny.countOf(world::CellKind::Plot) > 0);
    CHECK(tiny.countOf(world::CellKind::Pavement) == 0);
    // And a footway wider than half its cell leaves nothing to build on, which is refused by name.
    world::CitySettings fat;
    fat.footwayMetres = fat.moduleSize * 0.75f;
    const auto tooWide = world::planCity(fat);
    REQUIRE_FALSE(tooWide.has_value());
    CHECK(tooWide.error().message.find("footway") != std::string::npos);
}

TEST_CASE("Settings that cannot make a city are refused by name", "[world][city]") {
    const auto refused = [](world::CitySettings s) {
        const auto r = world::planCity(s);
        CHECK_FALSE(r.has_value());
        return r.has_value() ? std::string{} : r.error().message;
    };
    world::CitySettings zeroBlocks;
    zeroBlocks.blocksX = 0;
    CHECK(refused(zeroBlocks).find("block") != std::string::npos);

    world::CitySettings zeroModule;
    zeroModule.moduleSize = 0.0f;
    CHECK(refused(zeroModule).find("moduleSize") != std::string::npos);

    world::CitySettings huge;
    huge.blocksX = 400;
    huge.blocksZ = 400;
    huge.blockCells = 8;
    CHECK(refused(huge).find("too large") != std::string::npos);

    world::CitySettings badFraction;
    badFraction.plazaFraction = 2.0f;
    CHECK(refused(badFraction).find("plazaFraction") != std::string::npos);
}

// ---- placing (ADR-100, second half) -------------------------------------------------------------

namespace {

std::filesystem::path cityPiecesManifest() {
    return std::filesystem::path(AVGEN_SOURCE_DIR) / "assets" / "city-pieces.manifest.json";
}

} // namespace

TEST_CASE("The placer dresses every cell the library has a piece for", "[world][city][place]") {
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    INFO((library ? std::string{} : library.error().message));
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);
    CHECK_FALSE(roles.road.empty());
    CHECK_FALSE(roles.junction.empty());

    world::CitySettings s;
    s.blocksX = 2;
    s.blocksZ = 2;
    s.blockCells = 3;
    s.plazaFraction = 0.0f;
    const world::CityPlan plan = planOrFail(s);

    auto placed = world::placeCity(plan, roles, *library);
    INFO((placed ? std::string{} : placed.error().message));
    REQUIRE(placed.has_value());
    CHECK(placed->instanceCount() > 0);

    // One instance per dressable cell, no more and no fewer. A tile placed twice is z-fighting and a
    // tile missed is a hole in the road, and both read as "the city looks a bit wrong".
    // A plot counts twice: a building, and the ground it stands on. Every other cell is its own
    // floor -- a road tile *is* the road -- but a building is a solid thing on top of something, and
    // a plot given only a building has the void around its feet.
    const std::size_t dressable =
        plan.countOf(world::CellKind::Road) + plan.countOf(world::CellKind::Junction) +
        plan.countOf(world::CellKind::Crossing) + plan.countOf(world::CellKind::Pavement) +
        plan.countOf(world::CellKind::Courtyard) + plan.countOf(world::CellKind::Plot) * 2;
    // Tiles only. Props stand on cells and are counted by their own tests; a lamp post is not a
    // second pavement.
    std::size_t tiles = 0;
    for (const world::CityPlacement& p : placed->placements) {
        if (!p.prop) {
            tiles += p.cloud->count();
        }
    }
    CHECK(tiles == dressable);

    // Including the buildings, which is what distinguishes a city from a road layout. A plot left
    // undressed is not an error and still renders -- as an empty block -- so the report is the only
    // thing that would say why.
    CHECK(plan.countOf(world::CellKind::Plot) > 0);
    CHECK(std::ranges::find(placed->undressed, std::string("plot")) == placed->undressed.end());

    // The negative control. Without it the check above passes just as well against a placer that
    // never reports anything at all. The gap is made here rather than borrowed from the manifest:
    // an earlier version of this control relied on plazas having no piece, and silently stopped
    // testing anything the moment one was tagged.
    world::CityLibrary stripped = roles;
    stripped.plaza.clear();
    world::CitySettings openSettings = s;
    openSettings.plazaFraction = 1.0f;
    const world::CityPlan open = planOrFail(openSettings);
    REQUIRE(open.countOf(world::CellKind::Plaza) > 0);
    auto openPlaced = world::placeCity(open, stripped, *library);
    REQUIRE(openPlaced.has_value());
    CHECK(std::ranges::find(openPlaced->undressed, std::string("plaza")) !=
          openPlaced->undressed.end());
}

TEST_CASE("A placed tile is one module across and square to the lattice", "[world][city][place]") {
    // The two properties that make tiles *meet*. A piece scaled by its height instead of its
    // footprint leaves a seam; a piece given a few degrees of yaw "for variation" no longer adjoins
    // the one beside it, which is the most visible way a tiled city goes wrong.
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);

    world::CitySettings s;
    s.moduleSize = 8.0f;
    s.blocksX = 1;
    s.blocksZ = 1;
    s.blockCells = 3;
    const world::CityPlan plan = planOrFail(s);
    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    std::set<std::pair<int, int>> occupied;
    for (const world::CityPlacement& p : placed->placements) {
        // Ground pieces only. A building is not a tile -- it has no neighbour to meet across its
        // edges, and is scaled to its plot rather than to the pack -- and neither is a lamp post or
        // a tree, which stand *on* a cell rather than being it.
        if (p.kind == world::CellKind::Plot || p.prop) {
            continue;
        }
        const assets::AssetDescriptor* asset = library->find(p.asset);
        REQUIRE(asset != nullptr);
        REQUIRE(p.cloud != nullptr);
        const auto scales = p.cloud->scales();
        const auto rotations = p.cloud->rotations();
        const auto positions = p.cloud->positions();
        for (std::size_t i = 0; i < p.cloud->count(); ++i) {
            // The *tile* is one module across -- not the bounding box, which includes decoration
            // the artist meant to overhang. `road-side` bounds 1.0 x 1.31 because of its kerb, and
            // an earlier version of the placer scaled by that box and shrank the tile to 6.1 m of
            // an 8 m cell, leaving a gap beside every one of them.
            const float tileAfter = s.tileUnits * scales[i].x;
            INFO(p.asset << " instance " << i << " (bounds " << asset->naturalSize.x << " x "
                         << asset->naturalSize.z << ")");
            CHECK_THAT(tileAfter, WithinAbs(s.moduleSize, 1e-3f));
            // Yaw is a quarter turn and nothing else: the quaternion's x and z stay zero.
            CHECK_THAT(rotations[i].x, WithinAbs(0.0f, 1e-5f));
            CHECK_THAT(rotations[i].z, WithinAbs(0.0f, 1e-5f));
            // Every instance sits on a distinct cell centre.
            const int cx = static_cast<int>(std::lround(positions[i].x / s.moduleSize));
            const int cz = static_cast<int>(std::lround(positions[i].z / s.moduleSize));
            CHECK(occupied.insert({cx, cz}).second);
        }
    }
}

TEST_CASE("The same plan places the same city", "[world][city][place]") {
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);
    world::CitySettings s;
    s.seed = 77;
    const world::CityPlan plan = planOrFail(s);

    auto a = world::placeCity(plan, roles, *library);
    auto b = world::placeCity(plan, roles, *library);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    REQUIRE(a->placements.size() == b->placements.size());
    for (std::size_t i = 0; i < a->placements.size(); ++i) {
        INFO("placement " << i);
        CHECK(a->placements[i].asset == b->placements[i].asset);
        REQUIRE(a->placements[i].cloud->count() == b->placements[i].cloud->count());
        const auto pa = a->placements[i].cloud->positions();
        const auto pb = b->placements[i].cloud->positions();
        for (std::size_t k = 0; k < pa.size(); ++k) {
            CHECK_THAT(pa[k].x, WithinAbs(pb[k].x, 1e-5f));
            CHECK_THAT(pa[k].z, WithinAbs(pb[k].z, 1e-5f));
        }
    }
}

TEST_CASE("Which piece a cell gets does not depend on the cells before it", "[world][city][place]") {
    // Drawn per cell from its own coordinates rather than from one running stream, so growing the
    // city by a block does not reshuffle the part that was already there. A placer that used a
    // single stream would repaint the whole city every time a setting changed.
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);

    world::CitySettings small;
    small.blocksX = 1;
    small.blocksZ = 1;
    small.blockCells = 3;
    small.seed = 5;
    world::CitySettings big = small;
    big.blocksX = 2;

    const auto placedSmall = world::placeCity(planOrFail(small), roles, *library);
    const auto placedBig = world::placeCity(planOrFail(big), roles, *library);
    REQUIRE(placedSmall.has_value());
    REQUIRE(placedBig.has_value());

    // Both cities are centred on the origin, so compare by cell *kind* at matching plan coordinates
    // instead: the piece chosen for a given coordinate must be the same in both.
    const world::CityPlan planSmall = planOrFail(small);
    const world::CityPlan planBig = planOrFail(big);
    const auto assetAt = [&](const world::PlacedCity& city, const world::CityPlan& plan,
                             glm::ivec2 c) -> std::string {
        const glm::vec3 want = plan.centreOf(c);
        for (const world::CityPlacement& p : city.placements) {
            const auto positions = p.cloud->positions();
            for (const glm::vec3& pos : positions) {
                if (std::abs(pos.x - want.x) < 1e-3f && std::abs(pos.z - want.z) < 1e-3f) {
                    return p.asset;
                }
            }
        }
        return {};
    };
    int compared = 0;
    for (int z = 0; z < planSmall.depth; ++z) {
        for (int x = 0; x < planSmall.width; ++x) {
            if (planSmall.kindAt({x, z}) != planBig.kindAt({x, z})) {
                continue; // the bigger plan is a different shape here; nothing to compare
            }
            const std::string sa = assetAt(*placedSmall, planSmall, {x, z});
            const std::string ba = assetAt(*placedBig, planBig, {x, z});
            if (sa.empty() || ba.empty()) {
                continue;
            }
            INFO("cell " << x << "," << z);
            CHECK(sa == ba);
            ++compared;
        }
    }
    CHECK(compared > 0);
}

TEST_CASE("A library with nothing in it is refused rather than placing nothing", "[world][city][place]") {
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    if (!library) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    const world::CityPlan plan = planOrFail(world::CitySettings{});
    const world::CityLibrary empty;
    const auto r = world::placeCity(plan, empty, *library);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("tagged") != std::string::npos);
}

// ---- the node that installs one ------------------------------------------------------------------

TEST_CASE("A city node turns into instanced geometry", "[world][city][node]") {
    // The seam to the engine. A `city` node carries settings only -- a scatter cloud is runtime
    // state and is never serialised -- so the plan and the placements are made again on every
    // rebuild, exactly as a terrain's ecology scatter is. This is what makes a city survive a save.
    const std::filesystem::path scene =
        std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "city" / "first-block.scene.json";
    if (!std::filesystem::exists(scene) || !std::filesystem::exists(cityPiecesManifest())) {
        SKIP("the first-block example is not present in this checkout");
    }
    assets::AssetRegistry registry;
    // The base the scene's relative paths resolve against, which `Engine::loadComposition` sets
    // before loading. Without it the city's tiling manifest is looked for in the wrong place, the
    // rebuild warns, and the scene comes back with no city in it -- which looks exactly like the
    // city not working.
    registry.setBaseDirectory(scene.parent_path());
    auto composition = scene::Composition::loadFile(scene, registry);
    INFO((composition ? std::string{} : composition.error().message));
    REQUIRE(composition.has_value());

    // A composition is built lazily: loading parses the file and `update` is what flattens the
    // nodes into a scene. Reading `procedurals` before one would find an empty list and say nothing
    // about whether the city works.
    (*composition)->update(FrameTime{});

    const scene::CompositionNode* node = (*composition)->findNode("city");
    REQUIRE(node != nullptr);
    CHECK(node->kind == scene::NodeKind::City);
    // Against the file, not against a number typed here: the example is art direction and its
    // settings get retuned. A test that hardcodes one of them fails every time somebody makes the
    // city look better, which teaches people to edit the test rather than read it.
    const nlohmann::json raw = nlohmann::json::parse(std::ifstream(scene));
    CHECK(node->city.blockCells == raw["nodes"][0]["city"]["blockCells"].get<int>());
    CHECK(node->city.moduleSize == raw["nodes"][0]["city"]["moduleSize"].get<float>());
    CHECK(node->cityCells > 0); // the rebuild planned it

    // One instanced object per distinct piece, each carrying a cloud rather than a single transform.
    const auto& procedurals = (*composition)->scene().procedurals;
    std::size_t cityObjects = 0;
    std::size_t instances = 0;
    for (const scene::ProceduralGeometry& pg : procedurals) {
        if (pg.name.find("city_") == std::string::npos) {
            continue;
        }
        ++cityObjects;
        REQUIRE(pg.distribution.kind == scene::DistributionKind::Scatter);
        REQUIRE(pg.distribution.scatterCloud != nullptr);
        instances += pg.distribution.scatterCloud->count();
        // The mesh is resolved, not merely named. Setting `source.asset` alone generates nothing --
        // the first version of this did exactly that and rendered an empty frame while reporting
        // 152 instances placed.
        CHECK(pg.source.kind == scene::PrimitiveKind::Mesh);
        CHECK(pg.source.assetMesh != nullptr);
        CHECK(pg.lod.cull);
    }
    CHECK(cityObjects > 0);
    CHECK(instances > 0);
}

TEST_CASE("A city node round-trips through a scene file", "[world][city][node]") {
    const std::filesystem::path scene =
        std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "city" / "first-block.scene.json";
    if (!std::filesystem::exists(scene)) {
        SKIP("the first-block example is not present in this checkout");
    }
    assets::AssetRegistry registry;
    registry.setBaseDirectory(scene.parent_path());
    auto first = scene::Composition::loadFile(scene, registry);
    REQUIRE(first.has_value());
    (*first)->update(FrameTime{});
    const nlohmann::json doc = (*first)->toJson();

    auto second = scene::Composition::fromJson(doc, registry);
    INFO((second ? std::string{} : second.error().message));
    REQUIRE(second.has_value());
    (*second)->update(FrameTime{});
    const scene::CompositionNode* a = (*first)->findNode("city");
    const scene::CompositionNode* b = (*second)->findNode("city");
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    CHECK(b->kind == scene::NodeKind::City);
    CHECK(b->city.seed == a->city.seed);
    CHECK(b->city.blocksX == a->city.blocksX);
    CHECK(b->city.blockCells == a->city.blockCells);
    CHECK_THAT(b->city.moduleSize, WithinAbs(a->city.moduleSize, 1e-5f));
    CHECK_THAT(b->city.tileUnits, WithinAbs(a->city.tileUnits, 1e-5f));
    // And it planned the same city on the way back in, which is the point of carrying settings
    // rather than placements.
    CHECK(b->cityCells == a->cityCells);
}

TEST_CASE("A city whose settings cannot be planned is refused at load", "[world][city][node]") {
    // Refused when the file is read, not when the frame is drawn: a scene that cannot make a city
    // is a file somebody has to fix, and a warning during rebuild is a thing nobody sees.
    const auto dir = std::filesystem::temp_directory_path() /
                     ("avgen_city_bad_" + std::to_string(static_cast<long long>(getpid())));
    std::filesystem::create_directories(dir);
    const auto file = dir / "bad.scene.json";
    std::ofstream(file) << R"({"format":"avgen-scene","version":1,"name":"bad","nodes":[
        {"name":"city","kind":"city","city":{"footwayMetres":900.0}}]})";
    assets::AssetRegistry registry;
    const auto loaded = scene::Composition::loadFile(file, registry);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().message.find("footway") != std::string::npos);
    std::filesystem::remove_all(dir);
}

// ---- buildings ----------------------------------------------------------------------------------

TEST_CASE("Every building faces a street", "[world][city]") {
    // A plan property, so it needs no library: which way a building faces is decided by where the
    // roads are, and a row of buildings each facing a different way is the clearest sign that a city
    // was scattered rather than laid out.
    world::CitySettings s;
    s.blocksX = 3;
    s.blocksZ = 3;
    s.blockCells = 5;
    s.plazaFraction = 0.0f;
    s.seed = 1234u;
    const world::CityPlan plan = planOrFail(s);
    REQUIRE(plan.countOf(world::CellKind::Plot) > 0);

    std::size_t checked = 0;
    for (int z = 0; z < plan.depth; ++z) {
        for (int x = 0; x < plan.width; ++x) {
            const world::CityCell cell = plan.at({x, z});
            if (cell.kind != world::CellKind::Plot) {
                continue;
            }
            // The direction the quarter turn points, as a unit step. A piece faces +Z at rest.
            static constexpr glm::ivec2 kFacing[4] = {{0, 1}, {1, 0}, {0, -1}, {-1, 0}};
            const glm::ivec2 dir = kFacing[static_cast<int>(cell.rotation)];

            // Walk that way. A carriageway must be reachable without passing through another plot's
            // building: a house whose front door opens onto the back of the next house is exactly
            // the failure this rule exists to prevent.
            bool reachedRoad = false;
            for (int step = 1; step <= s.blockCells + 2; ++step) {
                const glm::ivec2 probe{x + dir.x * step, z + dir.y * step};
                if (!plan.inBounds(probe)) {
                    break;
                }
                if (plan.isCarriageway(probe)) {
                    reachedRoad = true;
                    break;
                }
                if (plan.kindAt(probe) == world::CellKind::Plot) {
                    break;
                }
            }
            INFO("plot at " << x << "," << z << " faces quarter "
                            << static_cast<int>(cell.rotation));
            CHECK(reachedRoad);
            ++checked;
        }
    }
    CHECK(checked > 0);
}

TEST_CASE("A building faces the nearest street, not just any street", "[world][city]") {
    // The negative control for the test above, which a plan that faced every building the same way
    // would also pass on a small block. An edge plot has one street closer than the rest, and that
    // is the one it must face.
    world::CitySettings s;
    s.blocksX = 1;
    s.blocksZ = 1;
    s.blockCells = 7;
    s.plazaFraction = 0.0f;
    const world::CityPlan plan = planOrFail(s);

    std::set<int> facings;
    for (int z = 0; z < plan.depth; ++z) {
        for (int x = 0; x < plan.width; ++x) {
            const world::CityCell cell = plan.at({x, z});
            if (cell.kind != world::CellKind::Plot) {
                continue;
            }
            facings.insert(static_cast<int>(cell.rotation));
            // Distance to the street it faces, against the distance to the nearest street at all.
            static constexpr glm::ivec2 kDirs[4] = {{0, 1}, {1, 0}, {0, -1}, {-1, 0}};
            const auto stepsTo = [&plan, &s](glm::ivec2 from, glm::ivec2 dir) {
                for (int step = 1; step <= s.blockCells + 2; ++step) {
                    const glm::ivec2 probe{from.x + dir.x * step, from.y + dir.y * step};
                    if (!plan.inBounds(probe)) {
                        return 9999;
                    }
                    if (plan.isCarriageway(probe)) {
                        return step;
                    }
                }
                return 9999;
            };
            int nearest = 9999;
            for (const glm::ivec2 d : kDirs) {
                nearest = std::min(nearest, stepsTo({x, z}, d));
            }
            const int faced = stepsTo({x, z}, kDirs[static_cast<int>(cell.rotation)]);
            INFO("plot at " << x << "," << z);
            CHECK(faced == nearest);
        }
    }
    // And they do not all face the same way, which is what a block of buildings looks like when the
    // rule is written but never actually applied.
    CHECK(facings.size() > 1);
}

TEST_CASE("A block builds from one family", "[world][city][place]") {
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);
    // More than one family, or the property below holds for reasons that have nothing to do with the
    // code under test.
    REQUIRE(roles.plotFamilies.size() > 1);

    world::CitySettings s;
    s.blocksX = 4;
    s.blocksZ = 4;
    s.blockCells = 5;
    s.plazaFraction = 0.0f;
    s.seed = 99u;
    const world::CityPlan plan = planOrFail(s);

    // Which family each asset belongs to.
    std::map<std::string, std::string> familyOf;
    for (const auto& [family, names] : roles.plotFamilies) {
        for (const std::string& n : names) {
            familyOf[n] = family;
        }
    }

    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    // Every building instance, back to the block it stands on, by position.
    std::map<std::pair<int, int>, std::set<std::string>> familiesPerBlock;
    for (const world::CityPlacement& p : placed->placements) {
        if (p.kind != world::CellKind::Plot) {
            continue;
        }
        const auto it = familyOf.find(p.asset);
        REQUIRE(it != familyOf.end());
        REQUIRE(p.cells.size() == p.cloud->count());
        for (const glm::ivec2 cell : p.cells) {
            // The cell the placer recorded, not one inferred from the position: a building is
            // shifted by its own off-centre pivot and again by its set-back from the kerb, and an
            // inferred cell was already landing next door for the widest of them.
            const world::CityCell at = plan.at(cell);
            REQUIRE(at.block.x >= 0);
            if (at.corner) {
                continue; // the corner shop: deliberately not the block's family
            }
            familiesPerBlock[{at.block.x, at.block.y}].insert(it->second);
        }
    }
    REQUIRE(familiesPerBlock.size() > 1);
    std::set<std::string> distinct;
    for (const auto& [block, families] : familiesPerBlock) {
        // The block's own family, and nothing else -- corners excluded above, since a corner is
        // allowed to trade. Everything between the corners is one family, which is what makes a
        // street read as a street.
        INFO("block " << block.first << "," << block.second << " has " << families.size()
                      << " families away from its corners");
        CHECK(families.size() == 1);
        distinct.insert(*families.begin());
    }
    // And the whole city is not one family either, which is what "every block picks one family"
    // degenerates to if the choice ignores the block.
    CHECK(distinct.size() > 1);
}

TEST_CASE("A building fits its plot whatever size it was drawn", "[world][city][place]") {
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);

    world::CitySettings s;
    s.blocksX = 3;
    s.blocksZ = 3;
    s.blockCells = 4;
    s.plazaFraction = 0.0f;
    const world::CityPlan plan = planOrFail(s);
    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    // The footprints really do differ, or the property below is about nothing.
    std::set<int> footprints;
    bool sawBuilding = false;
    for (const world::CityPlacement& p : placed->placements) {
        if (p.kind != world::CellKind::Plot) {
            continue;
        }
        const assets::AssetDescriptor* asset = library->find(p.asset);
        REQUIRE(asset != nullptr);
        const float footprint = std::max(asset->naturalSize.x, asset->naturalSize.z);
        footprints.insert(static_cast<int>(footprint * 100.0f));
        sawBuilding = true;

        for (const glm::vec3& scale : p.cloud->scales()) {
            // Uniform, so a building is never squashed to a square. A tower stays a tower.
            CHECK_THAT(scale.x, WithinAbs(scale.y, 1e-5f));
            CHECK_THAT(scale.y, WithinAbs(scale.z, 1e-5f));
            // And it covers its plot without overhanging it. This is the property the pack-wide tile
            // scale gets wrong: applied to a 1.3-unit building it gives a 10.4 m footprint on an 8 m
            // plot, which stands in the pavement.
            const float width = footprint * scale.x;
            INFO(p.asset << " is " << width << " m across an " << s.moduleSize << " m plot");
            CHECK(width <= s.moduleSize);
            CHECK(width > s.moduleSize * 0.5f);
        }
    }
    CHECK(sawBuilding);
    CHECK(footprints.size() > 1);
}

TEST_CASE("A yard has several things in it, inside the yard", "[world][city][place]") {
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);
    REQUIRE_FALSE(roles.prop.empty());

    world::CitySettings s;
    s.blocksX = 3;
    s.blocksZ = 3;
    s.blockCells = 5; // a core of 3x3, so the middle cell is a courtyard
    s.plazaFraction = 0.0f;
    s.seed = 31u;
    const world::CityPlan plan = planOrFail(s);
    const std::size_t courtyards = plan.countOf(world::CellKind::Courtyard);
    REQUIRE(courtyards > 0);

    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    // Which assets are props, so prop instances can be told from the ground under them.
    std::set<std::string> propNames(roles.prop.begin(), roles.prop.end());

    std::size_t propInstances = 0;
    for (const world::CityPlacement& p : placed->placements) {
        if (!propNames.contains(p.asset)) {
            continue;
        }
        for (const glm::vec3& pos : p.cloud->positions()) {
            ++propInstances;
            // Inside the cell it belongs to. A prop that strays into the next cell is a tree in the
            // road, which is the whole reason `propSpread` is below half a module.
            const float m = s.moduleSize;
            const int cx = static_cast<int>(
                std::floor((pos.x + static_cast<float>(plan.width) * m * 0.5f) / m));
            const int cz = static_cast<int>(
                std::floor((pos.z + static_cast<float>(plan.depth) * m * 0.5f) / m));
            const world::CellKind kind = plan.kindAt({cx, cz});
            INFO(p.asset << " at " << pos.x << "," << pos.z << " landed on "
                         << world::cellKindName(kind));
            CHECK((kind == world::CellKind::Courtyard || kind == world::CellKind::Plaza));

            const glm::vec3 centre = plan.centreOf({cx, cz});
            CHECK(std::abs(pos.x - centre.x) <= m * s.propSpread + 1e-3f);
            CHECK(std::abs(pos.z - centre.z) <= m * s.propSpread + 1e-3f);
        }
    }
    // Several per yard on average, not one: a courtyard with a single tree dead in its middle reads
    // as a placed object rather than as a yard.
    INFO(propInstances << " props over " << courtyards << " courtyards");
    CHECK(propInstances > courtyards);

    // And not always the same number, or it is a pattern rather than a yard. Counted per cell.
    std::map<std::pair<int, int>, int> perCell;
    for (const world::CityPlacement& p : placed->placements) {
        if (!propNames.contains(p.asset)) {
            continue;
        }
        for (const glm::ivec2 cell : p.cells) {
            perCell[{cell.x, cell.y}]++;
        }
    }
    std::set<int> counts;
    for (const auto& [cell, n] : perCell) {
        counts.insert(n);
    }
    CHECK(counts.size() > 1);
}

TEST_CASE("Props are turned every which way, and tiles are not", "[world][city][place]") {
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);

    world::CitySettings s;
    s.blocksX = 3;
    s.blocksZ = 3;
    s.blockCells = 5;
    s.seed = 8u;
    const world::CityPlan plan = planOrFail(s);
    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    std::set<std::string> propNames(roles.prop.begin(), roles.prop.end());
    bool sawOffAxisProp = false;
    for (const world::CityPlacement& p : placed->placements) {
        const bool isProp = propNames.contains(p.asset);
        for (const glm::vec4& r : p.cloud->rotations()) {
            // Yaw only, whatever the piece: nothing here should ever tilt.
            CHECK_THAT(r.x, WithinAbs(0.0f, 1e-5f));
            CHECK_THAT(r.z, WithinAbs(0.0f, 1e-5f));
            // A quarter turn has y in {0, +/-sin45, +/-1}. A prop is free of that, and at least one
            // must actually land off it -- a rule that is written but never fires is not a rule.
            const float y = std::abs(r.y);
            const bool quarter = y < 1e-4f || std::abs(y - 0.70710678f) < 1e-4f ||
                                 std::abs(y - 1.0f) < 1e-4f;
            if (isProp) {
                sawOffAxisProp = sawOffAxisProp || !quarter;
            } else {
                INFO(p.asset << " is a tile and must be square to the lattice");
                CHECK(quarter);
            }
        }
    }
    CHECK(sawOffAxisProp);
}

TEST_CASE("A block's ground belongs to its family", "[world][city][place]") {
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);
    // More than one family declares ground, or the property below holds for free.
    REQUIRE(roles.courtyardFamilies.size() > 1);

    world::CitySettings s;
    s.blocksX = 4;
    s.blocksZ = 4;
    s.blockCells = 5;
    s.plazaFraction = 0.0f;
    s.seed = 4242u;
    const world::CityPlan plan = planOrFail(s);

    // Ground assets, and which family each belongs to.
    std::map<std::string, std::string> familyOfGround;
    for (const auto& [family, names] : roles.courtyardFamilies) {
        for (const std::string& n : names) {
            familyOfGround[n] = family;
        }
    }

    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    std::size_t checked = 0;
    for (const world::CityPlacement& p : placed->placements) {
        const auto it = familyOfGround.find(p.asset);
        if (it == familyOfGround.end()) {
            continue; // a prop, a building, or the unfamilied fallback ground
        }
        REQUIRE(p.cells.size() == p.cloud->count());
        for (std::size_t inst = 0; inst < p.cells.size(); ++inst) {
            const glm::vec3 pos = p.cloud->positions()[inst];
            const int cx = p.cells[inst].x;
            const int cz = p.cells[inst].y;
            const world::CityCell at = plan.at({cx, cz});
            REQUIRE(at.block.x >= 0);
            if (at.corner) {
                // A corner plot may trade in another family, and its forecourt goes with it: a shop
                // on a grass lawn would be the odder result.
                continue;
            }
            INFO(p.asset << " is " << it->second << " ground on block " << at.block.x << ","
                         << at.block.y);
            CHECK(it->second == roles.familyFor(at.block, s.seed));
            ++checked;
        }
    }
    CHECK(checked > 0);
}

TEST_CASE("A street steps rather than jumps", "[world][city][place]") {
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);

    world::CitySettings s;
    s.blocksX = 4;
    s.blocksZ = 4;
    s.blockCells = 6; // a 4x4 core: enough plots in a block to have a spread at all
    s.plazaFraction = 0.0f;
    s.seed = 77u;
    const world::CityPlan plan = planOrFail(s);
    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    // How tall a building stands, as height over footprint: every building is scaled to the same
    // plot, so proportion is what decides it.
    const auto aspectOf = [&library](const std::string& name) -> float {
        const assets::AssetDescriptor* a = library->find(name);
        if (a == nullptr) {
            return 0.0f;
        }
        const float foot = std::max(a->naturalSize.x, a->naturalSize.z);
        return foot > 0.0f ? a->naturalSize.y / foot : a->naturalSize.y;
    };

    std::set<std::string> buildings(roles.plot.begin(), roles.plot.end());
    std::map<std::pair<int, int>, std::vector<float>> perBlock;
    std::map<std::pair<int, int>, std::string> familyOfBlock;
    for (const world::CityPlacement& p : placed->placements) {
        if (!buildings.contains(p.asset)) {
            continue;
        }
        const float aspect = aspectOf(p.asset);
        REQUIRE(p.cells.size() == p.cloud->count());
        for (std::size_t inst = 0; inst < p.cells.size(); ++inst) {
            const glm::vec3 pos = p.cloud->positions()[inst];
            const int cx = p.cells[inst].x;
            const int cz = p.cells[inst].y;
            const world::CityCell at = plan.at({cx, cz});
            REQUIRE(at.block.x >= 0);
            if (at.corner) {
                continue; // a corner may be another family entirely; the band governs the terrace
            }
            perBlock[{at.block.x, at.block.y}].push_back(aspect);
            familyOfBlock[{at.block.x, at.block.y}] = roles.familyFor(at.block, s.seed);
        }
    }
    REQUIRE(perBlock.size() > 4);

    const auto spread = [](std::vector<float> v) {
        const auto [lo, hi] = std::ranges::minmax_element(v);
        return *hi - *lo;
    };

    // Against the block's *own family*, which is the comparison that isolates what is being tested.
    //
    // The first version of this test compared a block's spread against the whole city's and passed
    // against a deliberately broken placer, because the city spans three families (0.57 to 3.15) and
    // any one block draws from one of them -- so the ratio held on the strength of the family rule
    // alone, which was already working. It measured the wrong thing and would have gone on passing
    // if the height band were deleted.
    std::map<std::string, std::vector<float>> familyAspects;
    for (const auto& [family, names] : roles.plotFamilies) {
        for (const std::string& n : names) {
            familyAspects[family].push_back(aspectOf(n));
        }
    }

    float ratioTotal = 0.0f;
    std::size_t counted = 0;
    for (const auto& [block, aspects] : perBlock) {
        const std::string& family = familyOfBlock[block];
        const auto it = familyAspects.find(family);
        if (it == familyAspects.end() || aspects.size() < 4) {
            continue;
        }
        const float familySpread = spread(it->second);
        if (familySpread <= 0.0f) {
            continue; // a family whose pieces are all the same height says nothing either way
        }
        ratioTotal += spread(aspects) / familySpread;
        ++counted;
    }
    REQUIRE(counted > 3);
    const float ratio = ratioTotal / static_cast<float>(counted);

    // A block occupies a band of its family's range, not the whole of it. Drawing each plot
    // independently puts this near 1 on a block with a dozen plots and ten pieces to choose from.
    INFO(counted << " blocks, mean spread " << ratio << " of the family's own range");
    CHECK(ratio < 0.6f);
}

TEST_CASE("A piece that dresses the ground actually covers its tile", "[world][city][place]") {
    // The invariant a whole afternoon went into discovering the hard way.
    //
    // `road-straight-barrier` was tagged `road`. It is 48 vertices, every one of them at |x| >= 0.45:
    // two rails meant to run *along* a carriageway, with no carriageway of its own. Tagged as a road
    // it was chosen for half the road cells, and each one rendered as a hole straight through to the
    // background -- while every count in the system said the city was complete, because a piece had
    // indeed been placed on every cell. `placeCity` counts pieces; it cannot know whether a piece
    // has a surface.
    //
    // Bounding boxes cannot catch this either: the rails span the full 1x1 tile, so the box is
    // exactly the box of a road. Only the triangles know.
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());

    // Seen from above, is any triangle under this point?
    const auto coversPoint = [](const scene::Scene& s, float px, float pz) {
        for (const scene::MeshData& mesh : s.meshes) {
            for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
                const glm::vec3 a = mesh.vertices[mesh.indices[i + 0]].position;
                const glm::vec3 b = mesh.vertices[mesh.indices[i + 1]].position;
                const glm::vec3 c = mesh.vertices[mesh.indices[i + 2]].position;
                const float d = (b.z - c.z) * (a.x - c.x) + (c.x - b.x) * (a.z - c.z);
                if (std::abs(d) < 1e-12f) {
                    continue; // edge-on from above; it covers nothing
                }
                const float l1 = ((b.z - c.z) * (px - c.x) + (c.x - b.x) * (pz - c.z)) / d;
                const float l2 = ((c.z - a.z) * (px - c.x) + (a.x - c.x) * (pz - c.z)) / d;
                const float l3 = 1.0f - l1 - l2;
                if (l1 >= -1e-5f && l2 >= -1e-5f && l3 >= -1e-5f) {
                    return true;
                }
            }
        }
        return false;
    };

    // The roles whose piece *is* the ground under your feet. A prop or a building stands on a cell;
    // these are the cell.
    static const std::vector<std::string> kGroundRoles = {"road",      "junction", "crossing",
                                                          "pavement",  "courtyard", "plaza"};
    std::size_t checked = 0;
    for (const assets::AssetDescriptor& asset : library->assets()) {
        const bool ground = std::ranges::any_of(
            kGroundRoles, [&asset](const std::string& r) { return asset.hasTag(r); });
        if (!ground) {
            continue;
        }
        scene::Scene s;
        auto loaded = assets::loadGltf(library->resolve(asset), s, {});
        INFO(asset.name << ": " << (loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        // The middle and four points well inside the tile. Not the corners: a piece is allowed to
        // stop short of its own edge where a neighbour's kerb overhangs into it.
        for (const auto [px, pz] : {std::pair{0.0f, 0.0f}, std::pair{0.3f, 0.3f},
                                    std::pair{-0.3f, 0.3f}, std::pair{0.3f, -0.3f},
                                    std::pair{-0.3f, -0.3f}}) {
            INFO(asset.name << " has no surface at (" << px << ", " << pz
                            << "); it is tagged for a ground role but a cell dressed with it is a "
                               "hole through to the background");
            CHECK(coversPoint(s, px, pz));
        }
        ++checked;
    }
    CHECK(checked > 0);
}

TEST_CASE("A corner may trade in another family, and nowhere else may", "[world][city][place]") {
    // Three other tests exclude corner plots, so this is what keeps that exclusion honest: without
    // it, a corner rule that never fired would leave every one of them passing.
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);
    REQUIRE(roles.plotFamilies.size() > 1);

    world::CitySettings s;
    s.blocksX = 4;
    s.blocksZ = 4;
    s.blockCells = 6;
    s.plazaFraction = 0.0f;
    s.seed = 5150u;
    const world::CityPlan plan = planOrFail(s);

    std::map<std::string, std::string> familyOf;
    for (const auto& [family, names] : roles.plotFamilies) {
        for (const std::string& n : names) {
            familyOf[n] = family;
        }
    }
    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    std::size_t corners = 0;
    std::size_t cornersTrading = 0;
    std::size_t interior = 0;
    for (const world::CityPlacement& p : placed->placements) {
        if (p.kind != world::CellKind::Plot || p.prop) {
            continue;
        }
        const auto it = familyOf.find(p.asset);
        REQUIRE(it != familyOf.end());
        REQUIRE(p.cells.size() == p.cloud->count());
        for (std::size_t inst = 0; inst < p.cells.size(); ++inst) {
            const glm::vec3 pos = p.cloud->positions()[inst];
            const int cx = p.cells[inst].x;
            const int cz = p.cells[inst].y;
            const world::CityCell at = plan.at({cx, cz});
            REQUIRE(at.block.x >= 0);
            const std::string block = roles.familyFor(at.block, s.seed);
            if (at.corner) {
                ++corners;
                cornersTrading += (it->second != block) ? 1 : 0;
            } else {
                ++interior;
                // The rule the other tests lean on: away from a corner, a block is one family.
                INFO(p.asset << " is " << it->second << " on a " << block << " block, not a corner");
                CHECK(it->second == block);
            }
        }
    }
    REQUIRE(corners > 0);
    REQUIRE(interior > 0);
    // Some corners trade and some do not -- `cornerMix` is a chance, not a rule that every corner is
    // a shop, which would be its own kind of pattern.
    INFO(cornersTrading << " of " << corners << " corners trade in another family");
    CHECK(cornersTrading > 0);
    CHECK(cornersTrading < corners);
}

TEST_CASE("Street furniture stands at the kerb and faces the road", "[world][city][place]") {
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);
    REQUIRE_FALSE(roles.streetProp.empty());

    world::CitySettings s;
    s.blocksX = 3;
    s.blocksZ = 3;
    s.blockCells = 5;
    s.plazaFraction = 0.0f;
    s.seed = 616u;
    const world::CityPlan plan = planOrFail(s);
    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    std::set<std::string> street(roles.streetProp.begin(), roles.streetProp.end());
    std::size_t placedCount = 0;
    for (const world::CityPlacement& p : placed->placements) {
        if (!street.contains(p.asset)) {
            continue;
        }
        CHECK(p.prop); // it stands on a footway; it is not the footway
        REQUIRE(p.cells.size() == p.cloud->count());
        for (std::size_t inst = 0; inst < p.cells.size(); ++inst) {
            const glm::vec3 pos = p.cloud->positions()[inst];
            const int cx = p.cells[inst].x;
            const int cz = p.cells[inst].y;
            // On a cell that carries a footway: a pavement cell, or a frontage plot where the
            // block's edge is built on and the footway shares the cell with the building.
            const world::CityCell at = plan.at({cx, cz});
            const bool carriesFootway =
                at.kind == world::CellKind::Pavement ||
                (at.kind == world::CellKind::Plot && at.frontage);
            INFO(p.asset << " at " << pos.x << "," << pos.z << " stands on "
                         << world::cellKindName(at.kind) << (at.frontage ? " (frontage)" : ""));
            CHECK(carriesFootway);

            // At the kerb: pushed well off the cell's centre, towards a carriageway. A lamp post in
            // the middle of a footway is in the way, and one at the back of it is in a garden.
            const glm::vec3 centre = plan.centreOf({cx, cz});
            const glm::vec2 offset(pos.x - centre.x, pos.z - centre.z);
            CHECK(std::max(std::abs(offset.x), std::abs(offset.y)) > s.moduleSize * 0.2f);

            // And the cell it was pushed towards carries traffic.
            const glm::ivec2 toward =
                std::abs(offset.x) > std::abs(offset.y)
                    ? glm::ivec2(offset.x > 0.0f ? 1 : -1, 0)
                    : glm::ivec2(0, offset.y > 0.0f ? 1 : -1);
            INFO("pushed towards " << toward.x << "," << toward.y << " which is "
                                   << world::cellKindName(plan.kindAt({cx + toward.x, cz + toward.y})));
            CHECK(plan.isCarriageway({cx + toward.x, cz + toward.y}));
            ++placedCount;
        }
    }
    REQUIRE(placedCount > 0);
    // Sparse, not on every footway cell: at one module per cell, furnishing them all is a lamp post
    // every 8 m, about three times the real spacing.
    std::size_t footways = plan.countOf(world::CellKind::Pavement);
    for (int z = 0; z < plan.depth; ++z) {
        for (int x = 0; x < plan.width; ++x) {
            const world::CityCell at = plan.at({x, z});
            footways += (at.kind == world::CellKind::Plot && at.frontage) ? 1 : 0;
        }
    }
    INFO(placedCount << " pieces over " << footways << " cells carrying a footway");
    CHECK(placedCount < footways / 2);
}

TEST_CASE("An overlay sits exactly on the surface it names", "[world][city][place]") {
    // The Kenney road kit is built in pairs: `road-straight` and `road-straight-barrier`, where the
    // second is a rail drawn to sit on the first and has no surface of its own. That is what made
    // `road-straight-barrier` punch holes through the city when it was tagged as a road. Placed as
    // an overlay it is correct -- but only if it lands on its own piece, with its own transform. A
    // rail offset by half a module runs through the middle of the road it is meant to edge.
    if (!std::filesystem::exists(cityPiecesManifest())) {
        SKIP("assets/city-pieces.manifest.json is not present");
    }
    auto library = assets::AssetLibrary::loadFile(cityPiecesManifest());
    REQUIRE(library.has_value());
    const world::CityLibrary roles = world::CityLibrary::fromTags(*library);
    REQUIRE_FALSE(roles.overlays.empty());

    world::CitySettings s;
    s.blocksX = 3;
    s.blocksZ = 3;
    s.blockCells = 5;
    s.seed = 2024u;
    const world::CityPlan plan = planOrFail(s);
    auto placed = world::placeCity(plan, roles, *library);
    REQUIRE(placed.has_value());

    // Which surface each overlay belongs to, and where every surface was laid.
    std::map<std::string, std::string> surfaceOf;
    for (const auto& [surface, list] : roles.overlays) {
        for (const std::string& o : list) {
            surfaceOf[o] = surface;
        }
    }
    const auto key = [](const glm::vec3& p) {
        return std::pair{static_cast<int>(std::lround(p.x * 100.0f)),
                         static_cast<int>(std::lround(p.z * 100.0f))};
    };
    std::map<std::string, std::map<std::pair<int, int>, glm::vec4>> laid;
    for (const world::CityPlacement& p : placed->placements) {
        if (surfaceOf.contains(p.asset)) {
            continue; // an overlay, not a surface
        }
        const auto rotations = p.cloud->rotations();
        const auto positions = p.cloud->positions();
        for (std::size_t i = 0; i < p.cloud->count(); ++i) {
            laid[p.asset][key(positions[i])] = rotations[i];
        }
    }

    std::size_t overlaid = 0;
    std::set<std::string> distinct;
    for (const world::CityPlacement& p : placed->placements) {
        const auto it = surfaceOf.find(p.asset);
        if (it == surfaceOf.end()) {
            continue;
        }
        CHECK(p.prop); // it stands on a cell; it is not the cell
        const auto& under = laid[it->second];
        const auto rotations = p.cloud->rotations();
        const auto positions = p.cloud->positions();
        const auto scales = p.cloud->scales();
        for (std::size_t i = 0; i < p.cloud->count(); ++i) {
            const auto at = under.find(key(positions[i]));
            INFO(p.asset << " at " << positions[i].x << "," << positions[i].z
                         << " should be sitting on a " << it->second);
            REQUIRE(at != under.end());
            // Same facing, or the rail runs across the road instead of along it.
            CHECK_THAT(at->second.y, WithinAbs(rotations[i].y, 1e-5f));
            CHECK_THAT(at->second.w, WithinAbs(rotations[i].w, 1e-5f));
            // Same scale, or it does not span the piece it edges.
            CHECK_THAT(scales[i].x, WithinAbs(s.moduleSize / s.tileUnits, 1e-4f));
            ++overlaid;
        }
        distinct.insert(p.asset);
    }
    CHECK(overlaid > 0);
    CHECK_FALSE(distinct.empty());

    // Runs, not single cells -- and asserted exactly rather than statistically. A first version of
    // this counted overlaid cells that adjoin another and required more than half; a placer deciding
    // per cell at 35% passed it, because a cell's chance of having an overlaid neighbour is already
    // about 58%. A measure that a broken placer passes is not a measure.
    //
    // The rule is exact: cells sharing a run bucket, laid with the same surface, share one decision.
    // So every such group is either wholly overlaid or wholly bare, and a per-cell placer breaks it
    // the first time a group comes out mixed.
    std::map<std::pair<int, int>, std::string> surfaceAt;
    std::set<std::pair<int, int>> overlaidAt;
    for (const world::CityPlacement& p : placed->placements) {
        const bool isOverlay = surfaceOf.contains(p.asset);
        for (const glm::ivec2 cell : p.cells) {
            if (isOverlay) {
                overlaidAt.insert({cell.x, cell.y});
            } else {
                surfaceAt[{cell.x, cell.y}] = p.asset;
            }
        }
    }
    // (run bucket, surface) -> whether each of its cells carries an overlay.
    std::map<std::tuple<int, int, std::string>, std::set<bool>> perGroup;
    for (const auto& [cell, surface] : surfaceAt) {
        if (roles.overlaysFor(surface).empty()) {
            continue; // nothing could have been laid here either way
        }
        const auto [cx, cz] = cell;
        perGroup[{cx / s.overlayRun, cz / s.overlayRun, surface}].insert(overlaidAt.contains(cell));
    }
    REQUIRE_FALSE(perGroup.empty());
    std::size_t mixed = 0;
    for (const auto& [group, decisions] : perGroup) {
        if (decisions.size() != 1) {
            ++mixed;
        }
    }
    INFO(mixed << " of " << perGroup.size() << " run groups are split between overlaid and bare");
    CHECK(mixed == 0);
    // And the run rule is not vacuously satisfied by overlaying everything, or nothing.
    CHECK_FALSE(overlaidAt.empty());
    CHECK(overlaidAt.size() < surfaceAt.size());
}

TEST_CASE("A deeper band of building fills a block, and says what it costs", "[world][city]") {
    // `buildDepth` exists because the band was always one cell while the yard grew with the square
    // of the block: a nine-cell block came out a ring of houses round a field.
    //
    // It also trades something away, and this records the trade rather than hiding it. One cell deep
    // is a perimeter block and every plot fronts a street. Deeper than that and the inner rows do
    // not: they still face the nearest street, but through their neighbours, the way a mews does.
    // That is a real arrangement, not a defect, but it is not the guarantee depth one gives, so
    // nothing should be written that quietly assumes it.
    const auto plotsAndYards = [](int depth) {
        world::CitySettings s;
        s.blocksX = 1;
        s.blocksZ = 1;
        s.blockCells = 9;
        s.plazaFraction = 0.0f;
        s.buildDepth = depth;
        auto plan = world::planCity(s);
        REQUIRE(plan.has_value());
        return std::pair{plan->countOf(world::CellKind::Plot),
                         plan->countOf(world::CellKind::Courtyard)};
    };

    // With the footway sharing its cell, a 9-cell block is a 9x9 core: depth one is its outer ring,
    // 81 - 49 = 32 plots round 49 of yard.
    const auto [plots1, yards1] = plotsAndYards(1);
    const auto [plots2, yards2] = plotsAndYards(2);
    const auto [plots3, yards3] = plotsAndYards(3);
    CHECK(plots1 == 32);
    CHECK(yards1 == 49);
    CHECK(plots2 == 56); // 81 - 25
    CHECK(plots3 == 72); // 81 - 9
    CHECK(yards2 < yards1);
    CHECK(yards3 < yards2);
    for (const auto& [p, y] : {std::pair{plots1, yards1}, std::pair{plots2, yards2},
                               std::pair{plots3, yards3}}) {
        CHECK(p + y == 81); // the two always account for the whole block
    }

    // Clamped rather than refused: a depth past what the block can hold fills it, and asking for ten
    // on a 9-cell block is a recipe being generous, not a mistake worth stopping a render for.
    const auto [plotsMax, yardsMax] = plotsAndYards(10);
    CHECK(plotsMax == 81);
    CHECK(yardsMax == 0);

    // The same arithmetic one cell in, when the block spends a ring on its footway: a 7x7 core.
    world::CitySettings ringed;
    ringed.blocksX = 1;
    ringed.blocksZ = 1;
    ringed.blockCells = 9;
    ringed.plazaFraction = 0.0f;
    ringed.footwayMetres = 0.0f;
    const world::CityPlan withRing = planOrFail(ringed);
    CHECK(withRing.countOf(world::CellKind::Plot) == 24);      // 49 - 25
    CHECK(withRing.countOf(world::CellKind::Courtyard) == 25);
    CHECK(withRing.countOf(world::CellKind::Pavement) == 32);  // 81 - 49, the ring

    // At depth one -- the default, and what the frontage guarantee rests on -- every plot fronts a
    // street: it is marked frontage, or it has a footway cell orthogonally beside it.
    world::CitySettings s;
    s.blocksX = 1;
    s.blocksZ = 1;
    s.blockCells = 9;
    s.plazaFraction = 0.0f;
    const world::CityPlan plan = planOrFail(s);
    for (int z = 0; z < plan.depth; ++z) {
        for (int x = 0; x < plan.width; ++x) {
            const world::CityCell cell = plan.at({x, z});
            if (cell.kind != world::CellKind::Plot) {
                continue;
            }
            const bool touchesFootway = cell.frontage ||
                                        plan.kindAt({x + 1, z}) == world::CellKind::Pavement ||
                                        plan.kindAt({x - 1, z}) == world::CellKind::Pavement ||
                                        plan.kindAt({x, z + 1}) == world::CellKind::Pavement ||
                                        plan.kindAt({x, z - 1}) == world::CellKind::Pavement;
            INFO("plot at " << x << "," << z << " at depth one");
            CHECK(touchesFootway);
        }
    }

    // And deeper, some plot does not -- or the trade this test documents is not actually being made.
    world::CitySettings deep = s;
    deep.buildDepth = 3;
    const world::CityPlan deepPlan = planOrFail(deep);
    std::size_t landlocked = 0;
    for (int z = 0; z < deepPlan.depth; ++z) {
        for (int x = 0; x < deepPlan.width; ++x) {
            const world::CityCell cell = deepPlan.at({x, z});
            landlocked += (cell.kind == world::CellKind::Plot && !cell.frontage) ? 1 : 0;
        }
    }
    CHECK(landlocked > 0);
}

