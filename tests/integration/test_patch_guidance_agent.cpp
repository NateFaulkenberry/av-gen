// ADR-2684: the owner's request of 13 Dec end to end. "Make a basic test scene with a light that casts shadows, some
// clouds and volumetric light", played by the fake `claude` (tests/tools/fake_claude.cpp) through Studio's real
// control plane, relay and tools. The scripted model makes each of the owner's five wrong guesses once, and its next
// call reads the refusal (`${<call>:<pointer>}`) and applies what it says, as a model reading the error would. Every
// corrected patch succeeds, and the scene ends with the light, the clouds and the volumetric light. No account, no
// network: the fake plays the model.

#include "ai/control_plane.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "integration/fake_claude_rig.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <thread>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

json add(const std::string& path, json value) {
    return json{{"document", "scene"}, {"patch", json::array({{{"op", "add"}, {"path", path}, {"value", std::move(value)}}})}};
}

// A patch whose path and value both come from call `id`'s refusal: its first finding's example.
json addExampleOf(const std::string& id) {
    return add("${" + id + ":/error/details/findings/0/example/pointer}",
               json("${" + id + ":/error/details/findings/0/example/value}"));
}

} // namespace

TEST_CASE("A basic test scene: each wrong key is refused with its correction, and the corrected patch lands",
          "[integration][ai][claude][guidance][adr2684]") {
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    fake::Rig rig;
    ai::ControlPlane plane{engine, &jobs};
    app::EditSystem edits;
    auto sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, plane.transactionSink());
    plane.setTransactionSink(sink.get());
    rig.apply(plane, "acc-a");
    REQUIRE(engine.loadComposition(fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "helix" / "helix.scene.json").has_value());
    REQUIRE(engine.composition()->toJson().contains("environment"));

    const json lobes = json::array({json{{"center", {0, 40, -120}}, {"radius", 20}}});
    rig.script({
        // 1. castShadow -> didYouMean castsShadow.
        fake::Turn{"Adding a key light.",
                   {fake::Call{"c1", "document.patch",
                               add("/lights", json::array({json{{"name", "key"}, {"type", "directional"},
                                                                {"castShadow", true}, {"volumetric", 1.0}}}))}}},
        fake::Turn{"",
                   {fake::Call{"c2", "document.patch",
                               add("/lights", json::array({json{{"name", "key"}, {"type", "directional"},
                                                                {"${c1:/error/details/findings/0/didYouMean/0}", true},
                                                                {"volumetric", 1.0}}}))}}},
        // 2 and 3. clouds under environment, then under sky -> elsewhere /clouds. 4. no lobes -> the example.
        fake::Turn{"Clouds.", {fake::Call{"c3", "document.patch", add("/environment/clouds", json{{"coverage", 0.5}})}}},
        fake::Turn{"", {fake::Call{"c4", "document.patch", add("/environment/sky", json{{"clouds", {{"coverage", 0.5}}}})}}},
        fake::Turn{"", {fake::Call{"c5", "document.patch", add("${c4:/error/details/findings/0/elsewhere/0}", json::object())}}},
        // 5. a lobe as center/radius -> the shape and the example.
        fake::Turn{"", {fake::Call{"c6", "document.patch", add("/clouds", json{{"lobes", lobes}})}}},
        fake::Turn{"", {fake::Call{"c7", "document.patch", addExampleOf("c6")}}},
        // 6. /volumetric -> environment.volumetricLight, with its example.
        fake::Turn{"Volumetric light.", {fake::Call{"c8", "document.patch", add("/volumetric", json{{"enabled", true}})}}},
        fake::Turn{"", {fake::Call{"c9", "document.patch", addExampleOf("c8")}}},
        fake::Turn{"A floor-less test scene: a shadow-casting key light, clouds and volumetric light."},
    });
    auto task = plane.submit("make a basic test scene with a light that casts shadows, some clouds and volumetric light");
    REQUIRE(task != nullptr);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!task->finished() && std::chrono::steady_clock::now() < deadline) {
        plane.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    plane.pump();
    INFO("error: " << task->outcome().error);
    REQUIRE(task->state() == ai::TaskState::Completed);

    const auto failed = [&](const std::string& id) { return rig.resultOf(id).value("success", true) == false; };
    const auto finding = [&](const std::string& id) {
        return rig.resultOf(id).at("error").at("details").at("findings").at(0);
    };
    // Each wrong guess was refused, with its correction in the finding.
    REQUIRE(failed("c1"));
    CHECK(finding("c1").at("didYouMean").at(0) == "castsShadow");
    REQUIRE(failed("c3"));
    CHECK(finding("c3").at("elsewhere").at(0) == "/clouds");
    REQUIRE(failed("c4"));
    CHECK(finding("c4").at("elsewhere").at(0) == "/clouds");
    REQUIRE(failed("c5"));
    CHECK(finding("c5").at("code") == "scene.parse");
    CHECK(finding("c5").at("example").at("pointer") == "/clouds");
    REQUIRE(failed("c6"));
    CHECK(finding("c6").at("message").get<std::string>().starts_with("clouds: a lobe needs 'c' (center) and 'r'"));
    REQUIRE(failed("c8"));
    CHECK(finding("c8").at("example").at("pointer") == "/environment/volumetricLight");
    // And each correction, written from the refusal, landed.
    for (const char* id : {"c2", "c7", "c9"}) {
        INFO(id << ": " << rig.resultOf(id).dump().substr(0, 1500));
        CHECK(rig.resultOf(id).value("success", false) == true);
    }
    // The arguments the model sent were the refusal's own words.
    for (const json& r : rig.records("tool_result")) {
        if (r.value("id", "") == "c2") {
            CHECK(r.at("arguments").at("patch").at(0).at("value").at(0).contains("castsShadow"));
        }
    }

    const json doc = engine.composition()->toJson();
    CHECK(doc.at("lights").at(0).at("castsShadow") == true);
    CHECK(doc.at("clouds").at("lobes").size() >= 1);
    CHECK(doc.at("environment").at("volumetricLight").at("enabled") == true);
    // One request, one undo.
    CHECK(edits.history().undoSize() == 1);
    plane.shutdown();
}
