// ADR-2460 (Phase E, E-10 and E-13): the Problems tab's view logic and the hand-offs into Edit. What is checked: a
// finding's kind in plain words and the route audit's verdicts as their own group; Go to's plan for every kind of
// target the pointer table names; Inspect's Edit button for each thing Inspect can show (the same selection, the section
// that owns it, or a reason); Create's change rows reaching their editor through the same table; and that Validate is
// refused during a show.

#include "ui/edit/handoff_logic.hpp"
#include "ui/edit/pointer_editor.hpp"
#include "ui/edit/problems_model.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/workspace/change_set_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using nlohmann::json;
namespace ed = avgen::ui::edit;
namespace ws = avgen::ui::workspace;
namespace studio = avgen::ui::studio;
using avgen::ui::SelectionRef;

namespace {

studio::InspectedSubject sceneSubject(SelectionRef::Kind kind, std::string name) {
    studio::InspectedSubject s;
    s.kind = studio::InspectedSubject::Kind::Scene;
    s.ref = SelectionRef{kind, std::move(name)};
    return s;
}

} // namespace

TEST_CASE("A finding's code reads as plain words, and the route audit is its own group", "[ui][edit][problems]") {
    CHECK(ed::problemKind("route.dead") == "Dead route");
    CHECK(ed::problemKind("route.hazard") == "Route may not work");
    CHECK(ed::problemKind("asset.missing") == "Missing file");
    CHECK(ed::problemKind("schema.range") == "Wrong value");
    CHECK(ed::problemKind("something.new") == "Problem");
    CHECK(ed::isRouteAudit("route.dead"));
    CHECK(ed::isRouteAudit("route.hazard"));
    CHECK_FALSE(ed::isRouteAudit("asset.missing"));
    // No kind carries a code or a number in its words.
    for (const char* code : {"route.dead", "asset.missing", "asset.relinked", "parameter.unknown", "project.warning"}) {
        CHECK(ed::problemKind(code).find('.') == std::string::npos);
    }
}

TEST_CASE("Route-audit verdicts from Validate land beside the others, errors first, with their editor", "[ui][edit][problems]") {
    ed::ProblemsModel m;
    const json result{{"valid", true},
                      {"findings",
                       {{{"severity", "info"}, {"code", "route.hazard"}, {"pointer", "/routes/2"}, {"message", "reaches the picture"}, {"document", "project"}},
                        {{"severity", "warning"}, {"code", "route.dead"}, {"pointer", "/routes/1"}, {"message", "emits nothing"}, {"document", "project"}},
                        {{"severity", "error"}, {"code", "asset.missing"}, {"pointer", "/nodes/0/asset"}, {"message", "gone"}, {"document", "scene"}}}}};
    REQUIRE(m.setValidate(result, {1, 5}));
    const auto list = m.problems({1, 5});
    REQUIRE(list.size() == 3);
    CHECK(list[0].code == "asset.missing");
    CHECK(list[1].code == "route.dead");
    CHECK(list[2].code == "route.hazard");
    CHECK(list[1].target.section == ed::Section::Modulation);
    CHECK(list[1].target.index == std::optional<std::size_t>(1));
    CHECK(list[0].target.workspace == ed::Workspace::Inspect);
}

TEST_CASE("A refused patch's findings show until the next Validate", "[ui][edit][problems]") {
    ed::ProblemsModel m;
    const json findings = json::array({json{{"severity", "error"}, {"code", "schema.type"}, {"pointer", "/lights/0/intensity"}, {"message", "bad"}, {"document", "scene"}}});
    REQUIRE(m.setPatch(findings));
    auto list = m.problems({1, 1});
    REQUIRE(list.size() == 1);
    CHECK(list[0].source == ed::ProblemSource::Patch);
    CHECK(list[0].target.section == ed::Section::Light);
    REQUIRE(m.setValidate(json{{"findings", json::array()}}, {1, 2}));
    CHECK(m.problems({1, 2}).empty());
}

TEST_CASE("Validate is refused during a show, with its reason", "[ui][edit][problems]") {
    namespace tool = avgen::ui::session::tool;
    CHECK(tool::project_validate.liveShow == avgen::ui::session::LiveTier::Never);
    CHECK_FALSE(std::string(tool::project_validate.liveShowWhy).empty());
}

