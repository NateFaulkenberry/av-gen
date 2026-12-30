// ADR-3411: a project package. Which file in it is the project, what the project is called, and that every door into a
// project takes one.

#include "app/engine.hpp"
#include "app/project_package.hpp"
#include "app/set_list.hpp"
#include "support/temp_dir.hpp"
#include "ui/shell/status_logic.hpp"
#include "ui/studio/app_state.hpp"
#include "ui/studio/home_model.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace avgen;
using Catch::Matchers::ContainsSubstring;
using nlohmann::json;
namespace fs = std::filesystem;
namespace package = avgen::app::package;

namespace {

fs::path scratch(const char* name) {
    const fs::path root = fs::weakly_canonical(testsupport::processTempDir()) / name;
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
}

void write(const fs::path& file, const json& doc) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << doc.dump();
}

const json kProject{{"format", "avgen-project"}, {"version", 1}};

} // namespace

TEST_CASE("A package is known by its name, and its name is the project's", "[package][adr3411]") {
    CHECK(package::isPackage("/a/Tide.avgen"));
    CHECK(package::isPackage("/a/Tide.avgen/"));
    CHECK(package::isPackage("/a/Tide.AVGEN"));
    CHECK_FALSE(package::isPackage("/a/Tide"));
    CHECK_FALSE(package::isPackage("/a/Tide.json"));
    CHECK_FALSE(package::isPackage("/a/Tide/.avgen")); // the project's own hidden folder
    CHECK_FALSE(package::isPackage(""));

    CHECK(package::shownName("/a/Reef.avgen/Tide.json") == "Reef");
    CHECK(package::shownName("/a/Reef.avgen") == "Reef");
    CHECK(package::shownName("/a/Reef.avgen/") == "Reef");
    CHECK(package::shownName("/a/Show v1.2.avgen/Show v1.json") == "Show v1.2"); // a name may hold dots
    CHECK(package::shownName("/a/Tide/Tide.json") == "Tide");
    CHECK(package::shownName("/a/Reef.avgen/takes/one/scene-1.json") == "scene-1"); // not the package's project
    CHECK(package::shownName("").empty());

    CHECK(package::shownItem("/a/Reef.avgen/Tide.json") == "/a/Reef.avgen");
    CHECK(package::shownFolder("/a/Reef.avgen/Tide.json") == "/a");
    CHECK(package::shownItem("/a/Tide/Tide.json") == "/a/Tide/Tide.json");
    CHECK(package::shownFolder("/a/Tide/Tide.json") == "/a/Tide");
}

TEST_CASE("The project of a package is found whatever the package is called", "[package][adr3411]") {
    const fs::path root = scratch("package-find");
    const fs::path p = root / "Reef.avgen";
    write(p / "Tide.json", kProject);

    SECTION("the only project in it, among everything else a project folder holds") {
        write(p / "Tide.scene.json", {{"name", "x"}});
        write(p / "Tide.recovery.json", kProject);
        write(p / "._Tide.json", kProject); // what a drive without extended attributes is given
        write(p / "notes.json", {{"format", "something-else"}});
        std::ofstream(p / "broken.json") << "{";
        std::ofstream(p / "list.json") << "[1]";
        const auto found = package::projectFileIn(p);
        REQUIRE(found.has_value());
        CHECK(*found == p / "Tide.json");
        CHECK(package::projectFileOf(p / "") == p / "Tide.json");
    }
    SECTION("the one with the package's name, when there are two") {
        write(p / "Reef.json", kProject);
        CHECK(package::projectFileIn(p) == p / "Reef.json");
    }
    SECTION("the one the record names, before either") {
        write(p / "Reef.json", kProject);
        write(package::recordFile(p), {{"format", "avgen-package"}, {"version", 1}, {"project", "Tide.json"}});
        CHECK(package::projectFileIn(p) == p / "Tide.json");
    }
    SECTION("a record that is broken, points outside or names a file that is gone is passed over") {
        for (const json& record : {json("x"), json{{"project", 3}}, json{{"project", "Gone.json"}}, json{{"project", "../Other.json"}},
                                   json{{"project", ".."}}, json{{"project", (root / "Other.json").string()}}}) {
            write(root / "Other.json", kProject);
            write(package::recordFile(p), record);
            INFO(record.dump());
            CHECK(package::projectFileIn(p) == p / "Tide.json");
        }
    }
    SECTION("two and nothing to choose by: refused, both named") {
        write(p / "Wave.json", kProject);
        const auto found = package::projectFileIn(p);
        REQUIRE_FALSE(found.has_value());
        CHECK_THAT(found.error().message, ContainsSubstring("Tide.json") && ContainsSubstring("Wave.json"));
    }
    SECTION("none") {
        fs::remove(p / "Tide.json");
        const auto found = package::projectFileIn(p);
        REQUIRE_FALSE(found.has_value());
        CHECK_THAT(found.error().message, ContainsSubstring("no project"));
    }
    SECTION("a plain project folder answers too, and a file is itself") {
        write(root / "Plain" / "Plain.json", kProject);
        write(root / "Plain" / "Older.json", kProject);
        CHECK(package::projectFileOf(root / "Plain") == root / "Plain" / "Plain.json");
        CHECK(package::projectFileOf(p / "Tide.json") == p / "Tide.json");
        CHECK(package::projectFileOf(root / "nothing.json") == root / "nothing.json");
    }
}

