// Home and Overview pressed and typed into as a person does (ADR-3453): a real controller over a real session.

#include "rendering/studio_pages.hpp"
#include "ui/kit/icons.hpp"

#include <fstream>

using namespace avgen;
using testui::Studio;
namespace fs = std::filesystem;
namespace st = avgen::ui::studio;
using nlohmann::json;
using ui::shell::WorkspaceId;

TEST_CASE("Home: a press on a project's card opens that project", "[ui][studio][home][real-input][adr3453]") {
    Studio s({1440.0f, 900.0f}, WorkspaceId::Home);
    const fs::path older = s.recentProject("Slow Tide", 1'700'000'000);
    (void)s.recent("Night Harbor", 1'700'000'100);
    s.page.frames(4);
    REQUIRE(s.page.find("##recent", 1) != nullptr);
    CHECK(s.page.shows("Night Harbor"));
    CHECK(s.page.cut() == "");
    s.page.click("##recent", 1); // the newest is first
    REQUIRE(s.until([&] { return s.rig.store.session.projectOpen() && !s.rig.controller->busy(); }));
    CHECK(fs::equivalent(s.rig.store.session.project.file, older)); // the app keeps a file's real path
}

TEST_CASE("Home: every card says when its project was last opened", "[ui][studio][home][adr3453]") {
    Studio s({620.0f, 1500.0f}, WorkspaceId::Home);
    const std::int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    (void)s.recent("Slow Tide", now - 26 * 3600);
    (void)s.recent("Night Harbor", now - 2 * 3600 - 60);
    s.page.frames(4);
    CHECK(s.page.shows("2 hours ago"));
    CHECK(s.page.shows("yesterday"));
    CHECK(s.page.cut() == "");
}

TEST_CASE("Home: a project that is not there is found again, or taken off the page", "[ui][studio][home][real-input][adr3453]") {
    Studio s({1440.0f, 900.0f}, WorkspaceId::Home);
    (void)s.recent("Old Sketch", 1'700'000'000, false);
    (void)s.recentPackage("Lost", 1'700'000'100, false);
    const fs::path here = s.rig.projects / "Moved" / "Old Sketch.json";
    fs::create_directories(here.parent_path());
    std::ofstream(here) << "{}";
    std::vector<std::pair<fs::path, fs::path>> moved;
    s.host.pickProjectFile = [&](std::function<void(std::string)> done) { done(here.string()); };
    s.page.frames(4);
    CHECK(s.page.shows("Not found in ~/Shows"));
    CHECK(s.page.find("##recent") == nullptr); // nothing here opens
    s.page.click("Remove", 0);
    REQUIRE(s.rig.recent.entries().size() == 1);
    CHECK(s.rig.recent.entries()[0].path.filename() == "Old Sketch.json");
    s.page.click("Find it...");
    REQUIRE(s.rig.recent.entries().size() == 1);
    CHECK(s.rig.recent.entries()[0].path == app::RecentFiles::normalise(here));
    s.page.frames(2);
    CHECK(s.page.find("##recent") != nullptr);
    CHECK_FALSE(s.page.shows("Not found in"));
}

TEST_CASE("Home: each of its buttons does what it says, at a first start too", "[ui][studio][home][real-input][adr3453]") {
    for (const bool first : {true, false}) {
        for (const float width : {1440.0f, 620.0f}) {
            CAPTURE(first, width);
            Studio s({width, 900.0f}, WorkspaceId::Home);
            if (!first) {
                (void)s.recent("Slow Tide", 1'700'000'000);
            }
            int help = 0;
            int without = 0;
            int opened = 0;
            s.host.openHelp = [&] { ++help; };
            s.host.continueWithoutProject = [&] { ++without; };
            s.host.pickProjectFile = [&](const std::function<void(std::string)>&) { ++opened; };
            s.page.frames(4);
            CHECK(s.page.cut() == "");
            s.page.click("Learn the basics");
            CHECK(help == 1);
            s.page.click("Work without a project");
            CHECK(without == 1);
            s.page.click("Open...");
            CHECK(opened == 1);
            s.page.click("Describe a world...");
            CHECK(s.page.find("##name") != nullptr); // the New Project sheet
            CHECK(s.ui.start == static_cast<int>(st::StartingPoint::Describe));
        }
    }
    Studio s({1440.0f, 900.0f}, WorkspaceId::Home);
    s.rig.controller->setManualOnly(true);
    s.page.frames(4);
    CHECK(s.page.find("Describe a world...") == nullptr); // no assistants
    s.page.click("New project...");
    CHECK(s.page.find("##name") != nullptr); // the New Project sheet
    CHECK(s.ui.start == static_cast<int>(st::StartingPoint::Empty));
}

TEST_CASE("Home asks for a picture only for the cards in sight", "[ui][studio][home][real-input][adr3453]") {
    Studio s({1440.0f, 900.0f}, WorkspaceId::Home);
    s.rig.recent = app::RecentFiles{s.rig.root / "prefs" / "recent.json", app::RecentFiles::kOnHome};
    for (int i = 0; i < 50; ++i) {
        (void)s.recent(("Sketch " + std::to_string(i)).c_str(), 1'700'000'000 + i);
    }
    std::vector<fs::path> asked;
    s.host.projectPicture = [&](const fs::path& p) {
        asked.push_back(p);
        return ui::kit::Picture{.mark = ui::kit::icon::kBox};
    };
    s.page.frames(4);
    asked.clear();
    s.page.frame();
    CHECK(asked.size() >= 4);
    CHECK(asked.size() <= 16);
    CHECK(s.page.shows("50"));
}

TEST_CASE("Overview: Save says why it cannot, and saves when it can", "[ui][studio][overview][real-input][adr3453]") {
    Studio s({1440.0f, 900.0f}, WorkspaceId::Overview);
    s.project("Night Harbor");
    REQUIRE_FALSE(s.rig.controller->appState().dirty);
    const std::size_t before = s.rig.store.notifications.history.size();
    s.rig.store.show.performanceMode = true; // a show runs
    s.page.frames(2);
    REQUIRE(s.page.find("###save") != nullptr);
    CHECK(s.page.find("###save")->disabled);
    s.page.click("###save");
    CHECK(s.rig.store.notifications.history.size() == before + 1);
    s.rig.store.show.performanceMode = false;
    s.rig.engine.bumpProjectRevision();
    REQUIRE(s.until([&] { return s.rig.controller->appState().dirty; }));
    CHECK(s.page.shows("unsaved changes"));
    s.page.click("###save");
    // The word that it is saved comes after the save: what is counted below starts from there.
    REQUIRE(s.until([&] { return !s.rig.controller->appState().dirty && s.rig.store.notifications.history.size() == before + 2; }));
    CHECK_FALSE(s.page.shows("unsaved changes"));
    s.page.frames(2);
    CHECK(s.page.find("###save")->disabled); // there, with nothing to do, and pressing it is no mistake
    const std::size_t after = s.rig.store.notifications.history.size();
    s.page.click("###save");
    CHECK(s.rig.store.notifications.history.size() == after);
    s.page.click("###describe");
    CHECK(s.rig.store.workspace.current == WorkspaceId::Create);
}

TEST_CASE("Overview: the creative direction is not on it, also when the project has one", "[ui][studio][overview][adr3203]") {
    for (const ImVec2 size : {ImVec2{1440.0f, 1600.0f}, ImVec2{900.0f, 2400.0f}, ImVec2{620.0f, 3200.0f}}) {
        Studio s(size, WorkspaceId::Overview);
        s.project("Night Harbor", {{"creativeDirection", {{"world", {{"text", "a harbor at night"}, {"status", "yours"}}},
                                                          {"look", {{"text", "deep blue"}, {"status", "draft"}}}}}});
        s.page.frames(4);
        INFO(size.x << " wide");
        for (const char* there : {"Latest results", "What's in it", "Needs attention", "Outside", "Approved"}) {
            CHECK(s.page.shows(there));
        }
        for (const char* gone : {"Creative direction", "Mood and story", "a harbor at night", "deep blue", "Keep"}) {
            INFO(gone);
            CHECK_FALSE(s.page.shows(gone));
        }
        CHECK(s.page.find("##direction") == nullptr);
        CHECK(s.rig.engine.creativeDirection().toJson()["look"]["text"] == "deep blue"); // and it is still the project's
    }
}

TEST_CASE("Overview: a cross takes an approved thing away", "[ui][studio][overview][real-input][adr3453]") {
    Studio s({1440.0f, 1200.0f}, WorkspaceId::Overview);
    s.project("Night Harbor", {{"approved", json::array({{{"id", "a1"}, {"thing", "The lamp color"}, {"words", "Yes, keep that orange."}, {"at", "2026-12-30T10:00:00Z"}},
                                                          {{"id", "a2"}, {"thing", "The opening shot"}, {"words", "Love this."}, {"at", "2026-12-30T10:00:00Z"}}})}});
    CHECK(s.page.shows("The lamp color"));
    CHECK(s.page.shows("Love this."));
    s.page.click("Remove##approved-a1");
    REQUIRE(s.until([&] { return s.page.find("Remove##approved-a1") == nullptr; }));
    CHECK(s.page.find("Remove##approved-a2") != nullptr);
}

TEST_CASE("Overview: a result opens from its picture, and what is wrong comes first when the page is narrow", "[ui][studio][overview][real-input][adr3453]") {
    Studio s({620.0f, 1400.0f}, WorkspaceId::Overview);
    std::vector<std::string> opened;
    s.host.results = [] {
        st::OverviewResults r;
        r.known = true;
        r.count = 12;
        for (const char* job : {"j1", "j2", "j3", "j4", "j5"}) {
            r.latest.push_back({.job = job, .name = "night-harbor", .what = "Still, yesterday 21:14"});
        }
        return r;
    };
    s.host.openResult = [&](const std::string& job) { opened.push_back(job); };
    // The folder is said to be missing only where a file should be in it.
    s.project("Night Harbor", {{"assets", {{"environment", "assets/skies/dusk.hdr"}}}});
    fs::remove_all(s.rig.controller->appState().folder / "assets");
    REQUIRE(s.rig.controller->refreshAssets());
    REQUIRE(s.until([&] { return s.page.find("Make it") != nullptr; }));
    CHECK(s.page.cut() == "");
    REQUIRE(s.page.find("##result-j1") != nullptr);
    CHECK(s.page.find("Make it")->rect.y0 < s.page.find("##result-j1")->rect.y0);
    s.page.click("##result-j1");
    s.page.click("##result-j4");
    CHECK(opened == std::vector<std::string>{"j1", "j4"});
    s.page.click("Make it");
    REQUIRE(s.until([&] { return fs::is_directory(s.rig.controller->appState().folder / "assets"); }));
}
