// ADR-3351: the autosave over a real engine: what it writes, what Don't Save puts back, a file changed by something else,
// and the recovery copy of a request. Temporary folders only.

#include "api/session.hpp"
#include "app/autosaver.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "comp/picture_layer.hpp"
#include "scene/composition.hpp"
#include "support/log_capture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <fstream>
#include <thread>
#include <future>
#include <functional>
#include <iterator>
#include <sstream>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string read(const fs::path& file) {
    std::ifstream in(file);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    std::unique_ptr<app::Autosaver> saver;
    app::Autosaver::Conditions now;

    explicit Rig(const std::string& name, const std::string& folder = "show")
        : root(fs::temp_directory_path() / ("avgen_autosaver_" + name + "_" + std::to_string(::getpid()))) {
        fs::remove_all(root);
        fs::create_directories(root);
        root = fs::canonical(root);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "autosave", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump(); // this thread is the one the tools run on
        ok("project.create", {{"path", folder + "/show.json"}, {"scene", "empty"}});
        ok("project.save", json::object());
        saver = std::make_unique<app::Autosaver>(engine, root / "prefs");
        now.enabled = true;
        tick(0.0);
    }
    ~Rig() {
        saver.reset();
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void ok(const std::string& tool, const json& args) {
        const api::CallResult r = s->call(tool, args);
        INFO(tool << " " << r.toWire().dump());
        REQUIRE(r.success);
    }
    void tick(double at) {
        now.now = at;
        saver->service(now);
        saver->flush();
    }
    fs::path project() const { return engine.projectPath(); }
    fs::path scene() const { return project().parent_path() / "show.scene.json"; }
    fs::path recovery() const { return project().parent_path() / "show.recovery.json"; }
    void edit(const std::string& light, const std::string& transaction = {}) {
        api::CallOptions options;
        if (!transaction.empty()) {
            options.transaction = transaction;
        }
        const api::CallResult r = s->call(
            "document.patch",
            {{"document", "scene"},
            {"patch", json::array({{{"op", "add"},
                                    {"path", "/lights"},
                                    {"value", json::array({{{"name", light}, {"type", "point"}, {"intensity", 4.0}}})}}})}},
            options);
        INFO(r.toWire().dump());
        REQUIRE(r.success);
    }
};

} // namespace

TEST_CASE("an autosave writes the files, leaves the project unsaved, and Don't Save puts the last save back",
          "[autosave][engine]") {
    Rig rig("discard");
    const std::string savedProject = read(rig.project());
    const std::string savedScene = read(rig.scene());
    rig.edit("autosaved");
    rig.tick(10.0);
    CHECK(read(rig.project()) == savedProject); // not yet
    rig.tick(400.0);
    CHECK((read(rig.project()) + read(rig.scene())).find("autosaved") != std::string::npos);
    CHECK(rig.engine.revisions().dirty());
    {
        app::Engine reopened(app::EngineMode::Offline);
        REQUIRE(reopened.loadProject(rig.project()).has_value());
        CHECK(reopened.composition()->toJson().dump().find("autosaved") != std::string::npos);
        CHECK(reopened.composition()->toJson().at("lights").size() == 1);
    }
    REQUIRE(rig.saver->discard().has_value());
    CHECK(read(rig.project()) == savedProject);
    CHECK(read(rig.scene()) == savedScene);
}

TEST_CASE("a save after an autosave and an undo still writes the scene as it is", "[autosave][engine]") {
    Rig rig("undone");
    rig.edit("passing");
    rig.tick(400.0);
    rig.ok("document.patch", {{"document", "scene"}, {"patch", json::array({{{"op", "remove"}, {"path", "/lights/0"}}})}});
    rig.ok("project.save", json::object());
    CHECK((read(rig.project()) + read(rig.scene())).find("passing") == std::string::npos);
}

TEST_CASE("a project file changed by something else is not written over", "[autosave][engine]") {
    Rig rig("changed");
    const std::string theirs = read(rig.project()) + "\n";
    std::ofstream(rig.project()) << theirs;
    rig.edit("mine");
    rig.tick(400.0);
    CHECK(read(rig.project()) == theirs);
    CHECK(read(rig.recovery()).find("mine") != std::string::npos);
    CHECK(rig.saver->takeNotice().has_value());
}

