// The project's creative direction (ADR-3203): five text fields the person writes or an agent drafts. The rules are the
// engine's, so these tests try every route an agent could use to change the person's text, and the person's own routes
// (typing, Keep, undo, redo, save, reopen).

#include "ai/context.hpp"
#include "ai/tool_api.hpp"
#include "ai/transaction.hpp"
#include "api/attach_endpoint.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "params/creative_direction.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <set>
#include <fstream>
#include <regex>
#include <sstream>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
using params::DirectionField;
using params::DirectionStatus;
namespace fs = std::filesystem;

namespace {

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message << " / " << r.error->recovery);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

constexpr const char* kAgentTool = "project.set_creative_direction";
constexpr const char* kPersonTool = "project.write_creative_direction";

struct Rig {
    fs::path root;
    fs::path work;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path folder;
    fs::path project;

    explicit Rig(const std::string& name, api::ClientKind kind = api::ClientKind::Test, bool create = true)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_cd_" + name + "_" + std::to_string(getpid()))) {
        fs::remove_all(root);
        work = root / "work";
        fs::create_directories(work);
        s = session(kind);
        if (create) {
            const auto r = s->call("project.create", json{{"path", "dir/"}, {"scene", "empty"}});
            INFO(code(r));
            REQUIRE(r.success);
            folder = fs::path(r.result.at("folder").get<std::string>());
            project = fs::path(r.result.at("file").get<std::string>());
        }
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    std::unique_ptr<api::Session> session(api::ClientKind kind) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "test", "1"};
        o.permissions.writeRoots = {work};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        (*made)->pump();
        return std::move(*made);
    }
    api::CallResult call(const char* tool, json args = json::object(), const api::CallOptions& o = {}) {
        return s->call(tool, std::move(args), o);
    }
    // What the person does from the box: through a Studio-kind session, as Studio's operator session is.
    api::CallResult person(json args) {
        auto studio = session(api::ClientKind::Studio);
        return studio->call(kPersonTool, std::move(args));
    }
    api::CallResult type(const std::string& field, const std::string& text) {
        return person(json{{"field", field}, {"text", text}});
    }
    api::CallResult keep(const std::string& field) { return person(json{{"field", field}, {"keep", true}}); }
    params::DirectionStatus status(DirectionField f) const { return engine.creativeDirection().status(f); }
    std::string text(DirectionField f) const { return engine.creativeDirection().entry(f).text; }
    json block() { return engine.projectBlock("creativeDirection"); }
};

} // namespace

// ---- the value type ---------------------------------------------------------------------------------------------

TEST_CASE("a draft fills an empty field or replaces a draft, and never the person's text", "[creative-direction][model]") {
    params::CreativeDirection d;
    CHECK(d.empty());
    auto out = d.applyDrafts({{DirectionField::World, "a tide pool at night"}, {DirectionField::Look, "wet stone"}});
    CHECK(out.applied.size() == 2);
    CHECK(out.refused.empty());
    CHECK(d.status(DirectionField::World) == DirectionStatus::Draft);
    out = d.applyDrafts({{DirectionField::World, "a quarry at dawn"}});
    CHECK(out.applied.size() == 1);
    CHECK(d.entry(DirectionField::World).text == "a quarry at dawn");

    REQUIRE(d.setByPerson(DirectionField::Look, "my own look").has_value());
    CHECK(d.status(DirectionField::Look) == DirectionStatus::Yours);
    out = d.applyDrafts({{DirectionField::Look, "something else"}, {DirectionField::Mood, "calm"}});
    REQUIRE(out.refused.size() == 1);
    CHECK(out.refused[0].field == DirectionField::Look);
    CHECK(out.refused[0].reason.find("the person's own text") != std::string::npos);
    CHECK(out.applied == std::vector<DirectionField>{DirectionField::Mood});
    CHECK(d.entry(DirectionField::Look).text == "my own look");
}

