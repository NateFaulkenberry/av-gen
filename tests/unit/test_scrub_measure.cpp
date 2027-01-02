// Where a scrub puts the bodies of a piece against where a play puts them. The measures are hidden: they print and judge
// nothing.
//   AVGEN_SCRUB_SCENE=path AVGEN_SCRUB_AT=10,20,30 avgen_tests "[scrub-measure]"

#include "app/engine.hpp"
#include "core/time.hpp"
#include "entity/character_quality.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <bit>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <map>
#include <sstream>
#include <vector>

using namespace avgen;

TEST_CASE("measure: a scrub against a play", "[.][scrub-measure]") {
    const char* given = std::getenv("AVGEN_SCRUB_SCENE");
    const char* times = std::getenv("AVGEN_SCRUB_AT");
    REQUIRE(given != nullptr);
    REQUIRE(times != nullptr);
    std::vector<int> frames;
    std::istringstream in(times);
    for (std::string s; std::getline(in, s, ',');) {
        frames.push_back(static_cast<int>(std::lround(std::atof(s.c_str()) * 60.0)));
    }
    const auto start = [&] {
        auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
        engine->setLiveControl(false);
        REQUIRE(engine->loadFile(given).has_value());
        engine->setDetailLimits(scene::DetailLimits::offlineDefault());
        engine->setSeekFrameRate(60.0);
        engine->setViewport(640, 360);
        return engine;
    };
    struct Seen {
        glm::vec3 at;
        float yaw;
        float speed;
        std::vector<std::string> how; // what the pose was made from, and what it came to
    };
    const auto look = [](app::Engine& e) {
        std::map<std::string, Seen> out;
        const scene::Composition& comp = *e.composition();
        for (const auto& b : comp.entityWorld().entities()) {
            Seen& s = out[b->name()];
            s = {b->state().position(), b->state().yaw, b->state().speed, {}};
            for (const auto& node : comp.nodes()) {
                if (node->name != b->desc().node) {
                    continue;
                }
                const scene::Transform t = comp.nodeWorldTransform(*node);
                s.how.push_back(fmt::format("node {:.5f} {:.5f} {:.5f}, turned {:.5f} {:.5f} {:.5f} {:.5f}", t.position.x, t.position.y, t.position.z, t.rotation.w, t.rotation.x, t.rotation.y, t.rotation.z));
                for (const scene::RigId id : node->rigs) {
                    const scene::SkinnedRig& rig = comp.scene().rigs[id];
                    float away = 1e9f;
                    for (const scene::Entity& drawn : comp.scene().entities) {
                        away = drawn.rig == id && drawn.visible ? std::min(away, glm::distance(comp.scene().camera.position, drawn.transform.position)) : away;
                    }
                    s.how.push_back(fmt::format("clip {} since {:.5f}, posed at {:.5f}, from the camera {:.2f}", rig.player.currentStateIndex(), rig.player.currentStart(), rig.paletteTime, away));
                    for (const scene::PoseLayer& l : rig.layers.layers()) {
                        if (l.kind == scene::PoseLayerKind::Foot) {
                            const auto& m = l.stance;
                            s.how.push_back(fmt::format("{} span {} {:.4f}; ground {} {:.4f} {:.4f} {:.4f}; held {} span {} {:.4f} at {:.4f}: {:.4f} {:.4f} {:.4f}", l.chainTip, l.contactSpan, l.contactElapsed, l.hasGround,
                                                         l.groundPoint.x, l.groundPoint.y, l.groundPoint.z, m.holding, m.span, m.elapsed, m.time, m.world.x, m.world.y, m.world.z));
                        }
                    }
                    double sum = 0.0;
                    std::uint64_t bits = 0;
                    for (const glm::mat4& m : rig.palette) {
                        for (int c = 0; c < 16; ++c) {
                            bits = bits * 1099511628211ull + std::bit_cast<std::uint32_t>(m[c / 4][c % 4]);
                        }
                        for (int c = 0; c < 4; ++c) {
                            sum += (double)glm::dot(m[c], glm::vec4(1.0f, 3.0f, 7.0f, 11.0f));
                        }
                    }
                    s.how.push_back(fmt::format("palette {:.9f} {:016x}", sum, bits));
                }
            }
        }
        return out;
    };
    std::map<int, std::map<std::string, Seen>> played;
    {
        auto engine = start();
        engine->seekSeconds(0.0);
        FixedStepClock clock(60.0);
        clock.restartAt(0.0);
        for (int f = 0; f <= frames.back(); ++f) {
            engine->update(engine->tick(clock));
            if (std::find(frames.begin(), frames.end(), f) != frames.end()) {
                played[f] = look(*engine);
            }
        }
    }
    for (const int f : frames) {
        auto engine = start();
        engine->seekSeconds(f / 60.0);
        FixedStepClock clock(60.0);
        clock.restartAt(f / 60.0);
        engine->update(engine->tick(clock));
        const auto now = look(*engine);
        int apart = 0;
        std::string who;
        for (const auto& [name, a] : played[f]) {
            const Seen& b = now.at(name);
            if (a.at != b.at || a.yaw != b.yaw || a.speed != b.speed || a.how != b.how) {
                ++apart;
                who += fmt::format("\n    {}: {:.6f} m, yaw {:.6f}, speed {:.6f} (play at {:.4f} {:.4f} {:.4f})", name, glm::length(a.at - b.at), a.yaw - b.yaw,
                                   a.speed - b.speed, a.at.x, a.at.y, a.at.z);
                for (std::size_t i = 0; i < a.how.size() && i < b.how.size(); ++i) {
                    if (a.how[i] != b.how[i]) {
                        who += "\n        played " + a.how[i] + "\n        sought " + b.how[i];
                    }
                }
            }
        }
        fmt::print("SCRUB {:.4f} s: {} of {} bodies apart{}\n", f / 60.0, apart, now.size(), who);
    }
}

