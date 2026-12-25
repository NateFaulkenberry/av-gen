// What building a scene again keeps from the last time (ADR-3243): each kept result is asked for again after every one of
// its inputs changed, and compared with one made afresh.

#include "entity/nav_grid.hpp"
#include "entity/navigation.hpp"
#include "scene/animation.hpp"
#include "scene/composition.hpp"
#include "scene/procedural_detail.hpp"
#include "scene/text_mesh.hpp"
#include "world/water.hpp"
#include "world/ecology.hpp"
#include "world/world_map.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace avgen;

namespace {

// A walkable world with a lake, trees in one biome, a hero and two rocks.
struct World {
    world::WorldMap map = world::defaultWorld();
    world::Ecology ecology;
    std::vector<world::HeroPoint> heroes;
    std::vector<spatial::NavigationObstacle> solids;
    entity::NavSettings settings;
    float cameraRadius = 0.6f;
    float cell = 8.0f;

    World() {
        world::ScatterLayer trees;
        trees.height = 2.0f;
        trees.category = "tree";
        trees.densities.push_back({map.biomes.biomes.front().name, 1.0f});
        ecology.layers.push_back(trees);
        world::HeroPoint hero;
        hero.radius = 9.0f;
        hero.height = 40.0f;
        hero.position = glm::vec3(55.0f, map.height({55.0f, 30.0f}), 30.0f);
        heroes.push_back(hero);
        for (const float x : {-40.0f, 60.0f}) {
            spatial::NavigationObstacle rock;
            rock.center = {x, 10.0f};
            rock.radius = 6.0f;
            rock.base = map.height({x, 10.0f});
            rock.height = 5.0f;
            solids.push_back(rock);
        }
    }

    [[nodiscard]] entity::Navigator navigator() const {
        world::ClearanceField field;
        field.map = &map;
        field.ecology = &ecology;
        field.heroes = heroes;
        field.cameraRadius = cameraRadius;
        field.groundClearance = 0.0f;
        entity::Navigator nav(&map, field, settings);
        auto obstacles = std::make_shared<spatial::ObstacleField>();
        for (const auto& o : solids) {
            obstacles->add(o);
        }
        obstacles->build();
        nav.setObstacles(std::move(obstacles));
        return nav;
    }
};

bool same(const entity::NavGrid& a, const entity::NavGrid& b) {
    const auto& s = a.stats();
    const auto& t = b.stats();
    if (s.width != t.width || s.height != t.height || s.cellSize != t.cellSize || s.walkable != t.walkable ||
        s.regions != t.regions || s.trusted != t.trusted || s.trustChecks != t.trustChecks) {
        return false;
    }
    for (int y = 0; y < s.height; ++y) {
        for (int x = 0; x < s.width; ++x) {
            const entity::NavCell& c = a.at({x, y});
            const entity::NavCell& d = b.at({x, y});
            if (c.ground != d.ground || c.flags != d.flags || c.slope != d.slope || c.obstruction != d.obstruction ||
                c.wade != d.wade || c.vault != d.vault) {
                return false;
            }
        }
    }
    return true;
}

} // namespace

