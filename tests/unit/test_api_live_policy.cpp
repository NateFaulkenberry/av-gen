// ADR-2411 (E6): the per-tool live policy. Every tool in the catalogue states a `liveShow` tier (safe, paused, never),
// the tiers are pinned here tool by tool (the UI's interim table, deleted by ADR-2418, was their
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
    {"camera.add", LiveShow::Paused},     // G-9
    {"camera.remove", LiveShow::Paused},
    {"camera.set_rig", LiveShow::Paused},
    {"camera.direct", LiveShow::Never}, // G-9 D6: a cut changes what the audience watches
    {"camera.direct_disable", LiveShow::Never},
    {"camera.direct_resume", LiveShow::Never},
    {"camera.direct_discard", LiveShow::Never},
    {"camera.set_path", LiveShow::Never},  // changes the camera the audience is watching
    {"camera.check_route", LiveShow::Paused}, // walks every instance: would stall the live frame
    {"modulation.set_depth", LiveShow::Paused},
    {"modulation.create", LiveShow::Paused},
    {"modulation.create_many", LiveShow::Paused}, // ADR-3320
    {"project.set_live_mode", LiveShow::Never},
    {"midi.add_mapping", LiveShow::Never},
    {"midi.add_key_mappings", LiveShow::Never},
    {"midi.set_mapping", LiveShow::Never},
    {"midi.remove_mapping", LiveShow::Never},
    {"midi.set_channel", LiveShow::Never},
    {"midi.remove_channel", LiveShow::Never},
    {"harmony.set", LiveShow::Never}, // ADR-3398
    {"harmony.remove", LiveShow::Never},
    {"modulation.set_route", LiveShow::Paused}, // ADR-2429
    {"modulation.remove", LiveShow::Paused},
    {"signal.create_source", LiveShow::Paused},
    {"signal.set_source", LiveShow::Paused},
    {"signal.remove_source", LiveShow::Paused},
    {"scene.set_node_transform", LiveShow::Paused},
    {"scene.set_node_visible", LiveShow::Paused},
    {"sequence.add_marker", LiveShow::Paused},
    {"sequence.add_shot", LiveShow::Paused},
    {"sequence.add_overlay", LiveShow::Paused},
    {"sequencer.add_keyframe", LiveShow::Paused},
    {"sequencer.remove_track", LiveShow::Paused},
    {"transaction.begin", LiveShow::Paused}, // except scope=values (ADR-2418), pinned below
    // ADR-2971: a group edit is an undo step that snapshots the organisation; the picture never changes, but it waits
    // for the pause like every other edit.
    {"timeline.create_group", LiveShow::Paused},
    {"timeline.delete_group", LiveShow::Paused},
    {"timeline.move", LiveShow::Paused},
    {"timeline.rename_group", LiveShow::Paused},
    {"timeline.organise", LiveShow::Paused},
    {"timeline.color_group", LiveShow::Paused}, // ADR-3013
    // Never: structural, job, project lifecycle, seek, import, and the reads that serialise the whole document.
    {"document.patch", LiveShow::Never},
    {"reference.fetch_image", LiveShow::Never}, // a web fetch competes with the live frame
    {"reference.fetch_file", LiveShow::Never},
    {"reference.fetch_texture_set", LiveShow::Never},
    {"reference.board", LiveShow::Never},       // a CPU picture
    {"footage.look", LiveShow::Never},          // ADR-3296: CPU jobs on video
    {"footage.split", LiveShow::Never},
    {"footage.read", LiveShow::Never},
    {"footage.compare", LiveShow::Never},
    {"sequencer.move_key", LiveShow::Never}, // ADR-2408
    {"sequencer.delete_key", LiveShow::Never},
    {"document.get", LiveShow::Never},
    {"document.read", LiveShow::Never},
    {"document.validate", LiveShow::Never},
    {"project.validate", LiveShow::Never},
    {"project.validate_start", LiveShow::Never}, // ADR-2443: a CPU job
    {"asset.inspect", LiveShow::Never},          // ADR-2442: a CPU job
    {"asset.preview", LiveShow::Never},          // ADR-2444: a CPU job
    {"project.diff_saved", LiveShow::Never},
    {"project.create_snapshot", LiveShow::Never},
    {"project.restore_snapshot", LiveShow::Never},
    {"project.create", LiveShow::Never},
    {"project.save", LiveShow::Never},
    {"project.save_as", LiveShow::Never},
    {"project.export", LiveShow::Never}, // ADR-3413: a CPU job that copies the project
    {"project.open", LiveShow::Never},
    {"project.close", LiveShow::Never},
    {"world.generate", LiveShow::Never},
    {"field.create", LiveShow::Never},
    {"scene.create_node", LiveShow::Never},
    {"material.set_textures", LiveShow::Never}, // a rebuild loads the new maps
    {"nav.build", LiveShow::Never}, // ADR-2225: a mesh build is a job
    {"nav.set_surface", LiveShow::Never}, // ADR-2225: an edit of the crowd block installs the crowd again
    {"nav.set_wall", LiveShow::Never},
    {"nav.remove_wall", LiveShow::Never},
    {"nav.set_portal", LiveShow::Never},
    {"nav.remove_portal", LiveShow::Never},
    {"crowd.set_group", LiveShow::Never},
    {"crowd.remove_group", LiveShow::Never},
    {"crowd.assign_nodes", LiveShow::Never},
    {"crowd.schedule", LiveShow::Never},
    {"crowd.unschedule", LiveShow::Never},
    {"crowd.get_state_at", LiveShow::Paused}, // simulates a copy of the crowd forward
    {"contact.explain", LiveShow::Paused}, // copies the project and reads the whole piece on another thread
    {"contact.query", LiveShow::Paused}, // copies the project and reads the whole piece on another thread
    {"contact.responses", LiveShow::Paused}, // copies the project and reads the whole piece on another thread
    {"contact.summary", LiveShow::Paused}, // copies the project and reads the whole piece on another thread
    {"contact.set_override", LiveShow::Never},
    {"contact.set_rule", LiveShow::Never},
    {"contact.set_surface", LiveShow::Never},
    {"contact.set_sound", LiveShow::Never},
    {"contact.set_tier", LiveShow::Never},
    {"scene.delete_node", LiveShow::Never},
    {"scene.create_water", LiveShow::Never}, // writes a sheet into the project and rebuilds the scene to draw it
    {"scene.set_water", LiveShow::Never},
    {"shader.check", LiveShow::Never},  // ADR-3186: a GPU job (compile, timed probe, preview)
    {"shader.add", LiveShow::Never},    // compiles a new pipeline for the layer
    {"shader.set", LiveShow::Never},
    {"shader.remove", LiveShow::Never},
    {"overlay.text", LiveShow::Never},
    {"overlay.shape", LiveShow::Never},
    {"overlay.picture", LiveShow::Never},
    {"overlay.remove", LiveShow::Never},
    {"look_picker.set", LiveShow::Never},
    {"look_picker.remove", LiveShow::Never},
    {"look_picker.save_favourite", LiveShow::Never},
    {"project.set_creative_direction", LiveShow::Never},   // ADR-3203: an edit of the project document, like document.patch
    {"project.write_creative_direction", LiveShow::Never}, // ADR-3203: the person's own typing and Keep
    {"project.approve", LiveShow::Never},           // ADR-3371: a change to the project's file
    {"project.withdraw_approval", LiveShow::Never}, // ADR-3371
    {"picture.crop", LiveShow::Never},              // ADR-3371: a CPU job
    {"scene.set_parent", LiveShow::Never},
    {"asset.import", LiveShow::Never},
    {"asset.set_notes", LiveShow::Never},
    {"asset.import_audio", LiveShow::Never},
    {"audio.import_stem", LiveShow::Never},
    {"project.localize_assets", LiveShow::Never}, // ADR-2791: copies files, rewrites what the project points at
    {"project.apply_fix", LiveShow::Never},       // ADR-2792
    {"audio.remove_stem", LiveShow::Never},
    {"audio.analyze_song", LiveShow::Never},
    {"audio.use_analysis", LiveShow::Never}, // ADR-3204: changes the stored analysis; a show starts no new work
    {"audio.compare_stems", LiveShow::Never},  // ADR-3200: grows with the square of the stem count, on the host thread
    {"audio.find_events", LiveShow::Never},      // ADR-3200: 30-45 ms on a five-minute song with 28 stems
    {"audio.compare_sections", LiveShow::Never}, // ADR-3200: 13 ms on the same song
    {"audio.set_feeds", LiveShow::Never},      // ADR-3200: rebuilds the beat grid and the response feed
    {"audio.apply_sections", LiveShow::Never}, // ADR-3200: rewrites the section timeline the show plays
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
    {"rehearsal.run", LiveShow::Never},
};

