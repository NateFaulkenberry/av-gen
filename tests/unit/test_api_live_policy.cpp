// ADR-2411 (E6): the per-tool live policy. Every tool in the catalogue states a `liveShow` tier (safe, paused, never),
// the tiers are pinned here tool by tool (the UI's interim table, `kLiveTierByName` on ui/114-e-kit, was their
// specification), and a live host enforces them on every client but Studio's own.

#include "ai/tool_api.hpp"
#include "api/describe.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <map>
#include <set>
#include <string>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json"; }

using ai::LiveShow;

// Every tool that is not Safe, by name. A tool added to the catalogue is Safe-by-reading, Safe-by-name below, or here.
const std::map<std::string, LiveShow> kHeldDuringShow = {
    // Paused: changes the picture, and costs a whole-document snapshot at the start of a gesture until E40.
    {"parameter.set", LiveShow::Paused},
    {"parameter.reset", LiveShow::Paused},
    {"environment.set", LiveShow::Paused},
    {"camera.set", LiveShow::Paused},
    {"camera.frame_node", LiveShow::Paused},
    {"modulation.set_depth", LiveShow::Paused},
    {"modulation.create", LiveShow::Paused},
    {"modulation.remove", LiveShow::Paused},
    {"scene.set_node_transform", LiveShow::Paused},
    {"scene.set_node_visible", LiveShow::Paused},
    {"sequence.add_marker", LiveShow::Paused},
    {"sequence.add_shot", LiveShow::Paused},
    {"sequence.add_overlay", LiveShow::Paused},
    {"sequencer.add_keyframe", LiveShow::Paused},
    {"sequencer.remove_track", LiveShow::Paused},
    {"transaction.begin", LiveShow::Paused},
    // Never: structural, job, project lifecycle, seek, import, and the reads that serialise the whole document.
    {"document.patch", LiveShow::Never},
    {"sequencer.move_key", LiveShow::Never}, // ADR-2408
    {"sequencer.delete_key", LiveShow::Never},
    {"document.get", LiveShow::Never},
    {"document.validate", LiveShow::Never},
    {"project.validate", LiveShow::Never},
    {"project.diff_saved", LiveShow::Never},
    {"project.create_snapshot", LiveShow::Never},
    {"project.restore_snapshot", LiveShow::Never},
    {"project.create", LiveShow::Never},
    {"project.save", LiveShow::Never},
    {"project.save_as", LiveShow::Never},
    {"project.open", LiveShow::Never},
    {"project.close", LiveShow::Never},
    {"world.generate", LiveShow::Never},
    {"field.create", LiveShow::Never},
    {"scene.create_node", LiveShow::Never},
    {"scene.delete_node", LiveShow::Never},
    {"scene.set_parent", LiveShow::Never},
    {"asset.import", LiveShow::Never},
    {"asset.import_audio", LiveShow::Never},
    {"audio.import_stem", LiveShow::Never},
    {"audio.remove_stem", LiveShow::Never},
    {"sequencer.set_playhead", LiveShow::Never},
    {"transport.step", LiveShow::Never},
    {"performance.set_live_quality", LiveShow::Never},
    {"performance.profile_scene", LiveShow::Never},
    {"performance.optimize_scene", LiveShow::Never},
    {"performance.apply_low_risk_optimizations", LiveShow::Never},
    {"performance.benchmark_before_after", LiveShow::Never},
    {"director.record_plan", LiveShow::Never},
    {"director.evaluate", LiveShow::Never},
    {"render.capture", LiveShow::Never},
    {"render.start", LiveShow::Never},
    {"render.coverage", LiveShow::Never},
};

// The tools that change something and are still Safe, named so that adding one is a decision a reviewer sees:
// the transport policy (not the clock), closing an open gesture, cancelling a job, the editor's view mode.
const std::set<std::string> kSafeAndMutating = {"transport.set_policy", "transaction.commit", "transaction.rollback",
                                                "job.cancel", "view.set_mode"};

} // namespace

TEST_CASE("E6: every tool states a liveShow tier, and a mutating tool is Safe only when this test names it",
          "[api][live][adr2411]") {
    const ai::ToolRegistry registry = api::makeCatalogueRegistry();
    std::set<std::string> seen;
    for (const ai::Tool* tool : registry.all()) {
        const std::string& name = tool->definition.name;
        const ai::ToolAnnotations& a = tool->definition.annotations;
        INFO(name);
        REQUIRE(a.liveShow.has_value());
        seen.insert(name);
        if (const auto it = kHeldDuringShow.find(name); it != kHeldDuringShow.end()) {
            CHECK(*a.liveShow == it->second);
            CHECK_FALSE(a.liveShowWhy.empty());
        } else {
            CHECK(*a.liveShow == LiveShow::Safe);
            CHECK(a.liveShowWhy.empty());
            if (!a.readOnly) {
                CHECK(kSafeAndMutating.contains(name));
            }
        }
        // The published catalogue carries the tier.
        CHECK(a.toJson().at("liveShow") == ai::liveShowName(*a.liveShow));
    }
    // The tables name only tools that exist, so a rename cannot leave a stale row behind.
    for (const auto& [name, tier] : kHeldDuringShow) {
        INFO(name);
        CHECK(seen.contains(name));
    }
    for (const std::string& name : kSafeAndMutating) {
        INFO(name);
        CHECK(seen.contains(name));
    }
}

TEST_CASE("E6: a live host holds Paused and Never tools for a client other than Studio's, and never queues them",
          "[api][session][live][adr2411]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    bool show = true;
    host.setShowPredicate([&show] { return show; }, [] { return std::optional<double>(12.5); });
    const auto session = [&host](api::ClientKind kind) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "k", "1"};
        o.policy = api::HostPolicy::Live;
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        (*s)->pump();
        return std::move(*s);
    };
    auto external = session(api::ClientKind::Mcp);

    SECTION("Paused: BUSY with retryAfterMs") {
        const api::CallResult r = external->call("camera.set", json::object());
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
        CHECK(r.error->details.at("liveShow") == "paused");
        CHECK(r.error->details.at("retryAfterMs") == 12500);
        CHECK_FALSE(external->availability("parameter.set").available);
    }
    SECTION("Never: BUSY, waits for the show to stop") {
        const api::CallResult r = external->call("sequencer.set_playhead", json{{"seconds", 1.0}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
        CHECK(r.error->details.at("liveShow") == "never");
        CHECK(r.error->recovery.find("waits for the show to stop") != std::string::npos);
        CHECK_FALSE(external->availability("document.get").available);
    }
    SECTION("Safe tools and reads run") {
        CHECK(external->availability("scene.get_summary").available);
        CHECK(external->availability("transport.set_policy").available);
        CHECK(external->availability("job.cancel").available);
        CHECK(external->call("session.info", json::object()).success);
    }
    SECTION("With no show running nothing is held") {
        show = false;
        CHECK(external->availability("parameter.set").available);
        CHECK(external->availability("sequencer.set_playhead").available);
    }
    SECTION("Studio's own operator session is exempt (the UI gates its own controls until F-12)") {
        auto person = session(api::ClientKind::Studio);
        CHECK(person->availability("parameter.set").available);
        CHECK(person->availability("sequencer.set_playhead").available);
    }
}
