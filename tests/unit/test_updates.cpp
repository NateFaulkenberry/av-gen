// ADR-3417: when an update may be prepared, and when a prepared one has to go. Nothing here asks a server or touches an app.

#include "app/updates/going_back.hpp"
#include "app/updates/updates.hpp"
#include "ui/shell/command_table.hpp"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

using namespace avgen::app::updates;
namespace cmd = avgen::ui::shell::cmd;

namespace {

// Stands in for Sparkle. `armed` is what the helper that waits for AV Gen's end would be.
struct FakeInstaller final : Installer {
    int checks = 0;
    int drops = 0;
    int restarts = 0;
    int disarms = 0;
    bool waiting = false;     // an update installs when AV Gen ends
    bool dropWorks = true;
    void check() override { ++checks; }
    void drop() override {
        ++drops;
        waiting = waiting && !dropWorks;
    }
    void restart() override { ++restarts; }
    [[nodiscard]] bool armed() const override { return waiting; }
    void disarm() override {
        ++disarms;
        waiting = false;
    }
};

struct Rig {
    Memory memory;
    World world{.now = 1'800'000'000.0, .freeBytes = 50'000'000'000};
    std::vector<Notice> said;
    int saves = 0;
    int quits = 0;
    FakeInstaller* fake = nullptr;
    std::unique_ptr<Updates> updates;

    explicit Rig(Place place = Place::Ready, std::string version = "0.3.9") {
        auto installer = std::make_unique<FakeInstaller>();
        fake = installer.get();
        updates = std::make_unique<Updates>(std::move(version), place, std::move(installer), memory, [this] { return world; },
                                            [this](const Notice& n) { said.push_back(n); }, [this] { ++saves; }, [this] { ++quits; });
    }
    void pass(double seconds) {
        for (double left = seconds; left > 0.0; left -= 1.0) {
            world.now += std::min(left, 1.0);
            updates->tick();
        }
    }
    static Found next(std::string v = "0.3.10") { return {std::move(v), "[]", 60'000'000}; }
    // The first check finds an update and prepares it.
    void prepare(const Found& f = next()) {
        updates->tick();
        pass(Updates::kFirstCheckAfter);
        REQUIRE(updates->state() == Updates::State::Checking);
        REQUIRE(fake->events.found(f));
        fake->waiting = true;
        fake->events.ready(f);
        REQUIRE(updates->state() == Updates::State::Ready);
    }
};

} // namespace

TEST_CASE("Updates are looked for soon after the start, and then once a day", "[updates]") {
    Rig r;
    r.updates->tick();
    r.pass(10);
    CHECK(r.fake->checks == 0);
    r.pass(6);
    CHECK(r.fake->checks == 1);
    r.fake->events.none();
    CHECK(r.said.empty()); // nobody asked
    CHECK(r.memory.lastCheck > 0);
    r.pass(3600);
    CHECK(r.fake->checks == 1);
    r.world.now += 24 * 3600.0;
    r.updates->tick();
    CHECK(r.fake->checks == 2);
}

TEST_CASE("A clock that was set back does not stop the checks", "[updates]") {
    Rig r;
    r.memory.lastCheck = static_cast<std::int64_t>(r.world.now) + 400LL * 24 * 3600;
    r.updates->tick();
    r.pass(Updates::kFirstCheckAfter);
    CHECK(r.fake->checks == 1);

    r.fake->events.failed(Trouble::Unreachable, "test");
    r.world.now -= 300.0 * 24 * 3600;
    r.updates->tick();
    r.pass(Updates::kAfterTrouble + 1);
    CHECK(r.fake->checks == 2);
}

TEST_CASE("A prepared update is announced once, and installs at an ordinary quit", "[updates]") {
    Rig r;
    r.prepare();
    REQUIRE(r.said.size() == 1);
    CHECK(r.said[0].title == "AV Gen 0.3.10 is ready");
    CHECK(r.said[0].command == cmd::kWhatsNew);
    CHECK(r.said[0].secondCommand == cmd::kUpdateRestart);
    CHECK(r.updates->quitting());
    CHECK(r.fake->waiting);
    CHECK(r.fake->disarms == 0);

    // The next start finds it again when it was not installed, and does not say it a second time.
    Rig again;
    again.memory = r.memory;
    again.memory.lastCheck = 0;
    again.prepare();
    CHECK(again.said.empty());
}