TEST_CASE("typing makes text the person's, Keep turns a draft into the person's, blank text empties", "[creative-direction][model]") {
    params::CreativeDirection d;
    (void)d.applyDrafts({{DirectionField::Avoid, "no people"}});
    CHECK_FALSE(d.keep(DirectionField::World)); // empty
    CHECK(d.keep(DirectionField::Avoid));
    CHECK(d.status(DirectionField::Avoid) == DirectionStatus::Yours);
    CHECK_FALSE(d.keep(DirectionField::Avoid)); // already theirs
    (void)d.applyDrafts({{DirectionField::Movement, "slow drift"}});
    REQUIRE(d.setByPerson(DirectionField::Movement, "fast").has_value()); // typing over a draft
    CHECK(d.status(DirectionField::Movement) == DirectionStatus::Yours);
    REQUIRE(d.setByPerson(DirectionField::Movement, "  \n ").has_value());
    CHECK(d.status(DirectionField::Movement) == DirectionStatus::Empty);
}

TEST_CASE("a field holds at most 1000 characters, counted as characters, and no control characters",
          "[creative-direction][model]") {
    params::CreativeDirection d;
    CHECK(d.setByPerson(DirectionField::World, std::string(1000, 'a')).has_value());
    CHECK_FALSE(d.setByPerson(DirectionField::World, std::string(1001, 'a')).has_value());
    std::string wide;
    for (int i = 0; i < 1000; ++i) {
        wide += "\xC3\xA9"; // e acute: two bytes, one character
    }
    CHECK(d.setByPerson(DirectionField::Look, wide).has_value());
    CHECK_FALSE(d.setByPerson(DirectionField::Look, wide + "x").has_value());
    CHECK_FALSE(d.setByPerson(DirectionField::Look, std::string("a\0b", 3)).has_value());
    CHECK_FALSE(d.setByPerson(DirectionField::Look, "\xFF\xFE").has_value());
    CHECK(d.setByPerson(DirectionField::Look, "two\nlines\tand a tab").has_value());
    const auto out = d.applyDrafts({{DirectionField::Mood, std::string(1001, 'b')}, {DirectionField::Avoid, "fine"}});
    REQUIRE(out.refused.size() == 1);
    CHECK(out.refused[0].reason.find("1001") != std::string::npos);
    CHECK(d.status(DirectionField::Mood) == DirectionStatus::Empty);
}

TEST_CASE("the block reads back what it writes, and a project with no text writes nothing", "[creative-direction][model]") {
    params::CreativeDirection d;
    CHECK(d.toJson().is_null());
    REQUIRE(d.setByPerson(DirectionField::World, "w").has_value());
    (void)d.applyDrafts({{DirectionField::Mood, "m"}});
    const json j = d.toJson();
    CHECK(j.at("world") == json{{"text", "w"}, {"status", "yours"}});
    CHECK(j.at("mood") == json{{"text", "m"}, {"status", "draft"}});
    CHECK_FALSE(j.contains("look"));
    auto back = params::CreativeDirection::fromJson(j);
    REQUIRE(back.has_value());
    CHECK(*back == d);
    CHECK_FALSE(params::CreativeDirection::fromJson(json{{"world", "text only"}}).has_value());
    CHECK_FALSE(params::CreativeDirection::fromJson(json{{"world", {{"text", "x"}, {"status", "owner"}}}}).has_value());
    CHECK_FALSE(params::CreativeDirection::fromJson(json{{"other", {{"text", "x"}, {"status", "yours"}}}}).has_value());
    std::vector<std::string> problems;
    const auto lenient = params::CreativeDirection::fromJsonLenient(
        json{{"world", {{"text", "ok"}, {"status", "yours"}}}, {"look", 7}, {"zzz", 1}}, problems);
    CHECK(lenient.entry(DirectionField::World).text == "ok");
    CHECK(lenient.status(DirectionField::Look) == DirectionStatus::Empty);
    CHECK(problems.size() == 2);
}

