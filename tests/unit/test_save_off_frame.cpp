// A person's Save written off the frame (Engine::beginSave): the same files and refusals as Save, "saved" only once they
// are in place, and every other writer waiting for it. Temporary folders only.

#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/autosaver.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "core/time.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "world/hero.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <thread>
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

    explicit Rig(const std::string& name)
        : root(fs::temp_directory_path() / ("avgen_saveoff_" + name + "_" + std::to_string(::getpid()))) {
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
        ok("project.create", {{"path", "show/show.json"}, {"scene", "empty"}});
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

namespace {

// The write waits on the writing thread until `release`.
struct Held {
    std::promise<void> go;
    std::shared_future<void> gate = go.get_future().share();
    bool released = false;
    explicit Held(app::Engine& engine, std::string fails = {}) {
        engine.beforeSaveRenameForTest = [gate = gate, fails] {
            gate.wait();
            return fails;
        };
    }
    void release() {
        if (!std::exchange(released, true)) {
            go.set_value();
        }
    }
    ~Held() { release(); }
};

std::shared_ptr<const app::SaveTicket> begin(Rig& rig) {
    auto ticket = rig.engine.beginSave(rig.project());
    REQUIRE(ticket.has_value());
    REQUIRE(*ticket != nullptr); // written off the frame, not at once
    return *ticket;
}

std::size_t filesIn(const fs::path& folder) {
    std::size_t n = 0;
    for (const auto& entry : fs::directory_iterator(folder)) {
        n += entry.is_regular_file() ? 1 : 0;
    }
    return n;
}

void sameAsSave(const std::string& name, const std::function<void(Rig&)>& change) {
    Rig today(name + "_today");
    Rig off(name + "_off");
    change(today);
    change(off);
    REQUIRE(today.engine.saveProject(today.project()).has_value());
    const auto ticket = begin(off);
    REQUIRE(ticket != nullptr); // written off the frame, not at once
    off.engine.finishSave();
    CHECK(ticket->error.empty());
    CHECK(read(off.project()) == read(today.project()));
    CHECK(read(off.scene()) == read(today.scene()));
    CHECK_FALSE(off.engine.revisions().dirty());
    CHECK_FALSE(off.engine.compareWithSaved(app::UnrecordedChange::Report).differs);
}

} // namespace

TEST_CASE("a Save off the frame writes what Save writes: scene edits", "[save-off-frame][engine][bytes]") {
    sameAsSave("scene", [](Rig& rig) { rig.edit("added"); });
}

TEST_CASE("a Save off the frame writes what Save writes: only knobs", "[save-off-frame][engine][bytes]") {
    sameAsSave("knobs", [](Rig& rig) {
        rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}});
    });
}

TEST_CASE("a Save off the frame writes what Save writes: a change the project carries", "[save-off-frame][engine][bytes]") {
    sameAsSave("carried", [](Rig& rig) {
        world::HeroPoint hero;
        hero.name = "starred";
        rig.engine.composition()->setHeroes({hero});
        rig.engine.bumpProjectRevision();
    });
}

TEST_CASE("nothing says saved until the files are in place, and an edit meanwhile stays unsaved",
          "[save-off-frame][engine]") {
    Rig rig("pending");
    rig.edit("mine");
    const std::string oldProject = read(rig.project());
    const std::string oldScene = read(rig.scene());
    Held held(rig.engine);
    const auto ticket = begin(rig);
    REQUIRE(ticket != nullptr);
    CHECK(rig.engine.savePending());
    CHECK(rig.engine.revisions().dirty());
    CHECK_FALSE(ticket->finished);
    CHECK(read(rig.project()) == oldProject);
    CHECK(read(rig.scene()) == oldScene);
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}});
    held.release();
    rig.engine.finishSave();
    CHECK(ticket->finished);
    CHECK(ticket->error.empty());
    CHECK(read(rig.scene()).find("mine") != std::string::npos);
    CHECK(rig.engine.revisions().dirty()); // the edit made during the write
}

