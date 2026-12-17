// ADR-2268: the shared store. What is checked: "dirty" and "which project" come only from session.info, a project
// switch resets everything per project (a stale selection is wrong and plausible), the one selection drives the one
// subject, notifications are bounded, and Perform remembers where to come back to.

#include "ui/studio/store.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen::ui;
using studio::StudioStore;
using shell::WorkspaceId;
namespace us = avgen::ui::session;

namespace {
us::SessionInfoView info(std::string file, std::uint64_t project = 1, bool dirty = false, bool show = false) {
    us::SessionInfoView v;
    v.project.state = file.empty() ? "none" : "open";
    v.project.file = std::move(file);
    v.revisions = {project, 1, dirty ? 0 : project, dirty};
    v.show.active = show;
    if (show) {
        v.show.reasons = {"output"};
    }
    v.apiLevel = 2;
    return v;
}
} // namespace

TEST_CASE("The session slice is session.info's, and the generation moves with the project", "[ui][store]") {
    StudioStore s;
    CHECK_FALSE(s.session.known);
    CHECK(s.applyInfo(info("")));
    CHECK_FALSE(s.session.projectOpen());
    const auto g0 = s.session.generation;
    CHECK(s.applyInfo(info("/p/tide.json")));
    CHECK(s.session.projectOpen());
    CHECK(s.session.generation == g0 + 1);
    CHECK_FALSE(s.applyInfo(info("/p/tide.json", 5, true))); // same project, an edit
    CHECK(s.session.dirty());
    CHECK(s.session.generation == g0 + 1);
    // The same file opened again: session.info cannot tell, the engine's generation can.
    CHECK_FALSE(s.noteEngineGeneration(7)); // the first reading is the start, not a switch
    CHECK(s.noteEngineGeneration(8));
    CHECK(s.session.generation == g0 + 2);
}

TEST_CASE("The show slice is verbatim, and the availability is rebuilt with it", "[ui][store]") {
    StudioStore s;
    s.applyInfo(info("/p/a.json", 1, false, true));
    CHECK(s.show.active);
    REQUIRE(s.show.reasons.size() == 1);
    CHECK(s.show.reasons[0] == "output");
    CHECK(s.availability.showActive());
    s.setPerformanceMode(true);
    CHECK(s.show.performanceMode);
}

TEST_CASE("One selection, one subject, reset when another project opens", "[ui][store][selection]") {
    StudioStore s;
    s.applyInfo(info("/p/a.json"));
    REQUIRE(s.setWorkspace(WorkspaceId::Inspect));
    const auto v0 = s.workspace.project.selectionVersion;
    s.select({SelectionRef{SelectionRef::Kind::Node, "rock"}, SelectionRef{SelectionRef::Kind::Light, "sun"}});
    CHECK(s.workspace.project.selection.size() == 2);
    CHECK(s.workspace.project.subject.kind == studio::InspectedSubject::Kind::Scene);
    CHECK(s.workspace.project.subject.ref.name == "sun"); // the primary: the last selected
    CHECK(s.workspace.project.selectionVersion > v0);

    // Opening an asset sets the subject without clearing the scene selection.
    s.inspect({studio::InspectedSubject::Kind::Asset, {}, "asset://project/models/rock.glb"});
    CHECK(s.workspace.project.selection.size() == 2);
    CHECK(s.workspace.project.subject.kind == studio::InspectedSubject::Kind::Asset);
    s.toggleSelected(SelectionRef{SelectionRef::Kind::Light, "sun"});
    CHECK(s.workspace.project.subject.ref.name == "rock");
    s.clearSelection();
    CHECK(s.workspace.project.subject.empty());

    s.select({SelectionRef{SelectionRef::Kind::Node, "hero"}});
    s.setView(studio::ViewChoice::Draft);
    s.applyInfo(info("/p/b.json"));
    CHECK(s.workspace.project.selection.empty()); // "hero" may exist in b too: that is why it is dropped
    CHECK(s.workspace.project.subject.empty());
    CHECK(s.workspace.project.view == studio::ViewChoice::Full);
    CHECK(s.workspace.generation == s.session.generation);
}