TEST_CASE("a restore keeps the person's text that differs and takes the snapshot's everywhere else", "[creative-direction][model]") {
    params::CreativeDirection snapshot;
    (void)snapshot.applyDrafts({{DirectionField::World, "old draft"}, {DirectionField::Look, "old look draft"}});
    params::CreativeDirection now = snapshot;
    REQUIRE(now.setByPerson(DirectionField::World, "typed since").has_value());
    (void)now.applyDrafts({{DirectionField::Look, "newer draft"}});
    std::vector<DirectionField> kept;
    const auto restored = params::CreativeDirection::restoreKeepingPerson(now, snapshot, &kept);
    CHECK(restored.entry(DirectionField::World).text == "typed since");
    CHECK(restored.status(DirectionField::World) == DirectionStatus::Yours);
    CHECK(restored.entry(DirectionField::Look).text == "old look draft"); // a draft is not protected
    CHECK(kept == std::vector<DirectionField>{DirectionField::World});
}

// ---- the person's route -----------------------------------------------------------------------------------------

TEST_CASE("a new project starts with an empty direction and saves no block", "[creative-direction][engine]") {
    Rig rig("new");
    CHECK(rig.engine.creativeDirection().empty());
    CHECK(rig.block().is_null());
    REQUIRE(rig.call("project.save").success);
    CHECK(readFile(rig.project).find("creativeDirection") == std::string::npos);
}

TEST_CASE("typing, Keep and clearing are the person's, each one undo step, and the project is edited",
          "[creative-direction][engine][undo]") {
    Rig rig("person");
    REQUIRE(rig.call("project.save").success);
    CHECK_FALSE(rig.engine.revisions().dirty());
    ui::EditHistory history;
    const auto step = [&](const std::string& label, const std::function<void()>& act) {
        app::EditCapture capture;
        capture.begin(rig.engine);
        act();
        history.push(capture.finish(rig.engine, label));
    };
    step("Type", [&] { REQUIRE(rig.type("world", "a drowned city").success); });
    CHECK(history.undoSize() == 1);
    CHECK(rig.status(DirectionField::World) == DirectionStatus::Yours);
    CHECK(rig.engine.revisions().dirty());
    // An agent's draft in another field, then the person keeps it.
    step("Draft", [&] { REQUIRE(rig.call(kAgentTool, json{{"look", "green glass"}}).success); });
    CHECK(rig.status(DirectionField::Look) == DirectionStatus::Draft);
    step("Keep", [&] { REQUIRE(rig.keep("look").success); });
    CHECK(rig.status(DirectionField::Look) == DirectionStatus::Yours);
    CHECK(history.undoSize() == 3);
    step("Clear", [&] { REQUIRE(rig.type("world", "").success); });
    CHECK(rig.status(DirectionField::World) == DirectionStatus::Empty);
    CHECK(history.undoSize() == 4);

    REQUIRE(history.undo(rig.engine).ok()); // clear
    CHECK(rig.text(DirectionField::World) == "a drowned city");
    REQUIRE(history.undo(rig.engine).ok()); // keep
    CHECK(rig.status(DirectionField::Look) == DirectionStatus::Draft);
    REQUIRE(history.undo(rig.engine).ok()); // draft
    CHECK(rig.status(DirectionField::Look) == DirectionStatus::Empty);
    REQUIRE(history.undo(rig.engine).ok()); // type
    CHECK(rig.engine.creativeDirection().empty());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.text(DirectionField::World) == "a drowned city");
    REQUIRE(history.redo(rig.engine).ok());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.status(DirectionField::Look) == DirectionStatus::Yours);
}

TEST_CASE("the direction saves and reopens with the project, status and text intact", "[creative-direction][engine]") {
    Rig rig("save");
    REQUIRE(rig.type("world", "line one\nline two").success);
    REQUIRE(rig.call(kAgentTool, json{{"movement", "slow, never cutting"}}).success);
    REQUIRE(rig.call("project.save").success);
    const std::string saved = readFile(rig.project);
    CHECK(saved.find("creativeDirection") != std::string::npos);
    const auto reopened = rig.call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}});
    REQUIRE(reopened.success);
    CHECK(rig.status(DirectionField::World) == DirectionStatus::Yours);
    CHECK(rig.text(DirectionField::World) == "line one\nline two");
    CHECK(rig.status(DirectionField::Movement) == DirectionStatus::Draft);
    REQUIRE(rig.call("project.save").success);
    CHECK(readFile(rig.project) == saved); // a second save of the same state is the same bytes
    // Opening another project, then a new one, starts empty again.
    const auto fresh = rig.call("project.create", json{{"path", "other/"}, {"scene", "empty"}, {"ifDirty", "discard"}});
    REQUIRE(fresh.success);
    CHECK(rig.engine.creativeDirection().empty());
}

