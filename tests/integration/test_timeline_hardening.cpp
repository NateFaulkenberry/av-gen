// ADR-3020: grouping the timeline changes how it is shown and nothing that plays. A project with groups (nested,
// coloured and locked), folds, a track height and the flat view plays frame for frame what the same project without
// them plays, bakes the same timeline, and saves the same file but for its two keys of organisation. Neon Dreams, the
// largest real cast, round-trips the same way when its generated scene is present.
//
// ADR-3050: the same holds with parameter animation tracks and modulation routes in the groups and in their sections.

#include "app/engine.hpp"
#include "core/time.hpp"
#include "seq/sequence.hpp"
#include "app/timeline_items.hpp"
#include "seq/timeline_organise.hpp"
#include "support/generated_input.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path scratch(const std::string& name) {
    const fs::path dir = testsupport::processTempDir() / ("tl_hardening_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

// Six orbs a sequence moves, shows and hides: no asset file needed.
fs::path writeStage(const fs::path& dir) {
    const fs::path path = dir / "stage.json";
    json nodes = json::array();
    for (int i = 0; i < 6; ++i) {
        nodes.push_back(json{{"name", "orb" + std::to_string(i)}, {"kind", "orb"}, {"position", {i * 2.0, 0.0, 0.0}},
                             {"scale", {0.3, 0.3, 0.3}}});
    }
    std::ofstream(path) << json{{"format", "avgen-scene"},
                                {"version", 1},
                                {"name", "stage"},
                                {"camera", {{"mode", 1}, {"position", {0, 4, 14}}, {"target", {0, 1, 0}}}},
                                {"nodes", nodes}}
                               .dump(1);
    return path;
}

seq::Sequence piece() {
    seq::Sequence s;
    s.name = "groups";
    for (int i = 0; i < 6; ++i) {
        seq::Actor a;
        a.id = (i < 3 ? "dancer_" : "walker_") + std::to_string(i);
        a.node = "orb" + std::to_string(i);
        a.keys.push_back(seq::ActorKey{.timeSeconds = 0.0, .position = {i * 2.0f, 0.0f, 0.0f}});
        a.keys.push_back(seq::ActorKey{.timeSeconds = 4.0 + i, .position = {i * 2.0f, 1.0f + i, -3.0f}});
        a.keys.push_back(seq::ActorKey{.timeSeconds = 12.0, .position = {-i * 1.0f, 0.0f, 2.0f}});
        a.clips.push_back(seq::ClipCue{.timeSeconds = 1.0 + i, .clip = "Walk"});
        a.visible = i != 5; // one hidden track: hiding is a sequence edit, and grouping must not undo it
        s.actors.push_back(std::move(a));
    }
    return s;
}

// What the film reads at one instant: every value the sequence writes, and where each orb is.
std::vector<float> stateAt(app::Engine& engine, double seconds, std::uint64_t frame) {
    FixedStepClock clock(60.0, seconds);
    FrameTime time = clock.tick();
    time.frameIndex = frame;
    engine.seekSeconds(seconds);
    engine.update(time);
    std::vector<float> out;
    std::vector<std::string> paths = engine.sequenceTargets();
    paths.insert(paths.end(), {"camera/fov", "nodes/orb2/scale", "nodes/orb4/scale"}); // the authored track and routes
    for (const std::string& path : paths) {
        if (const params::IParameter* p = engine.params().find(path)) {
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                out.push_back(p->finalComponent(c));
            }
        }
    }
    for (const auto& e : engine.scene().entities) {
        out.push_back(e.transform.position.x);
        out.push_back(e.transform.position.y);
        out.push_back(e.transform.position.z);
        out.push_back(e.visible ? 1.0f : 0.0f);
    }
    return out;
}

json readJson(const fs::path& p) {
    std::ifstream in(p);
    return json::parse(in);
}

// Everything a project file says but its organisation.
json withoutOrganisation(json doc) {
    doc.erase("timelineGroups");
    if (doc.contains("editor") && doc["editor"].is_object()) {
        doc["editor"].erase("timeline");
        if (doc["editor"].empty()) {
            doc.erase("editor");
        }
    }
    return doc;
}

// ADR-3050: an authored parameter track and two routes, which the organisation below groups and leaves in a section.
void addItems(json& doc) {
    json track{{"target", "camera/fov"},
               {"keys", json::array({json{{"time", 0.0}, {"value", json::array({50.0})}},
                                     json{{"time", 6.0}, {"value", json::array({30.0})}}})}};
    if (!doc.contains("timeline") || !doc["timeline"].is_object()) {
        doc["timeline"] = json{{"enabled", true}, {"tracks", json::array()}};
    }
    doc["timeline"]["tracks"].push_back(track);
    doc["routes"] = json::array({json{{"source", "audio.bass"}, {"target", "nodes/orb2/scale"}, {"amount", 0.5}},
                                 json{{"source", "audio.mid"}, {"target", "nodes/orb4/scale"}, {"amount", 0.25}}});
}

