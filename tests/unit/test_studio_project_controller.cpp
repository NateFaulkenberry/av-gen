// ADR-2272: the project flows bound to a real operator session on a real host. New project in the default folder,
// open, a failed open over the open project, Close, Recent and the landing rule, the questions a flow asks.

#include <optional>

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/recent_files.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/views.hpp"
#include "ui/studio/overview_model.hpp"
#include "ui/studio/project_controller.hpp"
#include "ui/studio/store.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <filesystem>
#include <algorithm>
#include <fstream>
#include <thread>
#include <unistd.h>

using namespace avgen;
using namespace avgen::ui::studio;
using Catch::Matchers::ContainsSubstring;
using nlohmann::json;
namespace us = avgen::ui::session;
namespace fs = std::filesystem;

namespace {

struct Rig {
    fs::path root = fs::temp_directory_path() / ("avgen-a1-controller-" + std::to_string(::getpid()));
    fs::path projects = root / "Shows"; // the folder the person chose (ADR-2660: there is no default)
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    std::unique_ptr<api::LocalHost> host;
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    StudioStore store;
    app::RecentFiles recent{root / "prefs" / "recent.json"};
    std::unique_ptr<ProjectController> controller;
    std::vector<fs::path> current;
    std::string otherActor;
    std::optional<bool> liveShow; // the engine's own show state, when a test sets it
    std::int64_t clock = 1764250000;
    int grants = 0;
    bool follows = false; // the application's half: Rig.follow
    std::string waits;

