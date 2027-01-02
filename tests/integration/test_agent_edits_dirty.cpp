// The project's unsaved flag follows what an agent changed (ADR-2154): a Create iteration in which the engine agent edits the
// scene and sets a parameter leaves the project dirty, in exactly the cases `project.diff_saved` would say a save writes
// something different. Played by the fake `claude` through the real bridge, with Studio's edit-history sink installed.

#include "ai/control_plane.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
#include <thread>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct DirtyRig {
    fs::path dir;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    static fs::path freshDir(const std::string& name) {
        const fs::path d = fs::temp_directory_path() / ("avgen_dirty_" + name + "_" + std::to_string(::getpid()));
        std::error_code ec;
        fs::remove_all(d, ec);
        fs::create_directories(d, ec);
        return fs::weakly_canonical(d, ec);
    }
    static api::SessionOptions optionsWith(const fs::path& d) {
        api::SessionOptions o = ai::studioSessionOptions();
        o.permissions.readRoots = {d};
        o.permissions.writeRoots = {d};
        return o;
    }

    explicit DirtyRig(const std::string& name) : dir(freshDir(name)), plane(engine, &jobs, optionsWith(dir)) {
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        sink->setAuthor("Claude");
        plane.setTransactionSink(sink.get());
        rig.apply(plane, "acc-a");
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
        plane.session().pump();
        // A project with a file, saved: the baseline a later edit is measured against. The history starts from it, as
        // it does when Studio opens a project.
        REQUIRE(engine.saveProject(dir / "p.json").has_value());
        REQUIRE_FALSE(engine.revisions().dirty());
        edits.attach(&engine);
    }
    ~DirtyRig() {
        plane.shutdown();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    bool finish(const std::shared_ptr<ai::AgentTask>& task, double seconds = 60.0) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!task->finished() && std::chrono::steady_clock::now() < deadline) {
            plane.pump();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        plane.pump();
        return task->finished();
    }
};

json call(const std::string& id, const std::string& tool, json args = json::object()) {
    return json{{"id", id}, {"name", tool}, {"arguments", std::move(args)}};
}

// Whether the model was answered "success" for the call: false for a call that failed and for one never made.
bool succeeded(const fake::Rig& rig, const std::string& id) {
    const json r = rig.resultOf(id);
    return r.is_object() && r.value("success", false);
}

// What `project.diff_saved` says, without letting it change the verdict it is checked against.
bool saveWouldDiffer(app::Engine& engine) {
    return engine.compareWithSaved(app::UnrecordedChange::Report).differs;
}

} // namespace

TEST_CASE("A Create iteration whose engine agent patches the scene and sets a parameter leaves the project dirty, as soon as "
          "it has changed anything",
          "[integration][ai][claude][dirty]") {
    DirtyRig r("engine");
    r.rig.script({
        fake::Turn{"The engine agent makes the edits.",
                   {},
                   "",
                   json{{"delegations",
                         json::array({json{{"id", "toolu_E"},
                                           {"agent", "engine"},
                                           {"description", "edit the scene"},
                                           {"text", "done"},
                                           {"toolCalls",
                                            json::array({call("e1", "scene.create_node", json{{"name", "boulder"}, {"kind", "group"}}),
                                                         json{{"id", "e2"}, {"name", "parameter.set"}, {"delayMs", 2500},
                                                              {"arguments", json{{"path", "camera/fov"}, {"value", 41.25}}}}})}}})}}},
        fake::Turn{"The scene has a boulder and a wider view."},
    });
    auto task = r.plane.submit("add a boulder and widen the view");
    REQUIRE(task != nullptr);

    // The request is still running (its second call waits), and the first has changed the scene: the project is unsaved
    // now, not only once the request commits.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!succeeded(r.rig, "e1") && !task->finished() && std::chrono::steady_clock::now() < deadline) {
        r.plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(succeeded(r.rig, "e1"));
    REQUIRE_FALSE(task->finished());
    r.plane.pump();
    CHECK(r.engine.revisions().dirty());
    CHECK(saveWouldDiffer(r.engine));

    REQUIRE(r.finish(task));
    INFO("error: " << task->outcome().error);
    REQUIRE(task->state() == ai::TaskState::Completed);
    REQUIRE(succeeded(r.rig, "e2"));

    REQUIRE(saveWouldDiffer(r.engine));
    CHECK(r.engine.revisions().dirty());
    // The checks above ran the comparison; it must not have been the one to notice.
    CHECK_FALSE(r.engine.compareWithSaved(app::UnrecordedChange::Report).unrecorded);
}

TEST_CASE("Undoing a Create iteration back to the saved state clears the unsaved flag again",
          "[integration][ai][claude][dirty]") {
    DirtyRig r("undo");
    r.rig.script({
        fake::Turn{"Widening the view.", {fake::Call{"e1", "parameter.set", json{{"path", "camera/fov"}, {"value", 41.25}}}}},
        fake::Turn{"Done."},
    });
    auto task = r.plane.submit("widen the view");
    REQUIRE(r.finish(task));
    REQUIRE(task->state() == ai::TaskState::Completed);
    REQUIRE(r.engine.revisions().dirty());
    REQUIRE(r.edits.history().undoSize() == 1);
    r.edits.history().undo(r.engine);
    CHECK_FALSE(r.engine.revisions().dirty());
    CHECK_FALSE(saveWouldDiffer(r.engine));
}
