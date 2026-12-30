// An animated volume: a grid whose values come from a file of frames, on the clock (`framesFile`). How a Houdini smoke
// or pyro sequence (avgen_export_volume with a frame range) reaches the engine's fog.
//
// Held to the seek rule and the file contract: which frame shows, and how much of the next, is a pure function of the
// time; the scene keeps the path and the frame keys, never the values; what cannot be played is refused at load with
// the file named; the frames are read on demand and stream under a budget.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "scene/composition.hpp"
#include "spatial/grid_field.hpp"
#include "spatial/grid_frames.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

void writeFloats(const fs::path& file, const std::vector<float>& values) {
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(values.data()), static_cast<std::streamsize>(values.size() * sizeof(float)));
}

// `frames` frames of 4 x 3 x 2 cells: cell (i, j, k) of frame f = 1000 f + i + 10 j + 100 k.
std::vector<float> frames(int count) {
    std::vector<float> v;
    for (int f = 0; f < count; ++f) {
        for (int k = 0; k < 2; ++k) {
            for (int j = 0; j < 3; ++j) {
                for (int i = 0; i < 4; ++i) {
                    v.push_back(static_cast<float>(1000 * f + i + 10 * j + 100 * k));
                }
            }
        }
    }
    return v;
}

json gridJson(const std::string& file, int count) {
    return json{{"name", "smoke"},
                {"mode", "scalar"},
                {"resolution", {4, 3, 2}},
                {"boundsMin", {-2.0, 0.0, -1.0}},
                {"boundsMax", {2.0, 3.0, 1.0}},
                {"framesFile", file},
                {"frameCount", count},
                {"frameRate", 24.0}};
}

json sceneWith(const json& grid) {
    return json{{"format", "avgen-scene"}, {"version", 1}, {"name", "vol"}, {"nodes", json::array()},
                {"grids", json::array({grid})}};
}

spatial::GridField sequence(int count, float rate, float start = 0.0f, bool loop = false, bool blend = true) {
    spatial::GridField g;
    g.name = "smoke";
    g.resolution = {4, 3, 2};
    g.framesFile = "art/out/smoke.density.f32";
    g.frameCount = count;
    g.frameRate = rate;
    g.frameStart = start;
    g.loop = loop;
    g.frameBlend = blend;
    return g;
}

} // namespace

TEST_CASE("The frame a sequence grid shows is a pure function of the clock", "[spatial][grid-frames][adr3148]") {
    SECTION("inside the sequence: floor(u) blended toward the next by fract(u)") {
        const spatial::GridField g = sequence(10, 24.0f);
        const spatial::GridFramePick p = spatial::gridFrameAt(g, 3.25 / 24.0);
        CHECK(p.first == 3);
        CHECK(p.second == 4);
        CHECK(p.blend == Approx(0.25f).margin(1e-4));
        const spatial::GridFramePick exact = spatial::gridFrameAt(g, 5.0 / 24.0);
        CHECK(exact.first == 5);
        CHECK(exact.blend == Approx(0.0f).margin(1e-4));
    }
    SECTION("before frameStart: frame 0; past the end: the last frame, held") {
        const spatial::GridField g = sequence(10, 24.0f, 2.0f);
        const spatial::GridFramePick before = spatial::gridFrameAt(g, 1.0);
        CHECK(before.first == 0);
        CHECK(before.second == 0);
        CHECK(before.blend == 0.0f);
        const spatial::GridFramePick start = spatial::gridFrameAt(g, 2.0 + 1.5 / 24.0);
        CHECK(start.first == 1);
        CHECK(start.second == 2);
        const spatial::GridFramePick after = spatial::gridFrameAt(g, 60.0);
        CHECK(after.first == 9);
        CHECK(after.second == 9);
        CHECK(after.blend == 0.0f);
    }
    SECTION("looping wraps, and the last frame blends into the first") {
        const spatial::GridField g = sequence(10, 10.0f, 0.0f, true);
        const spatial::GridFramePick p = spatial::gridFrameAt(g, 2.35); // u = 23.5
        CHECK(p.first == 3);
        CHECK(p.second == 4);
        const spatial::GridFramePick wrap = spatial::gridFrameAt(g, 0.95); // u = 9.5
        CHECK(wrap.first == 9);
        CHECK(wrap.second == 0);
        CHECK(wrap.blend == Approx(0.5f).margin(1e-4));
    }
    SECTION("frameBlend off holds each frame for its whole span") {
        const spatial::GridField g = sequence(10, 24.0f, 0.0f, false, false);
        const spatial::GridFramePick p = spatial::gridFrameAt(g, 3.75 / 24.0);
        CHECK(p.first == 3);
        CHECK(p.second == 3);
        CHECK(p.blend == 0.0f);
    }
    SECTION("the same time gives the same answer whatever came before") {
        const spatial::GridField g = sequence(48, 24.0f, 0.5f, true);
        const spatial::GridFramePick a = spatial::gridFrameAt(g, 7.123);
        (void)spatial::gridFrameAt(g, 1.0);
        const spatial::GridFramePick b = spatial::gridFrameAt(g, 7.123);
        CHECK(a.first == b.first);
        CHECK(a.second == b.second);
        CHECK(a.blend == b.blend);
    }
}