    explicit Rig(std::vector<fs::path> examples = {}) {
        fs::remove_all(root);
        edits.attach(&engine);
        host = std::make_unique<api::LocalHost>(engine);
        fs::create_directories(projects);
        us::OperatorRoots roots; // nothing granted: the controller grants the chosen folder (ADR-2662)
        roots.readRoots = {root, fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures"};
        auto made = us::OperatorSession::create(*host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump(); // this thread is the host thread
        client = std::make_unique<us::SessionClient>(op->session());
        ProjectHooks hooks;
        hooks.becameCurrent = [this](const fs::path& p) { current.push_back(p); };
        hooks.otherActor = [this] { return otherActor; };
        hooks.showActiveNow = [this] { return liveShow.value_or(store.show.active); };
        hooks.now = [this] { return clock; };
        hooks.projectGone = [this] { return engine.projectGone() ? engine.projectGoneMessage() : std::string(); };
        hooks.followProject = [this]() -> ProjectHooks::Followed {
            if (!follows || !engine.renamePending()) {
                return {};
            }
            if (!waits.empty()) {
                engine.setFollowsWhen(waits);
                return {.move = {}, .waits = waits};
            }
            engine.setFollowsWhen({});
            return {.move = engine.followRename(), .waits = {}};
        };
        hooks.allowFolder = [this](const fs::path& folder) {
            ++grants;
            const auto r = op->session().grantWriteRoot(folder);
            return r ? std::string() : r.error().message;
        };
        controller = std::make_unique<ProjectController>(*client, store, recent, std::move(examples),
                                                         ProjectSettings{root, false}, std::move(hooks));
        frame();
    }
    ~Rig() {
        controller.reset();
        client.reset();
        op.reset();
        fs::remove_all(root);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    // One Studio frame: the host's queue, the client's completions, the poll into the store, the controller.
    void frame() {
        op->session().pump();
        client->beginFrame();
        const api::CallResult info = op->session().call("session.info", json::object());
        REQUIRE(info.success);
        (void)store.applyInfo(us::parseSessionInfo(info.result));
        controller->service();
    }
    template <typename Pred>
    bool until(Pred done, int maxMs = 20'000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{maxMs};
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            frame();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        frame();
        return done();
    }
    bool settle() { return until([this] { return !controller->busy() || controller->pendingAsk(); }); }
};

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json"; }

} // namespace

TEST_CASE("New project in the folder the person chose: a folder of its own, Recent, and it lands in Create",
          "[studio][controller][adr2660]") {
    Rig rig;
    CHECK(rig.controller->appState().phase == AppPhase::Home);
    CHECK(rig.controller->suggestedLocation().empty()); // nothing in Recent: no folder is offered
    NewProjectRequest r;
    r.name = "Tide Garden";
    REQUIRE(rig.controller->newProject(r)); // no location: the flow refuses it, nothing created
    REQUIRE(rig.settle());
    REQUIRE(rig.controller->failure().has_value());
    CHECK(rig.controller->failure()->kind == FailureKind::InvalidRequest);
    CHECK(rig.grants == 0);
    rig.controller->dismissFailure();
    r.location = rig.projects;
    REQUIRE(rig.controller->newProject(r));
    CHECK(rig.grants == 1);
    REQUIRE(rig.settle());
    INFO((rig.controller->failure() ? rig.controller->failure()->error.message : std::string()));
    REQUIRE_FALSE(rig.controller->failure().has_value());
    const fs::path file = rig.projects / "Tide Garden.avgen" / "Tide Garden.json";
    CHECK(fs::exists(file));
    CHECK(fs::exists(file.parent_path() / "Tide Garden.scene.json"));
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
    CHECK(fs::path(rig.store.session.project.file) == file);
    // The shell lands it: a created project goes to Create through StudioShell::pendingLanding.
    CHECK(rig.controller->takeLanding() == ui::shell::WorkspaceId::Create);
    CHECK_FALSE(rig.controller->takeLanding().has_value());
    REQUIRE_FALSE(rig.recent.entries().empty());
    CHECK(rig.recent.entries().front().path == file);
    CHECK(rig.recent.entries().front().lastOpened == rig.clock);
    REQUIRE(rig.current.size() == 1);
    CHECK(rig.controller->appState().phase == AppPhase::Project);
    // The next New Project starts in the folder this one went into.
    CHECK(rig.controller->suggestedLocation() == rig.projects);

    // The workspace it is left in is remembered for its next landing.
    (void)rig.store.setWorkspace(ui::shell::WorkspaceId::Inspect);
    rig.frame();
    CHECK(rig.recent.lastWorkspace(file) == "inspect");

    // Overview reads project.get_state once it has arrived.
    REQUIRE(rig.until([&] { return rig.controller->projectState().is_object(); }));
    const OverviewModel m = buildOverview(rig.controller->appState(), rig.controller->projectState(), rig.root, false);
    CHECK(m.title == "Tide Garden");
    CHECK(m.state.empty()); // saved
    CHECK_FALSE(m.facts.empty());

    SECTION("the same name again is refused before anything is replaced") {
        REQUIRE(rig.controller->newProject(r));
        REQUIRE(rig.settle());
        REQUIRE(rig.controller->pendingAsk().has_value());
        CHECK(rig.controller->pendingAsk()->kind == AskKind::ProjectExists);
        rig.controller->answer(Answer{Choice::ChooseAnotherName, {}});
        REQUIRE(rig.settle());
        CHECK(rig.controller->takeReopenSheet());
    }
    SECTION("Save As keeps what is being typed with the project; another project does not get it") {
        const std::uint64_t before = rig.controller->documentId();
        REQUIRE(rig.controller->saveAs(rig.projects, "Tide Garden Two"));
        REQUIRE(rig.settle());
        REQUIRE_FALSE(rig.controller->failure().has_value());
        const fs::path copy = rig.projects / "Tide Garden Two.avgen" / "Tide Garden Two.json";
        REQUIRE(rig.until([&] { return fs::path(rig.store.session.project.file) == copy; }));
        CHECK(rig.controller->documentId() == before);
        r.name = "Another";
        REQUIRE(rig.controller->newProject(r));
        REQUIRE(rig.settle());
        REQUIRE(rig.until([&] { return fs::path(rig.store.session.project.file).stem() == "Another"; }));
        CHECK(rig.controller->documentId() != before);
    }
    SECTION("Close goes Home, through project.close") {
        REQUIRE(rig.controller->close());
        REQUIRE(rig.settle());
        INFO((rig.controller->failure() ? rig.controller->failure()->error.message : std::string()));
        REQUIRE_FALSE(rig.controller->failure().has_value());
        REQUIRE(rig.until([&] { return !rig.store.session.projectOpen(); }));
        const AppState s = rig.controller->appState();
        CHECK(s.phase == AppPhase::Home);
        CHECK_FALSE(s.closedFromElsewhere.has_value()); // the person closed it
        // Home: the first card is the project just closed.
        const HomeModel home = rig.controller->home();
        REQUIRE_FALSE(home.recent.empty());
        CHECK(home.recent[0].file == file);
        CHECK_FALSE(home.recent[0].missing);
    }
    SECTION("a project another session closes is a notice naming who") {
        rig.otherActor = "the assistant";
        rig.engine.newProject();
        REQUIRE(rig.until([&] { return !rig.store.session.projectOpen(); }));
        CHECK(rig.controller->appState().closedFromElsewhere == "the assistant");
    }
}

TEST_CASE("A failed open is the Open-failed sheet over the project that stays open, and undo survives",
          "[studio][controller]") {
    Rig rig;
    NewProjectRequest r;
    r.name = "Keep";
    r.location = rig.projects;
    REQUIRE(rig.controller->newProject(r));
    REQUIRE(rig.settle());
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
    const std::string kept = rig.store.session.project.file;

    // A recorded edit, to lose.
    ui::EditCommand command("Thicken the fog");
    const std::string path = "scene/volumeDensity";
    REQUIRE(rig.engine.params().find(path) != nullptr);
    const float v0 = rig.engine.params().find(path)->baseComponent(0);
    rig.engine.params().find(path)->setBaseComponent(0, v0 + 0.5f);
    command.params.push_back(ui::ParamChange{path, {v0}, {v0 + 0.5f}});
    rig.edits.history().push(std::move(command));
    REQUIRE(rig.edits.canExecute(app::EditAction::Undo));

    const fs::path broken = rig.projects / "broken.json";
    { std::ofstream(broken) << "{ not a project"; }
    REQUIRE(rig.controller->open(broken));
    REQUIRE(rig.settle());
    // Dirty: the close gate asks first; Don't Save.
    if (rig.controller->pendingAsk()) {
        CHECK(rig.controller->pendingAsk()->kind == AskKind::UnsavedChanges);
        rig.controller->answer(Answer{Choice::DontSave, {}});
        REQUIRE(rig.settle());
    }
    REQUIRE(rig.controller->failure().has_value());
    CHECK(rig.controller->failure()->kind == FailureKind::OpenFailed);
    CHECK(rig.controller->failure()->path == broken);
    rig.frame();
    const AppState s = rig.controller->appState();
    CHECK(s.phase == AppPhase::Project);
    CHECK(s.file == fs::path(kept));
    REQUIRE(s.openFailed.has_value());
    CHECK(rig.edits.canExecute(app::EditAction::Undo)); // nothing changed, so the history is still there

    // Check this project, from the sheet.
    REQUIRE(rig.controller->check(broken));
    REQUIRE(rig.settle());
    CHECK((rig.controller->checkResult().is_object() || rig.controller->failure().has_value()));
    rig.controller->dismissFailure();
    rig.controller->dismissCheck();
    CHECK_FALSE(rig.controller->appState().openFailed.has_value());
}

TEST_CASE("A project the person opens from outside every read root is granted and opens", "[studio][controller][adr2666]") {
    // The owner's case: a project in a folder nothing granted (e.g. ~/Documents/AV Gen/<Name>) used to fail with
    // "not inside a folder this session may read" once the default projects folder was gone.
    Rig rig;
    NewProjectRequest r;
    r.name = "Moved";
    r.location = rig.projects;
    REQUIRE(rig.controller->newProject(r));
    REQUIRE(rig.settle());
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
    const fs::path outside = fs::temp_directory_path() / ("avgen-a1-outside-" + std::to_string(::getpid()));
    fs::remove_all(outside);
    fs::create_directories(outside);
    fs::copy(rig.projects / "Moved.avgen", outside / "Moved.avgen", fs::copy_options::recursive);
    const fs::path file = outside / "Moved.avgen" / "Moved.json";
    REQUIRE(fs::exists(file));
    const int grantsBefore = rig.grants;

    REQUIRE(rig.controller->open(file));
    REQUIRE(rig.settle());
    if (rig.controller->pendingAsk()) {
        rig.controller->answer(Answer{Choice::DontSave, {}});
        REQUIRE(rig.settle());
    }
    CHECK_FALSE(rig.controller->failure().has_value());
    CHECK(rig.grants == grantsBefore + 1);
    // Compared as files: the temp folder is /var/... here and /private/var/... once the engine resolves it.
    const auto isOpen = [&] {
        std::error_code ec;
        const std::string& now = rig.store.session.project.file;
        return !now.empty() && fs::equivalent(fs::path(now), file, ec);
    };
    INFO("open: " << rig.store.session.project.file);
    REQUIRE(rig.until(isOpen));
    CHECK(rig.controller->appState().phase == AppPhase::Project);

    // An example is readable already: opening one grants nothing.
    const int grantsAfter = rig.grants;
    REQUIRE(rig.controller->open(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.json", true));
    REQUIRE(rig.settle());
    if (rig.controller->pendingAsk()) {
        rig.controller->answer(Answer{Choice::DontSave, {}});
        REQUIRE(rig.settle());
    }
    CHECK(rig.grants == grantsAfter);
    fs::remove_all(outside);
}

TEST_CASE("Open from Recent: a missing entry is a sheet, not a call", "[studio][controller]") {
    Rig rig;
    const fs::path gone = rig.root / "gone" / "gone.json";
    rig.recent.opened(gone, 1);
    CHECK_FALSE(rig.controller->openRecent(gone));
    REQUIRE(rig.controller->failure().has_value());
    CHECK_THAT(rig.controller->failure()->error.recovery, ContainsSubstring("Locate"));
    CHECK_FALSE(rig.controller->busy());
    const HomeModel home = rig.controller->home();
    REQUIRE(home.recent.size() == 1);
    CHECK(home.recent[0].missing);
    // Locate and Remove.
    const fs::path found = rig.root / "found" / "gone.json";
    REQUIRE(rig.controller->locate(gone, found));
    CHECK(rig.recent.entries()[0].path == found);
    REQUIRE(rig.controller->removeRecent(found));
    CHECK(rig.recent.entries().empty());
}

TEST_CASE("Opening a project lands where it was left; an example in place asks on every save",
          "[studio][controller]") {
    const fs::path lab = fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "response-board" / "audio-response-lab.json";
    Rig rig({lab});
    rig.recent.setLastWorkspace(lab, "render");
    REQUIRE(rig.controller->open(lab, true));
    REQUIRE(rig.settle());
    INFO((rig.controller->failure() ? rig.controller->failure()->error.message : std::string()));
    REQUIRE_FALSE(rig.controller->failure().has_value());
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
    // Every other landing is the shell's, through the rule: where it was left.
    ui::shell::LandingContext ctx;
    ctx.event = ui::shell::LandingEvent::OpenedExisting;
    CHECK(rig.controller->landingRule()(ctx) == ui::shell::WorkspaceId::Render);
    CHECK_FALSE(rig.controller->takeLanding().has_value()); // not a created project
    const AppState s = rig.controller->appState();
    CHECK(s.example);
    bool banner = false;
    for (const Banner& b : s.banners) {
        banner = banner || b.kind == BannerKind::Example;
    }
    CHECK(banner);
    for (int i = 0; i < 2; ++i) { // asked every time, never remembered
        REQUIRE(rig.controller->save());
        REQUIRE(rig.settle());
        REQUIRE(rig.controller->pendingAsk().has_value());
        CHECK(rig.controller->pendingAsk()->kind == AskKind::ExampleFirstSave);
        rig.controller->answer(Answer{Choice::Cancel, {}});
        REQUIRE(rig.settle());
    }
}

TEST_CASE("Check again: project.refresh_assets updates the banner without a revision bump", "[studio][controller]") {
    Rig rig;
    NewProjectRequest r;
    r.name = "Tide Garden";
    r.location = rig.projects;
    REQUIRE(rig.controller->newProject(r));
    REQUIRE(rig.settle());
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
    REQUIRE(rig.until([&] { return rig.controller->appState().assetRootState.has_value(); }));
    CHECK(rig.controller->appState().assetRootState == "ok");
    CHECK_FALSE(rig.controller->appState().degraded);

    // The folder changes behind Studio's back: session.info (as the store last saw it) still says ok.
    const fs::path assets = rig.projects / "Tide Garden.avgen" / "assets";
    REQUIRE(fs::is_directory(assets));
    fs::remove_all(assets);
    CHECK_FALSE(rig.controller->appState().degraded);

    const std::uint64_t before = rig.store.session.revisions.project;
    REQUIRE(rig.controller->refreshAssets());
    for (int i = 0; i < 2000 && rig.controller->refreshingAssets(); ++i) {
        rig.op->session().pump();
        rig.client->beginFrame();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE_FALSE(rig.controller->refreshingAssets());
    const AppState s = rig.controller->appState();
    CHECK(s.assetRootState == "missing");
    CHECK(s.degraded);
    REQUIRE(!s.banners.empty());
    CHECK(s.banners.back().kind == BannerKind::Degraded);
    CHECK_THAT(s.banners.back().text, ContainsSubstring("assets folder is missing"));
    CHECK(rig.store.session.revisions.project == before); // read-only: no revision moved

    // Nothing open: nothing to check.
    REQUIRE(rig.controller->close());
    REQUIRE(rig.settle());
    REQUIRE(rig.until([&] { return !rig.store.session.projectOpen(); }));
    CHECK_FALSE(rig.controller->refreshAssets());
}

// ---- the save after a Create request: its own file, never a question, history kept ---------------------------------

namespace {

// A recorded edit, as an agent's request or a person's drag leaves one.
void recordEdit(Rig& rig, float by, const std::string& path = "scene/volumeDensity") {
    ui::EditCommand command("Thicken the fog");
    REQUIRE(rig.engine.params().find(path) != nullptr);
    const float v0 = rig.engine.params().find(path)->baseComponent(0);
    rig.engine.params().find(path)->setBaseComponent(0, v0 + by);
    command.params.push_back(ui::ParamChange{path, {v0}, {v0 + by}});
    rig.edits.history().push(std::move(command));
}

void openNewProject(Rig& rig, const std::string& name) {
    NewProjectRequest r;
    r.name = name;
    r.location = rig.projects;
    REQUIRE(rig.controller->newProject(r));
    REQUIRE(rig.settle());
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
}

} // namespace

TEST_CASE("Autosave writes the project's own file once it has unsaved changes, and the undo history survives",
          "[studio][controller][autosave]") {
    Rig rig;
    openNewProject(rig, "Autosaved");
    // Nothing unsaved: nothing to write yet.
    CHECK(rig.controller->autosave() == ProjectController::Autosave::Later);
    CHECK_FALSE(rig.controller->busy());

    recordEdit(rig, 0.5f);
    REQUIRE(rig.until([&] { return rig.store.session.dirty(); }));
    REQUIRE(rig.controller->autosave() == ProjectController::Autosave::Started);
    REQUIRE(rig.settle());
    REQUIRE_FALSE(rig.controller->pendingAsk().has_value()); // never a question
    REQUIRE_FALSE(rig.controller->failure().has_value());
    REQUIRE(rig.until([&] { return !rig.store.session.dirty(); }));
    CHECK_FALSE(rig.engine.revisions().dirty());

    // The history is the person's: the save did not touch it, and undoing the edit makes the file out of date again.
    REQUIRE(rig.edits.canExecute(app::EditAction::Undo));
    rig.edits.history().undo(rig.engine);
    REQUIRE(rig.until([&] { return rig.store.session.dirty(); }));
}

TEST_CASE("Autosave never asks and never writes: an example, no project, a live show",
          "[studio][controller][autosave]") {
    const fs::path lab = fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "response-board" / "audio-response-lab.json";
    Rig rig({lab});
    // No project open: nothing to save to.
    CHECK(rig.controller->autosave() == ProjectController::Autosave::Never);
    CHECK_FALSE(rig.controller->busy());
    CHECK_FALSE(rig.controller->pendingAsk().has_value());

    // An example opened in place: Save asks where to keep a copy, so autosave does not start it.
    REQUIRE(rig.controller->open(lab, true));
    REQUIRE(rig.settle());
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
    recordEdit(rig, 0.5f);
    REQUIRE(rig.until([&] { return rig.store.session.dirty(); }));
    CHECK(rig.controller->autosave() == ProjectController::Autosave::Never);
    CHECK_FALSE(rig.controller->busy());
    CHECK_FALSE(rig.controller->pendingAsk().has_value());
    CHECK(rig.store.session.dirty()); // its marker stays
}

TEST_CASE("Autosave waits while a show is live, and saves once it ends", "[studio][controller][autosave]") {
    Rig rig;
    openNewProject(rig, "Live Show");
    recordEdit(rig, 0.5f);
    REQUIRE(rig.until([&] { return rig.store.session.dirty(); }));
    rig.store.show.active = true;
    CHECK(rig.controller->autosave() == ProjectController::Autosave::Later);
    CHECK_FALSE(rig.controller->busy());
    CHECK(rig.store.session.dirty());
    rig.store.show.active = false;
    REQUIRE(rig.controller->autosave() == ProjectController::Autosave::Started);
    REQUIRE(rig.settle());
    REQUIRE(rig.until([&] { return !rig.store.session.dirty(); }));
}

namespace {

bool said(const Rig& rig, const std::string& what) {
    const auto& notes = rig.store.notifications.history;
    return std::any_of(notes.begin(), notes.end(), [&](const Notification& n) {
        return n.title.find(what) != std::string::npos && n.toast;
    });
}

} // namespace

TEST_CASE("A save asked for while another project action runs says why nothing was saved",
          "[studio][controller][save]") {
    Rig rig;
    openNewProject(rig, "Busy");
    REQUIRE(rig.controller->check(rig.projects / "Busy.avgen" / "Busy.json")); // in flight until a frame answers it
    CHECK_FALSE(rig.controller->save());
    CHECK(said(rig, "Not saved: Studio is still checking the project. Try again when it finishes."));
    CHECK_FALSE(rig.controller->saveAs(rig.projects, "Busy copy"));
    REQUIRE(rig.settle());
}

TEST_CASE("Nothing saves during a show, and each way of asking says so", "[studio][controller][save]") {
    Rig rig;
    openNewProject(rig, "Shown");
    const fs::path file = rig.projects / "Shown.avgen" / "Shown.json";
    recordEdit(rig, 0.5f);
    REQUIRE(rig.until([&] { return rig.store.session.dirty(); }));
    const auto written = fs::last_write_time(file);
    rig.store.show.performanceMode = true;
    CHECK_FALSE(rig.controller->save());
    CHECK_FALSE(rig.controller->saveAs(rig.projects, "Shown copy"));
    CHECK(said(rig, "Not saved: stop the show first, then save."));
    CHECK(rig.controller->autosave() == ProjectController::Autosave::Later);
    CHECK(said(rig, "Not saved yet: Studio saves when the show stops."));
    CHECK_FALSE(rig.controller->busy());
    CHECK((fs::last_write_time(file) == written)); // (a file time does not print)
    rig.store.show.performanceMode = false;
}

TEST_CASE("A save asked for as a show ends goes through, and one asked for as a show starts is refused",
          "[studio][controller][save]") {
    Rig rig;
    openNewProject(rig, "Edge");
    recordEdit(rig, 0.5f);
    REQUIRE(rig.until([&] { return rig.store.session.dirty(); }));
    // The session info still says a show runs for a frame after it has ended: the engine's own answer decides.
    rig.store.show.active = true;
    rig.liveShow = false;
    CHECK(rig.controller->save());
    REQUIRE(rig.settle());
    rig.store.show.active = false;
    recordEdit(rig, 0.75f);
    REQUIRE(rig.until([&] { return rig.store.session.dirty(); }));
    // The other order: the show has started in the engine before the info shows it.
    rig.liveShow = true;
    CHECK_FALSE(rig.controller->save());
    CHECK(said(rig, "Not saved: stop the show first, then save."));
    CHECK_FALSE(rig.controller->busy());
    rig.liveShow = std::nullopt;
}

namespace {

// One file or folder by two spellings: the temp folder is /var/... here and /private/var/... once the engine resolves it.
bool samePlace(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return !a.empty() && fs::equivalent(a, b, ec);
}

} // namespace

TEST_CASE("A package the person opens is its project, under the name it has in Finder", "[studio][controller][package][adr3411]") {
    Rig rig;
    const fs::path package = rig.projects / "Reef.avgen";
    fs::create_directories(package);
    {
        app::Engine other{app::EngineMode::Offline};
        REQUIRE(other.saveProject(package / "Tide.json").has_value());
    }
    REQUIRE(rig.controller->open(package));
    REQUIRE(rig.settle());
    INFO((rig.controller->failure() ? rig.controller->failure()->error.message : std::string()));
    REQUIRE_FALSE(rig.controller->failure().has_value());
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
    CHECK(samePlace(rig.store.session.project.file, package / "Tide.json"));
    CHECK(rig.controller->appState().name == "Reef");
    REQUIRE_FALSE(rig.recent.entries().empty());
    CHECK(samePlace(rig.recent.entries().front().path, package / "Tide.json"));
    CHECK(samePlace(rig.controller->suggestedLocation(), rig.projects)); // beside the package, never inside it

    // Moved while nobody looked: Locate takes the package too.
    REQUIRE(rig.controller->close());
    REQUIRE(rig.settle());
    const fs::path listed = rig.recent.entries().front().path;
    fs::rename(package, rig.root / "Far.avgen");
    CHECK(rig.controller->locate(listed, rig.root / "Far.avgen"));
    CHECK(samePlace(rig.recent.entries().front().path, rig.root / "Far.avgen" / "Tide.json"));

    // Two projects and nothing that says which.
    fs::copy_file(rig.root / "Far.avgen" / "Tide.json", rig.root / "Far.avgen" / "Wave.json");
    fs::remove_all(rig.root / "Far.avgen" / ".avgen");
    CHECK_FALSE(rig.controller->open(rig.root / "Far.avgen"));
    REQUIRE(rig.controller->failure().has_value());
    CHECK(rig.controller->failure()->kind == FailureKind::OpenFailed);
    CHECK(rig.controller->failure()->title == "Couldn't open Far");
    CHECK_THAT(rig.controller->failure()->error.message, ContainsSubstring("Wave.json"));
}

TEST_CASE("A project handed over by Finder goes through Open's gates and says what it would not do", "[studio][controller][package][adr3412]") {
    using Handed = ProjectController::Handed;
    Rig rig;
    const auto make = [&](const char* name) {
        const fs::path package = rig.projects / (std::string(name) + ".avgen");
        fs::create_directories(package);
        app::Engine other{app::EngineMode::Offline};
        REQUIRE(other.saveProject(package / (std::string(name) + ".json")).has_value());
        return package;
    };
    const fs::path tide = make("Tide");
    const fs::path reef = make("Reef");
    const auto lastToast = [&] {
        return rig.store.notifications.history.empty() ? std::string() : rig.store.notifications.history.back().title;
    };
    CHECK(rig.controller->openHanded(tide) == Handed::Opening);
    // Two chosen in Finder at once: the first is opened, the second says why it was not.
    CHECK(rig.controller->openHanded(reef) == Handed::Refused);
    CHECK_THAT(lastToast(), ContainsSubstring("Couldn't open Reef"));
    REQUIRE(rig.settle());
    REQUIRE(rig.until([&] { return samePlace(rig.store.session.project.file, tide / "Tide.json"); }));

    // The same project again: nothing is read, and the work in it stays.
    recordEdit(rig, 0.5f, "scene/brightness");
    REQUIRE(rig.until([&] { return rig.store.session.dirty(); }));
    const std::uint64_t loads = app::Engine::projectLoadsOnThisThread();
    CHECK(rig.controller->openHanded(tide) == Handed::AlreadyOpen);
    CHECK(rig.controller->openHanded(tide / "Tide.json") == Handed::AlreadyOpen);
    CHECK_FALSE(rig.controller->busy());
    CHECK(app::Engine::projectLoadsOnThisThread() == loads);

    // Another project over unsaved work asks first, as File > Open does.
    CHECK(rig.controller->openHanded(reef) == Handed::Opening);
    REQUIRE(rig.settle());
    REQUIRE(rig.controller->pendingAsk().has_value());
    CHECK(rig.controller->pendingAsk()->kind == AskKind::UnsavedChanges);
    rig.controller->answer(Answer{Choice::Cancel, {}});
    REQUIRE(rig.settle());
    CHECK(samePlace(rig.store.session.project.file, tide / "Tide.json"));

    // While performing it is refused, and not kept for later.
    rig.store.show.performanceMode = true;
    CHECK(rig.controller->openHanded(reef) == Handed::Refused);
    CHECK_THAT(lastToast(), ContainsSubstring("Couldn't open Reef") && ContainsSubstring("Leave Perform first"));
    rig.store.show.performanceMode = false;
    CHECK_FALSE(rig.controller->busy());
    CHECK(rig.controller->openHanded(reef, "A take is playing: stop it first") == Handed::Refused);
    CHECK_THAT(lastToast(), ContainsSubstring("A take is playing"));
    CHECK(app::Engine::projectLoadsOnThisThread() == loads);
}

TEST_CASE("Studio says once that the open project was renamed, and Save As goes on from there", "[studio][controller][moved][adr3414]") {
    Rig rig;
    NewProjectRequest r;
    r.name = "Tide";
    r.location = rig.projects;
    REQUIRE(rig.controller->newProject(r));
    REQUIRE(rig.settle());
    REQUIRE_FALSE(rig.controller->failure().has_value());
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
    const fs::path old = rig.engine.projectPath().parent_path();
    const fs::path now = rig.projects / "Renamed";
    fs::rename(old, now);
    const auto told = [&] {
        return std::ranges::count_if(rig.store.notifications.history, [](const auto& n) { return n.body.find("Renamed") != std::string::npos; });
    };
    REQUIRE(rig.until([&] { return told() > 0; }));
    std::this_thread::sleep_for(std::chrono::milliseconds{1100});
    rig.frame();
    CHECK(told() == 1);
    CHECK_FALSE(rig.store.session.project.writable);
    CHECK(rig.controller->appState().gone);
    REQUIRE(rig.controller->saveAs(rig.projects, "Kept"));
    REQUIRE(rig.settle());
    INFO((rig.controller->failure() ? rig.controller->failure()->error.message : std::string()));
    CHECK_FALSE(rig.controller->failure().has_value());
    CHECK(rig.engine.projectPath().stem() == "Kept");
    CHECK_FALSE(rig.engine.projectGone());
    CHECK_FALSE(fs::exists(old));
}

TEST_CASE("Studio goes on with a renamed project, says so once, and keeps what is open", "[studio][controller][moved][follow][adr3414]") {
    Rig rig;
    rig.follows = true;
    NewProjectRequest r;
    r.name = "Tide";
    r.location = rig.projects;
    REQUIRE(rig.controller->newProject(r));
    REQUIRE(rig.settle());
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen(); }));
    (void)rig.store.setWorkspace(ui::shell::WorkspaceId::Inspect);
    const fs::path old = rig.engine.projectPath().parent_path();
    const fs::path now = rig.projects / "Reef.avgen";
    const std::uint64_t generation = rig.store.session.generation;
    const std::uint64_t document = rig.controller->documentId();
    recordEdit(rig, 0.5f, "scene/brightness");
    REQUIRE(rig.until([&] { return rig.store.session.dirty(); }));
    const auto told = [&] {
        return std::ranges::count_if(rig.store.notifications.history, [](const auto& n) { return n.source == "Project" && n.title.find("Reef") != std::string::npos; });
    };

    SECTION("within a second") {
        fs::rename(old, now);
        REQUIRE(rig.until([&] { return told() > 0; }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds{1100});
        rig.frame();
        REQUIRE(rig.controller->save());
    }
    SECTION("at once when it is saved") {
        fs::rename(old, now);
        REQUIRE(rig.controller->save());
    }
    SECTION("later, when something works in it") {
        rig.waits = "the render ends";
        fs::rename(old, now);
        REQUIRE(rig.until([&] { return rig.controller->appState().gone; }, 5000));
        CHECK(told() == 0);
        CHECK_FALSE(rig.controller->save());
        CHECK(rig.store.notifications.history.back().title == "Not saved: this project was renamed or moved: it can be saved when the render ends.");
        CHECK(rig.controller->autosave() == ProjectController::Autosave::Later);
        CHECK(rig.engine.projectGoneMessage().find("AV Gen goes on there when the render ends.") != std::string::npos);
        rig.waits.clear();
        REQUIRE(rig.until([&] { return told() > 0; }, 5000));
        REQUIRE(rig.controller->save());
    }
    REQUIRE(rig.settle());
    INFO((rig.controller->failure() ? rig.controller->failure()->error.message : std::string()));
    CHECK_FALSE(rig.controller->failure().has_value());
    REQUIRE(rig.until([&] { return !rig.store.session.dirty(); }));
    CHECK(told() == 1);
    CHECK(rig.engine.projectPath() == fs::canonical(now) / "Tide.json");
    CHECK(rig.controller->appState().name == "Reef");
    CHECK_FALSE(rig.controller->appState().gone);
    CHECK(rig.controller->appState().save.enabled);
    CHECK_FALSE(fs::exists(old));
    // The same project, not another one: nothing of the session started over.
    CHECK(rig.store.session.generation == generation);
    CHECK(rig.store.workspace.current == ui::shell::WorkspaceId::Inspect);
    CHECK(rig.controller->documentId() == document);
}