TEST_CASE("Go to plans what each target opens", "[ui][edit][handoff]") {
    ed::PointerContext ctx;
    ctx.nodeName = [](std::size_t i) -> std::optional<std::string> { return i == 3 ? std::optional<std::string>("Fern") : std::nullopt; };
    ctx.lightName = [](std::size_t i) -> std::optional<std::string> { return i == 0 ? std::optional<std::string>("key") : std::nullopt; };
    using Kind = ed::GoToPlan::Kind;

    auto plan = ed::planGoTo(ed::editorFor("scene", "/nodes/3", ctx));
    CHECK(plan.kind == Kind::SelectNode);
    CHECK(plan.name == "Fern");
    // A node index the scene does not have: nothing opens, and it says why.
    plan = ed::planGoTo(ed::editorFor("scene", "/nodes/9", ctx));
    CHECK(plan.kind == Kind::None);
    CHECK_FALSE(plan.note.empty());
    plan = ed::planGoTo(ed::editorFor("scene", "/lights/0/intensity", ctx));
    CHECK(plan.kind == Kind::SelectLight);
    CHECK(plan.name == "key");
    plan = ed::planGoTo(ed::editorFor("scene", "/environment/sky", ctx));
    CHECK(plan.kind == Kind::SelectEnvironment);
    plan = ed::planGoTo(ed::editorFor("scene", "/camera", ctx));
    CHECK(plan.kind == Kind::SelectCamera);
    plan = ed::planGoTo(ed::editorFor("project", "/parameters/scene~1volumeDensity", ctx));
    CHECK(plan.kind == Kind::FocusParameter);
    CHECK(plan.name == "scene/volumeDensity");
    plan = ed::planGoTo(ed::editorFor("project", "/routes/4", ctx));
    CHECK(plan.kind == Kind::ShowTab);
    CHECK(plan.tab == ed::Section::Modulation);
    plan = ed::planGoTo(ed::editorFor("project", "/assets/stems/0", ctx));
    CHECK(plan.kind == Kind::ShowTab);
    CHECK(plan.tab == ed::Section::Audio);
    // Another workspace owns it: Studio is asked to go there.
    plan = ed::planGoTo(ed::editorFor("scene", "/nodes/3/asset", ctx));
    CHECK(plan.kind == Kind::OpenWorkspace);
    CHECK(plan.workspace == ed::Workspace::Inspect);
    plan = ed::planGoTo(ed::editorFor("project", "/render/codec", ctx));
    CHECK(plan.kind == Kind::OpenWorkspace);
    CHECK(plan.workspace == ed::Workspace::Render);
    // The effects are Edit's now (ADR-2462): the World's stack opens under the Environment.
    plan = ed::planGoTo(ed::editorFor("scene", "/effects/0", ctx));
    CHECK(plan.kind == Kind::SelectEnvironment);
    // The world panel is still Advanced's.
    plan = ed::planGoTo(ed::editorFor("scene", "/world", ctx));
    CHECK(plan.workspace == ed::Workspace::Advanced);
    // A pointer no editor owns opens nothing and points at Advanced.
    plan = ed::planGoTo(ed::editorFor("project", "/nothing/here", ctx));
    CHECK(plan.kind == Kind::None);
    CHECK(plan.note.find("Advanced") != std::string::npos);
}

TEST_CASE("Inspect's Edit button opens the editor for what Inspect shows", "[ui][edit][handoff]") {
    using Kind = studio::InspectedSubject::Kind;
    auto h = ed::editHandoff(sceneSubject(SelectionRef::Kind::Light, "key"));
    REQUIRE(h.enabled);
    CHECK(h.target.section == ed::Section::Light);
    CHECK(h.target.subject == "key");
    CHECK(h.target.workspace == ed::Workspace::Edit);
    // The same target the Go to plan opens: the one selection, the section that owns it.
    auto plan = ed::planGoTo(h.target);
    CHECK(plan.kind == ed::GoToPlan::Kind::SelectLight);
    CHECK(plan.name == "key");

    h = ed::editHandoff(sceneSubject(SelectionRef::Kind::Node, "Fern"));
    REQUIRE(h.enabled);
    CHECK(h.target.section == ed::Section::Node);
    CHECK(ed::planGoTo(h.target).name == "Fern");

    h = ed::editHandoff(sceneSubject(SelectionRef::Kind::Camera, "Main"));
    REQUIRE(h.enabled);
    CHECK(ed::planGoTo(h.target).kind == ed::GoToPlan::Kind::SelectCamera);

    studio::InspectedSubject element;
    element.kind = Kind::Element;
    element.element = "environment";
    h = ed::editHandoff(element);
    REQUIRE(h.enabled);
    CHECK(ed::planGoTo(h.target).kind == ed::GoToPlan::Kind::SelectEnvironment);
    element.element = "procedural";
    h = ed::editHandoff(element);
    CHECK_FALSE(h.enabled);
    CHECK_FALSE(h.why.empty());

    studio::InspectedSubject stem;
    stem.kind = Kind::Stem;
    stem.id = "bass";
    h = ed::editHandoff(stem);
    REQUIRE(h.enabled);
    CHECK(ed::planGoTo(h.target).tab == ed::Section::Audio);

    for (const Kind kind : {Kind::None, Kind::Asset, Kind::Result}) {
        studio::InspectedSubject s;
        s.kind = kind;
        h = ed::editHandoff(s);
        CHECK_FALSE(h.enabled);
        CHECK_FALSE(h.why.empty());
    }
}

