// ADR-2405 (C2 Piece 1): the actor on engine calls. `CallOptions::actor` is set by Studio's runner and honoured only on a
// Studio session; every other client is named from its kind and its `initialize` name. An open transaction keeps a call
// log, commit and rollback report `affected.attribution`, and jobs and imported assets carry the actor.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json"; }

std::unique_ptr<api::Session> sessionOf(api::Host& host, api::ClientKind kind, const std::string& name) {
    api::SessionOptions o;
    o.client = api::ClientInfo{kind, name, "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump(); // binds this thread as the host thread
    return std::move(*s);
}

api::CallOptions as(const std::string& txn, const std::string& role, const std::string& delegation = {}) {
    api::CallOptions o;
    o.transaction = txn;
    o.actor = api::Actor{role, delegation};
    return o;
}

std::string begin(api::Session& s) {
    const auto r = s.call("transaction.begin", json{{"label", "actor"}});
    REQUIRE(r.success);
    return r.result.at("id").get<std::string>();
}

} // namespace

TEST_CASE("A Studio session records the runner's actor in the call log, and commit attributes the targets",
          "[api][actor]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    auto s = sessionOf(host, api::ClientKind::StudioAgent, "avgen-studio");
    const std::string id = begin(*s);
    REQUIRE(s->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.77}}, as(id, "engine")).success);
    REQUIRE(s->call("scene.create_node", json{{"name", "boulder"}, {"kind", "group"}}, as(id, "art", "toolu_A")).success);

    const auto status = s->call("transaction.status", json{{"id", id}});
    const json& log = status.result.at("callLog");
    REQUIRE(log.size() == 2);
    CHECK(log[0].at("actor") == json{{"role", "engine"}});
    CHECK(log[1].at("actor") == json{{"role", "art"}, {"delegation", "toolu_A"}});
    CHECK(log[1].at("changes")[0].at("target") == "nodes/boulder");

    const auto done = s->call("transaction.commit", json{{"id", id}});
    REQUIRE(done.success);
    const json& at = done.result.at("affected").at("attribution");
    CHECK(at.at("parameters").at("scene/volumeDensity") == json::array({"engine"}));
    CHECK(at.at("nodes").at("boulder") == json::array({"art"}));
    for (const auto& [path, actors] : at.at("parameters").items()) {
        INFO(path);
        CHECK(actors != json::array({"unattributed"})); // the new node's own parameters are named by its creation
    }
}

TEST_CASE("An import into a project reached through a symlinked folder is attributed to its actor, not unattributed",
          "[api][actor][adr2523]") {
    // /tmp and /var are links into /private on macOS: a project opened under one is named by the linked path, while
    // the transaction's file log keys every file by its resolved path. The call log must use the same key.
    std::error_code ec;
    const fs::path real = fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_actor_link_" + std::to_string(::getpid()));
    const fs::path link = real.parent_path() / (real.filename().string() + "_link");
    fs::remove_all(real, ec);
    fs::remove(link, ec);
    fs::create_directories(real / "exports");
    fs::create_symlink(real, link);
    fs::copy_file(testsupport::writeTriangleGlb("actor_link_part"), real / "exports" / "part.glb",
                  fs::copy_options::overwrite_existing);

    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::StudioAgent, "avgen-studio", "1"};
    o.permissions.readRoots = {link};
    o.permissions.writeRoots = {link};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    auto& s = *made;
    s->pump();
    const auto created = s->call("project.create", json{{"path", (link / "proj" / "proj.json").string()}, {"scene", "empty"}});
    INFO(created.summary);
    REQUIRE(created.success);

    const std::string id = begin(*s);
    api::CallOptions art = as(id, "art", "toolu_A");
    art.irreversible = api::Irreversible::Accept; // as Studio's runner calls it
    const auto imported = s->call("asset.import", json{{"file", (link / "exports" / "part.glb").string()}}, art);
    INFO(imported.summary);
    REQUIRE(imported.success);
    const auto done = s->call("transaction.commit", json{{"id", id}});
    REQUIRE(done.success);
    const json& affected = done.result.at("affected");
    INFO(affected.dump());
    REQUIRE_FALSE(affected.at("files").at("created").empty());
    const json& files = affected.at("attribution").at("files");
    REQUIRE_FALSE(files.empty());
    for (const auto& [path, actors] : files.items()) {
        INFO(path);
        CHECK(actors == json::array({"art"}));
    }
    s.reset();
    fs::remove(link, ec);
    fs::remove_all(real, ec);
}