TEST_CASE("during a request only the recovery copy is written, and it does not outlast the request",
          "[autosave][engine]") {
    Rig rig("request");
    const std::string saved = read(rig.project());
    const std::string savedScene = read(rig.scene());
    rig.now.request = true;
    rig.edit("agent");
    rig.tick(400.0);
    CHECK(read(rig.project()) == saved);
    CHECK(read(rig.scene()) == savedScene);
    CHECK(read(rig.recovery()).find("agent") != std::string::npos);
    CHECK(app::autosave::offerRecovery(rig.recovery(), rig.project()));
    rig.now.request = false;
    rig.tick(401.0);
    CHECK_FALSE(fs::exists(rig.recovery()));
}

TEST_CASE("a normal save removes the recovery copy, and a recovered copy opens as the project", "[autosave][engine]") {
    Rig rig("recover");
    rig.now.request = true;
    rig.edit("rescued");
    rig.tick(400.0);
    REQUIRE(fs::exists(rig.recovery()));
    {
        app::Engine reopened(app::EngineMode::Offline);
        REQUIRE(reopened.loadProject(rig.recovery()).has_value());
        reopened.adoptRecovered(rig.project());
        CHECK(reopened.revisions().dirty());
        CHECK(reopened.composition()->toJson().dump().find("rescued") != std::string::npos);
        CHECK(reopened.projectPath() == rig.project());
    }
    rig.ok("project.save", json::object());
    rig.now.request = false;
    rig.tick(402.0);
    CHECK_FALSE(fs::exists(rig.recovery()));
}

TEST_CASE("autosave does nothing unless it is switched on", "[autosave][engine]") {
    Rig rig("off");
    const std::string saved = read(rig.project()) + read(rig.scene());
    rig.now.enabled = false;
    rig.edit("unsaved");
    rig.tick(4000.0);
    CHECK(read(rig.project()) + read(rig.scene()) == saved);
    CHECK_FALSE(fs::exists(rig.recovery()));
}

TEST_CASE("closing with Don't Save through the project tool puts the last save back", "[autosave][engine]") {
    Rig rig("tool");
    const std::string savedProject = read(rig.project());
    const std::string savedScene = read(rig.scene());
    const fs::path project = rig.project();
    const fs::path scene = rig.scene();
    rig.edit("autosaved");
    rig.tick(400.0);
    REQUIRE((read(project) + read(scene)).find("autosaved") != std::string::npos);
    rig.ok("project.close", {{"ifDirty", "discard"}});
    CHECK(read(project) == savedProject);
    CHECK(read(scene) == savedScene);
}

TEST_CASE("undoing back to the last save puts that save back in the files", "[autosave][engine]") {
    // Closing would not ask, so the files must not keep what an autosave wrote.
    Rig rig("back");
    const std::string savedProject = read(rig.project());
    const std::string savedScene = read(rig.scene());
    const api::CallResult begun = rig.s->call("transaction.begin", {{"label", "a change taken back"}});
    REQUIRE(begun.success);
    rig.edit("passing", begun.result.at("id").get<std::string>());
    rig.tick(400.0);
    REQUIRE((read(rig.project()) + read(rig.scene())).find("passing") != std::string::npos);
    rig.ok("transaction.rollback", {{"id", begun.result.at("id")}});
    REQUIRE_FALSE(rig.engine.revisions().dirty());
    rig.tick(401.0);
    CHECK(read(rig.project()) == savedProject);
    CHECK(read(rig.scene()) == savedScene);
}

TEST_CASE("nothing is written while a show runs, and the due write follows it", "[autosave][engine]") {
    Rig rig("show");
    const std::string saved = read(rig.project()) + read(rig.scene());
    rig.edit("before");
    rig.now.show = true;
    rig.tick(10.0);
    rig.edit("during");
    rig.tick(4000.0); // long past due: a show still holds it
    CHECK_FALSE(fs::exists(rig.recovery()));
    CHECK(read(rig.project()) + read(rig.scene()) == saved);
    rig.now.show = false;
    rig.tick(4001.0);
    CHECK((read(rig.project()) + read(rig.scene())).find("during") != std::string::npos);
}

