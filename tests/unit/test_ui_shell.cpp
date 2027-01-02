// ADR-2269: the shell's registries. The workspace set and its rules (plan section 3), the landing hook, and the
// command registry: one chord, one command, in any scopes that can be active together; typing keys never global;
// the most specific scope wins; a show gates what is not live-safe.

#include "ui/editor_layout.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/shell/commands.hpp"
#include "ui/shell/workspaces.hpp"

#include <catch2/catch_test_macros.hpp>

#include <set>
#include <string>
#include <vector>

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

TEST_CASE("The workspace set: Home, five workspaces in order, Show setup, Perform; each with its own dock tree",
          "[ui][shell]") {
    const auto ws = workspaces();
    REQUIRE(ws.size() == 8);
    CHECK(ws[6].id == WorkspaceId::Setup); // ADR-2426: a page, not in the switcher
    CHECK(ws[6].kind == WorkspaceKind::Page);
    CHECK(ws.front().id == WorkspaceId::Home);
    CHECK(ws.front().kind == WorkspaceKind::State);
    CHECK(ws.back().id == WorkspaceId::Perform);
    CHECK(ws.back().kind == WorkspaceKind::Mode);
    const std::vector<std::string_view> order = {"overview", "create", "inspect", "render", "advanced"};
    std::set<std::string_view> docks;
    std::set<int> digits;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const WorkspaceDef& w = ws[i + 1];
        INFO(w.key);
        CHECK(w.key == order[i]);
        CHECK(w.kind == WorkspaceKind::Workspace);
        CHECK(w.shortcutDigit == static_cast<int>(i + 1)); // Cmd+1..Cmd+5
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

TEST_CASE("Workspace availability: no project, a show, manual-only, Perform needs a project", "[ui][shell]") {
    WorkspaceContext none;
    CHECK_FALSE(workspaceAvailability(WorkspaceId::Inspect, none).enabled);
    CHECK(workspaceAvailability(WorkspaceId::Home, none).enabled);
    WorkspaceContext open{.projectOpen = true};
    CHECK(workspaceAvailability(WorkspaceId::Inspect, open).enabled);
    CHECK_FALSE(workspaceAvailability(WorkspaceId::Home, open).enabled);
    // ADR-2416 (F-3): Perform is in the registry; it needs a project to show.
    CHECK(workspaceAvailability(WorkspaceId::Perform, open).enabled);
    const auto noProject = workspaceAvailability(WorkspaceId::Perform, none);
    CHECK_FALSE(noProject.enabled);
    CHECK_FALSE(noProject.reason.empty());
    WorkspaceContext show{.projectOpen = true, .showActive = true};
    CHECK_FALSE(workspaceAvailability(WorkspaceId::Advanced, show).enabled);
    CHECK(workspaceAvailability(WorkspaceId::Inspect, show).enabled);
    WorkspaceContext manual{.projectOpen = true, .manualOnly = true};
    CHECK_FALSE(workspaceAvailability(WorkspaceId::Create, manual).visible);
}

TEST_CASE("Landing follows plan section 3, and A1's rule can take over", "[ui][shell][landing]") {
    CHECK(defaultLanding({.event = LandingEvent::NewProject}) == WorkspaceId::Create);
    CHECK(defaultLanding({.event = LandingEvent::NewProject, .manualOnly = true}) == WorkspaceId::Inspect);
    CHECK(defaultLanding({.event = LandingEvent::OpenedExisting}) == WorkspaceId::Overview);
    CHECK(defaultLanding({.event = LandingEvent::OpenedExisting, .lastForProject = WorkspaceId::Render}) ==
          WorkspaceId::Render);
    CHECK(defaultLanding({.event = LandingEvent::OpenedExisting, .lastForProject = WorkspaceId::Perform}) ==
          WorkspaceId::Overview); // never lands in a mode
    CHECK(defaultLanding({.event = LandingEvent::ReturnedFromPerform, .leftForPerform = WorkspaceId::Inspect}) ==
          WorkspaceId::Inspect);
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
    // Declared but not bound: listed, and Disabled until something binds it.
    Command declared = cmd("file.later", {"Cmd+Shift+P"});
    declared.run = {};
    REQUIRE(r.add(declared).has_value());
    CHECK(r.gateOf(*r.find("file.later"), {}).state == avgen::ui::session::GateState::Disabled);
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

// ---- ADR-3415: Help > About ----

#include "api/version.hpp"
#include "ui/shell/about.hpp"
#include "ui/shell/command_table.hpp"

TEST_CASE("The Help menu names the version, and About explains it", "[ui][shell][about]") {
    CommandRegistry r;
    REQUIRE(registerStudioCommands(r).has_value());
    const Command* about = r.find(cmd::kAbout);
    REQUIRE(about != nullptr);
    CHECK(about->menu == "Help");
    CHECK(about->displayLabel() == "About AV Gen " + avgen::api::version().engine);
    CHECK_FALSE(about->liveSafe); // never a dialog over a show

    AboutFacts f{"0.3.142", "4f31c02ab9de", "2026-12-03", "Release", "macOS 27.3, Apple M3"};
    CHECK(aboutBuiltFrom(f) == "Built from 4f31c02ab9de, Dec 3, 2026.");
    CHECK(aboutVersionNote(f.version).empty());
    CHECK(aboutReport(f) == "AV Gen 0.3.142\nBuilt from 4f31c02ab9de, Dec 3, 2026. (Release)\nmacOS 27.3, Apple M3\n");
    CHECK(aboutVersionNote("0.3.142+local").find("built here") != std::string::npos);
    CHECK(aboutVersionNote("0.3.0+shallow") == aboutVersionNote("0.3.0+nogit"));
    f.date.clear(); // no git
    CHECK(aboutBuiltFrom(f) == "Built from 4f31c02ab9de.");
}

// ---- ADR-3418: Help > What's New ----

#include "ui/shell/whats_new.hpp"

TEST_CASE("What's New reads the package's list and nothing else", "[ui][shell][whats-new]") {
    const auto entries = parseWhatsNew(R"({"version":"0.3.9","entries":[
        {"version":"0.3.9","date":"2026-12-30","text":"Grass bends."},
        {"version":"0.3.x","date":"2026-12-30","text":"no number"},
        {"version":"0.3.8","date":"2026-12-29","text":"a line\nbreak"},
        {"version":"0.3.8","date":"2026-12-29"}, 7,
        {"version":"0.3.7","date":"2026-12-28","text":"Takes can be trimmed."}]})");
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].text == "Grass bends.");
    CHECK(entries[1].version == "0.3.7");
    CHECK(parseWhatsNew("").empty());
    CHECK(parseWhatsNew("[]").empty());
    CHECK(parseWhatsNew(R"({"entries":"no"})").empty());
    CHECK(avgen::ui::shell::loadWhatsNew("/nonexistent/MacOS/avgen").empty());
}

