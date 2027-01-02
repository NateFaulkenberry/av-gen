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

    // the store gone: missing, and nothing is wrong with a project that has nothing in it
    fs::remove_all(folder / "assets");
    info = s->call("session.info", json::object());
    CHECK(info.result.at("project").at("assetRootState") == "missing");
    CHECK(info.result.at("project").at("degraded") == false);
    // one that can't be written is a fault whatever the project uses
    fs::create_directories(folder / "assets");
    fs::permissions(folder / "assets", fs::perms::owner_read | fs::perms::owner_exec);
    info = s->call("session.info", json::object());
    CHECK(info.result.at("project").at("assetRootState") == "unwritable");
    CHECK(info.result.at("project").at("degraded") == true);
    fs::permissions(folder / "assets", fs::perms::owner_all);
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
    CHECK(info.result.at("project").at("degraded") == false);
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

#include "api/asset_root.hpp"
#include "audio/arrangement.hpp"
#include "audio/audio_file.hpp"
#include "support/synth.hpp"

#include <fstream>

TEST_CASE("classifyReference: project, project-unmanaged, external and builtin, through symlinked folders",
          "[api][assets][adr2208]") {
    const fs::path root = testsupport::processTempDir() / "asset_root_classify";
    fs::remove_all(root);
    fs::create_directories(root / "P" / "assets" / "audio");
    fs::create_directories(root / "P" / "audio");
    fs::create_directories(root / "elsewhere");
    for (const fs::path& f : {root / "P" / "assets" / "audio" / "a.wav", root / "P" / "audio" / "b.wav",
                              root / "elsewhere" / "c.wav"}) {
        std::ofstream(f) << "x";
    }
    fs::create_directory_symlink(root / "P", root / "link");
    using api::ReferenceScope;
    auto c = api::classifyReference(root / "link", root / "P" / "assets" / "audio" / "a.wav");
    CHECK(c.scope == ReferenceScope::Project);
    CHECK(c.path == "audio/a.wav");
    c = api::classifyReference(root / "P", root / "link" / "audio" / "b.wav");
    CHECK(c.scope == ReferenceScope::ProjectUnmanaged);
    CHECK(c.path == "audio/b.wav");
    c = api::classifyReference(root / "P", root / "elsewhere" / "c.wav");
    CHECK(c.scope == ReferenceScope::External);
    CHECK(fs::path(c.path).filename() == "c.wav");
    c = api::classifyReference(root / "P", root / "P" / "assets" / ".." / ".." / "elsewhere" / "c.wav");
    CHECK(c.scope == ReferenceScope::External); // a path that climbs out is outside
    c = api::classifyReference(root / "P", {}, "builtin:noise");
    CHECK(c.scope == ReferenceScope::Builtin);
    fs::remove_all(root);
}

TEST_CASE("the report lists working references outside the store, and they never make a project degraded",
          "[api][assets][adr2208]") {
    const fs::path root = testsupport::processTempDir() / "asset_root_external";
    fs::remove_all(root);
    fs::create_directories(root / "in");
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
    REQUIRE(s->call("project.create", json{{"path", "E/E.json"}, {"scene", "empty"}}).success);
    // two audio clips: one from outside the project folder, one inside it but outside assets/
    constexpr std::uint32_t rate = 48000;
    const auto tone = audio::AudioFile::fromInterleaved(
        testsupport::interleave(testsupport::sine(220.0f, rate, rate, 0.4f), 2), 2, rate);
    fs::create_directories(root / "E" / "audio");
    REQUIRE(tone.writeWav(root / "in" / "outside.wav").has_value());
    REQUIRE(tone.writeWav(root / "E" / "audio" / "inside.wav").has_value());
    audio::AudioClip a;
    a.file = root / "in" / "outside.wav";
    audio::AudioClip b;
    b.file = root / "E" / "audio" / "inside.wav";
    REQUIRE(engine.setAudioClips({a, b}).has_value());
    const auto r = s->call("project.refresh_assets", json::object());
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.at("externalCount") == 1);
    CHECK(r.result.at("external").at(0).at("kind") == "audioClip");
    CHECK(r.result.at("unmanagedCount") == 1);
    CHECK(r.result.at("unmanaged").at(0).at("path") == "audio/inside.wav");
    CHECK(r.result.at("degraded") == false);
    s->close();
    fs::remove_all(root);
}