namespace {
// What an autosave wrote, then what Cmd+S writes at the same moment.
void sameAsSave(Rig& rig, double at) {
    rig.tick(at);
    const std::string project = read(rig.project());
    const std::string scene = read(rig.scene());
    REQUIRE(rig.engine.saveProject(rig.project()).has_value());
    CHECK(read(rig.project()) == project);
    CHECK(read(rig.scene()) == scene);
}
params::IParameter& aNumber(app::Engine& engine) {
    params::IParameter* p = engine.params().find("camera/lens/focalLength");
    REQUIRE(p != nullptr);
    return *p;
}
} // namespace

TEST_CASE("an autosave writes what Save writes: scene edits", "[autosave][engine][bytes]") {
    Rig rig("same_scene");
    const std::string before = read(rig.project());
    rig.edit("added");
    sameAsSave(rig, 400.0);
    CHECK(read(rig.scene()).find("added") != std::string::npos);
}

TEST_CASE("an autosave writes what Save writes: only knobs", "[autosave][engine][bytes]") {
    Rig rig("same_knobs");
    const std::string before = read(rig.project());
    const std::string scene = read(rig.scene());
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}});
    sameAsSave(rig, 400.0);
    CHECK(read(rig.project()) != before);
    CHECK(read(rig.scene()) == scene);
}

TEST_CASE("an autosave writes what Save writes: a value held by a key is not saved", "[autosave][engine][bytes]") {
    Rig rig("same_held");
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}});
    params::IParameter& lens = aNumber(rig.engine);
    rig.engine.keyWrites().keyDown(lens);
    lens.setBaseComponent(0, 90.0f);
    rig.engine.keyWrites().keyWrote(lens);
    sameAsSave(rig, 400.0);
    CHECK(read(rig.project()).find("90.0") == std::string::npos);
    CHECK(read(rig.project()).find("61.0") != std::string::npos);
    CHECK(lens.baseComponent(0) == 90.0f); // still held
}

TEST_CASE("an autosave writes what Save writes: after the scene is replaced", "[autosave][engine][bytes]") {
    Rig rig("same_swap");
    rig.engine.newComposition();
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}});
    rig.tick(10.0);
    sameAsSave(rig, 800.0);
}

// The case the comparison with the scene file exists for: something the project carries itself, so the scene is not
// written and the autosave must work out the difference from the file, on its own thread.
TEST_CASE("an autosave writes what Save writes: a change the project carries", "[autosave][engine][bytes]") {
    Rig rig("same_carried");
    const std::string scene = read(rig.scene());
    world::HeroPoint hero;
    hero.name = "starred";
    rig.engine.composition()->setHeroes({hero});
    rig.engine.bumpProjectRevision();
    sameAsSave(rig, 400.0);
    CHECK(read(rig.project()).find("starred") != std::string::npos);
    CHECK(read(rig.scene()) == scene);
}

TEST_CASE("a due autosave waits for a quiet moment, two minutes at most", "[autosave][engine][quiet]") {
    Rig rig("quiet");
    const std::string saved = read(rig.project()) + read(rig.scene());
    rig.edit("patient");
    rig.now.busy = true;
    rig.tick(310.0);
    rig.tick(419.0);
    CHECK(read(rig.project()) + read(rig.scene()) == saved);
    rig.tick(421.0);
    CHECK((read(rig.project()) + read(rig.scene())).find("patient") != std::string::npos);
}

namespace {
// Holds the writing thread until released (or five seconds), and says when it got there.
struct Hold {
    std::promise<void> entered, release;
    std::shared_future<void> released = release.get_future().share();
};
std::function<void()> holding(const std::shared_ptr<Hold>& hold) {
    return [hold] {
        hold->entered.set_value();
        hold->released.wait_for(std::chrono::seconds(5));
    };
}
double secondsOf(const std::function<void()>& work) {
    const auto from = std::chrono::steady_clock::now();
    work();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
}
std::size_t temporaries(const fs::path& folder) {
    std::size_t n = 0;
    for (const auto& entry : fs::directory_iterator(folder)) {
        n += entry.path().filename().string().ends_with(".autosave-tmp") ? 1 : 0;
    }
    return n;
}
} // namespace