TEST_CASE("A crash during a show brings back the same version", "[updates][show]") {
    // A crash gives no chance to do anything, so from the show's first moment on nothing may be waiting.
    Rig r;
    r.prepare();
    SECTION("the update goes at once") {
        r.updates->showBegins();
        CHECK_FALSE(r.fake->waiting);
        CHECK(r.updates->state() == Updates::State::Idle);
    }
    SECTION("also when it does not go by itself") {
        r.fake->dropWorks = false;
        r.updates->showBegins();
        CHECK_FALSE(r.fake->waiting);
        CHECK(r.fake->disarms == 1);
    }
    SECTION("and one that appears a moment later is stopped as well") {
        r.updates->showBegins();
        r.world.live = true;
        r.fake->waiting = true; // the helper was still starting
        r.pass(3);
        CHECK_FALSE(r.fake->waiting);
    }
    r.world.live = true;
    const int checks = r.fake->checks;
    r.pass(4 * 3600);
    CHECK(r.fake->checks == checks);
    CHECK_FALSE(r.fake->waiting);
    // After the show it is prepared again, without waiting for the next day.
    r.world.live = false;
    r.pass(Updates::kQuietAfterBusy - 5);
    CHECK(r.fake->checks == checks);
    r.pass(10);
    CHECK(r.fake->checks == checks + 1);
}

TEST_CASE("A show that begins during the download stops it", "[updates][show]") {
    Rig r;
    r.updates->tick();
    r.pass(Updates::kFirstCheckAfter);
    REQUIRE(r.fake->events.found(Rig::next()));
    r.updates->showBegins();
    r.world.live = true;
    CHECK(r.fake->drops == 1);
    // What still arrives from it changes nothing.
    r.fake->waiting = true;
    r.fake->events.ready(Rig::next());
    CHECK(r.updates->state() == Updates::State::Idle);
    CHECK_FALSE(r.fake->waiting);
    CHECK(r.said.empty());
}

TEST_CASE("No update is prepared while another copy of AV Gen is open, or a render runs", "[updates]") {
    Rig r;
    r.world.othersOpen = true;
    r.updates->tick();
    r.pass(600);
    CHECK(r.fake->checks == 0);
    r.world.othersOpen = false;
    r.world.rendering = true;
    r.pass(600);
    CHECK(r.fake->checks == 0);
    r.world.rendering = false;
    r.pass(Updates::kQuietAfterBusy + 1);
    CHECK(r.fake->checks == 1);
    REQUIRE(r.fake->events.found(Rig::next()));
    r.fake->waiting = true;
    r.fake->events.ready(Rig::next());

    SECTION("one that opens later makes the update go") {
        r.world.othersOpen = true;
        r.updates->tick();
        CHECK_FALSE(r.fake->waiting);
    }
    SECTION("one that is open at quit does too") {
        r.world.othersOpen = true;
        CHECK_FALSE(r.updates->quitting());
        CHECK_FALSE(r.fake->waiting);
    }
    SECTION("and at Restart now, with a reason") {
        r.world.othersOpen = true;
        const std::size_t before = r.said.size();
        CHECK_FALSE(r.updates->restart("/p"));
        CHECK(r.fake->restarts == 0);
        CHECK(r.said.size() == before + 1);
        CHECK(r.memory.reopen.empty());
    }
}

TEST_CASE("Quitting during a download leaves nothing behind", "[updates]") {
    Rig r;
    r.updates->tick();
    r.pass(Updates::kFirstCheckAfter);
    REQUIRE(r.fake->events.found(Rig::next()));
    r.fake->waiting = true;
    r.fake->dropWorks = false;
    CHECK_FALSE(r.updates->quitting());
    CHECK_FALSE(r.fake->waiting);
}

TEST_CASE("Never an older or the same version, whatever the feed says", "[updates]") {
    for (const char* v : {"0.3.9", "0.3.8", "0.2.400", "", "newest", "0.3.9+local"}) {
        Rig r;
        r.updates->tick();
        r.pass(Updates::kFirstCheckAfter);
        CHECK_FALSE(r.fake->events.found(Rig::next(v)));
        CHECK(r.updates->state() == Updates::State::Idle);
        CHECK(r.said.empty());
    }
}

TEST_CASE("An update that an earlier run prepared is held to the same rules", "[updates]") {
    for (const char* v : {"0.3.9", "0.3.8", "0.3.12"}) {
        Rig r;
        r.world.heldBack = "0.3.12";
        r.updates->tick();
        r.pass(Updates::kFirstCheckAfter);
        r.fake->waiting = true;
        r.fake->events.ready(Rig::next(v)); // no found() before it
        CHECK(r.updates->state() == Updates::State::Idle);
        CHECK_FALSE(r.fake->waiting);
        r.pass(600);
        CHECK(r.fake->checks == 1);
    }
}