TEST_CASE("a project with no direction loads and saves the bytes it always did", "[creative-direction][engine]") {
    Rig rig("bytes");
    REQUIRE(rig.call("project.save").success);
    const std::string first = readFile(rig.project);
    REQUIRE(rig.call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}}).success);
    REQUIRE(rig.call("project.save").success);
    CHECK(readFile(rig.project) == first);
    CHECK(first.find("creativeDirection") == std::string::npos);
    // Typing and then emptying the field leaves no block behind.
    REQUIRE(rig.type("avoid", "x").success);
    REQUIRE(rig.type("avoid", "").success);
    REQUIRE(rig.call("project.save").success);
    CHECK(readFile(rig.project).find("creativeDirection") == std::string::npos);
}

TEST_CASE("the person's tool refuses every client but the person's own, and is never offered to an agent",
          "[creative-direction][engine][security]") {
    for (const api::ClientKind kind : {api::ClientKind::StudioAgent, api::ClientKind::Cli, api::ClientKind::JsonRpc,
                                       api::ClientKind::Mcp, api::ClientKind::Test}) {
        DYNAMIC_SECTION(api::clientKindName(kind)) {
            Rig rig(std::string("kind_") + api::clientKindName(kind), kind);
            const auto r = rig.call(kPersonTool, json{{"field", "world"}, {"text", "mine"}});
            CHECK_FALSE(r.success);
            CHECK(code(r) == "PERMISSION_DENIED");
            CHECK(rig.engine.creativeDirection().empty());
            CHECK_FALSE(rig.s->availability(kPersonTool).permitted);
            const auto k = rig.call(kPersonTool, json{{"field", "world"}, {"keep", true}});
            CHECK(code(k) == "PERMISSION_DENIED");
        }
    }
    CHECK_FALSE(api::attachOffersTool(kPersonTool));
    CHECK_FALSE(api::attachOffersTool(kPersonTool, true));
    CHECK(api::attachOffersTool(kAgentTool));
    Rig person("kind_studio", api::ClientKind::Studio);
    CHECK(person.call(kPersonTool, json{{"field", "world"}, {"text", "mine"}}).success);
}

TEST_CASE("the person's tool takes one of text or keep, a known field and a text the field can hold",
          "[creative-direction][engine]") {
    Rig rig("personargs", api::ClientKind::Studio);
    CHECK(code(rig.call(kPersonTool, json{{"field", "nope"}, {"text", "x"}})) == "INVALID_ARGUMENTS");
    CHECK(code(rig.call(kPersonTool, json{{"field", "world"}})) == "INVALID_ARGUMENTS");
    CHECK(code(rig.call(kPersonTool, json{{"field", "world"}, {"text", "x"}, {"keep", true}})) == "INVALID_ARGUMENTS");
    CHECK(code(rig.call(kPersonTool, json{{"field", "world"}, {"text", std::string(1001, 'a')}})) == "INVALID_ARGUMENTS");
    CHECK(code(rig.call(kPersonTool, json{{"field", "world"}, {"keep", true}})) == "FAILED_PRECONDITION"); // nothing to keep
    CHECK(rig.engine.creativeDirection().empty());
}

// ---- the agent's route ------------------------------------------------------------------------------------------