TEST_CASE("Versions compare as numbers, and only a higher published one is news", "[ui][shell][whats-new]") {
    CHECK(compareVersions("0.3.9", "0.3.10") == -1);
    CHECK(compareVersions("0.4.0", "0.3.900") == 1);
    CHECK(compareVersions("0.3.9+local", "0.3.9") == 0);
    CHECK_FALSE(compareVersions("0.3", "0.3.1").has_value());
    CHECK_FALSE(compareVersions("0.3.1.2", "0.3.1").has_value());
    CHECK_FALSE(compareVersions("0.3.-1", "0.3.1").has_value());
    CHECK_FALSE(compareVersions("0.3.99999999999", "0.3.1").has_value());
    CHECK(versionRose("0.3.9", "0.3.10"));
    CHECK_FALSE(versionRose("", "0.3.10"));            // a first start
    CHECK_FALSE(versionRose("0.3.10", "0.3.9"));       // went back
    CHECK_FALSE(versionRose("0.3.9", "0.3.10+local")); // built here
}

// ---- ADR-2294: Studio's command table ------------------------------------------------------------------------------

#include "ui/shell/command_table.hpp"
#include "ui/shell/palette_logic.hpp"
#include "ui/shell/status_logic.hpp"

TEST_CASE("Studio's command table registers with no overlapping chord and no global typing key",
          "[ui][shell][commands][table]") {
    CommandRegistry r;
    REQUIRE(registerStudioCommands(r).has_value());
    CHECK(r.conflicts().empty());
    CHECK(r.size() == studioCommands().size());
    for (const Command* c : r.all()) {
        INFO(c->id);
        for (const KeyChord& k : c->keys) {
            CHECK_FALSE((c->scope.kind == ScopeKind::Global && k.typingKey()));
        }
        CHECK_FALSE(c->label.empty());
    }
    // The menus, in order.
    CHECK(r.menus() == std::vector<std::string>{"File", "Edit", "Camera", "View", "Help"});
    // The keys the plan names (section 3).
    const auto keyOf = [&r](const char* id) { return r.find(id)->keysLabel(); };
    CHECK(keyOf(cmd::kGoTo) == "Cmd+K");
    CHECK(keyOf(cmd::kPerform) == "Cmd+Shift+L");
    CHECK(keyOf(cmd::kOpenProject) == "Cmd+O");
    CHECK(keyOf(cmd::kSaveProject) == "Cmd+S");
    CHECK(keyOf(cmd::kUndo) == "Cmd+Z");
    CHECK(keyOf(workspaceCommandId("overview").c_str()) == "Cmd+1");
    CHECK(keyOf(workspaceCommandId("advanced").c_str()) == "Cmd+5");
    // The bare dialog keys are gone: nothing in the table binds O, S or E.
    for (const char* k : {"O", "S", "E"}) {
        CHECK(r.resolve(*KeyChord::parse(k), FocusState{}) == nullptr);
        CHECK(r.resolve(*KeyChord::parse(k), FocusState{.viewportFocused = true}) == nullptr);
    }
    // Every legacy panel has its View entry.
    for (const avgen::ui::EditorPanel& p : avgen::ui::editorPanels()) {
        CHECK(r.find(panelCommandId(p.id)) != nullptr);
    }
    // Declared, unbound in the table: Disabled with a reason until the application binds it (Perform: ADR-2416).
    CHECK(r.gateOf(*r.find(cmd::kPerform), {}).state == us::GateState::Disabled);
    // Live-safe commands only, for Perform: switching away from a show to Advanced is not one.
    CHECK_FALSE(r.find(workspaceCommandId("advanced"))->liveSafe);
    CHECK(r.find(cmd::kGoTo)->liveSafe);
}