TEST_CASE("Trouble is told only to the person who asked", "[updates]") {
    Rig r;
    r.updates->tick();
    r.pass(Updates::kFirstCheckAfter);
    r.fake->events.failed(Trouble::Unreachable, "offline");
    CHECK(r.said.empty());
    r.pass(600);
    CHECK(r.fake->checks == 1);
    r.pass(Updates::kAfterTrouble);
    CHECK(r.fake->checks == 2);
    r.fake->events.failed(Trouble::NotGenuine, "forged"); // not again before tomorrow
    r.pass(2 * Updates::kAfterTrouble);
    CHECK(r.fake->checks == 2);

    r.updates->checkNow();
    CHECK(r.fake->checks == 3);
    r.fake->events.failed(Trouble::Unreachable, "offline");
    REQUIRE(r.said.size() == 1);
    CHECK(r.said[0].body.find("GitHub could not be reached") != std::string::npos);

    r.updates->checkNow();
    r.fake->events.none();
    REQUIRE(r.said.size() == 2);
    CHECK(r.said[1].title == "AV Gen is up to date");
}

TEST_CASE("Switched off, nothing is looked for; asked, it offers the download", "[updates]") {
    Rig r;
    r.updates->setAutomatic(false);
    r.updates->tick();
    r.pass(1000);
    CHECK(r.fake->checks == 0);
    CHECK_FALSE(r.updates->offers());
    r.updates->checkNow();
    REQUIRE(r.fake->checks == 1);
    CHECK_FALSE(r.fake->events.found(Rig::next()));
    REQUIRE(r.said.size() == 1);
    CHECK(r.said[0].command == cmd::kUpdateFetch);
    CHECK(r.said[0].body == "The download is 60 MB.");
    CHECK(r.updates->offers());
    r.updates->fetch();
    REQUIRE(r.fake->checks == 2);
    CHECK(r.fake->events.found(Rig::next()));

    SECTION("switching it off takes back what was prepared by itself") {
        Rig other;
        other.prepare();
        other.updates->setAutomatic(false);
        CHECK_FALSE(other.fake->waiting);
        other.pass(1000);
        CHECK(other.fake->checks == 1);
    }
}

TEST_CASE("An account that may not replace the app is told once, and never asked for a password", "[updates]") {
    Rig r(Place::NotAllowed);
    r.updates->tick();
    r.pass(Updates::kFirstCheckAfter);
    CHECK_FALSE(r.fake->events.found(Rig::next()));
    REQUIRE(r.said.size() == 1);
    CHECK(r.said[0].command == cmd::kUpdatePage);
    r.world.now += 25 * 3600.0;
    r.updates->tick();
    CHECK_FALSE(r.fake->events.found(Rig::next()));
    CHECK(r.said.size() == 1);
    r.world.now += 25 * 3600.0;
    r.updates->tick();
    CHECK_FALSE(r.fake->events.found(Rig::next("0.3.11")));
    CHECK(r.said.size() == 2);
}

TEST_CASE("Too little room: no download", "[updates]") {
    Rig r;
    r.world.freeBytes = Updates::kRoom - 1;
    r.updates->checkNow();
    CHECK_FALSE(r.fake->events.found(Rig::next()));
    REQUIRE(r.said.size() == 1);
    CHECK(r.said[0].title == "Not enough room for the update");
}

TEST_CASE("Restart to Update quits when the installer is ready, and keeps the project to open", "[updates]") {
    Rig r;
    CHECK_FALSE(r.updates->restart("/p/a.json")); // nothing is ready
    r.prepare();
    REQUIRE(r.updates->restart("/p/a.json"));
    CHECK(r.memory.reopen == "/p/a.json");
    CHECK(r.quits == 0); // only once the installer listens
    r.fake->events.quitNow();
    CHECK(r.quits == 1);
    CHECK(r.updates->quitting());
    CHECK(r.fake->waiting);
}

TEST_CASE("Restart to Update waits for a render and for the assistant", "[updates]") {
    Rig r;
    r.prepare();
    SECTION("a render") { r.world.rendering = true; }
    SECTION("the assistant") { r.world.assistant = true; }
    CHECK_FALSE(r.updates->restart("/p/a.json"));
    CHECK(r.fake->restarts == 0);
    CHECK(r.memory.reopen.empty());
    CHECK(r.said.back().title == "Not yet");
    CHECK(r.updates->state() == Updates::State::Ready); // it still installs at an ordinary quit
    r.world.rendering = r.world.assistant = false;
    CHECK(r.updates->restart("/p/a.json"));
}

