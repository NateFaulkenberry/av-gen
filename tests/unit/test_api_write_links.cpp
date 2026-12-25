// 113's security read (2026-12-01): no write ever goes through a symbolic link. The write gate (PathPolicy::forWrite)
// refuses a path with a link below its root, and the writers publish through api::writeFileAtomic / copyFileAtomic
// (an exclusive temporary file and a rename), so a link planted at a staging name, at the manifest, at the project
// file or at the scene file is refused or replaced -- never followed -- and nothing outside changes.

#include "api/compensation.hpp"
#include "api/open_for_write.hpp"
#include "api/path_policy.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/exr.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "graph/graph.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "params/serialization.hpp"
#include "scene/motion_database_io.hpp"
#include "scene/motion_pack.hpp"
#include "support/gltf_fixture.hpp"
#include "support/motion_fixtures.hpp"
#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    explicit Rig(const std::string& name) {
        root = testsupport::processTempDir() / name;
        fs::remove_all(root);
        fs::create_directories(root / "projects");
        fs::create_directories(root / "in");
        fs::create_directories(root / "outside");
        std::ofstream(root / "outside" / "victim") << "UNTOUCHED";
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {root / "in"};
        o.permissions.writeRoots = {root / "projects"};
        o.permissions.network = true; // no test here gets as far as a fetch
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    ~Rig() {
        if (s) s->close();
        fs::remove_all(root);
    }
    [[nodiscard]] bool victimUntouched() const { return slurp(root / "outside" / "victim") == "UNTOUCHED"; }
};

} // namespace

TEST_CASE("forWrite refuses a dangling leaf link and an intermediate-folder link", "[api][paths][security]") {
    Rig rig("write_links_gate");
    const fs::path dir = rig.root / "projects" / "P";
    fs::create_directories(dir);
    fs::create_symlink(rig.root / "outside" / "planted.plist", dir / "dangling.json"); // target does not exist
    fs::create_symlink(rig.root / "outside", dir / "sub");
    api::SessionPermissions perms;
    perms.writeRoots = {rig.root / "projects"};
    const api::PathPolicy policy(perms, &rig.engine);
    for (const fs::path& p : {dir / "dangling.json", dir / "sub" / "new.json", dir / "sub" / "victim"}) {
        INFO(p.string());
        const auto w = policy.forWrite(p.string());
        REQUIRE_FALSE(w.has_value());
        CHECK(w.error().code == ai::ToolErrorCode::PermissionDenied);
        CHECK(w.error().details.at("field") == "sandbox");
        CHECK(w.error().details.at("link") == true);
    }
    CHECK(policy.forWrite((dir / "ok.json").string()).has_value());
    CHECK_FALSE(fs::exists(rig.root / "outside" / "planted.plist"));
}

TEST_CASE("writeFileAtomic replaces a link at its target and never follows it", "[api][paths][security]") {
    Rig rig("write_links_atomic");
    const fs::path target = rig.root / "projects" / "f.json";
    fs::create_symlink(rig.root / "outside" / "victim", target);
    REQUIRE(api::writeFileAtomic(target, "NEW").has_value());
    CHECK_FALSE(fs::is_symlink(fs::symlink_status(target)));
    CHECK(slurp(target) == "NEW");
    CHECK(rig.victimUntouched());
}

TEST_CASE("asset.import: a link planted at the old staging name or at the manifest is never followed",
          "[api][paths][security]") {
    Rig rig("write_links_import");
    REQUIRE(rig.s->call("project.create", json{{"path", "P/P.json"}, {"scene", "empty"}}).success);
    const fs::path dir = rig.root / "projects" / "P";
    const fs::path glb = testsupport::writeTriangleGlb("write_links_import");
    fs::copy_file(glb, rig.root / "in" / "kit.glb", fs::copy_options::overwrite_existing);
    fs::create_directories(dir / "assets" / "models");
    fs::create_symlink(rig.root / "outside" / "victim", dir / "assets" / "models" / ".kit.glb.importing");
    if (fs::exists(dir / "assets" / "manifest.json")) {
        fs::remove(dir / "assets" / "manifest.json");
    }
    fs::create_directories(dir / "assets");
    std::ofstream(rig.root / "outside" / "manifest-victim") << "UNTOUCHED";
    fs::create_symlink(rig.root / "outside" / "manifest-victim", dir / "assets" / "manifest.json");
    const auto r = rig.s->call("asset.import", json{{"file", (rig.root / "in" / "kit.glb").string()}});
    INFO(r.toWire().dump());
    // the import may succeed or be refused; either way nothing outside changes and no link was written through
    CHECK(rig.victimUntouched());
    CHECK(slurp(rig.root / "outside" / "manifest-victim") == "UNTOUCHED");
    if (r.success) {
        CHECK_FALSE(fs::is_symlink(fs::symlink_status(dir / "assets" / "models" / "kit.glb")));
    }
    fs::remove(glb);
}