TEST_CASE("Every way the engine writes a project into a package leaves the record", "[package][adr3411]") {
    const fs::path root = scratch("package-record");
    const fs::path file = root / "Tide.avgen" / "Tide.json";
    app::Engine engine{app::EngineMode::Offline};
    const auto recorded = [](const fs::path& p) {
        std::ifstream in(package::recordFile(p));
        return in ? json::parse(in, nullptr, false).value("project", std::string{}) : std::string("(none)");
    };
    fs::create_directories(file.parent_path());
    SECTION("Save") {
        REQUIRE(engine.saveProject(file).has_value());
        CHECK(recorded(file.parent_path()) == "Tide.json");
        // Renamed in Finder, a second project put beside it: still the same project.
        const fs::path renamed = root / "Reef.avgen";
        fs::rename(file.parent_path(), renamed);
        write(renamed / "Reef.json", kProject);
        CHECK(package::projectFileIn(renamed) == renamed / "Tide.json");
        REQUIRE(engine.loadProject(renamed / "Tide.json").has_value());
        REQUIRE(engine.saveProject(renamed / "Tide.json").has_value());
        CHECK(recorded(renamed) == "Tide.json");
        CHECK_FALSE(fs::exists(file.parent_path()));
    }
    SECTION("Save As") {
        REQUIRE(engine.saveProjectAs(file, {}).has_value());
        CHECK(recorded(file.parent_path()) == "Tide.json");
    }
    SECTION("the save Studio writes in the background") {
        REQUIRE(engine.saveProject(file).has_value());
        fs::remove_all(file.parent_path() / ".avgen");
        const auto ticket = engine.beginSave(file);
        REQUIRE(ticket.has_value());
        engine.finishSave();
        CHECK(recorded(file.parent_path()) == "Tide.json");
    }
    SECTION("a plain folder gets none") {
        const fs::path plain = root / "Tide" / "Tide.json";
        fs::create_directories(plain.parent_path());
        REQUIRE(engine.saveProject(plain).has_value());
        CHECK_FALSE(fs::exists(package::recordFile(plain.parent_path())));
    }
}

TEST_CASE("Home, the title, the status line and the set list call a package by its own name", "[package][adr3411][studio]") {
    const fs::path file = "/home/someone/Music/Reef.avgen/Tide.json";
    CHECK(app::setListName(file) == "Reef");

    ui::studio::HomeOptions o;
    o.now = 1764250000;
    o.home = "/home/someone";
    o.presence = [](const app::RecentEntry&) { return app::RecentPresence::Present; };
    const ui::studio::HomeModel home = ui::studio::buildHome({{file, o.now}, {"/home/someone/Old/Reef.avgen/Tide.json", o.now},
                                                              {"/home/someone/Music/Plain/Plain.json", o.now}}, o);
    REQUIRE(home.recent.size() == 3);
    CHECK(home.recent[0].name == "Reef (Music)");
    CHECK(home.recent[1].name == "Reef (Old)");
    CHECK(home.recent[0].location == "~/Music");
    CHECK(home.recent[2].name == "Plain");
    CHECK(home.recent[2].location == "~/Music/Plain");

    ui::studio::SessionSlice s;
    s.project.state = "open";
    s.project.file = file.string();
    CHECK(ui::shell::projectTitle(s, false) == "Reef");

    const json info{{"project", {{"state", "open"}, {"file", file.string()}, {"folder", file.parent_path().string()}}}};
    CHECK(ui::studio::deriveAppState(info, {}).name == "Reef");
}

TEST_CASE("Show in Finder selects a package and never opens it", "[package]") {
    const fs::path root = fs::canonical(fs::temp_directory_path()) / ("avgen_reveal_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "Tide.avgen" / "renders");
    fs::create_directories(root / "plain");
    std::ofstream(root / "Tide.avgen" / "Tide.json") << "{}";
    const auto of = [](const fs::path& p) {
        const app::package::Reveal r = app::package::revealOf(p);
        return std::pair(r.item, r.select);
    };
    CHECK(of(root / "Tide.avgen") == std::pair(root / "Tide.avgen", true));
    CHECK(of(root / "Tide.avgen" / "Tide.json") == std::pair(root / "Tide.avgen" / "Tide.json", true));
    CHECK(of(root / "Tide.avgen" / "gone.json") == std::pair(root / "Tide.avgen", true));
    CHECK(of(root / "Tide.avgen" / "renders" / "gone.mp4") == std::pair(root / "Tide.avgen" / "renders", false));
    CHECK(of(root / "plain" / "gone" / "a.json") == std::pair(root / "plain", false));
    fs::remove_all(root);
}

#ifdef __APPLE__
TEST_CASE("A name Finder hands over with its accents apart is shown with them joined", "[package][adr3411]") {
    const std::string apart = "E\xCC\x81te\xCC\x81 a\xCC\x80 la Mer";
    const std::string joined = "\xC3\x89t\xC3\xA9 \xC3\xA0 la Mer";
    CHECK(package::composed(apart) == joined);
    CHECK(package::composed(joined) == joined);
    CHECK(package::composed("Tide") == "Tide");
    CHECK(package::composed("bad \xFF") == "bad \xFF");
    CHECK(package::shownName(fs::path("/p") / (apart + ".avgen") / "Tide.json") == joined);
}
#endif
