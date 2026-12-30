// The Engine API level 3 batch, phase A (ADR-2170..2175): what the S8 end-to-end PoC and the UI-readiness audit
// (113-engine-architecture/05-ui-readiness) found the level-2 contract could lose or hide.
//
//   ADR-2170  a scene edited as a document is saved as a document, and a render's snapshot carries it;
//   ADR-2171  project.open/create/close refuse to discard unsaved work, project.save_as/create refuse to replace a
//             file, and save_as makes a self-contained project;
//   ADR-2173  asset.import never writes over a different file of the same name; asset.get resolves directly;
//   ADR-2174  transaction.commit and transaction.rollback report what they affected;
//   ADR-2175  a route's processor chain is the project document's.
//
// Everything runs through a real `api::Session` over a real `app::Engine`, as an outside client drives it.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "api/describe.hpp"
#include "audio/audio_file.hpp"
#include "support/gltf_fixture.hpp"
#include "support/synth.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_api3_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

void checkOutput(const api::Session& s, const std::string& tool, const api::CallResult& r) {
    const ai::Tool* t = s.tools().find(tool);
    REQUIRE(t != nullptr);
    REQUIRE_FALSE(t->definition.outputSchema.is_null());
    const auto problem = ai::validateAgainstSchema(t->definition.outputSchema, r.result, tool);
    INFO((problem ? problem->message : std::string{}) << "\n" << r.result.dump(2).substr(0, 4000));
    CHECK_FALSE(problem.has_value());
}