TEST_CASE("A grid's framesFile loads as frames on demand and the scene keeps only the keys",
          "[spatial][grid-frames][adr3148]") {
    const fs::path dir = testsupport::processTempDir() / "grid_frames_load";
    fs::remove_all(dir);
    writeFloats(dir / "art/out/smoke.density.f32", frames(5));
    assets::AssetRegistry registry{dir};
    json grid = gridJson("art/out/smoke.density.f32", 5);
    grid["frameStart"] = 1.5;
    grid["loop"] = true;
    grid["frameBlend"] = false;
    auto comp = scene::Composition::fromJson(sceneWith(grid), registry);
    INFO((comp ? std::string() : comp.error().message));
    REQUIRE(comp.has_value());
    const spatial::GridField& g = (*comp)->grids()[0];
    REQUIRE(g.sequence());
    REQUIRE(g.frames != nullptr);
    CHECK(g.initial.empty()); // nothing loaded up front
    CHECK(g.frames->stats().reads == 0);
    auto f3 = g.frames->frame(3);
    REQUIRE(f3.has_value());
    REQUIRE((*f3)->size() == 24);
    CHECK((**f3)[g.index(3, 2, 1)] == 3123.0f);
    CHECK((**f3)[g.index(0, 0, 0)] == 3000.0f);
    // The scene keeps the path and the frame keys, never the values.
    const json saved = (*comp)->toJson();
    const json& gj = saved.at("grids").at(0);
    CHECK(gj.at("framesFile") == "art/out/smoke.density.f32");
    CHECK(gj.at("frameCount") == 5);
    CHECK(gj.at("frameRate").get<double>() == Approx(24.0));
    CHECK(gj.at("frameStart").get<double>() == Approx(1.5));
    CHECK(gj.at("loop") == true);
    CHECK(gj.at("frameBlend") == false);
    CHECK_FALSE(gj.contains("initial"));
    CHECK_FALSE(gj.contains("initialFile"));
    // A grid without frames writes none of the keys.
    spatial::GridField plain;
    const json pj = plain.toJson();
    CHECK_FALSE(pj.contains("framesFile"));
    CHECK_FALSE(pj.contains("frameCount"));
    CHECK_FALSE(pj.contains("loop"));
}

TEST_CASE("A framesFile that cannot be played is refused at load, naming the file or the key",
          "[spatial][grid-frames][adr3148]") {
    const fs::path dir = testsupport::processTempDir() / "grid_frames_refuse";
    fs::remove_all(dir);
    assets::AssetRegistry registry{dir};
    SECTION("missing") {
        auto comp = scene::Composition::fromJson(sceneWith(gridJson("art/out/none.density.f32", 4)), registry);
        REQUIRE_FALSE(comp.has_value());
        CHECK(comp.error().message.find("none.density.f32") != std::string::npos);
    }
    SECTION("the wrong size for frameCount frames") {
        writeFloats(dir / "art/out/short.density.f32", frames(3));
        auto comp = scene::Composition::fromJson(sceneWith(gridJson("art/out/short.density.f32", 4)), registry);
        REQUIRE_FALSE(comp.has_value());
        CHECK(comp.error().message.find("short.density.f32") != std::string::npos);
        CHECK(comp.error().message.find("4 frames") != std::string::npos);
    }
    SECTION("a value that is not a number, in a late frame") {
        std::vector<float> bad = frames(4);
        bad[3 * 24 + 7] = std::numeric_limits<float>::infinity();
        writeFloats(dir / "art/out/nan.density.f32", bad);
        auto comp = scene::Composition::fromJson(sceneWith(gridJson("art/out/nan.density.f32", 4)), registry);
        REQUIRE_FALSE(comp.has_value());
        CHECK(comp.error().message.find("nan.density.f32") != std::string::npos);
        CHECK(comp.error().message.find("frame 3") != std::string::npos);
    }
    SECTION("keys that would do nothing, or contradict the frames") {
        auto refuse = [](json g, const char* word) {
            auto parsed = spatial::GridField::fromJson(g);
            INFO(g.dump());
            REQUIRE_FALSE(parsed.has_value());
            INFO(parsed.error().message);
            CHECK(parsed.error().message.find(word) != std::string::npos);
        };
        json base = gridJson("art/out/smoke.density.f32", 4);
        json a = base;
        a["initialFile"] = "art/out/still.density.f32";
        refuse(a, "initialFile");
        json b = base;
        b["diffusion"] = 0.5;
        refuse(b, "diffusion");
        json c = base;
        c["injectField"] = "puff";
        refuse(c, "inject");
        json d = base;
        d["mode"] = "vector";
        refuse(d, "scalar");
        json e = base;
        e["frameCount"] = 1;
        refuse(e, "frameCount");
        json f = base;
        f["frameRate"] = 0.0;
        refuse(f, "frameRate");
    }
}