// The tools that change something and are still Safe, named so that adding one is a decision a reviewer sees:
// the transport policy (not the clock), closing an open gesture, cancelling a job, the editor's view mode, a timeline fold.
const std::set<std::string> kSafeAndMutating = {"look_picker.control", "transport.set_policy", "transaction.commit", "transaction.rollback",
                                                "job.cancel", "view.set_mode",
                                                "timeline.fold"}; // ADR-2971: folding is view state, no undo step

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

// ---- ADR-2418: a tier chosen by an argument ---------------------------------------------------------------------------

TEST_CASE("ADR-2418: transaction.begin is Safe for scope=values and Paused otherwise, stated in the catalogue",
          "[api][live][adr2418]") {
    const ai::ToolRegistry registry = api::makeCatalogueRegistry();
    const ai::Tool* begin = registry.find("transaction.begin");
    REQUIRE(begin != nullptr);
    const ai::ToolAnnotations& a = begin->definition.annotations;
    REQUIRE(a.liveShowWhen.size() == 1);
    const json values{{"scope", "values"}};
    const json document{{"scope", "document"}};
    CHECK(a.liveShowFor(nullptr).tier == LiveShow::Paused);
    CHECK(a.liveShowFor(&document).tier == LiveShow::Paused);
    CHECK(a.liveShowFor(&values).tier == LiveShow::Safe);
    CHECK(a.liveShowFor(&values).why.empty());
    CHECK(a.liveShowFor(nullptr).why == "opening a gesture snapshots the whole document");
    const json published = a.toJson();
    REQUIRE(published.at("liveShowWhen").size() == 1);
    CHECK(published.at("liveShowWhen")[0] == json{{"argument", "scope"}, {"equals", "values"}, {"liveShow", "safe"}});
    // Only transaction.begin has a clause today: the policy reads the catalogue, and names no tool.
    for (const ai::Tool* tool : registry.all()) {
        INFO(tool->definition.name);
        CHECK((tool->definition.name == "transaction.begin") == !tool->definition.annotations.liveShowWhen.empty());
    }
}