// The four seconds of this piece at which a scrub's 32 steps leave one drawn pose millionths away (ADR-3237): a render's 64
// leave none, so one started there has the frame a whole render has.
TEST_CASE("a render started part-way poses the cast as a whole render does", "[scrub][seek][determinism][adr3237]") {
    if (!std::filesystem::exists(std::filesystem::path(AVGEN_SOURCE_DIR) / "assets/farm/cow.glb")) {
        SKIP("assets/farm is not present");
    }
    const auto start = [] {
        auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
        engine->setLiveControl(false);
        REQUIRE(engine->loadFile(std::filesystem::path(AVGEN_SOURCE_DIR) / "tests/fixtures/landscape/glowmere-valley-3.json").has_value());
        engine->setDetailLimits(scene::DetailLimits::offlineDefault());
        engine->setSeekFrameRate(60.0);
        engine->setViewport(640, 360);
        return engine;
    };
    using Poses = std::map<std::string, std::vector<glm::mat4>>;
    const auto drawn = [](app::Engine& e) {
        Poses out;
        const scene::Scene& s = e.composition()->scene();
        for (const scene::Entity& entity : s.entities) {
            if (entity.visible && entity.rig < s.rigs.size()) {
                out[entity.name] = s.rigs[entity.rig].palette;
                out[entity.name].push_back(entity.transform.matrix());
            }
        }
        return out;
    };
    const std::vector<int> seconds{52, 113, 174, 178};
    std::map<int, Poses> whole;
    {
        auto engine = start();
        engine->seekSeconds(0.0);
        FixedStepClock clock(60.0);
        clock.restartAt(0.0);
        for (int f = 0; f <= seconds.back() * 60; ++f) {
            engine->update(engine->tick(clock));
            if (f % 60 == 0 && std::find(seconds.begin(), seconds.end(), f / 60) != seconds.end()) {
                whole[f / 60] = drawn(*engine);
            }
        }
    }
    for (const int s : seconds) {
        auto engine = start();
        engine->seekSeconds(s);
        FixedStepClock clock(60.0);
        clock.restartAt(s);
        engine->update(engine->tick(clock));
        const Poses part = drawn(*engine);
        REQUIRE(part.size() == whole[s].size());
        CHECK(part.size() > 10);
        for (const auto& [name, pose] : whole[s]) {
            INFO(name << " at " << s << " s");
            CHECK((part.at(name) == pose));
        }
    }
}

// What a scrub costs: the first to a second, and then short ones near it, in processor time (the machine is shared).
//   AVGEN_SCRUB_SCENE=path AVGEN_SCRUB_AT=60 avgen_tests "[scrub-cost]"
TEST_CASE("measure: what a scrub costs", "[.][scrub-cost]") {
    const char* given = std::getenv("AVGEN_SCRUB_SCENE");
    const char* times = std::getenv("AVGEN_SCRUB_AT");
    REQUIRE(given != nullptr);
    REQUIRE(times != nullptr);
    const double at = std::atof(times);
    app::Engine engine(app::EngineMode::Offline);
    engine.setLiveControl(false);
    REQUIRE(engine.loadFile(given).has_value());
    engine.setSeekFrameRate(60.0);
    engine.setViewport(640, 360);
    const auto cost = [&](double s) {
        const std::clock_t from = std::clock();
        engine.seekSeconds(s);
        return 1000.0 * static_cast<double>(std::clock() - from) / CLOCKS_PER_SEC;
    };
    const double first = cost(at);
    std::vector<double> near;
    for (int i = 0; i < 24; ++i) {
        near.push_back(cost(at - 0.1 - 0.37 * static_cast<double>((i * 7) % 24)));
    }
    std::sort(near.begin(), near.end());
    fmt::print("COST first {:.1f} ms; near it, median {:.1f} ms, least {:.1f}, most {:.1f}\n", first, near[12], near.front(), near.back());
}