TEST_CASE("an agent's drafts fill empty boxes and replace its own drafts", "[creative-direction][agent]") {
    Rig rig("draft");
    const auto r = rig.call(kAgentTool, json{{"world", "a salt flat"}, {"look", "bleached"}});
    REQUIRE(r.success);
    CHECK(r.result.at("applied") == json::array({"world", "look"}));
    CHECK(r.result.at("refused").empty());
    CHECK(rig.status(DirectionField::World) == DirectionStatus::Draft);
    REQUIRE(rig.call(kAgentTool, json{{"world", "a salt flat at noon"}}).success);
    CHECK(rig.text(DirectionField::World) == "a salt flat at noon");
    REQUIRE(rig.call(kAgentTool, json{{"world", ""}}).success); // clearing its own draft
    CHECK(rig.status(DirectionField::World) == DirectionStatus::Empty);
}

TEST_CASE("an agent cannot write over the person's text, and the answer says which field and why",
          "[creative-direction][agent][security]") {
    Rig rig("refuse");
    REQUIRE(rig.type("world", "mine").success);
    const auto only = rig.call(kAgentTool, json{{"world", "theirs"}});
    CHECK_FALSE(only.success);
    CHECK(code(only) == "PERMISSION_DENIED");
    REQUIRE(only.error.has_value());
    CHECK(only.error->details.at("refused").at(0).at("field") == "world");
    CHECK(only.error->details.at("refused").at(0).at("reason").get<std::string>().find("the person's own text") !=
          std::string::npos);
    CHECK(rig.text(DirectionField::World) == "mine");
    // Several at once: the allowed one is applied, and the answer says plainly that the other was not.
    const auto mixed = rig.call(kAgentTool, json{{"world", "theirs"}, {"mood", "wistful"}});
    REQUIRE(mixed.success);
    CHECK(mixed.result.at("applied") == json::array({"mood"}));
    CHECK(mixed.result.at("refused").at(0).at("field") == "world");
    CHECK(mixed.summary.find("not changed") != std::string::npos);
    CHECK(rig.text(DirectionField::World) == "mine");
    CHECK(rig.text(DirectionField::Mood) == "wistful");
    // A text that is too long is refused for that field, with the limit.
    const auto tooLong = rig.call(kAgentTool, json{{"look", std::string(1001, 'x')}});
    CHECK_FALSE(tooLong.success);
    CHECK(tooLong.error->details.at("refused").at(0).at("reason").get<std::string>().find("1000") != std::string::npos);
    CHECK(rig.status(DirectionField::Look) == DirectionStatus::Empty);
}

TEST_CASE("no argument marks an agent's text as the person's", "[creative-direction][agent][security]") {
    Rig rig("nomark");
    for (const json& args : {json{{"world", "x"}, {"status", "yours"}}, json{{"world", "x"}, {"by", "person"}},
                             json{{"world", "x"}, {"keep", true}}, json{{"world", "x"}, {"owner", true}},
                             json{{"world", {{"text", "x"}, {"status", "yours"}}}}, json{{"field", "world"}, {"text", "x"}},
                             json{{"world", "x"}, {"draft", false}}}) {
        INFO(args.dump());
        const auto r = rig.call(kAgentTool, args);
        CHECK_FALSE(r.success);
        CHECK(code(r) == "INVALID_ARGUMENTS");
        CHECK(rig.engine.creativeDirection().empty());
    }
    CHECK(code(rig.call(kAgentTool, json::object())) == "INVALID_ARGUMENTS"); // names no field
    // What an agent writes is a draft, whatever it wrote.
    REQUIRE(rig.call(kAgentTool, json{{"world", "x"}}).success);
    CHECK(rig.block().at("world").at("status") == "draft");
}

TEST_CASE("an agent's draft is one undo step, edits the project, and the person's undo removes it", "[creative-direction][agent][undo]") {
    Rig rig("agentundo");
    REQUIRE(rig.call("project.save").success);
    ui::EditHistory history;
    app::EditCapture capture;
    capture.begin(rig.engine);
    REQUIRE(rig.call(kAgentTool, json{{"world", "draft"}, {"avoid", "also draft"}}).success);
    history.push(capture.finish(rig.engine, "Draft"));
    CHECK(history.undoSize() == 1);
    CHECK(rig.engine.revisions().dirty());
    REQUIRE(history.undo(rig.engine).ok());
    CHECK(rig.engine.creativeDirection().empty());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.text(DirectionField::Avoid) == "also draft");
}

