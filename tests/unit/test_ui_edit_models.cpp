// ADR-2406 (Phase E): the names of every value (ADR-3443), the history list (E-9) and the Problems logic (E-10).

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "ui/edit/history_model.hpp"
#include "ui/edit/param_index.hpp"
#include "ui/edit/pointer_editor.hpp"
#include "ui/edit/problems_model.hpp"
#include "ui/session/gesture_transaction.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>

using namespace avgen;
using nlohmann::json;
namespace ed = avgen::ui::edit;
namespace us = avgen::ui::session;
namespace tool = avgen::ui::session::tool;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json"; }
struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    api::LocalHost host{engine};
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    Rig() {
        REQUIRE(engine.loadFile(helixScene()).has_value());
        edits.attach(&engine);
        auto r = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions({}));
        REQUIRE(r.has_value());
        op = std::move(*r);
        op->session().pump();
        client = std::make_unique<us::SessionClient>(op->session());
    }
    us::RevisionKey key() const {
        const auto r = engine.revisions();
        return {1, r.project, r.scene};
    }
};
} // namespace

TEST_CASE("Every value's name is read once, and again only when the scene's structure moves", "[ui][edit][param-tree][adr3443]") {
    Rig r;
    us::ReadCache cache(*r.client);
    ed::ParamIndex index(cache);
    auto t = Clock::now();
    const auto frame = [&](int n) {
        for (int i = 0; i < n; ++i) {
            r.client->beginFrame();
            cache.update(r.key(), t);
            index.update();
            t += std::chrono::milliseconds{16};
        }
    };
    frame(10);
    REQUIRE(index.ready());
    CHECK(cache.fetches() == 1);
    // Every exposed value, in one answer, whatever the page limit of a search is.
    std::size_t exposed = 0;
    for (const auto* p : r.engine.params().ordered()) {
        exposed += p->flags().exposed ? 1 : 0;
    }
    CHECK(exposed > 200);
    CHECK(index.tree().values().size() == exposed);
    // A value edit never asks again; a structural change asks once.
    const std::uint64_t serial = index.serial();
    REQUIRE(r.client->call(tool::parameter_set, json{{"path", "scene/volumeDensity"}, {"value", 0.2}}).result().success);
    frame(100);
    CHECK(cache.fetches() == 1);
    CHECK(index.serial() == serial);
    r.engine.bumpProjectRevision(app::RevisionScope::Scene);
    frame(100);
    CHECK(cache.fetches() == 2);
}

TEST_CASE("A key at the playhead is said so, and a key elsewhere is not", "[ui][edit][param-tree][adr3443]") {
    Rig r;
    const auto here = [&] {
        const auto got = r.client->call(tool::parameter_get, json{{"paths", {"scene/volumeDensity"}}}).result();
        REQUIRE(got.success);
        const json& p = got.result["parameters"][0];
        return std::pair{p.value("automated", false), p.value("keyAtPlayhead", false)};
    };
    CHECK(here() == std::pair{false, false});
    REQUIRE(r.engine.recordKey("scene/volumeDensity") != nullptr);
    CHECK(here() == std::pair{true, true});
    for (auto& track : r.engine.timeline().tracks()) {
        if (track.target == "scene/volumeDensity") {
            track.keys.front().time = 4.0;
        }
    }
    CHECK(here() == std::pair{true, false});
}

TEST_CASE("Every history entry says who made it, and the list marks now and saved", "[ui][edit][history]") {
    Rig r;
    avgen::ui::EditHistory& h = r.edits.history();
    // A person's gesture through the operator session: affected is attached, the author is the person.
    us::GestureTransaction g(*r.client, "Fog density");
    REQUIRE(g.begin());
    g.set(tool::parameter_set, json{{"path", "scene/volumeDensity"}, {"value", 0.3}}, "scene/volumeDensity");
    REQUIRE(g.commit().success);
    REQUIRE(h.undoSize() == 1);
    CHECK(avgen::ui::authorLabel(*h.undoEntries()[0].command) == "You");
    CHECK(ed::affectedSummary(h.undoEntries()[0].command->affected).find("scene/volumeDensity") != std::string::npos);

    // A task's edit, named later.
    avgen::ui::EditCommand c("Add fog");
    c.params.push_back({"scene/volumeDensity", {0.3f}, {0.5f}});
    h.push(std::move(c));
    const std::uint64_t taskState = h.stateId();
    CHECK(h.setAuthor(taskState, "Iteration 2"));
    CHECK_FALSE(h.setAuthor(999999, "x"));
    CHECK(h.undoLabel() == "Add fog"); // the author is not the label

    const auto saved = r.edits.savedState();
    ed::HistoryView v = ed::buildHistoryView(h, saved);
    REQUIRE(v.rows.size() == 3);
    CHECK(v.rows[0].author == "Iteration 2");
    CHECK(v.rows[0].byAgent);
    CHECK(v.rows[0].current);
    CHECK(v.rows[1].author == "You");
    CHECK(v.rows[2].kind == ed::HistoryRow::Kind::Start);
    CHECK(v.rows[2].depth == 0);

    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
    v = ed::buildHistoryView(h, r.edits.savedState());
    REQUIRE(v.rows.size() == 3);
    CHECK(v.rows[0].kind == ed::HistoryRow::Kind::Future);
    CHECK(v.rows[0].depth == 2);
    CHECK(v.rows[1].current);
    CHECK(v.current == 1);
    CHECK(ed::jumpGate(v.rows[1], "").allowed == false);
    CHECK(ed::jumpGate(v.rows[0], "").allowed);
    CHECK_FALSE(ed::jumpGate(v.rows[0], "Claude is working").allowed);
    CHECK(r.edits.jumpTo(v.rows[2].depth, r.engine) == 1);
    CHECK(h.undoSize() == 0);

    // A saved marker lands on exactly one row.
    int markers = 0;
    for (const auto& row : ed::buildHistoryView(h, r.edits.savedState()).rows) {
        markers += row.saved ? 1 : 0;
    }
    CHECK(markers <= 1);

    // Compaction keeps the first names and counts the rest.
    json big = {{"parameters", {{"changed", json::array()}}}};
    for (int i = 0; i < 200; ++i) {
        big["parameters"]["changed"].push_back("p" + std::to_string(i));
    }
    const json small = avgen::ui::compactAffected(big, 50);
    CHECK(small["parameters"]["changed"].size() == 50);
    CHECK(small["parameters"]["changedMore"] == 150);
    CHECK(ed::affectedSummary(small).find("200 values changed") != std::string::npos);
}