TEST_CASE("project.save refuses a linked project file; a linked scene file is replaced, not followed",
          "[api][paths][security]") {
    Rig rig("write_links_save");
    REQUIRE(rig.s->call("project.create", json{{"path", "P/P.json"}, {"scene", "empty"}}).success);
    const fs::path dir = rig.root / "projects" / "P";
    // the project file swapped for a link to a file outside
    fs::remove(dir / "P.json");
    fs::create_symlink(rig.root / "outside" / "victim", dir / "P.json");
    const auto saved = rig.s->call("project.save", json::object());
    INFO(saved.toWire().dump());
    CHECK_FALSE(saved.success);
    CHECK(rig.victimUntouched());
    // a scene file that is a link: the scene writer publishes beside it and replaces the link
    const fs::path scene = dir / "linked.scene.json";
    fs::create_symlink(rig.root / "outside" / "victim", scene);
    REQUIRE(rig.engine.saveComposition(scene).has_value());
    CHECK_FALSE(fs::is_symlink(fs::symlink_status(scene)));
    CHECK(rig.victimUntouched());
}

TEST_CASE("asset.import of audio: a link planted at <project>/audio/<name> is replaced, never written through",
          "[api][paths][security]") {
    Rig rig("write_links_audio");
    REQUIRE(rig.s->call("project.create", json{{"path", "P/P.json"}, {"scene", "empty"}}).success);
    const fs::path dir = rig.root / "projects" / "P";
    constexpr std::uint32_t rate = 48000;
    const auto tone = audio::AudioFile::fromInterleaved(
        testsupport::interleave(testsupport::sine(220.0f, rate, rate, 0.4f), 2), 2, rate);
    REQUIRE(tone.writeWav(rig.root / "in" / "tone.wav").has_value());
    fs::create_directories(dir / "audio");
    fs::create_symlink(rig.root / "outside" / "victim", dir / "audio" / "tone.wav");
    const auto r = rig.s->call("asset.import", json{{"file", (rig.root / "in" / "tone.wav").string()}});
    INFO(r.toWire().dump());
    CHECK(rig.victimUntouched());
    if (r.success) {
        CHECK_FALSE(fs::is_symlink(fs::symlink_status(dir / "audio" / "tone.wav")));
    }
}

TEST_CASE("render outputs: a planted frame_000000.png or .exr link is replaced, never written through",
          "[api][paths][security]") {
    Rig rig("write_links_render");
    const fs::path out = rig.root / "projects" / "renders";
    fs::create_directories(out);
    fs::create_symlink(rig.root / "outside" / "victim", out / "frame_000000.png");
    const std::vector<std::uint8_t> rgba(4 * 4 * 4, 200);
    REQUIRE(assets::writePng(out / "frame_000000.png", 4, 4, rgba).has_value());
    CHECK_FALSE(fs::is_symlink(fs::symlink_status(out / "frame_000000.png")));
    CHECK(rig.victimUntouched());
    fs::create_symlink(rig.root / "outside" / "victim", out / "frame_000000.exr");
    const std::vector<float> rgbaF(4 * 4 * 4, 0.5f);
    REQUIRE(assets::writeExr(out / "frame_000000.exr", 4, 4, rgbaF).has_value());
    CHECK_FALSE(fs::is_symlink(fs::symlink_status(out / "frame_000000.exr")));
    CHECK(rig.victimUntouched());
}

// ADR-2208's follow-ups. Writers that no tool reaches yet, and the two that were left on a fixed name or an ofstream, all
// publish through writeFileAtomic now: a link standing at the target is replaced and what it pointed at is not written.
TEST_CASE("the project file, a graph file and a motion database replace a planted link", "[api][paths][security]") {
    Rig rig("write_links_writers");
    const fs::path dir = rig.root / "projects" / "W";
    fs::create_directories(dir);
    const auto plant = [&](const char* name) {
        fs::create_symlink(rig.root / "outside" / "victim", dir / name);
        return dir / name;
    };
    {
        params::ParameterSet params;
        params::Modulator modulator;
        const fs::path file = plant("project.json");
        REQUIRE(params::saveProjectFile(file, params, modulator, nullptr, nullptr).has_value());
        CHECK_FALSE(fs::is_symlink(fs::symlink_status(file)));
        CHECK(json::parse(slurp(file)).is_object());
    }
    {
        graph::Graph g;
        const fs::path file = plant("graph.json");
        REQUIRE(g.saveFile(file).has_value());
        CHECK_FALSE(fs::is_symlink(fs::symlink_status(file)));
    }
    {
        const scene::MotionPack pack = testsupport::probePack();
        auto built = scene::buildMotionDatabase(pack, testsupport::probeOptions());
        REQUIRE(built.has_value());
        const fs::path file = plant("probe.motiondb");
        REQUIRE(scene::writeMotionDatabase(*built, file).has_value());
        CHECK_FALSE(fs::is_symlink(fs::symlink_status(file)));
        CHECK_FALSE(fs::exists(dir / "probe.motiondb.partial")); // the fixed temp name is gone
        REQUIRE(scene::readMotionDatabase(file).has_value());
    }
    CHECK(rig.victimUntouched());
}