TEST_CASE("a link inside the project that leaves every root: external, refused until its target is granted",
          "[api][assets][adr2208]") {
    const fs::path root = testsupport::processTempDir() / "asset_root_links";
    fs::remove_all(root);
    fs::create_directories(root / "projects");
    fs::create_directories(root / "store");            // outside every root the session holds
    fs::create_directories(root / "home" / ".ssh");    // a home-like folder with a dotfile secret
    std::ofstream(root / "home" / ".ssh" / "id_ed25519") << "PRIVATE KEY\n";
    const fs::path glb = testsupport::writeTriangleGlb("asset_root_links");
    fs::copy_file(glb, root / "store" / "kit.glb", fs::copy_options::overwrite_existing);
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.writeRoots = {root / "projects"};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& s = *made;
    s->pump();
    REQUIRE(s->call("project.create", json{{"path", "L/L.json"}, {"scene", "empty"}}).success);
    const fs::path folder = root / "projects" / "L";
    fs::create_directories(folder / "assets" / "models");
    fs::create_directories(folder / "assets" / "textures");
    const fs::path kit = folder / "assets" / "models" / "kit.glb";
    const fs::path key = folder / "assets" / "textures" / "x.png";
    fs::create_symlink(root / "store" / "kit.glb", kit);
    fs::create_symlink(root / "home" / ".ssh" / "id_ed25519", key);

    // classified where the data is
    CHECK(api::classifyReference(folder, kit).scope == api::ReferenceScope::External);
    CHECK(api::classifyReference(folder, key).scope == api::ReferenceScope::External);

    // without a grant: refused, naming the target and how to grant it -- by id and by path
    for (const std::string& id : {std::string("asset://project/models/kit.glb"), kit.string()}) {
        const auto r = s->call("asset.get", json{{"id", id}});
        INFO(r.toWire().dump());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::PermissionDenied);
        CHECK(r.error->details.at("field") == "sandbox");
        CHECK(r.error->details.at("link") == true);
        CHECK(fs::path(r.error->details.at("resolved").get<std::string>()).filename() == "kit.glb");
    }
    // the dotfile behind a harmless-looking asset name is refused the same way
    const auto secret = s->call("asset.get", json{{"id", "asset://project/textures/x.png"}});
    REQUIRE_FALSE(secret.success);
    CHECK(secret.error->code == ai::ToolErrorCode::PermissionDenied);

    api::SessionPermissions perms;
    perms.writeRoots = {root / "projects"};
    {
        const api::PathPolicy policy(perms, &engine);
        CHECK_FALSE(policy.forRead(kit.string()).has_value());
        CHECK_FALSE(policy.forRead(key.string()).has_value());
        CHECK_FALSE(policy.forWrite(kit.string()).has_value()); // never written through
        CHECK_FALSE(policy.forRead((folder / ".." / ".." / "store" / "kit.glb").string()).has_value());
    }
    // with a grant for the target's folder (a read root): the kit reads; the dotfile still does not
    perms.readRoots = {root / "store"};
    {
        const api::PathPolicy policy(perms, &engine);
        CHECK(policy.forRead(kit.string()).has_value());
        CHECK_FALSE(policy.forRead(key.string()).has_value());
        CHECK_FALSE(policy.forWrite(kit.string()).has_value()); // a read root is not a write root
    }
    s->close();
    fs::remove(glb);
    fs::remove_all(root);
}

TEST_CASE("no write through a link (dangling leaf, intermediate folder), and no existence oracle outside the roots",
          "[api][assets][adr2208]") {
    const fs::path root = testsupport::processTempDir() / "asset_root_write_links";
    fs::remove_all(root);
    fs::create_directories(root / "projects" / "W" / "assets");
    fs::create_directories(root / "outside");
    std::ofstream(root / "outside" / "real.txt") << "x";
    const fs::path assets = root / "projects" / "W" / "assets";
    fs::create_symlink(root / "outside" / "planted.plist", assets / "dangling.png"); // the target does not exist
    fs::create_symlink(root / "outside", assets / "dir");                            // an intermediate folder link
    fs::create_symlink(root / "outside" / "real.txt", assets / "existing.png");
    app::Engine engine(app::EngineMode::Offline);
    api::SessionPermissions perms;
    perms.writeRoots = {root / "projects"};
    const api::PathPolicy policy(perms, &engine);

    for (const fs::path& p : {assets / "dangling.png", assets / "dir" / "new.png", assets / "existing.png"}) {
        INFO(p.string());
        const auto w = policy.forWrite(p.string());
        REQUIRE_FALSE(w.has_value());
        CHECK(w.error().code == ai::ToolErrorCode::PermissionDenied);
        CHECK(w.error().details.at("field") == "sandbox");
    }
    CHECK_FALSE(fs::exists(root / "outside" / "planted.plist"));
    CHECK_FALSE(fs::exists(root / "outside" / "new.png"));
    // an ordinary write inside the root is still allowed
    CHECK(policy.forWrite((assets / "ok.png").string()).has_value());

    // reading: a dangling link out and an existing one out are the same refusal
    const auto a = policy.forRead((assets / "dangling.png").string());
    const auto b = policy.forRead((assets / "existing.png").string());
    REQUIRE_FALSE(a.has_value());
    REQUIRE_FALSE(b.has_value());
    CHECK(a.error().code == b.error().code);
    CHECK(a.error().details.at("link") == b.error().details.at("link"));
    fs::remove_all(root);
}

TEST_CASE("project.save_as never copies a link out of the readable folders as content", "[api][assets][adr2208]") {
    const fs::path root = testsupport::processTempDir() / "asset_root_saveas_links";
    fs::remove_all(root);
    fs::create_directories(root / "projects");
    fs::create_directories(root / "secret");
    std::ofstream(root / "secret" / "id_ed25519") << "PRIVATE KEY\n";
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.writeRoots = {root / "projects"};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& s = *made;
    s->pump();
    REQUIRE(s->call("project.create", json{{"path", "A/A.json"}, {"scene", "empty"}}).success);
    fs::create_directories(root / "projects" / "A" / "assets" / "textures");
    fs::create_symlink(root / "secret" / "id_ed25519", root / "projects" / "A" / "assets" / "textures" / "x.png");
    const auto r = s->call("project.save_as", json{{"path", "B/B.json"}});
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK_FALSE(fs::exists(root / "projects" / "B" / "assets" / "textures" / "x.png"));
    REQUIRE(r.result.at("notCopied").size() == 1);
    CHECK(fs::path(r.result.at("notCopied").at(0).get<std::string>()).filename() == "x.png");
    s->close();
    fs::remove_all(root);
}