// Organisation the way the panel leaves it: Dancers (Blue, locked) holding Lead, the rest of the walkers in Walkers;
// the camera's track and the bass route in Lead, the mid route left in its section, which is open.
void organise(json& doc) {
    doc["timelineGroups"] = json{
        {"version", 1},
        {"root", json::array({json{{"group", "d0000001"}}, json{{"group", "w0000001"}}})},
        {"groups",
         json{{"d0000001", json{{"name", "Dancers"}, {"color", "#6f8fb5"}, {"locked", true},
                                {"children", json::array({json{{"group", "d0000002"}}, json{{"actor", "dancer_2"}}})}}},
              {"d0000002", json{{"name", "Lead"},
                                {"children", json::array({json{{"actor", "dancer_0"}}, json{{"actor", "dancer_1"}},
                                                          json{{"param", "camera/fov"}},
                                                          json{{"route", "audio.bass>nodes/orb2/scale"}}})}}},
              {"w0000001", json{{"name", "Walkers"},
                                {"color", "#7fa37a"},
                                {"children", json::array({json{{"actor", "walker_3"}}, json{{"actor", "walker_4"}},
                                                          json{{"actor", "walker_5"}}})}}}}}};
    doc["editor"]["timeline"] = json{{"collapsed", json::array({"d0000002", "w0000001"})},
                                     {"density", "compact"},
                                     {"trackDensity", json{{"walker_4", "expanded"}}},
                                     {"flat", true},
                                     {"open", json::array({"@routes"})}};
}

} // namespace

TEST_CASE("Grouping a timeline changes nothing that plays: the same bake and the same frames", "[timeline-hardening]") {
    const fs::path dir = scratch("playback");
    const fs::path plain = dir / "plain.json";
    const fs::path grouped = dir / "grouped.json";
    {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadFile(writeStage(dir)).has_value());
        REQUIRE(engine.setSequence(piece()).has_value());
        REQUIRE(engine.saveProject(plain).has_value());
    }
    json doc = readJson(plain);
    CHECK_FALSE(doc.contains("timelineGroups"));
    addItems(doc);
    std::ofstream(plain) << doc.dump(1);
    organise(doc);
    std::ofstream(grouped) << doc.dump(1);

    app::Engine a(app::EngineMode::Offline);
    app::Engine b(app::EngineMode::Offline);
    REQUIRE(a.loadProject(plain).has_value());
    REQUIRE(b.loadProject(grouped).has_value());
    REQUIRE(b.timelineGroups().groups.size() == 3);
    REQUIRE(b.timelineGroups().find("d0000001")->locked);
    REQUIRE(b.timelineCollapsed().size() == 2);
    REQUIRE(b.timelineView().flat);
    REQUIRE(b.timelineView().open == std::vector<std::string>{"@routes"});
    // The rows the organisation names exist: the authored track and both routes are rows of their own.
    const app::TimelineItems items = app::timelineItems(b);
    CHECK(items.paramKeys == std::vector<std::string>{"camera/fov"});
    CHECK(items.routeKeys == std::vector<std::string>{"audio.bass>nodes/orb2/scale", "audio.mid>nodes/orb4/scale"});
    CHECK(a.modulator().routes().size() == b.modulator().routes().size());

    CHECK(a.sequence().toJson() == b.sequence().toJson());
    CHECK(a.timeline().toJson() == b.timeline().toJson());
    CHECK(a.sequenceTargets() == b.sequenceTargets());
    REQUIRE_FALSE(a.sequenceTargets().empty());

    // Played forward a frame at a time, and then reached by jumps in an order no playback makes.
    std::uint64_t frame = 0;
    for (double t = 0.0; t <= 14.0; t += 0.25, ++frame) {
        INFO("t = " << t);
        CHECK(stateAt(a, t, frame) == stateAt(b, t, frame));
    }
    for (double t : {11.5, 2.0, 7.25, 0.0, 13.0}) {
        INFO("jump to " << t);
        CHECK(stateAt(a, t, ++frame) == stateAt(b, t, frame));
    }

    // Saved again, the files differ only in the organisation; the plain one gains none.
    const fs::path plainAgain = dir / "plain-again.json";
    const fs::path groupedAgain = dir / "grouped-again.json";
    REQUIRE(a.saveProject(plainAgain).has_value());
    REQUIRE(b.saveProject(groupedAgain).has_value());
    const json p = readJson(plainAgain);
    const json g = readJson(groupedAgain);
    CHECK_FALSE(p.contains("timelineGroups"));
    CHECK(g["timelineGroups"] == doc["timelineGroups"]);
    CHECK(g["editor"]["timeline"] == doc["editor"]["timeline"]);
    CHECK(withoutOrganisation(p) == withoutOrganisation(g));
    CHECK(g["routes"].size() == 2);
    fs::remove_all(dir);
}