TEST_CASE("Save does not wait for an autosave that is still writing", "[autosave][engine][writing]") {
    Rig rig("save_during");
    auto hold = std::make_shared<Hold>();
    rig.saver->whileWritingForTest = holding(hold);
    rig.edit("first");
    rig.now.now = 400.0;
    rig.saver->service(rig.now);
    REQUIRE(hold->entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    rig.edit("second");
    CHECK(secondsOf([&] { REQUIRE(rig.engine.saveProject(rig.project()).has_value()); }) < 2.0);
    const std::string saved = read(rig.project()) + read(rig.scene());
    hold->release.set_value();
    rig.saver->flush();
    CHECK(read(rig.project()) + read(rig.scene()) == saved); // the older autosave was dropped
}

TEST_CASE("quitting waits about a second for a write, then drops it", "[autosave][engine][writing]") {
    Rig rig("quit_during");
    const std::string saved = read(rig.project()) + read(rig.scene());
    auto hold = std::make_shared<Hold>();
    rig.saver->whileWritingForTest = holding(hold);
    rig.edit("unfinished");
    rig.now.now = 400.0;
    rig.saver->service(rig.now);
    REQUIRE(hold->entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(secondsOf([&] {
              rig.saver->closed();
              rig.saver.reset();
          }) < 2.5);
    CHECK(temporaries(rig.project().parent_path()) == 0);
    hold->release.set_value();
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); // the abandoned thread wakes and must do nothing
    CHECK(read(rig.project()) + read(rig.scene()) == saved);
    CHECK(temporaries(rig.project().parent_path()) == 0);
}

TEST_CASE("a scene shared from another folder is never written, kept or put back", "[autosave][engine]") {
    Rig rig("shared");
    const fs::path shared = rig.root / "shared" / "set.scene.json";
    fs::create_directories(shared.parent_path());
    REQUIRE(rig.engine.saveComposition(shared).has_value());
    REQUIRE(rig.engine.saveProject(rig.project()).has_value());
    REQUIRE(fs::equivalent(rig.engine.compositionPath(), shared));
    const std::string before = read(shared);
    rig.tick(1.0);
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}});
    rig.tick(400.0);
    CHECK(read(shared) == before);
    rig.edit("shared edit"); // a scene edit: Save would move the scene into the project's folder, so only a copy
    rig.tick(800.0);
    CHECK(read(shared) == before);
    CHECK(fs::exists(rig.recovery()));
    REQUIRE(rig.saver->discard().has_value());
    CHECK(read(shared) == before);
    rig.saver->keepBeforeRequestSave();
    for (const app::autosave::Version& v : app::autosave::versions(rig.project().parent_path())) {
        CHECK_FALSE(fs::exists(v.folder / "set.scene.json"));
    }
}

TEST_CASE("a write that throws is reported and leaves the files as they were", "[autosave][engine]") {
    Rig rig("throws");
    const std::string saved = read(rig.project()) + read(rig.scene());
    world::HeroPoint hero;
    hero.name = "\xff\xfe not text";
    rig.engine.composition()->setHeroes({hero});
    rig.engine.bumpProjectRevision();
    for (const bool request : {false, true}) {
        rig.now.request = request;
        rig.engine.bumpProjectRevision();
        REQUIRE_NOTHROW(rig.tick(request ? 800.0 : 400.0));
        CHECK(rig.saver->takeNotice().has_value());
        CHECK(read(rig.project()) + read(rig.scene()) == saved);
        CHECK(temporaries(rig.project().parent_path()) == 0);
    }
}

TEST_CASE("a drag that outlasts the wait gets a copy, and the files are still saved after it", "[autosave][engine][quiet]") {
    Rig rig("long_drag");
    const std::string saved = read(rig.project()) + read(rig.scene());
    rig.edit("dragged");
    rig.now.held = true;
    rig.tick(310.0);
    CHECK_FALSE(fs::exists(rig.recovery()));
    rig.tick(421.0);
    CHECK(fs::exists(rig.recovery()));
    CHECK(read(rig.project()) + read(rig.scene()) == saved); // never under the drag
    rig.now.held = false;
    rig.tick(722.0); // an interval later, with nothing changed since the copy
    CHECK((read(rig.project()) + read(rig.scene())).find("dragged") != std::string::npos);
}