TEST_CASE("A restart that does not come is given up", "[updates]") {
    Rig r;
    r.prepare();
    REQUIRE(r.updates->restart("/p/a.json"));
    SECTION("in silence") { r.pass(Updates::kRestartPatience + 2); }
    SECTION("with an error") { r.fake->events.failed(Trouble::Other, "test"); }
    CHECK(r.updates->state() == Updates::State::Idle);
    CHECK(r.memory.reopen.empty());
    CHECK(r.said.size() == 2);
    r.fake->events.quitNow(); // too late
    CHECK(r.quits == 0);
}

TEST_CASE("A copy that cannot update itself says why and does nothing", "[updates]") {
    Memory memory;
    std::vector<Notice> said;
    const auto world = [] { return World{.now = 1'800'000'000.0}; };
    for (const Place p : {Place::BuiltHere, Place::NotSetUp, Place::Ready}) {
        Updates u("0.3.9+local", p, nullptr, memory, world, [&](const Notice& n) { said.push_back(n); }, [] {}, [] {});
        u.tick();
        u.showBegins();
        CHECK_FALSE(u.quitting());
        CHECK_FALSE(u.restart("/p"));
        CHECK(said.empty());
        u.checkNow();
        REQUIRE(said.size() == 1);
        CHECK_FALSE(said[0].body.empty());
        said.clear();
    }
    Rig moved(Place::Move);
    moved.updates->tick();
    moved.pass(1000);
    CHECK(moved.fake->checks == 0);
    CHECK(moved.said.size() == 1);
}

TEST_CASE("Where a copy runs decides whether it can update itself", "[updates]") {
    namespace fs = std::filesystem;
    CHECK(findPlace("0.3.9+local", "/Applications/AV Gen.app", true, "key") == Place::BuiltHere);
    CHECK(findPlace("0.3.9", "", true, "key") == Place::BuiltHere);
    CHECK(findPlace("0.3.9", "/Applications/AV Gen.app", false, "key") == Place::BuiltHere);
    CHECK(findPlace("0.3.9", "/Applications/AV Gen.app", true, "") == Place::NotSetUp);

    const fs::path dir = fs::temp_directory_path() / ("avgen-updates-" + std::to_string(::getpid()));
    const fs::path app = dir / "AV Gen.app";
    fs::create_directories(app / "Contents/MacOS");
    CHECK(findPlace("0.3.9", app.string(), true, "key") == Place::Ready);
    if (::geteuid() != 0) {
        fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
        CHECK(findPlace("0.3.9", app.string(), true, "key") == Place::NotAllowed); // the app's folder is not ours to change
        fs::permissions(dir, fs::perms::owner_all);
    }
    CHECK(findPlace("0.3.9", (dir / "missing.app").string(), true, "key") == Place::NotAllowed);

    const fs::path program = app / "Contents/MacOS/avgen";
    fs::copy_file("/usr/bin/true", program);
    CHECK(appFolderOf(program.string()) == fs::canonical(app).string());
    CHECK(appFolderOf("/usr/bin/true").empty());
    CHECK_FALSE(otherCopiesRun(app.string())); // nothing runs from there
    fs::remove_all(dir);
}

// ---- going back (ADR-3418) ---------------------------------------------------------------------------------------------

namespace {

namespace fs = std::filesystem;

struct Folder {
    fs::path root = fs::canonical(fs::temp_directory_path()) / ("avgen-going-back-" + std::to_string(::getpid()));
    Folder() { fs::remove_all(root); }
    ~Folder() { fs::remove_all(root); }
    [[nodiscard]] fs::path kept() const { return root / "home"; }
    [[nodiscard]] fs::path app() const { return root / "Applications/AV Gen.app"; }
    static void write(const fs::path& file, const std::string& text) {
        fs::create_directories(file.parent_path());
        std::ofstream(file) << text;
    }
    // An app with an ad-hoc signature, so that a change in it can be seen.
    void makeApp(const std::string& version) const {
        fs::remove_all(app());
        write(app() / "Contents/Info.plist",
              "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>test.avgen</string>"
              "<key>CFBundleExecutable</key><string>avgen</string></dict></plist>");
        fs::create_directories(app() / "Contents/MacOS");
        fs::copy_file("/usr/bin/true", app() / "Contents/MacOS/avgen");
        write(app() / "Contents/Resources/VERSION.json", "{\"engine\": \"" + version + "\"}");
        const std::string sign = "/usr/bin/codesign --force --sign - '" + app().string() + "' 2>/dev/null";
        REQUIRE(std::system(sign.c_str()) == 0); // NOLINT
    }
};

} // namespace

TEST_CASE("The version before is kept, and comes back whole", "[updates][going-back]") {
    Folder f;
    f.makeApp("0.3.9");
    REQUIRE(keepApp(f.app().string(), f.kept()).has_value());
    CHECK(versionOfApp(f.kept() / "previous/AV Gen.app") == "0.3.9");
    f.makeApp("0.3.10");

    SECTION("going back") {
        REQUIRE(goBack(f.app().string(), f.kept(), "0.3.10").has_value());
        CHECK(versionOfApp(f.app()) == "0.3.9");
        CHECK(heldBack(f.kept()) == "0.3.10");
    }
    SECTION("a damaged one is refused, and nothing changes") {
        Folder::write(f.kept() / "previous/AV Gen.app/Contents/Resources/VERSION.json", "{\"engine\": \"0.3.8\"}");
        CHECK_FALSE(goBack(f.app().string(), f.kept(), "0.3.10").has_value());
        CHECK(versionOfApp(f.app()) == "0.3.10");
        CHECK(heldBack(f.kept()).empty());
    }
    SECTION("none is kept") {
        fs::remove_all(f.kept());
        CHECK_FALSE(goBack(f.app().string(), f.kept(), "0.3.10").has_value());
        CHECK(versionOfApp(f.app()) == "0.3.10");
    }
    SECTION("the next one takes its place") {
        REQUIRE(keepApp(f.app().string(), f.kept()).has_value());
        CHECK(versionOfApp(f.kept() / "previous/AV Gen.app") == "0.3.10");
    }
}

TEST_CASE("Starts that do not come through are counted for one version", "[updates][going-back]") {
    Folder f;
    CHECK(noteStart(f.kept(), "0.3.10") == 0);
    CHECK(noteStart(f.kept(), "0.3.10") == 1);
    CHECK(noteStart(f.kept(), "0.3.10") == kFailedStarts);
    CHECK(noteStart(f.kept(), "0.3.1") == 0); // another version, although its number begins the same
    CHECK(noteStart(f.kept(), "0.3.10") == 0);
    startedWell(f.kept());
    CHECK(noteStart(f.kept(), "0.3.10") == 0);
}

TEST_CASE("The version that was gone back from is not installed again; the next one is", "[updates][going-back]") {
    Rig r;
    r.world.heldBack = "0.3.10";
    r.updates->tick();
    r.pass(Updates::kFirstCheckAfter);
    CHECK_FALSE(r.fake->events.found(Rig::next("0.3.10")));
    CHECK(r.said.empty());
    r.updates->checkNow();
    CHECK_FALSE(r.fake->events.found(Rig::next("0.3.10")));
    REQUIRE(r.said.size() == 1);
    CHECK(r.said[0].title == "0.3.10 is the newest");
    r.updates->checkNow();
    CHECK(r.fake->events.found(Rig::next("0.3.11")));
}

TEST_CASE("The app that runs is kept once per prepared update, and the project to open is for that version only", "[updates][going-back]") {
    Rig r;
    int kept = 0;
    r.updates->beforeReplacing = [&] { ++kept; };
    r.prepare();
    CHECK(kept == 1);
    r.updates->checkNow(); // says it again
    CHECK(kept == 1);
    REQUIRE(r.updates->restart("/p/a.json"));
    CHECK(r.memory.reopenFor == "0.3.10");
}

TEST_CASE("A project says when a newer version saved it", "[updates][going-back]") {
    const auto by = [](const char* v) { return nlohmann::json{{"app", {{"name", "avgen"}, {"version", v}}}}; };
    CHECK(savedByNewer(by("0.3.10"), "0.3.9") == "0.3.10");
    CHECK(savedByNewer(by("0.3.10+local"), "0.3.9") == "0.3.10+local");
    CHECK(savedByNewer(by("0.3.9"), "0.3.9").empty());
    CHECK(savedByNewer(by("0.3.8"), "0.3.9").empty());
    CHECK(savedByNewer(by("0.1.0-dev"), "0.3.9").empty());
    CHECK(savedByNewer(by("0.3.10"), "0.3.0+nogit").empty()); // a build that cannot count its own number
    CHECK(savedByNewer(nlohmann::json::object(), "0.3.9").empty());
    CHECK(savedByNewer(nlohmann::json{{"app", "avgen"}}, "0.3.9").empty());
    CHECK(savedByNewer(nlohmann::json::array(), "0.3.9").empty());
}