std::string readText(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

json readJson(const fs::path& p) { return json::parse(readText(p)); }

fs::path writeBoxGlb(const std::string& name, float height) {
    std::vector<testsupport::GlbMesh> meshes(1);
    meshes[0].node = "Body";
    meshes[0].material = "Stone";
    testsupport::appendBox(meshes[0], {-0.5f, 0.0f, -0.5f}, {0.5f, height, 0.5f});
    return testsupport::writeMeshesGlb(name + "_" + std::to_string(getpid()), meshes);
}

const json kRed = json::array({1.0, 0.0, 0.0});

struct Rig {
    fs::path root;
    fs::path read;
    fs::path write;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    explicit Rig(const std::string& name) : root(freshDir(name)), read(root / "exports"), write(root / "work") {
        fs::create_directories(read);
        fs::create_directories(write);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {read};
        o.permissions.writeRoots = {write};
        host.setOfferedTimePolicies({app::TimePolicy::Offline, app::TimePolicy::Stepped});
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    api::CallResult call(const std::string& tool, const json& args, const api::CallOptions& o = {}) {
        return s->call(tool, args, o);
    }
    api::CallResult ok(const std::string& tool, const json& args, const api::CallOptions& o = {}) {
        auto r = call(tool, args, o);
        INFO(tool << ": " << code(r) << "\n" << args.dump().substr(0, 2000));
        REQUIRE(r.success);
        return r;
    }
    json scene() { return ok("document.get", json{{"document", "scene"}}).result.at("content"); }
    json background() { return scene().at("environment").at("background"); }
    void paintBackground(const json& colour = kRed) {
        ok("document.patch", json{{"document", "scene"},
                                  {"patch", json::array({{{"op", "replace"},
                                                          {"path", "/environment/background"},
                                                          {"value", colour}}})}});
    }
    // A project with an empty scene, one imported model and a node made from its id: the PoC's first steps.
    std::string build(const std::string& project) {
        ok("project.create", json{{"path", std::filesystem::path(project).has_extension() || project.ends_with('/') ? project : project + "/"}, {"scene", "empty"}});
        fs::copy_file(writeBoxGlb("api3_box", 2.0f), read / "box.glb", fs::copy_options::overwrite_existing);
        const auto imported = ok("asset.import", json{{"file", (read / "box.glb").string()}});
        const std::string id = imported.result.at("id").get<std::string>();
        ok("scene.create_node", json{{"name", "box"}, {"asset", id}});
        return id;
    }
};

bool nodeNamed(const json& scene, const std::string& name) {
    for (const json& n : scene.value("nodes", json::array())) {
        if (n.value("name", std::string{}) == name) {
            return true;
        }
    }
    return false;
}

// A node that LOADED (toJson also writes a node the load skipped for a missing asset, verbatim: ADR-2151).
bool liveNode(const app::Engine& engine, const std::string& name) {
    const scene::Composition* comp = engine.composition();
    if (comp == nullptr) {
        return false;
    }
    return std::any_of(comp->nodes().begin(), comp->nodes().end(), [&](const auto& n) { return n->name == name; });
}

} // namespace

// ---- ADR-2170: scene edits survive a save ---------------------------------------------------------------------

TEST_CASE("A patched background survives project.save and a reopen, and the save writes the scene file",
          "[api][api3][adr2170]") {
    Rig rig("bg_save");
    rig.build("tide");
    rig.ok("project.save", json::object());
    const fs::path folder = rig.write / "tide";
    rig.paintBackground();
    const auto saved = rig.ok("project.save", json::object());
    checkOutput(*rig.s, "project.save", saved);
    CHECK(saved.result.at("scene") == (folder / "tide.scene.json").string());
    // The scene file holds the edit; the project names it.
    CHECK(readJson(folder / "tide.scene.json").at("environment").at("background") == kRed);
    CHECK(readJson(folder / "tide.json").at("assets").at("scene").at("path").at("path") == "tide.scene.json");

    // A fresh engine opening the project sees it, and the node from its asset id.
    Rig fresh("bg_save_reopen");
    fs::copy(folder, fresh.write / "tide", fs::copy_options::recursive);
    fresh.ok("project.open", json{{"path", "tide"}});
    CHECK(fresh.background() == kRed);
    CHECK(liveNode(fresh.engine, "box"));
    // A save with nothing patched since writes no scene.
    CHECK(fresh.ok("project.save", json::object()).result.at("scene").is_null());
}

TEST_CASE("A render's snapshot of a patched session carries the patch, and resolves the scene's asset ids",
          "[api][api3][adr2170]") {
    Rig rig("bg_copy");
    rig.build("tide");
    rig.paintBackground();
    const fs::path copy = rig.root / "scratch" / "snapshot-0.json";
    fs::create_directories(copy.parent_path());
    // What render.capture and render.start load (api/render_tools.cpp): a copy written elsewhere.
    REQUIRE(rig.engine.writeProjectCopy(copy).has_value());
    const json written = readJson(copy);
    REQUIRE(written.at("assets").at("scene").contains("inline"));
    CHECK(written.at("assets").at("scene").at("base") == (rig.write / "tide").string());

    app::Engine render(app::EngineMode::Offline);
    REQUIRE(render.loadProject(copy).has_value());
    REQUIRE(render.composition() != nullptr);
    const json scene = render.composition()->toJson();
    CHECK(scene.at("environment").at("background") == kRed);
    // The node built from asset://project/models/box.glb loaded: its id resolved against the live project's folder.
    CHECK(nodeNamed(scene, "box"));
    CHECK(render.unresolvedReferences().empty());
    CHECK(liveNode(render, "box"));
}

TEST_CASE("A patch a rollback undid is not an unsaved scene edit, and diff_saved does not clear a real one",
          "[api][api3][adr2170]") {
    Rig rig("bg_rollback");
    rig.build("tide");
    rig.ok("project.save", json::object());
    const auto begun = rig.ok("transaction.begin", json{{"label", "try red"}});
    const std::string txn = begun.result.at("id").get<std::string>();
    api::CallOptions in;
    in.transaction = txn;
    rig.ok("document.patch",
           json{{"document", "scene"},
                {"patch", json::array({{{"op", "replace"}, {"path", "/environment/background"}, {"value", kRed}}})}},
           in);
    CHECK(rig.engine.sceneDocumentEdited());
    rig.ok("transaction.rollback", json{{"id", txn}});
    CHECK_FALSE(rig.engine.sceneDocumentEdited());
    CHECK(rig.ok("project.save", json::object()).result.at("scene").is_null());

    rig.paintBackground();
    const auto diff = rig.ok("project.diff_saved", json::object());
    INFO(diff.result.dump());
    CHECK(rig.engine.revisions().dirty());
    CHECK(rig.engine.sceneDocumentEdited());
}

TEST_CASE("project.save_as writes a self-contained project that does not point back at the old one",
          "[api][api3][adr2170][adr2171]") {
    Rig rig("save_as");
    rig.build("tide");
    rig.ok("project.save", json::object());
    rig.paintBackground();
    const fs::path oldFolder = rig.write / "tide";
    const fs::path newFolder = rig.write / "fork";
    const auto saved = rig.ok("project.save_as", json{{"path", newFolder.string() + "/"}});
    checkOutput(*rig.s, "project.save_as", saved);
    CHECK(saved.result.at("scene") == (newFolder / "fork.scene.json").string());
    CHECK(saved.result.at("previous") == (oldFolder / "tide.json").string());
    CHECK(fs::exists(newFolder / "fork.scene.json"));
    CHECK(fs::exists(newFolder / "assets" / "models" / "box.glb"));
    CHECK(fs::exists(newFolder / "assets" / "manifest.json"));
    // Nothing in the new project or its scene names the old folder.
    for (const fs::path& file : {newFolder / "fork.json", newFolder / "fork.scene.json"}) {
        INFO(file);
        const std::string text = readText(file);
        CHECK(text.find("tide") == std::string::npos);
        CHECK(text.find(oldFolder.string()) == std::string::npos);
    }
    // The session works in the new project.
    CHECK(rig.engine.projectPath() == newFolder / "fork.json");
    CHECK(rig.ok("session.info", json::object()).result.at("project").at("folder") == newFolder.string());

    // The old project can go: the fork opens whole without it, background and node included.
    fs::remove_all(oldFolder);
    Rig fresh("save_as_reopen");
    fs::copy(newFolder, fresh.write / "fork", fs::copy_options::recursive);
    const auto opened = fresh.ok("project.open", json{{"path", "fork"}});
    CHECK_FALSE(opened.result.contains("unresolved"));
    CHECK(fresh.background() == kRed);
    CHECK(nodeNamed(fresh.scene(), "box"));
    CHECK(liveNode(fresh.engine, "box"));
}

// ---- ADR-2171: ifDirty and ifExists ----------------------------------------------------------------------------

TEST_CASE("project.open and project.create refuse to discard unsaved work unless ifDirty: discard",
          "[api][api3][adr2171]") {
    Rig rig("ifdirty");
    rig.ok("project.create", json{{"path", "a/"}, {"scene", "empty"}});
    rig.ok("project.create", json{{"path", "b/"}, {"scene", "empty"}, {"ifDirty", "refuse"}}); // a was clean
    rig.ok("project.open", json{{"path", "a"}});
    rig.ok("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
    const auto revisions = rig.engine.revisions();

    for (const auto& [tool, args] : {std::pair{std::string("project.open"), json{{"path", "b"}}},
                                     std::pair{std::string("project.create"), json{{"path", "c/"}}},
                                     std::pair{std::string("project.close"), json::object()}}) {
        INFO(tool);
        const auto refused = rig.call(tool, args);
        CHECK(code(refused) == "FAILED_PRECONDITION");
        REQUIRE(refused.error.has_value());
        CHECK(refused.error->details.at("dirty") == true);
        CHECK(refused.error->details.at("revisions").at("project") == revisions.project);
        CHECK(rig.engine.projectPath() == rig.write / "a" / "a.json");
        CHECK(rig.engine.revisions() == revisions);
    }
    CHECK_FALSE(fs::exists(rig.write / "c"));

    // An edit set back to its saved value is not unsaved work.
    rig.ok("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 0.0}});
    rig.ok("project.open", json{{"path", "b"}});

    // A patch is unsaved work too (ADR-2170), and discard drops it.
    rig.paintBackground();
    CHECK(code(rig.call("project.open", json{{"path", "a"}})) == "FAILED_PRECONDITION");
    rig.ok("project.open", json{{"path", "a"}, {"ifDirty", "discard"}});
    CHECK(rig.background() != kRed);
}

TEST_CASE("project.close drops the project, refuses unsaved work, and is a no-op with nothing open",
          "[api][api3][adr2171]") {
    Rig rig("close");
    const auto idle = rig.ok("project.close", json::object());
    checkOutput(*rig.s, "project.close", idle);
    CHECK(idle.result.at("closed").is_null());

    rig.build("tide");
    rig.ok("project.save", json::object());
    const auto closed = rig.ok("project.close", json::object());
    checkOutput(*rig.s, "project.close", closed);
    CHECK(closed.result.at("closed") == (rig.write / "tide" / "tide.json").string());
    CHECK(closed.result.at("discarded") == false);
    CHECK(rig.engine.projectPath().empty());
    CHECK(rig.engine.composition() == nullptr);
    CHECK(rig.engine.assets().sceneCount() == 0);
    CHECK(rig.ok("session.info", json::object()).result.at("project").at("state") == "none");

    rig.ok("project.open", json{{"path", "tide"}});
    rig.ok("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.0}});
    CHECK(code(rig.call("project.close", json::object())) == "FAILED_PRECONDITION");
    const auto discarded = rig.ok("project.close", json{{"ifDirty", "discard"}});
    CHECK(discarded.result.at("discarded") == true);
}

TEST_CASE("project.save_as and project.create refuse to replace a file unless ifExists: overwrite",
          "[api][api3][adr2171]") {
    Rig rig("ifexists");
    rig.ok("project.create", json{{"path", "other/"}, {"scene", "empty"}});
    const std::string otherBytes = readText(rig.write / "other" / "other.json");
    rig.ok("project.create", json{{"path", "mine/"}, {"scene", "empty"}});

    const auto refused = rig.call("project.save_as", json{{"path", "other/"}});
    CHECK(code(refused) == "CONFLICT");
    REQUIRE(refused.error.has_value());
    CHECK(refused.error->details.at("path") == (rig.write / "other" / "other.json").string());
    CHECK(readText(rig.write / "other" / "other.json") == otherBytes);
    CHECK(rig.engine.projectPath() == rig.write / "mine" / "mine.json");

    // Its own file is not a conflict.
    rig.ok("project.save_as", json{{"path", "mine/"}});

    CHECK(code(rig.call("project.create", json{{"path", "other/"}})) == "CONFLICT");
    const auto replaced = rig.ok("project.create", json{{"path", "other/"}, {"ifExists", "overwrite"}});
    CHECK(replaced.result.at("replaced") == true);

    rig.ok("project.open", json{{"path", "mine"}});
    rig.ok("project.save_as", json{{"path", "other/"}, {"ifExists", "overwrite"}});
    CHECK(rig.engine.projectPath() == rig.write / "other" / "other.json");
}

// ---- ADR-2173: assets ------------------------------------------------------------------------------------------

TEST_CASE("Re-importing a revised file under the same name is refused, or versioned, never written over",
          "[api][api3][adr2173]") {
    Rig rig("reimport");
    const std::string id = rig.build("tide");
    const fs::path copy = rig.write / "tide" / "assets" / "models" / "box.glb";
    const std::string before = readText(copy);

    fs::copy_file(writeBoxGlb("api3_box_tall", 5.0f), rig.read / "box.glb", fs::copy_options::overwrite_existing);
    const auto refused = rig.call("asset.import", json{{"file", (rig.read / "box.glb").string()}});
    CHECK(code(refused) == "CONFLICT");
    REQUIRE(refused.error.has_value());
    CHECK(refused.error->details.at("id") == id);
    CHECK(refused.error->details.at("existingSha256") != refused.error->details.at("sha256"));
    CHECK(readText(copy) == before);

    const auto versioned = rig.ok("asset.import", json{{"file", (rig.read / "box.glb").string()}, {"ifExists", "version"}});
    checkOutput(*rig.s, "asset.import", versioned);
    CHECK(versioned.result.at("id") == "asset://project/models/box-2.glb");
    CHECK(versioned.result.at("versionOf") == id);
    CHECK(readText(copy) == before);
    // The same revised bytes again are the version already there.
    const auto again = rig.ok("asset.import", json{{"file", (rig.read / "box.glb").string()}});
    CHECK(again.result.at("duplicate") == true);
    CHECK(again.result.at("id") == "asset://project/models/box-2.glb");
}

TEST_CASE("asset.get resolves an id or path directly: a busy read root or a copied project is not NOT_FOUND",
          "[api][api3][adr2173]") {
    Rig rig("asset_get");
    // More files in the first read root than the catalogue walk lists (its cap is 2,000).
    for (int i = 0; i < 2001; ++i) {
        std::ofstream(rig.read / ("frame_" + std::to_string(i) + ".png")) << "x";
    }
    const std::string id = rig.build("tide");
    rig.ok("project.save", json::object());
    // A copy of the project folder, opened in place of the original.
    fs::copy(rig.write / "tide", rig.write / "copy", fs::copy_options::recursive);
    fs::rename(rig.write / "copy" / "tide.json", rig.write / "copy" / "copy.json");
    rig.ok("project.open", json{{"path", "copy"}});

    const auto got = rig.ok("asset.get", json{{"id", id}});
    checkOutput(*rig.s, "asset.get", got);
    CHECK(got.result.at("path") == (rig.write / "copy" / "assets" / "models" / "box.glb").string());
    CHECK(got.result.at("source") == "project");
    CHECK(got.result.at("manifest").is_object());
    // A real file past the catalogue's cap, by path.
    const auto frame = rig.ok("asset.get", json{{"id", (rig.read / "frame_2000.png").string()}});
    CHECK(frame.result.at("type") == "texture");
    CHECK(code(rig.call("asset.get", json{{"id", "asset://project/models/nothing.glb"}})) == "NOT_FOUND");
}

// ---- ADR-2174: affected resources ------------------------------------------------------------------------------

TEST_CASE("transaction.commit and rollback report routes, nodes and parameters affected, not only values",
          "[api][api3][adr2174]") {
    Rig rig("affected");
    const std::string id = rig.build("tide");
    rig.ok("project.save", json::object());
    auto txn = rig.ok("transaction.begin", json::object()).result.at("id").get<std::string>();
    api::CallOptions in;
    in.transaction = txn;
    // A route and nothing else: level 2 reported "0 parameter value(s) changed".
    rig.ok("modulation.create", json{{"source", "audio.bass"}, {"target", "nodes/box/scale"}, {"amount", 0.5}}, in);
    auto committed = rig.ok("transaction.commit", json{{"id", txn}});
    checkOutput(*rig.s, "transaction.commit", committed);
    const json& a = committed.result.at("affected");
    INFO(a.dump(2));
    CHECK(a.at("domains") == json::array({"routes"}));
    REQUIRE(a.at("routes").at("added").size() == 1);
    CHECK(a.at("routes").at("added")[0].at("target") == "nodes/box/scale");
    CHECK(a.at("parameters").at("changed").empty());
    CHECK(a.at("jobs").empty());
    CHECK_FALSE(committed.result.contains("changedTargets"));

    txn = rig.ok("transaction.begin", json::object()).result.at("id").get<std::string>();
    in.transaction = txn;
    rig.ok("scene.create_node", json{{"name", "twin"}, {"asset", id}}, in);
    rig.ok("parameter.set", json{{"path", "nodes/box/position"}, {"value", {1.0, 0.0, 0.0}}}, in);
    const auto rolled = rig.ok("transaction.rollback", json{{"id", txn}});
    const json& r = rolled.result.at("affected");
    INFO(r.dump(2));
    CHECK(r.at("nodes").at("removed") == json::array({"twin"}));
    CHECK(std::find(r.at("parameters").at("changed").begin(), r.at("parameters").at("changed").end(),
                    json("nodes/box/position")) != r.at("parameters").at("changed").end());
    CHECK(std::find(r.at("parameters").at("removed").begin(), r.at("parameters").at("removed").end(),
                    json("nodes/twin/position")) != r.at("parameters").at("removed").end());
    CHECK(r.at("scene").at("hashBefore") != r.at("scene").at("hashAfter"));
}

// ---- ADR-2175: a route's chain ---------------------------------------------------------------------------------

TEST_CASE("modulation.create takes the project document's chain: one route delays, offsets and thresholds",
          "[api][api3][adr2175]") {
    Rig rig("chain");
    rig.build("tide");
    const json chain{{"delayMs", 120.0}, {"offset", -0.2}, {"threshold", "subtract"}, {"thresholdLevel", 0.55},
                     {"attackMs", 10.0}, {"decayMs", 90.0}, {"gain", 12.0}};
    const auto made = rig.ok("modulation.create",
                             json{{"source", "audio.bass"}, {"target", "nodes/box/emissiveBoost"}, {"chain", chain}});
    const json& c = made.result.at("chain");
    CHECK(c.at("delayMs").get<double>() == Catch::Approx(120.0));
    CHECK(c.at("threshold") == "subtract");
    CHECK(c.at("thresholdLevel").get<double>() == Catch::Approx(0.55));
    CHECK(c.at("gain").get<double>() == Catch::Approx(12.0));
    const auto& route = rig.engine.modulator().routes().back();
    CHECK(route.chain.delayMs == Catch::Approx(120.0f));
    CHECK(route.chain.offset == Catch::Approx(-0.2f));
    // The listing reports the same chain, and the saved project writes it.
    const auto listed = rig.ok("modulation.list", json{{"target", "nodes/box/emissiveBoost"}});
    CHECK(listed.result.at("routes")[0].at("chain").at("delayMs") == c.at("delayMs"));
    // A key the chain does not read, and the level-2 flat keys, are refused.
    CHECK(code(rig.call("modulation.create", json{{"source", "audio.bass"},
                                                  {"target", "nodes/box/scale"},
                                                  {"chain", {{"delay", 5}}}})) == "INVALID_ARGUMENTS");
    CHECK(code(rig.call("modulation.create",
                        json{{"source", "audio.bass"}, {"target", "nodes/box/scale"}, {"attackMs", 5}})) ==
          "INVALID_ARGUMENTS");
}

// ---- ADR-3208: a route's depth signal and a track's loop -----------------------------------------------------------

TEST_CASE("modulation.create and set_route take a depth signal and its range", "[api][api3][adr3208]") {
    Rig rig("depth");
    rig.build("tide");
    const auto made = rig.ok("modulation.create", json{{"source", "audio.mid"}, {"target", "nodes/box/emissiveBoost"},
                                                       {"depthSource", "audio.bass"}, {"depthMin", 0.25}});
    CHECK(made.result.at("depthSource") == "audio.bass");
    const std::size_t index = rig.engine.modulator().routes().size() - 1;
    const auto route = [&]() -> const params::ModRoute& { return rig.engine.modulator().routes()[index]; };
    CHECK(route().depthMin == Catch::Approx(0.25f));
    CHECK(route().depthMax == Catch::Approx(1.0f));
    CHECK(route().depthId != signals::kInvalidSignal);

    CHECK(rig.ok("modulation.set_route", json{{"index", index}, {"depthMax", 0.5}}).result.at("depthMin") == Catch::Approx(0.25));
    CHECK(route().depthMax == Catch::Approx(0.5f));
    // A signal that is not there, and a range with nothing to follow, are refused and change nothing.
    CHECK(code(rig.call("modulation.set_route", json{{"index", index}, {"depthSource", "audio.nope"}})) == "NOT_FOUND");
    CHECK(route().depthSource == "audio.bass");
    CHECK_FALSE(rig.ok("modulation.set_route", json{{"index", index}, {"depthSource", ""}}).result.contains("depthSource"));
    CHECK(route().depthMin == 0.0f);
    CHECK(route().depthMax == 1.0f);
    CHECK(code(rig.call("modulation.set_route", json{{"index", index}, {"depthMin", 0.5}})) == "INVALID_ARGUMENTS");
    CHECK(code(rig.call("modulation.create", json{{"source", "audio.mid"}, {"target", "nodes/box/scale"},
                                                  {"depthMax", 0.5}})) == "INVALID_ARGUMENTS");
}

TEST_CASE("sequencer.add_keyframe sets a track's loop, and leaves it alone when not told", "[api][api3][adr3208]") {
    Rig rig("loop");
    rig.build("tide");
    const auto key = [&](double time, json more = json::object()) {
        json args{{"target", "nodes/box/emissiveBoost"}, {"time", time}, {"value", time}, {"interp", "linear"}};
        args.update(more);
        return rig.ok("sequencer.add_keyframe", args).result;
    };
    key(0.0);
    CHECK(key(2.0, {{"loopLength", 4.0}}).at("loopLength") == Catch::Approx(4.0));
    CHECK(key(1.0).at("loopLength") == Catch::Approx(4.0));
    const params::Track* track = rig.engine.timeline().findTrack("nodes/box/emissiveBoost", -1);
    REQUIRE(track != nullptr);
    CHECK(track->evaluate(5.0)[0] == Catch::Approx(1.0f));
    CHECK_FALSE(key(1.0, {{"loopLength", 0.0}}).contains("loopLength"));
    CHECK(code(rig.call("sequencer.add_keyframe", json{{"target", "nodes/box/emissiveBoost"}, {"time", 0.0},
                                                       {"loopLength", -1.0}})) != "");
}

// ---- phase B: what a host that runs no frames reports (ADR-2179; the clean-room S8's findings) --------------------

namespace {

fs::path writeClickWav(const fs::path& path, float seconds = 4.0f) {
    constexpr std::uint32_t rate = 48000;
    const auto frames = static_cast<std::size_t>(seconds * rate);
    auto mono = testsupport::mix(testsupport::clickTrack(120.0f, rate, frames), testsupport::sine(60.0f, rate, frames, 0.4f));
    auto file = audio::AudioFile::fromInterleaved(testsupport::interleave(mono, 2), 2, rate);
    REQUIRE(file.writeWav(path).has_value());
    return path;
}

} // namespace

TEST_CASE("scene.get_summary and camera.get report the camera camera.set placed, on a host that runs no frames",
          "[api][api3][adr2179]") {
    Rig rig("stale_camera");
    rig.build("tide");
    rig.ok("camera.set", json{{"position", {3.0, 4.0, 9.0}}, {"target", {0.0, 1.0, 0.0}}, {"fovDegrees", 35.0}});
    const json summary = rig.ok("scene.get_summary", json::object()).result.at("camera");
    CHECK(summary.at("position")[0].get<double>() == Catch::Approx(3.0));
    CHECK(summary.at("position")[2].get<double>() == Catch::Approx(9.0));
    CHECK(summary.at("fovDegrees").get<double>() == Catch::Approx(35.0).margin(0.01));
    const json effective = rig.ok("camera.get", json::object()).result.at("effective");
    CHECK(effective.at("position")[1].get<double>() == Catch::Approx(4.0));
}

TEST_CASE("the tempo and the analysis are there without a running transport, and events read when they fired",
          "[api][api3][adr2179]") {
    Rig rig("analysis");
    rig.build("tide");
    writeClickWav(rig.read / "click.wav");
    rig.ok("asset.import_audio", json{{"file", (rig.read / "click.wav").string()}});
    const json audio = rig.ok("sequence.get_state", json::object()).result.at("audio");
    INFO(audio.dump());
    CHECK(audio.at("beatCount").get<int>() > 0);
    CHECK(audio.at("tempoBpm").get<double>() == Catch::Approx(120.0).margin(3.0));
    CHECK(audio.at("tempoSource").is_string());
    const json analysis = rig.ok("audio.get_analysis", json::object()).result;
    CHECK(analysis.at("hasFrame") == true);

    // Step a beat at a time; a one-frame event fired inside a stepped frame is reported by signal.list.
    rig.ok("transport.set_policy", json{{"policy", "stepped"}});
    int fired = 0;
    for (int i = 0; i < 48; ++i) {
        rig.ok("transport.step", json{{"frames", 1}, {"fps", 12.0}});
        const json signals = rig.ok("signal.list", json{{"query", "audio.onset"}}).result.at("signals");
        for (const json& sig : signals) {
            if (sig.at("name") == "audio.onset" && sig.value("fired", false)) {
                ++fired;
            }
        }
    }
    CHECK(fired >= 4); // a click every 0.5 s, 4 s stepped
}

TEST_CASE("a route that binds and does nothing says so in its result and the call's warnings",
          "[api][api3][adr2179]") {
    Rig rig("route_warning");
    rig.build("tide"); // the box's material emits nothing
    const auto made =
        rig.ok("modulation.create", json{{"source", "audio.bass"}, {"target", "nodes/box/emissiveBoost"}, {"amount", 2.0}});
    CHECK(made.result.at("bound") == true);
    CHECK(made.result.at("liveness").at("verdict") == "dead");
    bool warned = false;
    for (const api::Warning& w : made.warnings) {
        warned = warned || (w.code == "route.dead" && w.message.find("node-emits-nothing") != std::string::npos);
    }
    CHECK(warned);
    const json listed = rig.ok("modulation.list", json{{"target", "nodes/box/emissiveBoost"}}).result.at("routes");
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].at("liveness").at("verdict") == "dead");
    // A live route has no warning.
    const auto live = rig.ok("modulation.create", json{{"source", "audio.bass"}, {"target", "nodes/box/scale"}, {"amount", 0.2}});
    CHECK(live.result.at("liveness").at("verdict") == "live");
    CHECK(live.warnings.empty());
}

TEST_CASE("the most-used read and edit tools return what their output schemas say", "[api][api3][adr2179]") {
    Rig rig("output_schemas");
    rig.build("tide");
    writeClickWav(rig.read / "click.wav", 2.0f);
    const std::vector<std::pair<std::string, json>> calls = {
        {"asset.import_audio", {{"file", (rig.read / "click.wav").string()}}},
        {"parameter.list_groups", json::object()},
        {"parameter.search", {{"query", "box"}}},
        {"parameter.get", {{"paths", {"nodes/box/scale", "nope/nope"}}}},
        {"parameter.set", {{"path", "nodes/box/scale"}, {"value", 1.2}}},
        {"parameter.reset", {{"path", "nodes/box/scale"}}},
        {"signal.list", {{"query", "bass"}}},
        {"modulation.create", {{"source", "audio.bass"}, {"target", "nodes/box/scale"}}},
        {"modulation.list", json::object()},
        {"modulation.set_depth", {{"index", 0}, {"amount", 0.5}}},
        {"modulation.remove", {{"index", 0}}},
        {"scene.get_summary", json::object()},
        {"scene.find_nodes", json::object()},
        {"scene.get_node", {{"name", "box"}}},
        {"scene.set_node_transform", {{"name", "box"}, {"position", {0.0, 1.0, 0.0}}}},
        {"scene.set_node_visible", {{"name", "box"}, {"visible", true}}},
        {"camera.get", json::object()},
        {"camera.set", {{"position", {0.0, 2.0, 8.0}}}},
        {"environment.get", json::object()},
        {"environment.set", {{"values", {{"env/intensity", 0.8}}}}},
        {"lighting.list", json::object()},
        {"material.list", json::object()},
        {"audio.get_analysis", json::object()},
        {"sequence.get_state", json::object()},
        {"sequencer.get_state", json::object()},
        {"sequencer.set_playhead", {{"seconds", 1.0}}},
        {"asset.list", json::object()},
        {"asset.search", {{"query", "box"}}},
        {"asset.list_importable", json::object()},
        {"capability.list_tools", json::object()},
        {"entity.list", json::object()},
        {"field.list", json::object()},
        {"render.probe", {{"node", "box"}}},
        {"render.probe", json::object()},
        {"project.get_state", json::object()},
        {"project.open", {{"path", "tide"}, {"ifDirty", "discard"}}},
    };
    for (const auto& [tool, args] : calls) {
        INFO(tool << " " << args.dump());
        const auto r = rig.call(tool, args);
        INFO(code(r));
        REQUIRE(r.success);
        checkOutput(*rig.s, tool, r);
    }
}

TEST_CASE("render.probe's rectangle is the node's geometry, not a box around it", "[api][api3][adr2179]") {
    Rig rig("probe");
    rig.ok("project.create", json{{"path", "p/"}, {"scene", "empty"}});
    // A thin diagonal rod, rotated: its axis-aligned box is a cube 4 m on a side; the rod itself fills a sliver.
    std::vector<testsupport::GlbMesh> meshes(1);
    meshes[0].node = "Rod";
    meshes[0].material = "Stone";
    testsupport::appendBox(meshes[0], {-0.05f, 0.0f, -0.05f}, {0.05f, 4.0f, 0.05f});
    fs::copy_file(testsupport::writeMeshesGlb("api3_rod_" + std::to_string(getpid()), meshes), rig.read / "rod.glb",
                  fs::copy_options::overwrite_existing);
    const auto imported = rig.ok("asset.import", json{{"file", (rig.read / "rod.glb").string()}});
    rig.ok("scene.create_node", json{{"name", "rod"}, {"asset", imported.result.at("id")}});
    rig.ok("scene.set_node_transform", json{{"name", "rod"}, {"rotation", {0.0, 0.0, 45.0}}});
    rig.ok("camera.set", json{{"position", {0.0, 1.5, 10.0}}, {"target", {0.0, 1.5, 0.0}}, {"fovDegrees", 40.0}});
    const json node = rig.ok("render.probe", json{{"node", "rod"}, {"width", 1000}, {"height", 1000}, {"aspect", 1.0}})
                          .result.at("node");
    INFO(node.dump());
    CHECK(node.at("rectangleFrom") == "geometry");
    // The rod's projected rectangle: as wide as tall (45 degrees), about 2.83 m each at 10 m. Its world box's 8
    // corners, the nearer face 1.45 m closer, project wider than the rod by the depth's perspective.
    const double w = node.at("pixels").at("right").get<double>() - node.at("pixels").at("left").get<double>();
    const double h = node.at("pixels").at("bottom").get<double>() - node.at("pixels").at("top").get<double>();
    CHECK(w == Catch::Approx(h).epsilon(0.08));
    const double focal = 500.0 / std::tan(glm::radians(20.0));
    CHECK(w == Catch::Approx(2.0 * 4.0 * std::sin(glm::radians(45.0)) / 10.0 * focal * 0.5 + 0.1 / 10.0 * focal).epsilon(0.1));
}

TEST_CASE("the packaged reference names no source file, ADR or repository script in its generated headers",
          "[api][api3][adr2179]") {
    const ai::ToolRegistry registry = api::makeCatalogueRegistry();
    for (const api::Artefact& a : api::generatedArtefacts(registry)) {
        if (a.relativePath.extension() != ".md") {
            continue;
        }
        INFO(a.relativePath);
        const std::string head = a.contents.substr(0, std::min<std::size_t>(a.contents.size(), 600));
        CHECK(head.find("src/") == std::string::npos);
        CHECK(head.find("tools/gen_api.sh") == std::string::npos);
        CHECK(head.find("ADR-") == std::string::npos);
        CHECK(head.find("tests/") == std::string::npos);
    }
}