TEST_CASE("a write that fails leaves the old files, the project unsaved, and the next save writes it all",
          "[save-off-frame][engine]") {
    Rig rig("fails");
    rig.edit("mine");
    const std::string oldProject = read(rig.project());
    const std::string oldScene = read(rig.scene());
    const std::size_t files = filesIn(rig.project().parent_path());
    {
        Held held(rig.engine, "the disk is full");
        const auto ticket = begin(rig);
        held.release();
        rig.engine.finishSave();
        CHECK(ticket->error == "the disk is full");
    }
    CHECK(read(rig.project()) == oldProject);
    CHECK(read(rig.scene()) == oldScene);
    CHECK(filesIn(rig.project().parent_path()) == files); // no temporary left
    CHECK(rig.engine.revisions().dirty());
    rig.engine.beforeSaveRenameForTest = nullptr;
    REQUIRE(rig.engine.saveProject(rig.project()).has_value());
    CHECK(read(rig.scene()).find("mine") != std::string::npos);
}

TEST_CASE("a file changed by something else while a save is written is not written over", "[save-off-frame][engine]") {
    Rig rig("changed");
    rig.edit("mine");
    Held held(rig.engine);
    const auto ticket = begin(rig);
    const std::string theirs = read(rig.project()) + "\n";
    std::ofstream(rig.project()) << theirs;
    fs::last_write_time(rig.project(), fs::file_time_type::clock::now() + std::chrono::seconds(2));
    held.release();
    rig.engine.finishSave();
    CHECK(ticket->error.find("changed by something else") != std::string::npos);
    CHECK(read(rig.project()) == theirs);
    CHECK(rig.engine.revisions().dirty());
}

TEST_CASE("a Save off the frame refuses a missing scene with today's words", "[save-off-frame][engine]") {
    Rig rig("missing");
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}});
    fs::remove(rig.scene());
    const auto today = rig.engine.saveProject(rig.project());
    REQUIRE_FALSE(today.has_value());
    const auto ticket = begin(rig);
    REQUIRE(ticket != nullptr);
    rig.engine.finishSave();
    CHECK(ticket->error == today.error().message);
    CHECK(rig.engine.revisions().dirty());
}

TEST_CASE("another save waits for the one being written, and the newest state is what stays", "[save-off-frame][engine]") {
    Rig rig("order");
    rig.edit("first");
    Held held(rig.engine);
    const auto ticket = begin(rig);
    rig.edit("second"); // as an agent would, then ask for its own save
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        held.release();
    });
    rig.ok("project.save", json::object());
    later.join();
    CHECK(ticket->finished);
    CHECK(ticket->error.empty());
    CHECK(read(rig.scene()).find("second") != std::string::npos);
    CHECK_FALSE(rig.engine.revisions().dirty());
}

TEST_CASE("autosave writes nothing while a person's save is being written", "[save-off-frame][engine]") {
    Rig rig("auto");
    rig.edit("mine");
    Held held(rig.engine);
    const auto ticket = begin(rig);
    const std::string old = read(rig.project()) + read(rig.scene());
    rig.tick(400.0);
    CHECK(read(rig.project()) + read(rig.scene()) == old);
    CHECK_FALSE(fs::exists(rig.recovery()));
    CHECK_FALSE(ticket->finished);
    held.release();
}

TEST_CASE("closing the engine does not drop a save being written", "[save-off-frame][engine]") {
    const fs::path root = fs::temp_directory_path() / ("avgen_saveoff_close_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    {
        app::Engine engine(app::EngineMode::Offline);
        engine.newComposition();
        const fs::path file = root / "show.json";
        REQUIRE(engine.saveComposition(root / "show.scene.json").has_value());
        REQUIRE(engine.saveProject(file).has_value());
        fs::resize_file(file, 1);
        engine.beforeSaveRenameForTest = [] {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            return std::string();
        };
        engine.bumpProjectRevision();
        REQUIRE(engine.beginSave(file).has_value());
    }
    CHECK(fs::file_size(root / "show.json") > 1);
    fs::remove_all(root);
}

