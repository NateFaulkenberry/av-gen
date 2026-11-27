// ADR-2269: the shell's registries. The workspace set and its rules (plan section 3), the landing hook, and the
// command registry: one chord, one command, in any scopes that can be active together; typing keys never global;
// the most specific scope wins; a show gates what is not live-safe.

#include "ui/editor_layout.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/shell/commands.hpp"
#include "ui/shell/workspaces.hpp"

#include <catch2/catch_test_macros.hpp>

#include <set>

using namespace avgen::ui::shell;
namespace us = avgen::ui::session;

namespace {
Command cmd(std::string id, std::vector<std::string> keys, Scope scope = Scope::global(), int* ran = nullptr) {
    Command c;
    c.id = id;
    c.label = id;
    c.category = "Test";
    for (const std::string& k : keys) {
        c.keys.push_back(*KeyChord::parse(k));
    }
    c.scope = std::move(scope);
    c.run = [ran] {
        if (ran != nullptr) {
            ++*ran;
        }
    };
    return c;
}
} // namespace

TEST_CASE("The workspace set: Home, six workspaces in order, Perform; each with its own dock tree", "[ui][shell]") {
    const auto ws = workspaces();
    REQUIRE(ws.size() == 8);
    CHECK(ws.front().id == WorkspaceId::Home);
    CHECK(ws.front().kind == WorkspaceKind::State);
    CHECK(ws.back().id == WorkspaceId::Perform);
    CHECK(ws.back().kind == WorkspaceKind::Mode);
    const std::vector<std::string_view> order = {"overview", "create", "inspect", "edit", "render", "advanced"};
    std::set<std::string_view> docks;
    std::set<int> digits;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const WorkspaceDef& w = ws[i + 1];
        INFO(w.key);
        CHECK(w.key == order[i]);
        CHECK(w.kind == WorkspaceKind::Workspace);
        CHECK(w.shortcutDigit == static_cast<int>(i + 1)); // Cmd+1..Cmd+6
        CHECK(docks.insert(w.dockspace).second);
        CHECK_FALSE(w.emptyTitle.empty());
        CHECK_FALSE(w.emptyBody.empty());
        CHECK(findWorkspace(w.key) == &w);
    }
    CHECK(workspace(WorkspaceId::Overview).viewport == ViewportRole::None);
    CHECK(workspace(WorkspaceId::Render).viewport == ViewportRole::Framed);
}

TEST_CASE("Advanced hosts every legacy panel; no other workspace hosts any", "[ui][shell]") {
    const auto advanced = legacyPanelsIn(WorkspaceId::Advanced);
    CHECK(advanced.size() == avgen::ui::editorPanels().size());
    for (const WorkspaceDef& w : workspaces()) {
        if (w.id != WorkspaceId::Advanced) {
            INFO(w.key);
            CHECK(legacyPanelsIn(w.id).empty());
        }
    }
}

TEST_CASE("Workspace availability: no project, a show, manual-only, Perform not yet", "[ui][shell]") {
    WorkspaceContext none;
    CHECK_FALSE(workspaceAvailability(WorkspaceId::Edit, none).enabled);
    CHECK(workspaceAvailability(WorkspaceId::Home, none).enabled);
    WorkspaceContext open{.projectOpen = true};
    CHECK(workspaceAvailability(WorkspaceId::Edit, open).enabled);
    CHECK_FALSE(workspaceAvailability(WorkspaceId::Home, open).enabled);
    const auto perform = workspaceAvailability(WorkspaceId::Perform, open);
    CHECK_FALSE(perform.enabled);
    CHECK_FALSE(perform.reason.empty());
    WorkspaceContext show{.projectOpen = true, .showActive = true};
    CHECK_FALSE(workspaceAvailability(WorkspaceId::Advanced, show).enabled);
    CHECK(workspaceAvailability(WorkspaceId::Inspect, show).enabled);
    WorkspaceContext manual{.projectOpen = true, .manualOnly = true};
    CHECK_FALSE(workspaceAvailability(WorkspaceId::Create, manual).visible);
}