TEST_CASE("a long request gets a copy of every later edit, not only of its first", "[autosave][engine][request]") {
    // The assistant's whole request is one transaction, and the project's revision moves once for all of it.
    Rig rig("long_request");
    const std::string saved = read(rig.project()) + read(rig.scene());
    rig.now.request = true;
    const api::CallResult begun = rig.s->call("transaction.begin", {{"label", "a long request"}});
    REQUIRE(begun.success);
    const std::string id = begun.result.at("id").get<std::string>();
    api::CallOptions inside;
    inside.transaction = id;
    const auto call = [&](const char* tool, const json& args) {
        const api::CallResult r = rig.s->call(tool, args, inside);
        INFO(tool << " " << r.toWire().dump());
        REQUIRE(r.success);
    };
    call("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}});
    rig.tick(301.0);
    REQUIRE(fs::exists(rig.recovery()));
    const std::string first = read(rig.recovery());
    rig.tick(1000.0);
    CHECK(read(rig.recovery()) == first); // nothing new to copy

    rig.edit("later", id);
    rig.tick(1700.0); // long past due
    CHECK(read(rig.recovery()).find("later") != std::string::npos);
    call("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 77.0}});
    rig.tick(1701.0);
    CHECK(read(rig.recovery()).find("77.0") == std::string::npos); // not yet
    rig.tick(2001.0);
    CHECK(read(rig.recovery()).find("77.0") != std::string::npos);
    CHECK(read(rig.project()) + read(rig.scene()) == saved);

    // A Save in the middle holds everything so far; what comes after it is copied again.
    REQUIRE(rig.engine.beginSave(rig.project()).has_value()); // the person's Cmd+S
    rig.engine.finishSave();
    CHECK_FALSE(rig.engine.revisions().dirty());
    CHECK((read(rig.project()) + read(rig.scene())).find("later") != std::string::npos);
    rig.tick(2002.0);
    CHECK_FALSE(fs::exists(rig.recovery()));
    rig.edit("after the save", id);
    rig.tick(2303.0);
    CHECK(read(rig.recovery()).find("after the save") != std::string::npos);
}

TEST_CASE("a copy dropped for a save that then failed is written again", "[autosave][engine][request]") {
    Rig rig("dropped");
    rig.now.request = true;
    rig.edit("owed");
    auto hold = std::make_shared<Hold>();
    rig.saver->whileWritingForTest = holding(hold);
    rig.now.now = 301.0;
    rig.saver->service(rig.now);
    REQUIRE(hold->entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    rig.engine.beforeSaveRenameForTest = [] { return std::string("the disk is full"); };
    REQUIRE(rig.engine.beginSave(rig.project()).has_value());
    hold->release.set_value();
    rig.engine.finishSave();
    rig.saver->flush();
    rig.saver->whileWritingForTest = nullptr;
    REQUIRE(rig.engine.revisions().dirty());
    REQUIRE_FALSE(fs::exists(rig.recovery()));
    rig.tick(302.0);
    rig.tick(603.0); // nothing was edited in between
    CHECK(read(rig.recovery()).find("owed") != std::string::npos);
}

TEST_CASE("a copy that could not be written is tried again", "[autosave][engine][request]") {
    Rig rig("retried");
    rig.now.request = true;
    rig.edit("owed");
    fs::create_directories(rig.recovery() / "in the way");
    rig.tick(301.0);
    CHECK(rig.saver->takeNotice().has_value());
    fs::remove_all(rig.recovery());
    rig.tick(400.0);
    CHECK_FALSE(fs::exists(rig.recovery())); // not every frame
    rig.tick(602.0);
    CHECK(read(rig.recovery()).find("owed") != std::string::npos);
}

TEST_CASE("the log says once why unsaved changes are not being written", "[autosave][engine][log]") {
    const test::LogCapture log(spdlog::level::info);
    const auto count = [&](std::string_view needle) {
        int n = 0;
        std::istringstream lines(log.str());
        for (std::string line; std::getline(lines, line);) {
            n += line.find("nothing written for") != std::string::npos && line.find(needle) != std::string::npos ? 1 : 0;
        }
        return n;
    };
    Rig rig("held_log");
    rig.tick(5000.0);
    CHECK(count("") == 0); // nothing unsaved
    rig.saver.reset();
    rig.saver = std::make_unique<app::Autosaver>(rig.engine, rig.root / "prefs");
    rig.tick(0.0);
    rig.edit("before");
    rig.now.show = true;
    rig.tick(500.0);
    CHECK(count("") == 0); // not long yet
    rig.tick(601.0);
    rig.tick(602.0);
    CHECK(count("a show or Perform is open") == 1);
    rig.now.show = false;
    rig.tick(603.0);
    rig.tick(1204.0);
    rig.tick(1205.0);
    CHECK(count("nothing has changed since the last one") == 1);
    CHECK(count("") == 2);
}

// ---- ADR-3414: the project's folder renamed or moved in Finder while it is open

namespace {

const char* kFolders[] = {"show", "show.avgen"};

std::size_t entriesNamed(const fs::path& folder, const std::string& part) {
    std::size_t n = 0;
    for (const auto& e : fs::directory_iterator(folder)) {
        n += e.path().filename().string().find(part) != std::string::npos ? 1 : 0;
    }
    return n;
}

} // namespace

TEST_CASE("a project renamed while it is open is never made again under its old name", "[autosave][engine][moved]") {
    for (const char* name : kFolders) {
        INFO(name);
        Rig rig("moved", name);
        const fs::path old = rig.project().parent_path();
        const fs::path now = rig.root / "elsewhere" / (std::string("renamed") + old.extension().string());
        fs::create_directories(now.parent_path());
        fs::rename(old, now);
        rig.edit("after the rename");
        CHECK(rig.engine.projectGone());
        CHECK(rig.engine.projectMovedTo() == now);

        // The copy is made at once and lies beside the project where it is now.
        rig.tick(10.0);
        CHECK_FALSE(fs::exists(old));
        CHECK(read(now / "show.recovery.json").find("after the rename") != std::string::npos);
        rig.edit("and a later edit");
        rig.tick(800.0);
        CHECK_FALSE(fs::exists(old));
        CHECK(read(now / "show.recovery.json").find("and a later edit") != std::string::npos);

        // Save says why, in every way there is to save.
        const api::CallResult save = rig.s->call("project.save", json::object());
        REQUIRE_FALSE(save.success);
        CHECK(save.error->message.find("Save As") != std::string::npos);
        CHECK(save.error->message.find(now.string()) != std::string::npos);
        CHECK_FALSE(rig.engine.saveProject(rig.project()).has_value());
        CHECK_FALSE(rig.engine.beginSave(rig.project()).has_value());
        CHECK_FALSE(fs::exists(old));
        CHECK(rig.engine.revisions().dirty());

        // Save As keeps the changes.
        rig.ok("project.save_as", {{"path", (rig.root / "kept" / "kept.json").string()}});
        CHECK_FALSE(rig.engine.revisions().dirty());
        CHECK_FALSE(rig.engine.projectGone());
        rig.tick(810.0);
        CHECK_FALSE(fs::exists(old));
        CHECK(entriesNamed(now, "recovery") == 0); // they are saved: nothing to offer
        app::Engine reopened(app::EngineMode::Offline);
        REQUIRE(reopened.loadProject(rig.root / "kept" / "kept.json").has_value());
        CHECK(reopened.composition()->toJson().dump().find("and a later edit") != std::string::npos);
    }
}

TEST_CASE("opening a renamed project again still offers the changes that could not be saved", "[autosave][engine][moved]") {
    for (const char* name : kFolders) {
        for (const bool autosave : {true, false}) {
            INFO(name << " autosave " << autosave);
            Rig rig("reopened", name);
            rig.now.enabled = autosave;
            const fs::path old = rig.project().parent_path();
            const fs::path now = rig.root / (std::string("renamed") + old.extension().string());
            fs::rename(old, now);
            rig.tick(5.0);
            rig.edit("not saved");
            // No look at the project between the edit and the answer: Don't Save itself keeps the copy.
            rig.ok("project.open", {{"path", (now / "show.json").string()}, {"ifDirty", "discard"}});
            rig.tick(20.0);
            CHECK_FALSE(fs::exists(old));
            REQUIRE(read(now / "show.recovery.json").find("not saved") != std::string::npos);
            CHECK(app::autosave::offerRecovery(now / "show.recovery.json", now / "show.json"));

            REQUIRE(rig.engine.loadProject(now / "show.recovery.json").has_value());
            rig.engine.adoptRecovered(now / "show.json");
            rig.ok("project.save", json::object());
            app::Engine reopened(app::EngineMode::Offline);
            REQUIRE(reopened.loadProject(now / "show.json").has_value());
            CHECK(reopened.composition()->toJson().dump().find("not saved") != std::string::npos);
        }
    }
}

TEST_CASE("a refused Save As of a moved project leaves the session as it was", "[autosave][engine][moved]") {
    Rig rig("refused");
    const fs::path file = rig.project();
    const fs::path scene = rig.engine.compositionPath();
    rig.ok("project.create", {{"path", (rig.root / "other" / "other.json").string()}, {"scene", "empty"}, {"ifDirty", "discard"}});
    rig.ok("project.open", {{"path", file.string()}, {"ifDirty", "discard"}});
    fs::rename(file.parent_path(), rig.root / "renamed");
    rig.edit("kept in the session");
    const api::CallResult taken = rig.s->call("project.save_as", {{"path", (rig.root / "other" / "other.json").string()}});
    CHECK_FALSE(taken.success);
    CHECK(rig.engine.projectPath() == file);
    CHECK(rig.engine.compositionPath() == scene);
    CHECK(rig.engine.projectGone());
    CHECK(rig.engine.revisions().dirty());
    CHECK(rig.engine.composition()->toJson().dump().find("kept in the session") != std::string::npos);
}

TEST_CASE("a deleted project keeps its changes too", "[autosave][engine][moved]") {
    Rig rig("deleted");
    const fs::path old = rig.project().parent_path();
    fs::remove_all(old);
    rig.edit("still here");
    rig.tick(10.0);
    CHECK_FALSE(fs::exists(old));
    CHECK(rig.engine.projectMovedTo().empty());
    REQUIRE(fs::exists(rig.root / "prefs"));
    CHECK(entriesNamed(rig.root / "prefs", ".recovery.json") == 1);
    rig.ok("project.save_as", {{"path", (rig.root / "kept" / "kept.json").string()}});
    app::Engine reopened(app::EngineMode::Offline);
    REQUIRE(reopened.loadProject(rig.root / "kept" / "kept.json").has_value());
    CHECK(reopened.composition()->toJson().dump().find("still here") != std::string::npos);
}

// ---- ADR-3414: the open project is followed to its new name

TEST_CASE("an open project that was renamed or moved is worked on where it is now", "[autosave][engine][moved][follow]") {
    for (const char* name : kFolders) {
        INFO(name);
        Rig rig("follow", name);
        const fs::path old = rig.project().parent_path();
        rig.edit("before the rename");
        const json before = rig.engine.composition()->toJson();
        const fs::path now = rig.root / "elsewhere" / (std::string("renamed") + old.extension().string());
        fs::create_directories(now.parent_path());
        fs::rename(old, now);
        rig.tick(5.0); // a recovery copy, made before the project is followed

        const std::optional<FolderMove> move = rig.engine.followRename();
        REQUIRE(move.has_value());
        rig.saver->moved(*move);
        CHECK(rig.project() == now / "show.json");
        CHECK(rig.engine.compositionPath() == now / "show.scene.json");
        CHECK_FALSE(rig.engine.projectGone());
        CHECK(rig.engine.revisions().dirty()); // what was not saved is still not saved
        CHECK(rig.engine.composition()->toJson() == before);
        CHECK_FALSE(rig.engine.followRename().has_value());

        // Autosave and Save write there, and nothing appears under the old name.
        rig.edit("after the rename");
        rig.tick(800.0);
        CHECK(read(now / "show.scene.json").find("after the rename") != std::string::npos);
        CHECK(rig.engine.revisions().dirty());
        rig.ok("project.save", json::object());
        CHECK_FALSE(rig.engine.revisions().dirty());
        rig.tick(810.0);
        CHECK(entriesNamed(now, "recovery") == 0);
        CHECK_FALSE(fs::exists(old));
        app::Engine reopened(app::EngineMode::Offline);
        REQUIRE(reopened.loadProject(now / "show.json").has_value());
        CHECK(reopened.composition()->toJson().dump().find("after the rename") != std::string::npos);

        // Again, and Don't Save puts the last save back there.
        const fs::path third = rig.root / (std::string("third") + old.extension().string());
        fs::rename(now, third);
        const auto again = rig.engine.followRename();
        REQUIRE(again.has_value());
        rig.saver->moved(*again);
        const std::string saved = read(third / "show.scene.json");
        rig.edit("not wanted");
        rig.tick(1700.0);
        CHECK(read(third / "show.scene.json") != saved);
        rig.ok("project.close", {{"ifDirty", "discard"}});
        rig.tick(1710.0);
        CHECK(read(third / "show.scene.json") == saved);
        CHECK_FALSE(fs::exists(now));
    }
}

TEST_CASE("a project that is not certainly the same one, or is in the Trash, is not followed", "[autosave][engine][moved][follow]") {
    Rig rig("notfollowed", "show.avgen");
    const fs::path file = rig.project();
    const fs::path old = file.parent_path();
    const fs::path now = rig.root / "renamed.avgen";
    CHECK_FALSE(rig.engine.followRename().has_value()); // where it was
    SECTION("in the Trash") {
        fs::create_directories(rig.root / ".Trash");
        fs::rename(old, rig.root / ".Trash" / "show.avgen");
        CHECK_FALSE(rig.engine.followRename().has_value());
    }
    SECTION("deleted") {
        fs::remove_all(old);
        CHECK_FALSE(rig.engine.followRename().has_value());
    }
    SECTION("something else has its old name now") {
        fs::rename(old, now);
        fs::create_directories(old);
        CHECK_FALSE(rig.engine.followRename().has_value());
    }
    SECTION("the project was taken out of the folder") {
        fs::rename(old, now);
        fs::rename(now / "show.json", rig.root / "show.json");
        CHECK_FALSE(rig.engine.followRename().has_value());
    }
    CHECK(rig.project() == file);
}

TEST_CASE("a project renamed only in its capital letters is followed", "[autosave][engine][moved][follow]") {
    Rig rig("capitals", "show.avgen");
    const fs::path old = rig.project().parent_path();
    const fs::path now = rig.root / "Show.avgen";
    fs::rename(old, now);
    if (!fs::exists(old)) {
        SKIP("this disk tells capital letters apart");
    }
    const auto move = rig.engine.followRename();
    REQUIRE(move.has_value());
    CHECK(rig.project().parent_path().filename() == "Show.avgen");
    CHECK_FALSE(rig.engine.followRename().has_value());
}

TEST_CASE("what a followed project names outside itself is still found", "[autosave][engine][moved][follow]") {
    Rig rig("outside", "a/show.avgen");
    const fs::path clip = rig.root / "a" / "song.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(std::vector<float>(8000, 0.1f), 1, 16000).writeWav(clip).has_value());
    REQUIRE(rig.engine.loadAudio(clip).has_value());
    rig.ok("project.save", json::object());
    const fs::path now = rig.root / "far" / "away" / "show.avgen";
    fs::create_directories(now.parent_path());
    fs::rename(rig.project().parent_path(), now);
    const auto move = rig.engine.followRename();
    REQUIRE(move.has_value());
    rig.saver->moved(*move);
    rig.ok("project.save", json::object());
    app::Engine reopened(app::EngineMode::Offline);
    REQUIRE(reopened.loadProject(now / "show.json").has_value());
    CHECK(reopened.hasAudio());
    CHECK(fs::equivalent(reopened.audioPath(), clip));
}

TEST_CASE("the picture of a layer goes with a followed project", "[autosave][engine][moved][follow][picture]") {
    Rig rig("picture", "show.avgen");
    const fs::path logo = rig.project().parent_path() / "assets" / "textures" / "logo.png";
    fs::create_directories(logo.parent_path());
    REQUIRE(assets::writePng(logo, 4, 4, std::vector<std::uint8_t>(64, 200)).has_value());
    const auto layer = rig.engine.addPictureLayer(logo);
    REQUIRE(layer.has_value());
    const fs::path now = rig.root / "renamed.avgen";
    fs::rename(rig.project().parent_path(), now);
    REQUIRE(rig.engine.followRename().has_value());
    CHECK((*layer)->file() == now / "assets" / "textures" / "logo.png");
    rig.ok("project.save", json::object());
    app::Engine reopened(app::EngineMode::Offline);
    REQUIRE(reopened.loadProject(now / "show.json").has_value());
    CHECK(reopened.unresolvedReferences().empty());
    CHECK(read(now / "show.json").find("..") == std::string::npos);
}

TEST_CASE("the system takes Studio down: the recovery copy is written at once, with autosave off too",
          "[autosave][engine][quit]") {
    Rig rig("quit");
    const std::string saved = read(rig.project()) + read(rig.scene());
    rig.now.enabled = false;
    rig.edit("unsaved");
    rig.tick(1.0);
    rig.saver->keepForQuit();
    REQUIRE(fs::exists(rig.recovery()));
    CHECK(read(rig.recovery()).find("unsaved") != std::string::npos);
    CHECK(read(rig.project()) + read(rig.scene()) == saved);
    rig.saver.reset();
    CHECK(fs::exists(rig.recovery()));
}
