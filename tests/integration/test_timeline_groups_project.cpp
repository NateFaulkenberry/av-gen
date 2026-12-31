// ADR-2900: the project's `timelineGroups` block and `editor.timeline` on a real engine: a legacy project is untouched,
// the block and the collapsed set round-trip through save and load, a block this build cannot read survives a save,
// and a group edit through `document.patch` is one undo entry that leaves the sequence -- and so playback -- alone.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_tlgroups_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

json actorsJson(int n) {
    json actors = json::array();
    for (int i = 0; i < n; ++i) {
        const std::string id = "alien_" + std::to_string(i);
        actors.push_back(json{{"id", id},
                              {"node", id},
                              {"keys", json::array({json{{"time", 0.0}, {"position", {i * 1.0, 0.0, 0.0}}},
                                                    json{{"time", 4.0}, {"position", {i * 1.0, 0.0, 5.0}}}})},
                              {"clips", json::array({json{{"time", 0.5}, {"clip", "Walk"}}, json{{"time", 2.0}, {"clip", "Run"}}})}});
    }
    return actors;
}

json groupsJson() {
    return json{{"version", 1},
                {"root", json::array({json{{"group", "c0000001"}}})},
                {"groups", json{{"c0000001", json{{"name", "Characters"}, {"color", "#6f8fb5"},
                                                  {"children", json::array({json{{"group", "c0000002"}}, json{{"actor", "alien_2"}}})}}},
                                {"c0000002", json{{"name", "Main"}, {"children", json::array({json{{"actor", "alien_0"}}})}}}}}};
}

// The rig's session is a test client: a client from outside the process, so every group it makes is stamped as the
// agent's (ADR-2972). The block it reads back says so.
json agentGroupsJson() {
    json j = groupsJson();
    for (auto& [id, group] : j["groups"].items()) {
        group["arrangedBy"] = "agent";
    }
    return j;
}

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    explicit Rig(const std::string& name) : root(freshDir(name)) {
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.create", json{{"path", "tl/"}, {"scene", "empty"}});
        ok("document.patch",
           json{{"document", "project"},
                {"patch", json::array({json{{"op", "add"}, {"path", "/sequence"}, {"value", json{{"actors", actorsJson(4)}}}}})}});
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult ok(const std::string& tool, const json& args) {
        auto r = s->call(tool, args);
        INFO(tool << ": " << (r.error ? r.error->message : std::string()));
        REQUIRE(r.success);
        return r;
    }
    api::CallResult patchGroups(const json& value) {
        return s->call("document.patch",
                       json{{"document", "project"},
                            {"patch", json::array({json{{"op", "add"}, {"path", "/timelineGroups"}, {"value", value}}})}});
    }
};

json readFile(const fs::path& p) {
    std::ifstream in(p);
    return json::parse(in);
}

} // namespace

TEST_CASE("a project without groups loads and saves without gaining a block", "[timeline-groups][adr2900]") {
    Rig rig("legacy");
    CHECK(rig.engine.timelineGroups().empty());
    const json sequenceBefore = rig.engine.sequence().toJson();
    const fs::path file = rig.root / "legacy.json";
    REQUIRE(rig.engine.saveProject(file).has_value());
    const json saved = readFile(file);
    CHECK_FALSE(saved.contains("timelineGroups"));
    CHECK_FALSE(saved.value("editor", json::object()).contains("timeline"));
    REQUIRE(rig.engine.loadProject(file).has_value());
    CHECK(rig.engine.timelineGroups().empty());
    CHECK(rig.engine.timelineCollapsed().empty());
    CHECK(rig.engine.sequence().toJson() == sequenceBefore);
}

TEST_CASE("groups and the collapsed set round-trip through save and load", "[timeline-groups][adr2900]") {
    Rig rig("roundtrip");
    REQUIRE(rig.patchGroups(groupsJson()).success);
    rig.engine.setTimelineCollapsed({"c0000002"});
    const fs::path file = rig.root / "rt.json";
    REQUIRE(rig.engine.saveProject(file).has_value());
    const json saved = readFile(file);
    CHECK(saved["timelineGroups"] == agentGroupsJson());
    CHECK(saved["editor"]["timeline"]["collapsed"] == json::array({"c0000002"}));

    app::Engine other{app::EngineMode::Offline};
    REQUIRE(other.loadProject(file).has_value());
    CHECK(other.timelineGroups().toJson() == agentGroupsJson());
    CHECK(other.timelineCollapsed() == std::vector<std::string>{"c0000002"});
}