TEST_CASE("Create's change rows reach their editor through the pointer table", "[ui][edit][handoff][changeset]") {
    const json affected{{"nodes", {{"added", {"Glow"}}, {"removed", {"Old"}}}},
                        {"parameters", {{"changed", {"nodes/Fern/scale", "scene/volumeDensity"}}}},
                        {"routes", {{"added", {{{"source", "audio.bass"}, {"target", "scene/volumeDensity"}}}}}},
                        {"files", {{"created", {"models/heart.glb"}}}}};
    std::vector<ws::ChangeGroup> groups = ws::groupAffected(affected);
    ws::resolveNodes(groups, [](const std::string& n) { return n != "Old"; });
    const auto index = [](const std::string& n) -> std::optional<std::size_t> {
        if (n == "Glow") {
            return 2;
        }
        if (n == "Fern") {
            return 7;
        }
        return std::nullopt;
    };
    const auto find = [&](const char* group, const std::string& label) -> std::pair<const ws::ChangeGroup*, const ws::ChangeRow*> {
        for (const ws::ChangeGroup& g : groups) {
            if (g.name == group) {
                for (const ws::ChangeRow& r : g.rows) {
                    if (r.label == label) {
                        return {&g, &r};
                    }
                }
            }
        }
        return {nullptr, nullptr};
    };

    auto [g, r] = find("Scene", "Glow");
    REQUIRE(r != nullptr);
    ws::RowPointer rp = ws::rowPointer(*g, *r, index);
    CHECK(rp.document == "scene");
    CHECK(rp.pointer == "/nodes/2");
    const ed::EditorTarget node = ed::editorFor(rp.document, rp.pointer);
    CHECK(node.known);
    CHECK(node.workspace == ed::Workspace::Edit);
    CHECK(node.section == ed::Section::Node);

    // A node the change removed has no editor.
    std::tie(g, r) = find("Scene", "Old");
    REQUIRE(r != nullptr);
    CHECK(ws::rowPointer(*g, *r, index).empty());

    std::tie(g, r) = find("Look", "Fern");
    REQUIRE(r != nullptr);
    CHECK(ws::rowPointer(*g, *r, index).pointer == "/nodes/7");
    std::tie(g, r) = find("Look", "scene");
    REQUIRE(r != nullptr);
    rp = ws::rowPointer(*g, *r, index);
    CHECK(ed::editorFor(rp.document, rp.pointer).section == ed::Section::Environment);

    std::tie(g, r) = find("Reactivity", "audio.bass -> scene/volumeDensity");
    REQUIRE(r != nullptr);
    rp = ws::rowPointer(*g, *r, index);
    CHECK(ed::planGoTo(ed::editorFor(rp.document, rp.pointer)).tab == ed::Section::Modulation);

    std::tie(g, r) = find("Files", "models/heart.glb");
    REQUIRE(r != nullptr);
    CHECK(ws::rowPointer(*g, *r, index).empty());
}

TEST_CASE("Every problem is its own row, however many there are or what kind", "[ui][edit][problems]") {
    ed::ProblemsModel m;
    m.setOpened({"route 3 does not reach the picture, so it changes nothing you can see or hear at all",
                 "route 4 does not reach the picture", "audio clip 'a.wav' is missing from the project"});
    const json result{{"findings",
                       {{{"severity", "error"}, {"code", "asset.missing"}, {"pointer", "/nodes/0/asset"},
                         {"message", "the file\nmodels/a/very/long/path/that/goes/on/and/on/heart.glb is missing"}, {"document", "scene"}},
                        {{"severity", "warning"}, {"code", "route.dead"}, {"pointer", "/routes/1"}, {"message", "emits nothing"}, {"document", "project"}}}}};
    REQUIRE(m.setValidate(result, {1, 1}));
    const auto list = m.problems({1, 1});
    const auto rows = ed::problemRows(list);
    REQUIRE(rows.size() == list.size());
    CHECK(rows.size() == 5);
    std::set<std::size_t> seen;
    for (const auto& r : rows) {
        seen.insert(r.problem);
        // One row's text never carries a line break: the next problem starts its own row, and the panel wraps the rest.
        CHECK(r.message.find('\n') == std::string::npos);
        CHECK(r.kind.find('\n') == std::string::npos);
        CHECK_FALSE(r.kind.empty());
    }
    CHECK(seen.size() == rows.size());
    // The route audit's verdicts follow the rest.
    CHECK(rows.back().audit);
    CHECK_FALSE(rows.front().audit);
    // The warnings the project opened with share a kind and are still separate rows.
    std::size_t warnings = 0;
    for (const auto& r : rows) {
        warnings += r.kind == "Project warning" ? 1 : 0;
    }
    CHECK(warnings == 3);
}