TEST_CASE("The navigation grid is kept while its world stands and built again when any of it changes", "[navigation][composition][adr3243]") {
    struct Change {
        const char* what;
        std::function<void(World&)> make;
        bool shows = true; // false: compared, though this walker's grid comes out the same
    };
    const std::vector<Change> changes{
        {"the ground's height", [](World& w) { w.map.baseHeight += 3.0f; }},
        {"the ground's shape", [](World& w) { w.map.layers.front().amplitude *= 2.0f; }},
        {"the ground's seed", [](World& w) { w.map.seed += 1; }},
        {"the size of the world", [](World& w) { w.map.size *= 0.5f; }},
        {"the sea", [](World& w) { w.map.seaLevel = w.map.sampledMinHeight + 0.5f * (w.map.sampledMaxHeight - w.map.sampledMinHeight); }},
        {"a height image", [](World& w) {
             auto image = std::make_shared<world::HeightImage>();
             image->width = image->height = 2;
             image->samples = {0.0f, 1.0f, 0.3f, 0.6f};
             w.map.image = image;
         }},
        {"the biomes", [](World& w) { w.map.biomes.biomes.front().rule.weight = 0.0f; }},
        {"what grows", [](World& w) { w.ecology.layers.front().height = 0.2f; }},
        {"a clearing", [](World& w) {
             world::ScatterClearance c;
             c.radius = 80.0f;
             w.ecology.clearances.push_back(c);
         }},
        {"where a hero stands", [](World& w) { w.heroes.front().position.x += 25.0f; }},
        {"a hero's girth", [](World& w) { w.heroes.front().radius = 20.0f; }},
        {"a hero gone", [](World& w) { w.heroes.clear(); }},
        {"the walker's room round a hero", [](World& w) { w.cameraRadius = 14.0f; }, false},
        {"where a solid is", [](World& w) { w.solids.front().center.y += 30.0f; }},
        {"a solid's size", [](World& w) { w.solids.front().radius = 15.0f; }},
        {"a solid's height", [](World& w) { w.solids.front().height = 0.1f; }, false},
        {"a solid more", [](World& w) { w.solids.push_back(w.solids.front()); w.solids.back().center.y -= 50.0f; }},
        {"how deep one wades", [](World& w) { w.settings.wadeDepth = 3.0f; }},
        {"the walker's width", [](World& w) { w.settings.bodyRadius = 9.0f; }},
        {"how steep one climbs", [](World& w) { w.settings.maxSlope = 0.02f; }},
        {"the cell size", [](World& w) { w.cell = 5.0f; }},
    };
    for (const Change& change : changes) {
        DYNAMIC_SECTION(change.what) {
            World w;
            entity::KeptNavGrid kept;
            entity::Navigator first = w.navigator();
            kept.give(first, w.cell);
            REQUIRE(first.grid() != nullptr);

            entity::Navigator again = w.navigator(); // another navigator, other obstacle storage, the same world
            kept.give(again, w.cell);
            CHECK(again.grid() == first.grid());
            CHECK(kept.built() == 1);

            change.make(w);
            entity::Navigator now = w.navigator();
            kept.give(now, w.cell);
            entity::Navigator fresh = w.navigator();
            fresh.buildGrid(w.cell);
            CHECK(kept.built() == 2);
            if (change.shows) {
                CHECK_FALSE(same(*fresh.grid(), *first.grid()));
            }
            CHECK(same(*now.grid(), *fresh.grid()));
        }
    }
}

namespace {

scene::SkinnedRig walker() {
    scene::SkinnedRig rig;
    rig.skeleton.joints = {{"hips", -1, {}}, {"foot", 0, {}}};
    rig.skeleton.joints[1].rest.position = {0.0f, -1.0f, 0.0f};
    rig.skeleton.palette = {0, 1};
    rig.skeleton.inverseBind.assign(2, glm::mat4(1.0f));
    scene::AnimationClip clip;
    clip.name = "walk";
    clip.duration = 1.0f;
    scene::AnimationChannel lift;
    lift.joint = 1;
    lift.path = scene::AnimationPath::Translation;
    for (int i = 0; i <= 10; ++i) {
        const float t = static_cast<float>(i) / 10.0f;
        lift.times.push_back(t);
        lift.values.push_back({0.0f, t < 0.5f ? -1.0f : -1.0f + 1.6f * (t < 0.75f ? t - 0.5f : 1.0f - t), t < 0.5f ? 0.0f : 0.02f, 0.0f});
    }
    clip.channels.push_back(lift);
    rig.clips = std::vector<scene::AnimationClip>{clip};
    rig.contactJoints = {{"foot", scene::ContactKind::Foot}};
    return rig;
}

bool same(const scene::SkinnedRig& a, const scene::SkinnedRig& b) {
    if (a.clipContacts.size() != b.clipContacts.size() || a.clipPhases.size() != b.clipPhases.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.clipPhases.size(); ++i) {
        if (a.clipPhases[i].phase != b.clipPhases[i].phase || a.clipPhases[i].cyclic != b.clipPhases[i].cyclic ||
            a.clipPhases[i].sampleRate != b.clipPhases[i].sampleRate || a.clipContacts[i].size() != b.clipContacts[i].size()) {
            return false;
        }
        for (std::size_t k = 0; k < a.clipContacts[i].size(); ++k) {
            const auto& c = a.clipContacts[i][k];
            const auto& d = b.clipContacts[i][k];
            if (c.joint != d.joint || c.jointIndex != d.jointIndex || c.lowest != d.lowest || c.dutyCycle != d.dutyCycle ||
                c.spans.size() != d.spans.size()) {
                return false;
            }
            for (std::size_t n = 0; n < c.spans.size(); ++n) {
                if (c.spans[n].start != d.spans[n].start || c.spans[n].end != d.spans[n].end) {
                    return false;
                }
            }
        }
    }
    return true;
}

} // namespace