TEST_CASE("Neon Dreams keeps its sequence and bake with groups, and saves them back", "[timeline-hardening][neon][generated]") {
    AVGEN_REQUIRE_NEON_DREAMS();
    const fs::path dir = scratch("neon");
    const fs::path plain = dir / "nd.json";
    const fs::path grouped = dir / "nd-groups.json";
    app::Engine a(app::EngineMode::Offline);
    REQUIRE(a.loadProject(testsupport::generatedInput("examples/neon-dreams/scene/neon-dreams.json")).has_value());
    REQUIRE(a.sequence().actors.size() > 100);
    REQUIRE(a.saveProject(plain).has_value());

    // Every actor in a group named for its id's first word, top-level groups coloured, the first one locked and folded.
    json doc = readJson(plain);
    json groups = json::object();
    json root = json::array();
    std::map<std::string, std::string> idOf;
    for (const auto& actor : a.sequence().actors) {
        const std::string stem = actor.id.substr(0, actor.id.find('_'));
        auto [it, made] = idOf.try_emplace(stem, "");
        if (made) {
            char id[9];
            std::snprintf(id, sizeof id, "%08zx", idOf.size());
            it->second = id;
            groups[it->second] = json{{"name", stem}, {"color", "#b58f6f"}, {"children", json::array()}};
            root.push_back(json{{"group", it->second}});
        }
        groups[it->second]["children"].push_back(json{{"actor", actor.id}});
    }
    groups[root[0]["group"].get<std::string>()]["locked"] = true;
    doc["timelineGroups"] = json{{"version", 1}, {"root", root}, {"groups", groups}};
    // ADR-3050: every parameter track and route too, by the organising pass's default rules.
    const app::TimelineItems items = app::timelineItems(a);
    REQUIRE(items.paramKeys.size() > 100);
    REQUIRE(items.routeKeys.size() > 50);
    std::vector<std::string> actorIds;
    for (const auto& actor : a.sequence().actors) {
        actorIds.push_back(actor.id);
    }
    const seq::TrackIds tracks = items.ids(actorIds);
    const auto organised = seq::TimelineGroups::fromJson(doc["timelineGroups"]);
    REQUIRE(organised.has_value());
    const auto outcome = seq::applyOrganisePlan(
        *organised, tracks, seq::defaultItemPlan(*organised, tracks, items.paramKeys, items.routeKeys), 1);
    REQUIRE(outcome.has_value());
    CHECK(outcome->skipped.empty());
    CHECK(outcome->placed.size() == items.paramKeys.size() + items.routeKeys.size());
    doc["timelineGroups"] = outcome->groups.toJson();
    doc["editor"]["timeline"] = json{{"collapsed", json::array({root[0]["group"]})},
                                     {"density", "expanded"},
                                     {"open", json::array({"@params", "@routes"})}};
    std::ofstream(grouped) << doc.dump(1);

    app::Engine b(app::EngineMode::Offline);
    REQUIRE(b.loadProject(grouped).has_value());
    REQUIRE(b.timelineGroups().groups.size() == outcome->groups.groups.size());
    CHECK(a.sequence().toJson() == b.sequence().toJson());
    CHECK(a.timeline().toJson() == b.timeline().toJson());
    // Every parameter track and route is listed, so no section is drawn, and each one exists.
    std::vector<std::string> ids;
    for (const auto& actor : b.sequence().actors) {
        ids.push_back(actor.id);
    }
    const app::TimelineItems itemsB = app::timelineItems(b);
    for (const seq::GroupRow& row : seq::groupRows(b.timelineGroups(), itemsB.ids(ids), {}, b.timelineView().open)) {
        CHECK(row.kind != seq::GroupRow::Kind::Section);
    }
    CHECK(itemsB == items);

    const fs::path again = dir / "nd-groups-again.json";
    REQUIRE(b.saveProject(again).has_value());
    const json saved = readJson(again);
    CHECK(saved["timelineGroups"] == doc["timelineGroups"]);
    CHECK(saved["editor"]["timeline"] == doc["editor"]["timeline"]);
    CHECK(withoutOrganisation(saved) == withoutOrganisation(readJson(plain)));
    fs::remove_all(dir);
}