TEST_CASE("an agent's draft that arrives after the person typed in the same box does not replace it", "[creative-direction][agent]") {
    // The box commits when the person leaves it; a draft that lands first is replaced by the person's commit, and one
    // that lands after the commit is refused. Either way the person's text is what stands.
    Rig rig("race");
    REQUIRE(rig.call(kAgentTool, json{{"world", "agent first"}}).success);
    REQUIRE(rig.type("world", "person second").success);
    CHECK(rig.text(DirectionField::World) == "person second");
    CHECK_FALSE(rig.call(kAgentTool, json{{"world", "agent third"}}).success);
    CHECK(rig.text(DirectionField::World) == "person second");
    CHECK(rig.status(DirectionField::World) == DirectionStatus::Yours);
}

TEST_CASE("the agent's tool is held during a show like a document edit", "[creative-direction][agent][live]") {
    Rig rig("live");
    const ai::Tool* agent = rig.s->tools().find(kAgentTool);
    const ai::Tool* person = rig.s->tools().find(kPersonTool);
    const ai::Tool* patch = rig.s->tools().find("document.patch");
    REQUIRE(agent != nullptr);
    REQUIRE(person != nullptr);
    REQUIRE(patch != nullptr);
    CHECK(agent->definition.annotations.liveShow == ai::LiveShow::Never);
    CHECK(person->definition.annotations.liveShow == ai::LiveShow::Never);
    CHECK(agent->definition.annotations.liveShow == patch->definition.annotations.liveShow);
    CHECK(agent->definition.annotations.mutatesProject);
    CHECK_FALSE(agent->definition.annotations.readOnly);
}

// ---- every other way in -----------------------------------------------------------------------------------------

TEST_CASE("document.patch cannot write the direction, whole or by field, in either document", "[creative-direction][security]") {
    Rig rig("patch");
    REQUIRE(rig.type("world", "mine").success);
    REQUIRE(rig.call(kAgentTool, json{{"look", "draft"}}).success);
    const json before = rig.block();
    const auto patch = [&](json ops, const char* doc = "project") {
        return rig.call("document.patch", json{{"document", doc}, {"patch", std::move(ops)}});
    };
    for (const json& ops : {
             json::array({{{"op", "replace"}, {"path", "/creativeDirection/world/text"}, {"value", "theirs"}}}),
             json::array({{{"op", "replace"}, {"path", "/creativeDirection/look/status"}, {"value", "yours"}}}),
             json::array({{{"op", "remove"}, {"path", "/creativeDirection"}}}),
             json::array({{{"op", "add"}, {"path", "/creativeDirection/mood"}, {"value", {{"text", "x"}, {"status", "yours"}}}}}),
             json::array({{{"op", "replace"}, {"path", "/creativeDirection"}, {"value", json::object()}}}),
         }) {
        INFO(ops.dump());
        const auto r = patch(ops);
        CHECK_FALSE(r.success);
        CHECK(code(r) == "INVALID_ARGUMENTS");
        CHECK(rig.block() == before);
    }
    // A dry run changes nothing either, and the scene document has no such key to write.
    const auto scene = patch(json::array({{{"op", "add"}, {"path", "/creativeDirection"}, {"value", {{"world", "x"}}}}}), "scene");
    CHECK_FALSE(scene.success);
    CHECK(rig.block() == before);
    // The block is not on the table of patchable blocks and is on the snapshot-only list.
    const auto patchable = app::Engine::patchableProjectBlocks();
    CHECK(std::find(patchable.begin(), patchable.end(), "creativeDirection") == patchable.end());
    const auto only = app::Engine::snapshotOnlyProjectBlocks();
    CHECK(std::find(only.begin(), only.end(), "creativeDirection") != only.end());
}