TEST_CASE("The Help surface is the table: menu paths, shortcuts and bindings", "[ui][shell][commands][table]") {
    const avgen::help::RegisteredSurface s = helpSurface();
    const auto has = [&s](const std::string& path, const std::string& keys) {
        return std::any_of(s.commands.begin(), s.commands.end(),
                           [&](const avgen::help::AppCommand& c) { return c.menuPath == path && c.shortcut == keys; });
    };
    CHECK(has("File > Save Project", "Cmd+S"));
    CHECK(has("Edit > Redo", "Cmd+Shift+Z"));
    CHECK(has("View > Go to Anything...", "Cmd+K"));
    CHECK(std::any_of(s.shortcuts.begin(), s.shortcuts.end(),
                      [](const avgen::help::AppShortcut& k) { return k.keys == "Cmd+Y" && k.action == cmd::kRedo; }));
}

TEST_CASE("Go to Anything: prefixes, gates, recent projects and help", "[ui][shell][palette]") {
    CommandRegistry r;
    REQUIRE(registerStudioCommands(r).has_value());
    r.rebind(cmd::kSaveProject, [] {});
    r.rebind(workspaceCommandId("inspect"), [] {});
    PaletteSources src;
    src.commands = &r;
    src.gates.toolGate = [](const us::ToolId& t) {
        return t.name == "project.save" ? us::Gate{us::GateState::Disabled, "No project is open", ""} : us::Gate::ok();
    };
    src.recent = {"/p/tide-garden/tide-garden.json", "/p/neon/neon-dreams.json"};
    src.help = {{"reference/keyboard-shortcuts", "Keyboard Shortcuts"}, {"start/interface", "The Interface"}};

    CHECK(parsePaletteQuery("  > save ").prefix == '>');
    CHECK(parsePaletteQuery("  > save ").text == "save");

    auto items = paletteItems("insp", src);
    REQUIRE_FALSE(items.empty());
    CHECK(items.front().id == workspaceCommandId("inspect"));
    CHECK(items.front().keys == "Cmd+3");

    items = paletteItems("save project", src);
    const auto save = std::find_if(items.begin(), items.end(), [](const PaletteItem& i) { return i.id == cmd::kSaveProject; });
    REQUIRE(save != items.end());
    CHECK(save->gate.state == us::GateState::Disabled); // listed, with its reason
    CHECK(save->gate.reason == "No project is open");

    items = paletteItems("tide", src);
    REQUIRE_FALSE(items.empty());
    CHECK(items.front().kind == PaletteKind::Recent);
    CHECK(items.front().label == "tide-garden");

    items = paletteItems("?key", src);
    REQUIRE(items.size() == 1);
    CHECK(items.front().kind == PaletteKind::Help);

    items = paletteItems(">tide", src);
    CHECK(items.empty()); // commands only

    items = paletteItems("@elder", src); // no finder (no project): one disabled row
    REQUIRE(items.size() == 1);
    CHECK(items.front().kind == PaletteKind::NotYet);
    CHECK_FALSE(items.front().gate.enabled());

    // ADR-2368: with Inspect's finder, @ lists the nodes it found for this text; an older answer shows as searching.
    src.found.available = true;
    src.found.prefix = '@';
    src.found.forText = "elder";
    PaletteItem node;
    node.kind = PaletteKind::Node;
    node.id = "pop_0004";
    node.label = "pop_0004";
    src.found.items = {node};
    src.found.matched = 3;
    items = paletteItems("@elder", src);
    REQUIRE(items.size() == 2);
    CHECK(items[0].kind == PaletteKind::Node);
    CHECK(items[1].kind == PaletteKind::Info); // "1 of 3 nodes shown"
    items = paletteItems("@elders", src);
    REQUIRE_FALSE(items.empty());
    CHECK(items.front().kind == PaletteKind::Info); // searching for the new text
    items = paletteItems("#elder", src);            // nothing found for # yet
    REQUIRE(items.size() == 1);
    CHECK(items.front().kind == PaletteKind::Info);
    CHECK(paletteItems("/speed", src).front().kind == PaletteKind::NotYet); // parameters: not in this build
    src.found = PaletteFound{};

    src.perform = true; // only live-safe commands, and nothing else
    for (const PaletteItem& i : paletteItems("", src, 500)) {
        CHECK(i.kind == PaletteKind::Command);
        CHECK(r.find(i.id)->liveSafe);
    }
}