TEST_CASE("A rig's foot contacts are kept while its clips stand and found again when any input changes", "[animation][composition][adr3243]") {
    using Kept = std::vector<std::shared_ptr<const scene::RigAnalysis>>;
    struct Change {
        const char* what;
        std::function<void(scene::SkinnedRig&, scene::ContactSettings&)> make;
    };
    const std::vector<Change> changes{
        {"a clip's movement", [](scene::SkinnedRig& r, scene::ContactSettings&) { r.clips.mutate()[0].channels[0].values[1].y = -0.2f; }},
        {"a clip's timing", [](scene::SkinnedRig& r, scene::ContactSettings&) { r.clips.mutate()[0].channels[0].times[5] = 0.55f; }},
        {"a clip more", [](scene::SkinnedRig& r, scene::ContactSettings&) { r.clips.push_back(r.clips[0]); }},
        {"the skeleton", [](scene::SkinnedRig& r, scene::ContactSettings&) { r.skeleton.joints[0].rest.position.y = 4.0f; }},
        {"which joint", [](scene::SkinnedRig& r, scene::ContactSettings&) { r.contactJoints[0].joint = "hips"; }},
        {"how contact is told", [](scene::SkinnedRig&, scene::ContactSettings& s) { s.sampleRate = 60.0f; }},
    };
    for (const Change& change : changes) {
        DYNAMIC_SECTION(change.what) {
            scene::SkinnedRig first = walker();
            scene::ContactSettings settings;
            Kept before;
            first.analyse(settings, {}, before);
            REQUIRE(before.size() == 1);

            Kept now;
            scene::SkinnedRig again = walker(); // read again from its file: equal, and not the same storage
            REQUIRE_FALSE(again.clips.sharesWith(first.clips));
            again.analyse(settings, before, now);
            REQUIRE(now.size() == 1);
            CHECK(now[0] == before[0]);
            CHECK(same(again, first));
            again.analyse(settings, before, now); // a second of the same in one scene
            CHECK(now.size() == 1);

            scene::SkinnedRig changed = first;
            change.make(changed, settings);
            scene::SkinnedRig fresh = changed;
            fresh.analyse(settings);
            changed.analyse(settings, before, now);
            CHECK_FALSE(same(fresh, first)); // the change is one the contacts show
            CHECK(same(changed, fresh));
            CHECK(now.size() == 2);
            CHECK(before[0]->clips[0].channels[0].values[1].y == -1.0f); // what is kept is not what was edited
        }
    }
}

TEST_CASE("A text's kept box is the box of its mesh, whatever about it changes", "[procedural][composition][adr3243]") {
    const std::vector<std::function<void(scene::TextMeshSpec&)>> changes{
        [](scene::TextMeshSpec&) {},
        [](scene::TextMeshSpec& s) { s.text = "WIDER"; },
        [](scene::TextMeshSpec& s) { s.size *= 2.0f; },
        [](scene::TextMeshSpec& s) { s.depth += 0.7f; },
        [](scene::TextMeshSpec& s) { s.tracking += 0.4f; },
        [](scene::TextMeshSpec& s) { s.align = scene::TextAlign3d::Left; },
        [](scene::TextMeshSpec& s) { s.valign = scene::TextVAlign3d::Baseline; },
        [](scene::TextMeshSpec& s) { s.text = " "; },
    };
    for (std::size_t i = 0; i < changes.size(); ++i) {
        INFO("change " << i);
        scene::TextMeshSpec spec;
        spec.text = "gap";
        changes[i](spec);
        const auto fresh = scene::makeTextMesh(spec);
        for (int time = 0; time < 2; ++time) {
            const auto kept = scene::cachedTextExtent(spec);
            REQUIRE(kept.has_value() == (fresh.has_value() && !fresh->vertices.empty()));
            if (!kept) {
                continue;
            }
            glm::vec3 lo = fresh->vertices.front().position;
            glm::vec3 hi = lo;
            glm::vec3 reach(0.0f);
            for (const scene::Vertex& v : fresh->vertices) {
                lo = glm::min(lo, v.position);
                hi = glm::max(hi, v.position);
                reach = glm::max(reach, glm::abs(v.position));
            }
            CHECK(kept->lo == lo);
            CHECK(kept->hi == hi);
            CHECK(kept->reach == reach);
        }
    }
}