TEST_CASE("Workspaces: Home only with no project, the last workspace remembered, Perform returns", "[ui][store]") {
    StudioStore s;
    s.applyInfo(info(""));
    CHECK(s.workspace.current == WorkspaceId::Home);
    CHECK_FALSE(s.setWorkspace(WorkspaceId::Inspect)); // nothing open
    s.applyInfo(info("/p/a.json"));
    CHECK_FALSE(s.setWorkspace(WorkspaceId::Home)); // Home is where Studio is when nothing is open
    REQUIRE(s.setWorkspace(WorkspaceId::Inspect));
    CHECK(s.prefs.lastWorkspaceByProject.at("/p/a.json") == WorkspaceId::Inspect);
    REQUIRE(s.setWorkspace(WorkspaceId::Perform));
    REQUIRE(s.workspace.leftForPerform.has_value());
    CHECK(*s.workspace.leftForPerform == WorkspaceId::Inspect);
    CHECK(s.prefs.lastWorkspaceByProject.at("/p/a.json") == WorkspaceId::Inspect); // a mode is not a workspace to land in
    REQUIRE(s.setWorkspace(WorkspaceId::Inspect));
    CHECK_FALSE(s.workspace.leftForPerform.has_value());
    s.applyInfo(info("")); // closed from anywhere: Home
    CHECK(s.workspace.current == WorkspaceId::Home);
}

TEST_CASE("Notifications: toasts expire, the centre is bounded, unread is counted", "[ui][store][notifications]") {
    StudioStore s;
    const auto t = studio::Clock::time_point{} + std::chrono::hours{1};
    for (int i = 0; i < 5; ++i) {
        s.notify({.severity = studio::Severity::Info, .title = "n" + std::to_string(i)}, t);
    }
    CHECK(s.notifications.unread() == 5);
    const auto showing = s.notifications.toasts(t + std::chrono::seconds{1});
    REQUIRE(showing.size() == studio::NotificationsSlice::kMaxToasts);
    CHECK(showing.back()->title == "n4");
    CHECK(s.notifications.toasts(t + std::chrono::seconds{7}).empty());
    s.dismissToast(showing.back()->id);
    CHECK(s.notifications.toasts(t + std::chrono::seconds{1}).back()->title == "n3");
    s.markAllRead();
    CHECK(s.notifications.unread() == 0);
    for (int i = 0; i < 300; ++i) {
        s.notify({.title = "bulk"}, t);
    }
    CHECK(s.notifications.history.size() == studio::NotificationsSlice::kHistory);
}

TEST_CASE("Jobs and agents are projections", "[ui][store]") {
    StudioStore s;
    us::JobFeed feed;
    auto table = std::make_shared<avgen::api::JobTable>();
    feed.add(std::make_unique<us::JobTableSource>(us::JobOrigin::Operator, "You", table));
    (void)table->create("render.capture", "capture", nlohmann::json::object(), "");
    feed.refresh(/*relistAll=*/true);
    s.applyJobs(feed);
    CHECK(s.jobs.unfinished == 1);
    REQUIRE(s.jobs.headline.has_value());
    s.setAgentTasks({{"t1", "brighter", "declined", "Orchestrator", 0, true},
                     {"t2", "obelisk", "working", "Art", 1, false}});
    REQUIRE(s.agents.active() != nullptr);
    CHECK(s.agents.active()->id == "t2");
    CHECK(s.agents.needsYou() == 1);
}

TEST_CASE("Scratch work may use Advanced only; workspace changes are reported", "[ui][store]") {
    StudioStore s;
    s.applyInfo(info(""));
    CHECK_FALSE(s.setWorkspace(WorkspaceId::Advanced));
    s.setScratch(true);
    CHECK(s.setWorkspace(WorkspaceId::Advanced));
    CHECK_FALSE(s.setWorkspace(WorkspaceId::Inspect)); // every other workspace needs a project
    s.applyInfo(info("", 2)); // a poll with still no project keeps scratch work where it is
    CHECK(s.workspace.current == WorkspaceId::Advanced);
    s.setScratch(false);
    CHECK(s.workspace.current == WorkspaceId::Home);

    std::vector<std::pair<std::string, WorkspaceId>> told;
    s.onWorkspaceChanged = [&told](const std::string& f, WorkspaceId w) { told.emplace_back(f, w); };
    s.applyInfo(info("/p/a.json"));
    REQUIRE(s.setWorkspace(WorkspaceId::Render));
    REQUIRE(told.size() == 1);
    CHECK(told[0].first == "/p/a.json");
    CHECK(told[0].second == WorkspaceId::Render);
}