TEST_CASE("The bars say only what the engine reported", "[ui][shell][status]") {
    namespace st = avgen::ui::studio;
    st::SessionSlice s;
    CHECK(saveStateText(s, false) == "No project");
    CHECK(saveStateText(s, true) == "Scratch: not saved");
    CHECK(loadingEffectsText(5) == "Loading effects: 5 left");
    CHECK(projectTitle(s, true) == "Scratch");
    s.project.state = "open";
    s.project.file = "/x/Tide Garden/tide-garden.json";
    s.revisions = {41, 3, 40, true};
    CHECK(projectTitle(s, false) == "tide-garden");
    CHECK(saveStateText(s, false) == "Unsaved changes");

    st::ShowSlice show;
    CHECK(showChipText(show).empty()); // a playing transport is not a show the UI infers
    show.active = true;
    show.reasons = {"output", "share"};
    CHECK(showChipText(show) == "SHOW \xc2\xb7 output, share");
    CHECK(gpuLockText(show).empty());
    show.gpuLock = us::GpuLockView{.held = false, .contended = true, .holderPid = 4121, .holderName = "gv3-test"};
    CHECK(gpuLockText(show) == "Waiting for the GPU: another render is using it");
    CHECK(gpuLockText(show).find("gv3-test") == std::string::npos);
    CHECK(gpuLockText(show).find("4121") == std::string::npos);
    show.gpuLock = us::GpuLockView{.held = false, .contended = true};
    CHECK(gpuLockText(show) == "Waiting for the GPU: another render is using it"); // no holder named: the same words
    show.gpuLock = us::GpuLockView{.held = true};
    CHECK(gpuLockText(show).empty()); // this Studio holds the lock: nothing to say

    st::JobsSlice jobs;
    CHECK(jobsText(jobs).empty());
    us::JobEntry e;
    e.job.state = avgen::api::JobState::Running;
    e.job.phase = "rendering";
    e.job.progress = 0.34;
    jobs.unfinished = 2;
    jobs.headline = e;
    CHECK(jobsText(jobs) == "Jobs 2 \xc2\xb7 rendering 34%");
    jobs.headline->job.phase = "paused: show active";
    CHECK(jobsText(jobs) == "Jobs 2 \xc2\xb7 paused: show active"); // a state, never a failure

    CHECK(assetChipText({}).empty()); // the engine does not report it yet: nothing is drawn
    CHECK(assetChipText({.external = 2, .unresolved = 0}) == "2 external");
    CHECK(assetChipText({.external = 2, .unresolved = 3}) == "3 missing");
}