TEST_CASE("an EXR is encoded in memory: no staging file, and a link at the old staging name is left alone",
          "[api][paths][security]") {
    Rig rig("write_links_exr");
    const fs::path out = rig.root / "projects" / "exr";
    fs::create_directories(out);
    fs::create_symlink(rig.root / "outside" / "victim", out / ".frame.exr.stage");
    const std::vector<float> rgba(4 * 4 * 4, 0.25f);
    REQUIRE(assets::writeExr(out / "frame.exr", 4, 4, rgba).has_value());
    CHECK(fs::is_symlink(fs::symlink_status(out / ".frame.exr.stage"))); // never touched, never needed
    CHECK(rig.victimUntouched());
    auto read = assets::readExr(out / "frame.exr");
    REQUIRE(read.has_value());
    CHECK(read->width == 4);
}

TEST_CASE("a rollback restores a replaced file over a link planted since, never through it", "[api][paths][security]") {
    Rig rig("write_links_rollback");
    const fs::path dir = rig.root / "projects" / "R";
    fs::create_directories(dir);
    const fs::path file = dir / "scene.json";
    std::ofstream(file) << "CURRENT";
    api::CompensationLog log; // outside any transaction
    log.record({ai::ToolContext::FileEvent::Kind::Replaced, file, ai::ToolContext::FileRole::ProjectAsset, "PREVIOUS"});
    fs::remove(file);
    fs::create_symlink(rig.root / "outside" / "victim", file);
    const auto outcome = log.rollback({});
    CHECK(outcome.restored.size() == 1);
    CHECK_FALSE(fs::is_symlink(fs::symlink_status(file)));
    CHECK(slurp(file) == "PREVIOUS");
    CHECK(rig.victimUntouched());
}