TEST_CASE("Landing follows plan section 3, and A1's rule can take over", "[ui][shell][landing]") {
    CHECK(defaultLanding({.event = LandingEvent::NewProject}) == WorkspaceId::Create);
    CHECK(defaultLanding({.event = LandingEvent::NewProject, .manualOnly = true}) == WorkspaceId::Edit);
    CHECK(defaultLanding({.event = LandingEvent::OpenedExisting}) == WorkspaceId::Overview);
    CHECK(defaultLanding({.event = LandingEvent::OpenedExisting, .lastForProject = WorkspaceId::Render}) ==
          WorkspaceId::Render);
    CHECK(defaultLanding({.event = LandingEvent::OpenedExisting, .lastForProject = WorkspaceId::Perform}) ==
          WorkspaceId::Overview); // never lands in a mode
    CHECK(defaultLanding({.event = LandingEvent::ReturnedFromPerform, .leftForPerform = WorkspaceId::Edit}) ==
          WorkspaceId::Edit);
    CHECK(defaultLanding({.event = LandingEvent::ProjectClosed}) == WorkspaceId::Home);
    LandingRules rules;
    CHECK(rules.land({.event = LandingEvent::NewProject}) == WorkspaceId::Create);
    rules.setRule([](const LandingContext& c) -> std::optional<WorkspaceId> {
        return c.event == LandingEvent::NewProject ? std::optional(WorkspaceId::Inspect) : std::nullopt;
    });
    CHECK(rules.land({.event = LandingEvent::NewProject}) == WorkspaceId::Inspect);
    CHECK(rules.land({.event = LandingEvent::ProjectClosed}) == WorkspaceId::Home); // nullopt: the default
}

TEST_CASE("Key chords parse and print one way", "[ui][shell][commands]") {
    const auto z = KeyChord::parse("cmd+shift+z");
    REQUIRE(z.has_value());
    CHECK(z->label() == "Cmd+Shift+Z");
    CHECK(KeyChord::parse("Shift+Cmd+Z") == z); // modifier order does not matter
    CHECK(KeyChord::parse("Space")->label() == "Space");
    CHECK(KeyChord::parse("esc")->label() == "Escape");
    CHECK(KeyChord::parse("Cmd+1")->label() == "Cmd+1");
    CHECK_FALSE(KeyChord::parse("Hyper+K").has_value());
    CHECK_FALSE(KeyChord::parse("Cmd+Cmd+K").has_value());
    CHECK_FALSE(KeyChord::parse("Cmd+NotAKey").has_value());
    CHECK(KeyChord::parse("O")->typingKey());
    CHECK(KeyChord::parse("Shift+O")->typingKey());
    CHECK_FALSE(KeyChord::parse("Cmd+O")->typingKey());
    CHECK_FALSE(KeyChord::parse("Delete")->typingKey());
}

TEST_CASE("No two commands share a chord in overlapping scopes; typing keys are never global", "[ui][shell][commands]") {
    CommandRegistry r;
    REQUIRE(r.add(cmd("file.open", {"Cmd+O"})).has_value());
    REQUIRE(r.add(cmd("tool.rotate", {"E"}, Scope::viewport())).has_value());
    // Today's bare O, S and E dialog keys cannot come back: a typing key in Global scope is refused.
    const auto bare = r.add(cmd("file.open_audio", {"O"}));
    REQUIRE_FALSE(bare.has_value());
    CHECK(bare.error().message.find("typing key") != std::string::npos);
    // The same chord in an overlapping scope is refused, naming both.
    const auto dup = r.add(cmd("file.other", {"Cmd+O"}, Scope::inPanel("Sequence")));
    REQUIRE_FALSE(dup.has_value());
    CHECK(dup.error().message.find("file.open") != std::string::npos);
    // In scopes that cannot be active together, it is fine.
    REQUIRE(r.add(cmd("strip.slice", {"E"}, Scope::inPanel("Sequence"))).has_value());
    REQUIRE(r.add(cmd("outline.rename", {"Return"}, Scope::inPanel("Outline"))).has_value());
    REQUIRE(r.add(cmd("strip.split", {"Return"}, Scope::inPanel("Sequence"))).has_value());
    CHECK_FALSE(r.add(cmd("file.open", {"Cmd+P"})).has_value()); // an id once
    CHECK(r.conflicts().empty());
}