TEST_CASE("only the person's Studio session saves off the frame", "[save-off-frame][engine]") {
    Rig rig("kinds");
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}});
    rig.s->deferNextSave(); // a Test session: ignored
    rig.ok("project.save", json::object());
    CHECK_FALSE(rig.engine.savePending());
    CHECK_FALSE(rig.engine.revisions().dirty());

    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Studio, "studio", "1"};
    o.permissions.readRoots = {rig.root};
    o.permissions.writeRoots = {rig.root};
    auto studio = api::Session::create(std::move(o), rig.host);
    REQUIRE(studio.has_value());
    (*studio)->pump();
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 62.0}});
    Held held(rig.engine);
    (*studio)->deferNextSave();
    const api::CallResult r = (*studio)->call("project.save", json::object());
    INFO(r.toWire().dump());
    REQUIRE(r.success);
    CHECK(r.result.value("pending", false));
    CHECK(rig.engine.savePending());
    held.release();
    rig.engine.finishSave();
    CHECK_FALSE(rig.engine.revisions().dirty());
}

// ADR-3342 with a Save off the frame: what is played is never what is written.
TEST_CASE("a Save off the frame started while notes are played writes the person's values", "[save-off-frame][engine]") {
    Rig rig("played");
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.5}});
    params::IParameter* lens = rig.engine.params().find("camera/lens/focalLength");
    REQUIRE(lens != nullptr);
    FixedStepClock clock(60.0);
    rig.engine.update(rig.engine.tick(clock)); // a first frame, as a running Studio has had
    rig.engine.setAgentWriter(true); // an agent works: the notes play over the project
    rig.engine.performance().keyDown(*lens);
    rig.engine.performance().write(*lens, 0, 87.25f);
    rig.engine.update(rig.engine.tick(clock));
    REQUIRE(lens->finalComponent(0) == 87.25f);
    Held held(rig.engine);
    const auto ticket = begin(rig);
    REQUIRE(ticket != nullptr);
    rig.engine.performance().write(*lens, 0, 93.75f); // played on while the file is written
    rig.engine.update(rig.engine.tick(clock));
    held.release();
    rig.engine.finishSave();
    CHECK(ticket->error.empty());
    const std::string written = read(rig.project());
    CHECK(written.find("61.5") != std::string::npos);
    CHECK(written.find("87.25") == std::string::npos);
    CHECK(written.find("93.75") == std::string::npos);
    CHECK(lens->baseComponent(0) == 61.5f);
    CHECK_FALSE(rig.engine.revisions().dirty());
}

TEST_CASE("a Save off the frame started while a key holds a value writes what the person set", "[save-off-frame][engine]") {
    Rig rig("keyheld");
    rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.5}});
    params::IParameter* lens = rig.engine.params().find("camera/lens/focalLength");
    REQUIRE(lens != nullptr);
    rig.engine.keyWrites().keyDown(*lens);
    lens->setBaseComponent(0, 87.25f);
    rig.engine.keyWrites().keyWrote(*lens);
    const auto ticket = begin(rig);
    REQUIRE(ticket != nullptr);
    rig.engine.finishSave();
    CHECK(ticket->error.empty());
    CHECK(read(rig.project()).find("61.5") != std::string::npos);
    CHECK(read(rig.project()).find("87.25") == std::string::npos);
    CHECK(lens->baseComponent(0) == 87.25f); // still held
}

// A render's or a look's copy taken during the write: the scene file on disk is still the old one, and the engine
// already counts the edit as saved.
TEST_CASE("a copy taken while a Save is being written holds what is being saved", "[save-off-frame][engine]") {
    Rig rig("copy");
    const api::CallResult edited = rig.s->call(
        "document.patch",
        {{"document", "scene"}, {"patch", json::array({{{"op", "add"}, {"path", "/name"}, {"value", "renamed"}}})}});
    INFO(edited.toWire().dump());
    REQUIRE(edited.success);
    Held held(rig.engine);
    const auto ticket = begin(rig);
    REQUIRE(ticket != nullptr);
    const fs::path copy = rig.root / "show" / "copy.json";
    REQUIRE(rig.engine.writeProjectCopy(copy).has_value());
    app::Engine loaded(app::EngineMode::Offline);
    REQUIRE(loaded.loadProject(copy).has_value());
    REQUIRE(loaded.composition() != nullptr);
    CHECK(loaded.composition()->toJson().value("name", std::string()) == "renamed");
    const fs::path recovered = rig.root / "show" / "recovered.json";
    std::ofstream(recovered) << app::Engine::snapshotText(rig.engine.recoveryDocument(recovered));
    app::Engine again(app::EngineMode::Offline);
    REQUIRE(again.loadProject(recovered).has_value());
    REQUIRE(again.composition() != nullptr);
    CHECK(again.composition()->toJson().value("name", std::string()) == "renamed");
}