TEST_CASE("An open dialog owns the keyboard: only text editing and Settings run under it", "[ui][shell][adr2664]") {
    Command save;
    save.id = "file.save";
    save.scope = Scope::global();
    CHECK_FALSE(runsUnderModal(save));
    Command viewportKey;
    viewportKey.id = "view.frame";
    viewportKey.scope = Scope::viewport();
    CHECK_FALSE(runsUnderModal(viewportKey));
    Command panelKey;
    panelKey.id = "seq.split";
    panelKey.scope = Scope::inPanel("Sequence");
    CHECK_FALSE(runsUnderModal(panelKey));
    Command copy;
    copy.id = "text.copy";
    copy.scope = Scope::text();
    CHECK(runsUnderModal(copy));
    Command settings;
    settings.id = cmd::kSettings;
    settings.scope = Scope::global();
    CHECK(runsUnderModal(settings));
}

TEST_CASE("A Save that is refused is reported, during a show as at any other time", "[ui][shell][commands][save]") {
    CommandRegistry r;
    REQUIRE(registerStudioCommands(r).has_value());
    bool ran = false;
    r.rebind(cmd::kSaveProject, [&ran] { ran = true; });
    r.rebind(cmd::kUndo, [] {});
    std::vector<std::string> refused;
    r.onRefused = [&refused](const Command& c, const us::Gate&) { refused.push_back(c.id); };
    GateContext show;
    show.showActive = true;
    CHECK_FALSE(r.invoke(cmd::kSaveProject, show).enabled());
    CHECK_FALSE(ran);
    (void)r.invoke(cmd::kUndo, show); // only the commands that would lose work speak up
    CHECK(refused == std::vector<std::string>{cmd::kSaveProject});
}