TEST_CASE("Dispatch: text, then the focused panel, then the viewport, then global", "[ui][shell][commands]") {
    CommandRegistry r;
    int undo = 0, textUndo = 0, play = 0, rotate = 0, slice = 0;
    REQUIRE(r.add(cmd("edit.undo", {"Cmd+Z"}, Scope::global(), &undo)).has_value());
    REQUIRE(r.add(cmd("transport.play", {"Space"}, Scope::global(), &play)).has_value());
    REQUIRE(r.add(cmd("tool.rotate", {"E"}, Scope::viewport(), &rotate)).has_value());
    REQUIRE(r.add(cmd("strip.slice", {"E"}, Scope::inPanel("Sequence"), &slice)).has_value());
    const KeyChord e = *KeyChord::parse("E");
    const KeyChord space = *KeyChord::parse("Space");
    const KeyChord cmdz = *KeyChord::parse("Cmd+Z");
    CHECK(r.resolve(e, {.viewportFocused = true})->id == "tool.rotate");
    CHECK(r.resolve(e, {.panel = "Sequence"})->id == "strip.slice");
    CHECK(r.resolve(e, {}) == nullptr); // a single-letter tool key works only in the viewport
    CHECK(r.resolve(e, {.textEditing = true, .viewportFocused = true}) == nullptr); // typing an "e"
    CHECK(r.resolve(space, {.textEditing = true}) == nullptr);                       // typing a space
    CHECK(r.resolve(space, {})->id == "transport.play");
    CHECK(r.resolve(cmdz, {.textEditing = true})->id == "edit.undo");
    (void)textUndo;
}

TEST_CASE("A command's gate: its tools, its predicate, and the show", "[ui][shell][commands]") {
    CommandRegistry r;
    int ran = 0;
    Command save = cmd("file.save", {"Cmd+S"}, Scope::global(), &ran);
    save.tools = {us::tool::project_save};
    REQUIRE(r.add(save).has_value());
    Command fps = cmd("view.fps", {}, Scope::global(), &ran);
    fps.liveSafe = true;
    REQUIRE(r.add(fps).has_value());

    GateContext ctx;
    ctx.toolGate = [](const us::ToolId& t) {
        return t.name == "project.save" ? us::Gate{us::GateState::Disabled, "no project open", ""} : us::Gate::ok();
    };
    CHECK(r.invoke("file.save", ctx).state == us::GateState::Disabled);
    CHECK(ran == 0);
    ctx.toolGate = {};
    CHECK(r.invoke("file.save", ctx).enabled());
    CHECK(ran == 1);
    ctx.showActive = true;
    CHECK(r.invoke("file.save", ctx).state == us::GateState::Busy);
    CHECK(r.invoke("view.fps", ctx).enabled());
    CHECK(ran == 2);
    REQUIRE(r.rebind("view.fps", [&ran] { ran += 10; }, [] {
        return us::Gate{us::GateState::Locked, "no", ""};
    }));
    CHECK(r.invoke("view.fps", ctx).state == us::GateState::Locked);
    CHECK(r.invoke("nope", ctx).state == us::GateState::Hidden);
}

TEST_CASE("The palette's command search ranks prefixes first and filters to live-safe in Perform",
          "[ui][shell][commands][palette]") {
    CommandRegistry r;
    Command a = cmd("file.open", {"Cmd+O"});
    a.label = "Open Project...";
    a.category = "File";
    Command b = cmd("view.reset", {});
    b.label = "Reset This Workspace";
    b.category = "View";
    Command c = cmd("transport.play", {"Space"});
    c.label = "Play or Pause";
    c.category = "Transport";
    c.liveSafe = true;
    REQUIRE(r.add(a).has_value());
    REQUIRE(r.add(b).has_value());
    REQUIRE(r.add(c).has_value());
    auto m = r.search("open");
    REQUIRE_FALSE(m.empty());
    CHECK(m.front().command->id == "file.open");
    m = r.search("rtw"); // subsequence
    REQUIRE_FALSE(m.empty());
    CHECK(m.front().command->id == "view.reset");
    m = r.search("", true);
    REQUIRE(m.size() == 1);
    CHECK(m.front().command->id == "transport.play");
}