TEST_CASE("The pointer table opens the editor that owns the pointer", "[ui][edit][problems]") {
    ed::PointerContext ctx;
    ctx.nodeName = [](std::size_t i) { return i == 3 ? std::optional<std::string>("City") : std::nullopt; };
    auto t = ed::editorFor("project", "/parameters/scene~1volumeDensity", ctx);
    CHECK(t.known);
    CHECK(t.section == ed::Section::Parameters);
    CHECK(t.subject == "scene/volumeDensity");
    t = ed::editorFor("scene", "/nodes/3/asset", ctx);
    CHECK(t.workspace == ed::Workspace::Inspect); // the more specific rule wins
    CHECK(t.index == 3);
    CHECK(t.subject == "City");
    t = ed::editorFor("scene", "/nodes/3/transform/position", ctx);
    CHECK(t.section == ed::Section::Node);
    CHECK(t.detail == "transform/position");
    CHECK(t.editsNow);
    t = ed::editorFor("project", "/routes/12", ctx);
    CHECK(t.section == ed::Section::Modulation);
    CHECK(t.workspace == ed::Workspace::Advanced);
    CHECK(*t.index == 12);
    t = ed::editorFor("project", "/assets/stems/2/file", ctx);
    CHECK(t.section == ed::Section::Audio);
    CHECK_FALSE(t.editsNow); // needs the project patch
    t = ed::editorFor("project", "/nodes/x", ctx);
    CHECK_FALSE(t.known);
    CHECK_FALSE(ed::editorFor("scene", "", ctx).known);
    CHECK_FALSE(ed::editorFor("scene", "/nodes/abc", ctx).known); // not an index
}

TEST_CASE("Problems merge the sources into one ordered list", "[ui][edit][problems]") {
    ed::ProblemsModel m;
    const ed::CheckedAt at{1, 10};
    CHECK(m.counts(at).total() == 0);
    CHECK(ed::countsText(m.counts(at), m.validated()) == "Not checked yet");
    m.setOpened({"relinked a.png", "something odd"});
    const json report = {{"findings",
                          {{{"severity", "warning"}, {"code", "asset.relinked"}, {"pointer", ""}, {"message", "relinked a.png"}, {"document", "project"}},
                           {{"severity", "error"}, {"code", "asset.missing"}, {"pointer", "/nodes/1/asset"}, {"message", "gone"}, {"document", "scene"}},
                           {{"severity", "info"}, {"code", "x"}, {"pointer", "/routes/0"}, {"message", "fyi"}, {"document", "project"}}}}};
    REQUIRE(m.setValidate(report, at));
    CHECK_FALSE(m.setValidate(json::object(), at));
    const auto list = m.problems(at);
    REQUIRE(list.size() == 4); // the relinked warning is reported once
    CHECK(list[0].severity == ed::Severity::Error);
    CHECK(list[0].target.section == ed::Section::Assets); // a node's missing file opens its asset
    CHECK(list[3].severity == ed::Severity::Note);
    CHECK(ed::countsText(m.counts(at), true) == "1 error, 2 warnings, 1 note");
    CHECK_FALSE(list[0].stale);
    CHECK(m.stale({1, 11}));
    CHECK(m.problems({1, 11})[0].stale);
    CHECK(m.setPatch(json::array({json{{"severity", "error"}, {"code", "schema.type"}, {"pointer", "/lights/0"}, {"message", "bad"}, {"document", "scene"}}})));
    CHECK(m.counts(at).errors == 2);
    REQUIRE(m.setValidate(report, at)); // a Validate clears the last patch's findings
    CHECK(m.counts(at).errors == 1);
    m.reset();
    CHECK_FALSE(m.validated());
    CHECK(m.counts(at).total() == 0);
}
