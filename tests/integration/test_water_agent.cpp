// An agent can make a pond (ADR-3171): the fake `claude` plays an engine agent that calls scene.create_water through the
// real bridge, under the engine role's permissions and Studio's edit history. The pond is a node with engine water in it,
// the project is unsaved from that call, one undo takes the pond back, and the capability list no longer says water is
// out of reach. The model that told a person "the engine has no real water surface" had read that sentence there.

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
#include <thread>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct PondRig {
    fs::path dir;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    static fs::path freshDir() {
        const fs::path d = fs::temp_directory_path() / ("avgen_pond_" + std::to_string(::getpid()));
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
    PondRig() : dir(freshDir()), plane(engine, &jobs, optionsWith(dir)) {
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
        sink->setAuthor("Claude");
        plane.setTransactionSink(sink.get());
        rig.apply(plane, "acc-a");
        REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json").has_value());
        plane.session().pump();
        REQUIRE(engine.saveProject(dir / "p.json").has_value());
        edits.attach(&engine);
    }
    ~PondRig() {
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

} // namespace

TEST_CASE("an engine agent asked for a pond makes real water, in one undoable step", "[integration][ai][claude][water-tools]") {
    PondRig r;
    r.rig.script({
        fake::Turn{"The engine agent lays the pond in the clearing.",
                   {},
                   "",
                   json{{"delegations",
                         json::array({json{{"id", "toolu_W"},
                                           {"agent", "engine"},
                                           {"description", "a pond in the clearing"},
                                           {"text", "done"},
                                           {"toolCalls",
                                            json::array({json{{"id", "w1"}, {"name", "scene.create_water"},
                                                              {"arguments", json{{"name", "pond"},
                                                                                 {"ellipse", {{"center", {2.0, 3.0}}, {"size", {8.0, 5.0}}}},
                                                                                 {"level", 0.1},
                                                                                 {"look", "pond"}}}},
                                                         json{{"id", "w2"}, {"name", "scene.get_node"},
                                                              {"arguments", json{{"name", "pond"}}}}})}}})}}},
        fake::Turn{"There is a pond in the clearing."},
    });
    auto task = r.plane.submit("add a pond in the clearing");
    REQUIRE(task != nullptr);
    REQUIRE(r.finish(task));
    INFO("error: " << task->outcome().error);
    REQUIRE(task->state() == ai::TaskState::Completed);

    const json made = r.rig.resultOf("w1");
    REQUIRE(made.is_object());
    INFO(made.dump());
    CHECK(made.value("success", false));
    const json got = r.rig.resultOf("w2");
    REQUIRE(got.value("success", false));
    CHECK(got.dump().find("\"water\"") != std::string::npos); // the material is reported as water

    REQUIRE(r.engine.composition()->findNode("pond") != nullptr);
    CHECK(r.engine.composition()->findNode("pond")->waterMaterials.size() == 1);
    CHECK(r.engine.revisions().dirty());
    CHECK(fs::exists(r.dir / "assets" / "water" / "pond.glb"));
    REQUIRE(r.edits.history().undoSize() == 1);
    r.edits.history().undo(r.engine);
    CHECK(r.engine.composition()->findNode("pond") == nullptr);
    CHECK_FALSE(r.engine.revisions().dirty());
}

TEST_CASE("the capability list says water can be placed", "[integration][ai][water-tools]") {
    PondRig r;
    const auto caps = r.plane.session().call("capability.list", json::object());
    REQUIRE(caps.success);
    bool seen = false;
    for (const json& d : caps.result.at("domains")) {
        if (d.at("id") == "water") {
            seen = true;
            CHECK(d.at("supported").get<bool>());
            CHECK(d.dump().find("scene.create_water") != std::string::npos);
            CHECK(d.dump().find("Not exposed in this pass") == std::string::npos);
        }
    }
    CHECK(seen);
}