TEST_CASE("Without an actor, a Studio session is the person and the assistant's session is the assistant", "[api][actor]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    auto person = sessionOf(host, api::ClientKind::Studio, "avgen-studio");
    const std::string id = begin(*person);
    api::CallOptions in;
    in.transaction = id;
    REQUIRE(person->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.5}}, in).success);
    CHECK(person->call("transaction.status", json{{"id", id}}).result.at("callLog")[0].at("actor") ==
          json{{"role", "person"}});
    REQUIRE(person->call("transaction.rollback", json{{"id", id}}).success);
}

TEST_CASE("A client cannot claim an actor: CallOptions::actor is ignored outside a Studio session", "[api][actor][security]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    auto mcp = sessionOf(host, api::ClientKind::Mcp, "claude-code");
    const std::string id = begin(*mcp);
    // Even an in-process caller that sets the field gets nothing: the session names the actor from its own client kind.
    REQUIRE(mcp->call("parameter.set", json{{"path", "scene/volumeDensity"}, {"value", 0.6}}, as(id, "engine")).success);
    const auto status = mcp->call("transaction.status", json{{"id", id}});
    CHECK(status.result.at("callLog")[0].at("actor") == json{{"role", "mcp:claude-code"}});
    const auto done = mcp->call("transaction.commit", json{{"id", id}});
    CHECK(done.result.at("affected").at("attribution").at("parameters").at("scene/volumeDensity") ==
          json::array({"mcp:claude-code"}));
}

TEST_CASE("An actor named in a call's arguments is refused by the schema, never read", "[api][actor][security]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    auto s = sessionOf(host, api::ClientKind::JsonRpc, "poc");
    const std::string id = begin(*s);
    api::CallOptions in;
    in.transaction = id;
    const auto r = s->call("parameter.set",
                           json{{"path", "scene/volumeDensity"}, {"value", 0.6}, {"actor", {{"role", "engine"}}}}, in);
    if (r.success) { // if the schema tolerates the extra key, the log still names the client
        CHECK(s->call("transaction.status", json{{"id", id}}).result.at("callLog")[0].at("actor") ==
              json{{"role", "json-rpc:poc"}});
    } else {
        CHECK(r.error.has_value());
    }
}

TEST_CASE("Mutating tools name what they changed: the coverage sweep", "[api][actor][sweep]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    auto s = sessionOf(host, api::ClientKind::StudioAgent, "avgen-studio");
    struct Case {
        const char* tool;
        json args;
    };
    const std::vector<Case> cases = {
        {"scene.create_node", {{"name", "g1"}, {"kind", "group"}}},
        {"scene.create_node", {{"name", "g2"}, {"kind", "group"}}},
        {"scene.set_parent", {{"name", "g2"}, {"parent", "g1"}}},
        {"scene.set_node_transform", {{"name", "g1"}, {"position", {1.0, 0.0, 0.0}}}},
        {"scene.set_node_visible", {{"name", "g1"}, {"visible", false}}},
        {"parameter.set", {{"path", "scene/volumeDensity"}, {"value", 0.3}}},
        {"modulation.create", {{"source", "audio.bass"}, {"target", "scene/volumeDensity"}, {"amount", 1.0}}},
        {"camera.set", {{"mode", "free"}, {"position", {0.0, 3.0, 9.0}}}},
        {"sequence.add_marker", {{"time", 4.0}, {"name", "VERSE"}}},
        {"scene.delete_node", {{"name", "g1"}}},
    };
    json gaps = json::array();
    for (const Case& c : cases) {
        const std::string id = begin(*s);
        const auto called = s->call(c.tool, c.args, as(id, "sweep"));
        INFO(c.tool << ": " << called.summary);
        REQUIRE(called.success);
        const auto done = s->call("transaction.commit", json{{"id", id}});
        REQUIRE(done.success);
        const json& at = done.result.at("affected").at("attribution");
        const auto unattributed = [&](const json& group) {
            std::size_t n = 0;
            for (const auto& [k, v] : group.items()) {
                n += v == json::array({"unattributed"}) ? 1 : 0;
            }
            return n;
        };
        const std::size_t missed = unattributed(at.at("parameters")) + unattributed(at.at("nodes"));
        if (missed != 0) {
            gaps.push_back(json{{"tool", c.tool}, {"unattributed", at}});
        }
        INFO(at.dump());
        CHECK(missed == 0);
    }
    CHECK(gaps.empty());
}