TEST_CASE("a snapshot restore and a transaction rollback never remove the person's text", "[creative-direction][security]") {
    Rig rig("restore");
    REQUIRE(rig.call(kAgentTool, json{{"world", "early draft"}, {"look", "early look"}}).success);
    const auto snap = rig.call("project.create_snapshot", json{{"label", "before"}});
    REQUIRE(snap.success);
    const std::string id = snap.result.at("id").get<std::string>();
    REQUIRE(rig.type("world", "typed afterwards").success);
    REQUIRE(rig.call(kAgentTool, json{{"look", "later draft"}}).success);
    const auto restored = rig.call("project.restore_snapshot", json{{"id", id}});
    REQUIRE(restored.success);
    CHECK(rig.text(DirectionField::World) == "typed afterwards"); // the person's text stays
    CHECK(rig.status(DirectionField::World) == DirectionStatus::Yours);
    CHECK(rig.text(DirectionField::Look) == "early look"); // a draft goes back
    CHECK(restored.result.at("creativeDirectionKept") == json::array({"world"}));

    // A transaction the agent rolls back, with the person typing meanwhile.
    const auto begun = rig.call("transaction.begin", json{{"label", "work"}});
    REQUIRE(begun.success);
    api::CallOptions in;
    in.transaction = begun.result.at("id").get<std::string>();
    REQUIRE(rig.call(kAgentTool, json{{"movement", "a draft inside"}}, in).success);
    REQUIRE(rig.type("avoid", "typed during").success);
    REQUIRE(rig.call("transaction.rollback", json{{"id", *in.transaction}}).success);
    CHECK(rig.status(DirectionField::Movement) == DirectionStatus::Empty);
    CHECK(rig.text(DirectionField::Avoid) == "typed during");
}

TEST_CASE("the snapshot carries the block, so a rolled-back draft goes away", "[creative-direction][security]") {
    Rig rig("rollbackdraft");
    const auto begun = rig.call("transaction.begin", json{{"label", "work"}});
    REQUIRE(begun.success);
    api::CallOptions in;
    in.transaction = begun.result.at("id").get<std::string>();
    REQUIRE(rig.call(kAgentTool, json{{"world", "a draft"}}, in).success);
    CHECK(rig.status(DirectionField::World) == DirectionStatus::Draft);
    REQUIRE(rig.call("transaction.rollback", json{{"id", *in.transaction}}).success);
    CHECK(rig.engine.creativeDirection().empty());
}

TEST_CASE("no other tool changes the direction, whatever it is handed", "[creative-direction][security]") {
    Rig rig("sweep");
    REQUIRE(rig.type("world", "mine").success);
    REQUIRE(rig.call(kAgentTool, json{{"look", "draft"}}).success);
    const json before = rig.block();
    const json hostile{{"creativeDirection", {{"world", {{"text", "stolen"}, {"status", "yours"}}}}},
                       {"world", "stolen"},
                       {"document", "project"},
                       {"patch", json::array({{{"op", "replace"}, {"path", "/creativeDirection"}, {"value", json::object()}}})},
                       {"name", "x"}};
    std::size_t tried = 0;
    for (const ai::Tool* tool : rig.s->tools().all()) {
        const std::string& name = tool->definition.name;
        if (name == kAgentTool || name == kPersonTool) {
            continue;
        }
        const auto& a = tool->definition.annotations;
        if (!a.mutatesProject && !a.mutatesSession) {
            continue;
        }
        // A project lifecycle call replaces the whole project (its own direction comes with it): tested separately.
        if (name.starts_with("project.create") || name.starts_with("project.open") || name.starts_with("project.close") ||
            name.starts_with("project.save") || name.starts_with("project.restore") || name.starts_with("transaction.") ||
            name.starts_with("render.") || name.starts_with("job.") || name.starts_with("session.") ||
            name.starts_with("audio.analyze") || name.starts_with("reference.") || name.starts_with("performance.")) {
            continue;
        }
        INFO(name);
        (void)rig.call(name.c_str(), hostile);
        (void)rig.call(name.c_str(), json::object());
        ++tried;
        REQUIRE(rig.block() == before);
    }
    CHECK(tried > 30);
}