TEST_CASE("ADR-2418: a values gesture begins, commits and rolls back during a show; a full begin is refused",
          "[api][session][live][adr2418]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(helixScene()).has_value());
    api::LocalHost host(engine);
    host.setShowPredicate([] { return true; }, [] { return std::optional<double>(12.5); });
    const auto session = [&host](api::ClientKind kind) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "k", "1"};
        o.policy = api::HostPolicy::Live;
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        (*s)->pump();
        return std::move(*s);
    };
    const char* path = "scene/volumeDensity";
    const json valuesBegin{{"label", "drag"}, {"scope", "values"}, {"parameters", json::array({path})}};
    const auto base = [&] { return engine.params().find(path)->baseComponent(0); };

    for (const api::ClientKind kind : {api::ClientKind::Studio, api::ClientKind::StudioAgent}) {
        const bool isStudio = kind == api::ClientKind::Studio;
        INFO(std::string(isStudio ? "Studio" : "the assistant"));
        auto s = session(kind);
        const float before = base();

        { // a values gesture begins, commits and rolls back
            for (const char* ending : {"transaction.commit", "transaction.rollback"}) {
                INFO(ending);
                const api::CallResult begun = s->call("transaction.begin", valuesBegin);
                REQUIRE(begun.success);
                CHECK(begun.result.at("scope") == "values");
                const api::CallResult closed = s->call(ending, json{{"id", begun.result.at("id")}});
                REQUIRE(closed.success);
                CHECK(base() == before);
            }
        }
        { // a full begin: Studio's own session is exempt, the assistant is refused
            const api::CallResult r = s->call("transaction.begin", json{{"label", "full"}});
            if (isStudio) {
                REQUIRE(r.success);
                REQUIRE(s->call("transaction.rollback", json{{"id", r.result.at("id")}}).success);
            } else {
                REQUIRE_FALSE(r.success);
                CHECK(r.error->code == ai::ToolErrorCode::Busy);
                CHECK(r.error->details.at("liveShow") == "paused");
                CHECK(r.error->details.at("retryAfterMs") == 12500);
                CHECK_FALSE(s->availability("transaction.begin").available);
            }
            const api::CallResult explicitDocument =
                s->call("transaction.begin", json{{"label", "full"}, {"scope", "document"}});
            CHECK(explicitDocument.success == isStudio);
            if (explicitDocument.success) {
                REQUIRE(s->call("transaction.rollback", json{{"id", explicitDocument.result.at("id")}}).success);
            }
        }
        { // the tools a values gesture wraps follow their own tiers
            const api::CallResult begun = s->call("transaction.begin", valuesBegin);
            REQUIRE(begun.success);
            api::CallOptions in;
            in.transaction = begun.result.at("id").get<std::string>();
            const api::CallResult set = s->call("parameter.set", json{{"path", path}, {"value", 0.77}}, in);
            if (isStudio) {
                REQUIRE(set.success);
                CHECK(base() == 0.77f);
            } else {
                REQUIRE_FALSE(set.success);
                CHECK(set.error->code == ai::ToolErrorCode::Busy);
                CHECK(set.error->details.at("liveShow") == "paused");
                CHECK(base() == before);
            }
            REQUIRE(s->call("transaction.rollback", json{{"id", in.transaction}}).success);
            CHECK(base() == before);
        }
    }
}