namespace {

// Studio's one undo history over the rig's session.
struct Undoable {
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    Rig& rig;
    explicit Undoable(Rig& r) : rig(r) {
        edits.attach(&rig.engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(rig.engine, edits, rig.s->transactionSink());
        REQUIRE(rig.s->setTransactionSink(sink.get()).has_value());
    }
    ~Undoable() { (void)rig.s->setTransactionSink(nullptr); }
    void undo() { REQUIRE(edits.execute(app::EditAction::Undo, rig.engine)); }
    bool unsaved() const { return rig.engine.revisions().dirty(); }
    bool differs() const { return rig.engine.compareWithSaved(app::UnrecordedChange::Report).differs; }
    std::string files() const { return read(rig.project()) + read(rig.scene()); }
};

bool reopensWithTheLight(const Rig& rig) {
    app::Engine fresh(app::EngineMode::Offline);
    REQUIRE(fresh.loadProject(rig.project()).has_value());
    return fresh.composition()->toJson().dump().find("zz_lantern") != std::string::npos;
}

void sceneEdit(Rig& rig) { rig.edit("zz_lantern"); }
void knobEdit(Rig& rig) { rig.ok("parameter.set", {{"path", "camera/lens/focalLength"}, {"value", 61.0}}); }
void secondEdit(Rig& rig) { rig.ok("parameter.set", {{"path", "camera/fov"}, {"value", 63.5}}); }

} // namespace

TEST_CASE("undone to the old saved state while a save is written: the mark is right however it ends",
          "[save-off-frame][engine][undo]") {
    const bool fails = GENERATE(false, true);
    const bool scene = GENERATE(false, true);
    CAPTURE(fails, scene);
    Rig rig(std::string("undo_old_") + (fails ? "f" : "s") + (scene ? "scene" : "knob"));
    Undoable u(rig);
    const std::string old = u.files();
    scene ? sceneEdit(rig) : knobEdit(rig);
    Held held(rig.engine, fails ? "the disk is full" : "");
    REQUIRE(begin(rig) != nullptr);
    u.undo(); // back to what was on disk when Cmd+S was pressed
    held.release();
    rig.engine.finishSave();
    if (fails) {
        CHECK(u.files() == old);
        CHECK_FALSE(u.unsaved());
        CHECK_FALSE(u.differs()); // Close must not ask
    } else {
        CHECK(u.files() != old);
        CHECK(u.unsaved()); // the files hold the edit the person has since undone
        CHECK(u.differs());
        rig.engine.beforeSaveRenameForTest = nullptr;
        REQUIRE(rig.engine.saveProject(rig.project()).has_value());
        CHECK_FALSE(reopensWithTheLight(rig)); // the project records that it is gone
        CHECK_FALSE(u.unsaved());
    }
}

TEST_CASE("undone to the state being saved while it is written: the mark is right however it ends",
          "[save-off-frame][engine][undo]") {
    const bool fails = GENERATE(false, true);
    const bool scene = GENERATE(false, true);
    CAPTURE(fails, scene);
    Rig rig(std::string("undo_new_") + (fails ? "f" : "s") + (scene ? "scene" : "knob"));
    Undoable u(rig);
    const std::string old = u.files();
    scene ? sceneEdit(rig) : knobEdit(rig);
    Held held(rig.engine, fails ? "the disk is full" : "");
    REQUIRE(begin(rig) != nullptr);
    secondEdit(rig);
    u.undo(); // back to the state Cmd+S took
    held.release();
    rig.engine.finishSave();
    if (fails) {
        CHECK(u.files() == old);
        CHECK(u.unsaved());
        u.undo(); // and back to what is on disk
        CHECK_FALSE(u.unsaved());
        CHECK_FALSE(u.differs());
    } else {
        CHECK(u.files() != old);
        CHECK_FALSE(u.unsaved());
        CHECK_FALSE(u.differs());
    }
}
