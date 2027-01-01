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
    (void)s.recent("Night Harbour", 1'700'000'100);
    s.page.frames(4);
    REQUIRE(s.page.find("##recent", 1) != nullptr);
    CHECK(s.page.shows("Night Harbour"));
    CHECK(s.page.cut() == "");
    s.page.click("##recent", 1); // the newest is first
    REQUIRE(s.until([&] { return s.rig.store.session.projectOpen() && !s.rig.controller->busy(); }));
    CHECK(fs::equivalent(s.rig.store.session.project.file, older)); // the app keeps a file's real path
}

TEST_CASE("Home: every card says when its project was last opened", "[ui][studio][home][adr3453]") {
    Studio s({620.0f, 1500.0f}, WorkspaceId::Home);
    const std::int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    (void)s.recent("Slow Tide", now - 26 * 3600);
    (void)s.recent("Night Harbour", now - 2 * 3600 - 60);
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
    s.project("Night Harbour");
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
    REQUIRE(s.until([&] { return !s.rig.controller->appState().dirty; }));
    CHECK_FALSE(s.page.shows("unsaved changes"));
    s.page.frames(2);
    CHECK(s.page.find("###save")->disabled); // there, with nothing to do, and pressing it is no mistake
    const std::size_t after = s.rig.store.notifications.history.size();
    s.page.click("###save");
    CHECK(s.rig.store.notifications.history.size() == after);
    s.page.click("###describe");
    CHECK(s.rig.store.workspace.current == WorkspaceId::Create);
}

TEST_CASE("Overview: what is typed in a box is kept when the box is left, and a draft by its button", "[ui][studio][overview][real-input][adr3453]") {
    Studio s({1440.0f, 900.0f}, WorkspaceId::Overview);
    s.project("Night Harbour");
    CHECK(st::directionWord("world") == "Empty");
    CHECK(s.page.find("Keep##direction-world")->disabled);
    s.page.clickField("##direction-world");
    s.page.type("a harbour at night");
    CHECK(st::directionWord("world") == "Yours"); // as it is typed
    s.page.clickField("##direction-mood");
    const auto held = [&](const char* key) { return s.rig.engine.creativeDirection().toJson().value(key, json::object()); };
    REQUIRE(s.until([&] { return held("world").value("text", std::string()) == "a harbour at night"; }));

}

TEST_CASE("Overview: a draft is kept by its button, and its text stays", "[ui][studio][overview][real-input][adr3453]") {
    Studio s({1440.0f, 900.0f}, WorkspaceId::Overview);
    s.project("Night Harbour", {{"creativeDirection", {{"look", {{"text", "deep blue"}, {"status", "draft"}}}}}});
    CHECK(st::directionWord("look") == "Draft");
    CHECK(s.page.shows("1 draft"));
    REQUIRE(s.page.find("Keep##direction-look") != nullptr);
    REQUIRE_FALSE(s.page.find("Keep##direction-look")->disabled);
    s.page.click("Keep##direction-look");
    REQUIRE(s.until([&] { return s.rig.engine.creativeDirection().toJson()["look"]["status"] == "yours"; }));
    CHECK(s.rig.engine.creativeDirection().toJson()["look"]["text"] == "deep blue");
    s.page.frames(10);
    CHECK(st::directionWord("look") == "Yours");
    CHECK(s.page.find("Keep##direction-look")->disabled);
}

TEST_CASE("Overview: a cross takes an approved thing away", "[ui][studio][overview][real-input][adr3453]") {
    Studio s({1440.0f, 1200.0f}, WorkspaceId::Overview);
    s.project("Night Harbour", {{"approved", json::array({{{"id", "a1"}, {"thing", "The lamp colour"}, {"words", "Yes, keep that orange."}, {"at", "2026-12-30T10:00:00Z"}},
                                                          {{"id", "a2"}, {"thing", "The opening shot"}, {"words", "Love this."}, {"at", "2026-12-30T10:00:00Z"}}})}});
    CHECK(s.page.shows("The lamp colour"));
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
            r.latest.push_back({.job = job, .name = "night-harbour", .what = "Still, yesterday 21:14"});
        }
        return r;
    };
    s.host.openResult = [&](const std::string& job) { opened.push_back(job); };
    s.project("Night Harbour");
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
