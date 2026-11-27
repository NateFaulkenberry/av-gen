// ADR-2262: typed views of Session results. Two checks per view: every field it reads is a property the tool's output
// schema declares (so a schema change fails a named view, not a panel at run time), and a real envelope from a real
// session parses with no problems.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "ui/session/views.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>

using namespace avgen;
using nlohmann::json;
namespace us = avgen::ui::session;

namespace {

json catalogueTool(std::string_view name) {
    std::ifstream in(std::filesystem::path(AVGEN_SOURCE_DIR) / "schemas" / "tool-catalogue.json");
    const json c = json::parse(in);
    for (const json& t : c.at("tools")) {
        if (t.at("name") == name) {
            return t;
        }
    }
    return nullptr;
}

std::unique_ptr<api::Session> session(api::Host& host, api::ClientKind kind = api::ClientKind::Studio) {
    api::SessionOptions o;
    o.client = api::ClientInfo{kind, "views-test", "1"};
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump();
    return std::move(*s);
}

} // namespace

TEST_CASE("Every field a typed view reads is in its tool's output schema", "[ui][session][views]") {
    for (const us::ViewFields& v : us::viewFieldTable()) {
        INFO(v.tool);
        const json tool = catalogueTool(v.tool);
        REQUIRE(tool.is_object());
        REQUIRE(tool.contains("outputSchema"));
        const json& props = tool.at("outputSchema").at("properties");
        for (const std::string_view f : v.fields) {
            INFO(f);
            CHECK(props.contains(std::string(f)));
        }
        // The schema's required fields are read, or the view does not need them (job.* outputs and request are panel
        // detail, read as JSON by the Render workspace).
        if (const auto req = tool.at("outputSchema").find("required"); req != tool.at("outputSchema").end()) {
            for (const json& r : *req) {
                const std::string name = r.get<std::string>();
                const bool read = std::find(v.fields.begin(), v.fields.end(), name) != v.fields.end();
                const bool knownUnread = name == "outputs" || name == "result" || name == "request";
                INFO("required " << name);
                CHECK((read || knownUnread));
            }
        }
    }
}

TEST_CASE("A real session.info parses into the view with no problems", "[ui][session][views]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    host.setShowPredicate([] { return true; }, [] { return 12.5; });
    auto s = session(host);
    const auto info = s->call("session.info", json::object());
    REQUIRE(info.success);
    std::vector<std::string> problems;
    const us::SessionInfoView v = us::parseSessionInfo(info.result, &problems);
    INFO(info.result.dump(2).substr(0, 2000));
    CHECK(problems.empty());
    CHECK(v.clientKind == "studio");
    CHECK(v.clientName == "views-test");
    CHECK(v.apiLevel >= 2);
    CHECK(v.project.state == "none");
    CHECK_FALSE(v.project.open());
    CHECK_FALSE(v.revisions.dirty);
    CHECK(v.show.active);
    REQUIRE(v.show.remainingSeconds.has_value());
    CHECK(*v.show.remainingSeconds == 12.5);
    CHECK(v.tools.supported > 50);
    CHECK_FALSE(v.transaction.has_value());

    SECTION("an open transaction and its commit parse") {
        const auto begun = s->call("transaction.begin", json{{"label", "drag"}});
        REQUIRE(begun.success);
        const us::TransactionView t = us::parseTransaction(begun.result, &problems);
        CHECK(t.state == "open");
        CHECK(t.label == "drag");
        const us::SessionInfoView during = us::parseSessionInfo(s->call("session.info").result, &problems);
        REQUIRE(during.transaction.has_value());
        CHECK(during.transaction->id == t.id);
        const auto done = s->call("transaction.commit", json{{"id", t.id}});
        REQUIRE(done.success);
        const us::TransactionView c = us::parseTransaction(done.result, &problems);
        CHECK(c.state == "committed");
        CHECK(c.revisions.has_value());
        CHECK(problems.empty());
    }
}

TEST_CASE("A field of the wrong type is a named problem, and the rest still parses", "[ui][session][views]") {
    std::vector<std::string> problems;
    const json bad{{"revisions", {{"project", "seven"}, {"scene", 3}, {"savedAt", 3}, {"dirty", false}}},
                   {"project", {{"state", "open"}, {"file", "/p/x.json"}}}};
    const us::SessionInfoView v = us::parseSessionInfo(bad, &problems);
    REQUIRE(problems.size() == 1);
    CHECK(problems[0].find("revisions.project") != std::string::npos);
    CHECK(v.revisions.scene == 3);
    CHECK(v.project.open());
}

TEST_CASE("A job record and its wire form read the same", "[ui][session][views]") {
    api::JobRecord r;
    r.id = "job-4";
    r.tool = "render.start";
    r.kind = "sequence";
    r.state = api::JobState::Queued;
    r.phase = "held: show active";
    r.progress = 0.25;
    const us::JobView a = us::jobViewOf(r);
    std::vector<std::string> problems;
    const us::JobView b = us::parseJob(r.toJson(), &problems);
    CHECK(problems.empty());
    CHECK(a.id == b.id);
    CHECK(a.state == b.state);
    CHECK(a.phase == b.phase);
    CHECK(a.progress == b.progress);
    CHECK(a.heldOrWaiting()); // held is a state, not a failure
    r.state = api::JobState::Failed;
    r.error = ai::ToolError{ai::ToolErrorCode::Busy, "show", "later", nullptr};
    const us::JobView failed = us::parseJob(r.toJson(), &problems);
    CHECK(failed.finished());
    CHECK_FALSE(failed.heldOrWaiting());
    REQUIRE(failed.errorCode.has_value());
    CHECK(*failed.errorCode == "BUSY");
}