TEST_CASE("a block this build cannot read is a warning, and is kept for the next save", "[timeline-groups][adr2900]") {
    Rig rig("unread");
    const fs::path file = rig.root / "later.json";
    REQUIRE(rig.engine.saveProject(file).has_value());
    json doc = readFile(file);
    const json later{{"version", 2}, {"root", json::array()}, {"lanes", "something new"}};
    doc["timelineGroups"] = later;
    {
        std::ofstream out(file);
        out << doc.dump(1);
    }
    app::Engine other{app::EngineMode::Offline};
    REQUIRE(other.loadProject(file).has_value());
    CHECK(other.timelineGroups().empty());
    bool warned = false;
    for (const std::string& w : other.projectWarnings()) {
        warned = warned || w.find("timelineGroups") != std::string::npos;
    }
    CHECK(warned);
    const fs::path again = rig.root / "again.json";
    REQUIRE(other.saveProject(again).has_value());
    CHECK(readFile(again)["timelineGroups"] == later);
}

TEST_CASE("a group edit is one undo entry that never touches the sequence or re-bakes it", "[timeline-groups][adr2900][undo]") {
    Rig rig("undo");
    const json sequenceBefore = rig.engine.sequence().toJson();
    const json timelineBefore = rig.engine.timeline().toJson();
    const std::uint64_t installs = rig.engine.sequenceRevision();
    const std::uint64_t groupsRevision = rig.engine.timelineGroupsRevision();

    app::EditCapture capture;
    capture.begin(rig.engine);
    REQUIRE(rig.patchGroups(groupsJson()).success);
    ui::EditCommand command = capture.finish(rig.engine, "Group tracks");
    REQUIRE_FALSE(command.empty());
    REQUIRE(command.blocks != nullptr);
    CHECK(command.timeline == nullptr);   // not a sequence edit
    CHECK(command.automation == nullptr); // and no automation moved
    CHECK(rig.engine.timelineGroupsRevision() != groupsRevision);
    CHECK(rig.engine.sequenceRevision() == installs);

    ui::EditHistory history;
    history.push(std::move(command));
    REQUIRE(history.undo(rig.engine).ok());
    CHECK(rig.engine.timelineGroups().empty());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.engine.timelineGroups().toJson() == agentGroupsJson());

    // Nothing that plays the piece moved: the sequence, the baked timeline, and no install happened.
    CHECK(rig.engine.sequence().toJson() == sequenceBefore);
    CHECK(rig.engine.timeline().toJson() == timelineBefore);
    CHECK(rig.engine.sequenceRevision() == installs);
}

TEST_CASE("a patch that breaks the rules is refused whole", "[timeline-groups][adr2900]") {
    Rig rig("refuse");
    json twice = groupsJson();
    twice["root"].push_back(json{{"actor", "alien_0"}}); // alien_0 is already in Main
    const auto r = rig.patchGroups(twice);
    CHECK_FALSE(r.success);
    CHECK(rig.engine.timelineGroups().empty());
    // Listing an actor the sequence does not have is allowed: it is kept (and not drawn), so an undone deletion finds
    // its group again.
    json ghost = groupsJson();
    ghost["root"].push_back(json{{"actor", "not_here"}});
    CHECK(rig.patchGroups(ghost).success);
}

TEST_CASE("The timeline's height, per-track heights and flat view round-trip with the project", "[timeline-groups][timeline-layout]") {
    Rig rig("view");
    const std::uint64_t before = rig.engine.timelineViewRevision();
    app::Engine::TimelineView view;
    view.density = "compact";
    view.trackDensity = {{"alien_1", "expanded"}};
    view.flat = true;
    rig.engine.setTimelineView(view);
    CHECK(rig.engine.timelineViewRevision() == before + 1);
    rig.engine.setTimelineView(view); // the same view moves nothing
    CHECK(rig.engine.timelineViewRevision() == before + 1);
    const fs::path file = rig.root / "view.json";
    REQUIRE(rig.engine.saveProject(file).has_value());
    const json saved = readFile(file);
    CHECK(saved["editor"]["timeline"]["density"] == "compact");
    CHECK(saved["editor"]["timeline"]["trackDensity"] == json{{"alien_1", "expanded"}});
    CHECK(saved["editor"]["timeline"]["flat"] == true);
    CHECK_FALSE(saved["editor"]["timeline"].contains("collapsed"));

    app::Engine other{app::EngineMode::Offline};
    REQUIRE(other.loadProject(file).has_value());
    CHECK(other.timelineView() == view);
    // A project that never chose keeps no key: the Studio setting decides.
    rig.engine.setTimelineView({});
    REQUIRE(rig.engine.saveProject(file).has_value());
    CHECK_FALSE(readFile(file).value("editor", json::object()).contains("timeline"));
}
