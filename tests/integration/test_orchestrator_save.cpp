// The orchestrator may save the project (`project.save`); the engine and art agents may not, and nobody may Save As: a
// path is the person's choice. Played by the fake `claude` through the real bridge, so what is offered is what the model
// would be offered.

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
#include <fstream>
#include <thread>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct SaveRig {
    fs::path dir;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    static fs::path freshDir(const std::string& name) {
        const fs::path d = fs::temp_directory_path() / ("avgen_osave_" + name + "_" + std::to_string(::getpid()));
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
    explicit SaveRig(const std::string& name) : dir(freshDir(name)), plane(engine, &jobs, optionsWith(dir)) {
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        plane.setTransactionSink(sink.get());
        edits.attach(&engine);
        rig.apply(plane, "acc-a");
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
        plane.session().pump();
        REQUIRE(engine.saveProject(dir / "p.json").has_value());
    }
    ~SaveRig() {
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
    [[nodiscard]] std::string projectText() const {
        std::ifstream in(dir / "p.json");
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
};

// Whether the model was answered "success" for the call: false for a call that failed and for one never offered.
bool succeeded(const fake::Rig& rig, const std::string& id) {
    const json r = rig.resultOf(id);
    return r.is_object() && r.value("success", false);
}

json call(const std::string& id, const std::string& tool, json args = json::object()) {
    return json{{"id", id}, {"name", tool}, {"arguments", std::move(args)}};
}

} // namespace

TEST_CASE("The orchestrator saves the project when it is asked to, and the project is clean after the request",
          "[integration][ai][claude][save]") {
    SaveRig r("orch");
    r.rig.script({
        fake::Turn{"Widening the view and saving.",
                   {fake::Call{"s1", "parameter.set", json{{"path", "camera/fov"}, {"value", 41.25}}},
                    fake::Call{"s2", "project.save"}}},
        fake::Turn{"Saved."},
    });
    auto task = r.plane.submit("widen the view and save the project");
    REQUIRE(r.finish(task));
    INFO("error: " << task->outcome().error);
    REQUIRE(task->state() == ai::TaskState::Completed);
    REQUIRE(succeeded(r.rig, "s1"));
    INFO(r.rig.resultOf("s2").dump());
    REQUIRE(succeeded(r.rig, "s2"));
    CHECK(r.projectText().find("41.25") != std::string::npos);
    // The request's own entry in the undo history does not make a project that was just saved look edited again.
    CHECK_FALSE(r.engine.revisions().dirty());
}

TEST_CASE("The engine agent and the art agent cannot save; nobody can Save As", "[integration][ai][claude][save]") {
    SaveRig r("agents");
    r.rig.script({
        fake::Turn{"Handing it over.",
                   {fake::Call{"o1", "project.save_as", json{{"path", (r.dir / "other" / "other.json").string()}}}},
                   "",
                   json{{"delegations",
                         json::array({json{{"id", "toolu_E"},
                                           {"agent", "engine"},
                                           {"description", "edit and try to save"},
                                           {"text", "done"},
                                           {"toolCalls", json::array({call("e1", "parameter.set", json{{"path", "camera/fov"}, {"value", 41.25}}),
                                                                      call("e2", "project.save"),
                                                                      call("e3", "project.save_as", json{{"path", (r.dir / "other" / "other.json").string()}})})}},
                                      json{{"id", "toolu_A"},
                                           {"agent", "art"},
                                           {"description", "try to save"},
                                           {"text", "done"},
                                           {"toolCalls", json::array({call("a1", "project.save")})}}})}}},
        fake::Turn{"Done."},
    });
    auto task = r.plane.submit("edit, and see who can save");
    REQUIRE(r.finish(task));
    REQUIRE(task->state() == ai::TaskState::Completed);
    REQUIRE(succeeded(r.rig, "e1"));
    CHECK_FALSE(succeeded(r.rig, "e2"));
    CHECK_FALSE(succeeded(r.rig, "e3"));
    CHECK_FALSE(succeeded(r.rig, "a1"));
    CHECK_FALSE(succeeded(r.rig, "o1"));
    CHECK_FALSE(fs::exists(r.dir / "other"));
    CHECK(r.projectText().find("41.25") == std::string::npos);
    // The edit stands, unsaved.
    CHECK(r.engine.revisions().dirty());
}