// ADR-3279: a tool that checks a folder and writes a file further down is stopped by a link anywhere on the way, before the
// first file is written. One row a tool and a place; the link leads to a folder, or to a file, outside the session's own.
TEST_CASE("No tool that writes a file writes outside through a link in the project", "[api][paths][security][adr3279]") {
    struct Row {
        const char* name;
        const char* tool;
        std::function<json(const fs::path& in)> args;
        const char* link; // in the project
        bool file = false;   // a link to a file; else to a folder
        bool beside = false; // the tool works, and writes under another name
    };
    const auto named = [](const char* key, const char* file) {
        return [=](const fs::path& in) { return json{{key, (in / file).string()}}; };
    };
    const auto pond = [](const fs::path&) {
        return json{{"name", "lake"}, {"outline", {{0, 0}, {20, -2}, {26, 10}, {10, 16}, {-4, 8}}}, {"level", 1.5}, {"look", "lake"}};
    };
    const auto picture = [](const fs::path&) { return json{{"url", "https://example.com/bark.png"}, {"name", "bark"}}; };
    const std::vector<Row> rows{
        {"localize, the audio folder", "project.localize_assets", [](const fs::path&) { return json::object(); }, "audio"},
        {"localize, the file", "project.localize_assets", [](const fs::path&) { return json::object(); }, "audio/song.wav", true, true},
        {"a model's own folder", "asset.import", named("file", "tri.gltf"), "assets/models/tri"},
        {"a folder in the model's", "asset.import", named("file", "tri.gltf"), "assets/models/tri/data"},
        {"a stem, the folder", "audio.import_stem",
         [](const fs::path& in) { return json{{"file", (in / "song.wav").string()}, {"key", "drums"}}; }, "audio"},
        {"water, the folder", "scene.create_water", pond, "assets/water"},
        {"water, the file", "scene.create_water", pond, "assets/water/lake.glb", true},
        {"water, a name the writer used to take on the way", "scene.create_water", pond, "assets/water/.lake.glb.tmp", true, true},
        {"a picture from the web", "reference.fetch_image", picture, "references/web"},
        {"a new project, its assets folder", "project.create", [](const fs::path&) { return json{{"path", "P/P.json"}}; }, "assets"},
    };
    for (const Row& row : rows) {
        DYNAMIC_SECTION(row.name) {
            Rig rig("write_links_table");
            const fs::path in = rig.root / "in";
            const fs::path dir = rig.root / "projects" / "P";
            const auto tone = audio::AudioFile::fromInterleaved(std::vector<float>(16000, 0.1f), 1, 16000);
            REQUIRE(tone.writeWav(in / "song.wav").has_value());
            fs::create_directories(in / "data");
            std::ofstream(in / "data" / "tri.bin", std::ios::binary) << std::string(36, '\0');
            std::ofstream(in / "tri.gltf")
                << json{{"asset", {{"version", "2.0"}}},
                        {"buffers", json::array({{{"uri", "data/tri.bin"}, {"byteLength", 36}}})},
                        {"bufferViews", json::array({{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", 36}}})},
                        {"accessors", json::array({{{"bufferView", 0}, {"componentType", 5126}, {"count", 3}, {"type", "VEC3"},
                                                     {"min", {0, 0, 0}}, {"max", {1, 1, 0}}}})},
                        {"meshes", json::array({{{"primitives", json::array({{{"attributes", {{"POSITION", 0}}}}})}}})},
                        {"nodes", json::array({{{"mesh", 0}}})},
                        {"scenes", json::array({{{"nodes", {0}}}})},
                        {"scene", 0}}
                       .dump();
            const bool creates = std::string(row.tool) == "project.create";
            if (!creates) {
                REQUIRE(rig.s->call("project.create", json{{"path", "P/P.json"}, {"scene", "empty"}}).success);
            }
            if (std::string(row.tool) == "project.localize_assets") {
                REQUIRE(rig.engine.loadAudio(in / "song.wav").has_value());
            }
            // A link stands where the tool will write; what it leads to is kept as it is.
            const fs::path link = dir / row.link;
            std::error_code ec;
            fs::remove_all(link, ec);
            fs::create_directories(link.parent_path());
            const fs::path target = row.file ? rig.root / "outside" / "victim" : rig.root / "outside";
            fs::create_symlink(target, link);
            const auto r = rig.s->call(row.tool, row.args(in));
            const std::string message = r.error ? r.error->message : std::string{};
            INFO(r.toWire().dump());
            CHECK_FALSE(fs::exists(dir / "assets" / "models" / "tri" / "tri.gltf"));
            CHECK(rig.victimUntouched());
            CHECK(std::distance(fs::directory_iterator(rig.root / "outside"), fs::directory_iterator{}) == 1);
            if (!r.success) { // the link is named, with where it leads
                CHECK(r.error->code == ai::ToolErrorCode::PermissionDenied);
                CHECK(message.find("/P/" + std::string(row.link) + "' is a link to") != std::string::npos);
                CHECK(message.find("nothing was written") != std::string::npos);
            }
            CHECK(r.success == row.beside);
        }
    }
}

TEST_CASE("The tools write where the person's projects folder is itself a link", "[api][paths][security][adr3279]") {
    Rig rig("write_links_above");
    fs::create_directory_symlink(rig.root / "projects", rig.root / "Linked");
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.readRoots = {rig.root / "in"};
    o.permissions.writeRoots = {rig.root / "Linked"};
    rig.s->close();
    auto made = api::Session::create(std::move(o), rig.host);
    REQUIRE(made.has_value());
    rig.s = std::move(*made);
    rig.s->pump();
    const auto tone = audio::AudioFile::fromInterleaved(std::vector<float>(16000, 0.1f), 1, 16000);
    REQUIRE(tone.writeWav(rig.root / "in" / "song.wav").has_value());
    const auto ok = [&](const char* tool, const json& args) {
        const auto r = rig.s->call(tool, args);
        INFO(tool << " " << r.toWire().dump());
        CHECK(r.success);
    };
    ok("project.create", json{{"path", (rig.root / "Linked" / "P" / "P.json").string()}, {"scene", "empty"}});
    ok("scene.create_water", json{{"name", "lake"}, {"outline", {{0, 0}, {20, -2}, {26, 10}, {10, 16}, {-4, 8}}}, {"level", 1.5}, {"look", "lake"}});
    REQUIRE(rig.engine.loadAudio(rig.root / "in" / "song.wav").has_value());
    ok("project.localize_assets", json::object());
    CHECK(fs::is_regular_file(rig.root / "projects" / "P" / "assets" / "water" / "lake.glb"));
    CHECK(fs::is_regular_file(rig.root / "projects" / "P" / "audio" / "song.wav"));
}