TEST_CASE("The frame store streams under a budget and reads ahead", "[spatial][grid-frames][adr3148]") {
    const fs::path dir = testsupport::processTempDir() / "grid_frames_stream";
    fs::remove_all(dir);
    writeFloats(dir / "smoke.f32", frames(12));
    auto opened = spatial::GridFrames::open(dir / "smoke.f32", 24, 12, "smoke");
    REQUIRE(opened.has_value());
    spatial::GridFrames& store = **opened;
    store.setBudget(4 * 24 * sizeof(float)); // four frames
    for (int f = 0; f < 12; ++f) {
        auto frame = store.frame(f);
        REQUIRE(frame.has_value());
        CHECK((**frame)[0] == static_cast<float>(1000 * f));
        store.prefetch(f + 1);
        CHECK(store.stats().held <= 5); // four, plus a read that may still be in flight
    }
    CHECK(store.stats().reads >= 12);
    // A prefetched frame is answered without another read.
    store.prefetch(2);
    auto again = store.frame(2);
    REQUIRE(again.has_value());
    CHECK((**again)[5] == 2011.0f); // cell (1, 1, 0)
    const auto readsBefore = store.stats().reads;
    REQUIRE(store.frame(2).has_value());
    CHECK(store.stats().reads == readsBefore);
    // Out of range is an error, not a crash.
    CHECK_FALSE(store.frame(12).has_value());
    CHECK_FALSE(store.frame(-1).has_value());
}

TEST_CASE("An animated volume survives save, reopen and Save As, with its file carried",
          "[api][grid-frames][adr3148][self-contained]") {
    const fs::path root =
        fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_gridframes_" + std::to_string(::getpid()));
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
    writeFloats(folder / "art/out/smoke.density.f32", frames(6));
    const auto patched = s->call(
        "document.patch",
        json{{"document", "scene"},
             {"patch", json::array({{{"op", "add"},
                                     {"path", "/grids"},
                                     {"value", json::array({gridJson("art/out/smoke.density.f32", 6)})}}})}});
    INFO((patched.error ? patched.error->message : std::string()));
    REQUIRE(patched.success);
    const auto grids = [&] { return engine.composition()->grids(); };
    REQUIRE(grids().size() == 1);
    REQUIRE(grids()[0].frames != nullptr);
    REQUIRE(s->call("project.save", json::object()).success);
    const auto reopened = s->call("project.open", json{{"path", project.string()}, {"ifDirty", "discard"}});
    INFO((reopened.error ? reopened.error->message : std::string()));
    REQUIRE(reopened.success);
    REQUIRE(grids().size() == 1);
    REQUIRE(grids()[0].frames != nullptr);
    auto f5 = grids()[0].frames->frame(5);
    REQUIRE(f5.has_value());
    CHECK((**f5)[grids()[0].index(3, 2, 1)] == 5123.0f);
    const fs::path fork = work / "Fork" / "";
    const auto forked = s->call("project.save_as", json{{"path", fork.string()}});
    INFO((forked.error ? forked.error->message : std::string()));
    REQUIRE(forked.success);
    std::ifstream in(fork / "Fork.scene.json");
    const json scene = json::parse(in);
    const std::string file = scene.at("grids").at(0).at("framesFile").get<std::string>();
    INFO(file);
    CHECK(fs::exists(fork / file));
    const auto openFork =
        s->call("project.open", json{{"path", forked.result.at("file").get<std::string>()}, {"ifDirty", "discard"}});
    INFO((openFork.error ? openFork.error->message : std::string()));
    REQUIRE(openFork.success);
    REQUIRE(grids().size() == 1);
    REQUIRE(grids()[0].frames != nullptr);
    s.reset();
    fs::remove_all(root);
}
