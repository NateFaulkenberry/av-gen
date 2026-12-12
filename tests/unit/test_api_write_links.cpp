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
#include <iterator>
#include <string>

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