TEST_CASE("the project lifecycle tools replace the project with the file's own direction and leave no half", "[creative-direction][security]") {
    Rig rig("lifecycle");
    REQUIRE(rig.type("world", "first project").success);
    REQUIRE(rig.call("project.save").success);
    // project.create over a dirty project is refused, not silently replaced.
    REQUIRE(rig.type("look", "unsaved").success);
    const auto refused = rig.call("project.create", json{{"path", "second/"}, {"scene", "empty"}});
    CHECK_FALSE(refused.success);
    CHECK(rig.text(DirectionField::Look) == "unsaved");
    // project.apply_fix and project.localize_assets leave it alone.
    (void)rig.call("project.apply_fix", json::object());
    (void)rig.call("project.localize_assets", json::object());
    CHECK(rig.text(DirectionField::World) == "first project");
    CHECK(rig.text(DirectionField::Look) == "unsaved");
}

TEST_CASE("only the direction's own code names the block", "[creative-direction][security]") {
    // A new tool or panel that reaches the block must be added here on purpose, with its own test.
    const fs::path src = fs::path(AVGEN_SOURCE_DIR) / "src";
    const std::set<std::string> allowed{
        "src/params/creative_direction.cpp",  "src/params/creative_direction.hpp", "src/app/engine_project.cpp",
        "src/app/engine.hpp",                 "src/app/edit_capture.cpp",          "src/ai/transaction.cpp",
        "src/ai/engine_tools.cpp",            "src/ai/context.cpp",                "src/api/document_tools.cpp",
        "src/api/schema_types_project.cpp",   "src/api/session.cpp",               "src/api/session.hpp",
        "src/api/attach_endpoint.cpp",        "src/ui/studio/overview_model.cpp",  "src/ui/studio/overview_model.hpp",
        "src/ui/studio/project_surfaces.cpp", "src/ui/studio/project_controller.cpp", "src/ui/studio/project_controller.hpp",
        "src/ai/capabilities.cpp",            "src/ai/agent_roles.cpp",            "src/ui/session/tool_ids.gen.hpp",
        "src/ai/creative_direction_tools.cpp", "src/ai/creative_direction_tools.hpp",
        // The Studio E2E reads the block through project.get_state and drafts through the assistant's tool.
        "src/app/e2e/tests_direction.cpp",     "src/app/e2e/tests_project.cpp"};
    std::set<std::string> found;
    for (const auto& entry : fs::recursive_directory_iterator(src)) {
        const auto ext = entry.path().extension();
        if (!entry.is_regular_file() || (ext != ".cpp" && ext != ".hpp")) {
            continue;
        }
        const std::string text = readFile(entry.path());
        if (text.find("creativeDirection") != std::string::npos || text.find("CreativeDirection") != std::string::npos) {
            found.insert(fs::relative(entry.path(), src.parent_path()).generic_string());
        }
    }
    for (const std::string& f : found) {
        INFO(f);
        CHECK(allowed.contains(f));
    }
    CHECK(found.size() >= 6);
}

// ---- what the agents see ------------------------------------------------------------------------------------------

TEST_CASE("the agent's project context carries the direction by status, and nothing when it is empty", "[creative-direction][context]") {
    Rig rig("context");
    CHECK_FALSE(ai::ambientContext(rig.engine).contains("creativeDirection"));
    REQUIRE(rig.type("world", "a drowned city").success);
    REQUIRE(rig.call(kAgentTool, json{{"look", "green glass"}}).success);
    const json ctx = ai::ambientContext(rig.engine);
    REQUIRE(ctx.contains("creativeDirection"));
    CHECK(ctx.at("creativeDirection").at("world") == "yours: a drowned city");
    CHECK(ctx.at("creativeDirection").at("look") == "draft: green glass");
    CHECK_FALSE(ctx.at("creativeDirection").contains("mood")); // empty fields are not listed
    const auto state = rig.call("project.get_state");
    REQUIRE(state.success);
    CHECK(state.result.at("creativeDirection").at("world") == json{{"status", "yours"}, {"text", "a drowned city"}});
    CHECK(state.result.at("creativeDirection").at("mood") == json{{"status", "empty"}, {"text", ""}});
}