TEST_CASE("Water bodies stay while the ground and the flow they were made from do", "[water][composition][adr3243]") {
    world::WorldMap map;
    map.size = {200.0f, 200.0f};
    map.layers = {{0.02f, 2.0f, 0.0f, 0.0f}};
    world::Feature river;
    river.name = "run";
    river.kind = world::FeatureKind::River;
    river.width = 6.0f;
    river.amplitude = 3.0f;
    river.roughness = 0.2f;
    river.water = true;
    river.path = {{0.0f, 4.0f, -50.0f}, {0.0f, 2.0f, 0.0f}, {0.0f, -1.0f, 50.0f}};
    map.features.push_back(river);
    map.prepare();
    const auto terrain = [](const world::WorldMap& of) { return world::terrainQuery(of, nullptr, {}); };
    const std::vector<std::pair<const char*, std::function<void(world::WorldMap&, world::WaterFlowSettings&)>>> changes{
        {"the river's course", [](world::WorldMap& m, world::WaterFlowSettings&) { m.features.front().path[1].x = 30.0f; }},
        {"the river's width", [](world::WorldMap& m, world::WaterFlowSettings&) { m.features.front().width = 14.0f; }},
        {"no river", [](world::WorldMap& m, world::WaterFlowSettings&) { m.features.clear(); }},
        {"how fast it runs", [](world::WorldMap&, world::WaterFlowSettings& f) { f.speedOverride = 4.0f; }},
        {"how it slows at the bank", [](world::WorldMap&, world::WaterFlowSettings& f) { f.bankShear = 0.1f; }},
    };
    for (const auto& [what, change] : changes) {
        INFO(what);
        world::WorldMap now = map;
        world::WaterFlowSettings flow;
        world::WaterBodySet kept;
        std::shared_ptr<const world::WaterBodiesInputs> from;
        CHECK(world::keepWaterBodies(kept, from, now, flow, terrain(now)));
        const std::uint64_t was = kept.structuralHash();
        CHECK_FALSE(world::keepWaterBodies(kept, from, now, flow, terrain(now)));
        CHECK(kept.structuralHash() == was);
        change(now, flow);
        if (flow == world::WaterFlowSettings{}) {
            now.prepare(); // a map prepared again counts as another, which would hide the flow's own say
        }
        const world::TerrainQuery query = terrain(now);
        CHECK(world::keepWaterBodies(kept, from, now, flow, query));
        CHECK(kept.structuralHash() != was);
        CHECK(kept.structuralHash() == world::waterBodies(now, flow, &query).structuralHash());
    }
}

TEST_CASE("The texture table's digest moves with any byte of any texture", "[composition][adr3243]") {
    std::vector<scene::TextureData> table(2);
    for (std::size_t t = 0; t < table.size(); ++t) {
        table[t].width = 7;
        table[t].height = 6;
        table[t].data.resize(7 * 6 * 4 + 3); // eight-word blocks, single words and a tail
        for (std::size_t i = 0; i < table[t].data.size(); ++i) {
            table[t].data[i] = static_cast<std::uint8_t>(i * 31 + t);
        }
    }
    const std::uint64_t was = scene::textureTableDigest(table);
    CHECK(was == scene::textureTableDigest(table));
    std::vector<std::uint64_t> seen{was};
    for (std::size_t t = 0; t < table.size(); ++t) {
        for (std::size_t i = 0; i < table[t].data.size(); ++i) {
            table[t].data[i] ^= 1u;
            seen.push_back(scene::textureTableDigest(table));
            table[t].data[i] ^= 1u;
        }
    }
    auto swapped = table; // two words of one block change places
    std::swap_ranges(swapped[0].data.begin(), swapped[0].data.begin() + 8, swapped[0].data.begin() + 8);
    seen.push_back(scene::textureTableDigest(swapped));
    std::sort(seen.begin(), seen.end());
    CHECK(std::adjacent_find(seen.begin(), seen.end()) == seen.end());
}
