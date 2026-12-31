// Whatever a tool changes in the scene is there after a save and a reopen (ADR-3276).
//
// A project names its scene file and records only some of what the session changed: node additions and removals, lights,
// heroes, effects, cameras, staging and parameter values. Anything else is lost unless the save writes the scene file. So
// each tool that edits the project is either in `edits()`, where it is called on a project with a scene file of its own,
// saved, reopened and compared, or in `notTheScene()`, with where its work is kept. A new tool in neither fails here.

#include "ai/transaction.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/world_builder.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"
#include "ui/world_edit.hpp"
#include "ui/world_editor.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Step {
    std::string tool;
    json args;
};
struct Edit {
    Step step;
    std::vector<Step> first = {}; // before the save the edit is measured from
};

json xz(double x, double z) { return json::array({x, z}); }

const std::vector<Edit>& edits() {
    static const std::vector<Edit> all = {
        {{"nav.set_surface", {{"cellSize", 0.4}, {"bounds", 30.0}}}}, // the grid stays; the settings are still the author's
        {{"nav.set_wall", {{"points", json::array({xz(5, 5), xz(8, 5)})}}}},
        {{"nav.remove_wall", {{"index", 0}}}},
        {{"nav.set_portal", {{"a", xz(3, -1)}, {"b", xz(3, 1)}}}},
        {{"nav.remove_portal", {{"index", 0}}}},
        {{"contact.set_rule", {{"name", "steps"}, {"when", {{"kind", "foot"}}}, {"do", json::array({{{"glow", {{"fade", 3.0}}}}})}}}},
        {{"contact.set_surface", {{"name", "carpet"}, {"match", {{"material", "moss"}}}}}},
        {{"contact.set_override", {{"rule", "steps"}, {"from", 4.0}, {"to", 8.0}, {"enabled", false}}},
         {{"contact.set_rule", {{"name", "steps"}, {"when", {{"kind", "foot"}}}, {"do", json::array({{{"glow", json::object()}}})}}}}},
        {{"contact.set_sound", {{"on", false}}}},
        {{"contact.set_tier", {{"budgets", {{"glow", {{"featured", 1}}}}}}}},
        {{"crowd.set_group", {{"name", "extras"}, {"radius", 0.25}, {"seed", 7}}}},
        {{"crowd.remove_group", {{"name", "spare"}}}},
        {{"crowd.assign_nodes", {{"group", "walkers"}, {"nodes", json::array({"b"})}}}},
        {{"crowd.schedule", {{"entry", {{"at", 3.0}, {"group", "walkers"}, {"command", "hold"}}}}}},
        {{"crowd.unschedule", {{"index", 0}}}},
        {{"field.create", {{"name", "bloom"}, {"radius", 6.0}}}},
        {{"scene.create_node", {{"name", "c"}, {"kind", "group"}, {"parent", "a"}}}},
        {{"scene.delete_node", {{"name", "b"}}}},
        {{"scene.set_parent", {{"name", "b"}, {"parent", "a"}}}},
        {{"scene.set_node_transform", {{"name", "a"}, {"position", {1.0, 2.0, 3.0}}}}},
        {{"scene.set_node_visible", {{"name", "a"}, {"visible", false}}}},
        {{"parameter.set", {{"path", "nodes/a/position"}, {"value", {4.0, 5.0, 6.0}}}}},
        {{"parameter.reset", {{"path", "nodes/a/position"}}},
         {{"parameter.set", {{"path", "nodes/a/position"}, {"value", {4.0, 5.0, 6.0}}}}}},
        {{"environment.set", {{"values", {{"scene/volumeDensity", 0.4}}}}}},
        {{"camera.set", {{"mode", "free"}, {"position", {1.0, 2.0, 9.0}}, {"target", {0.0, 1.0, 0.0}}}}},
        {{"camera.add", {{"name", "side"}, {"position", {5.0, 2.0, 0.0}}, {"target", {0.0, 1.0, 0.0}}}}},
        {{"camera.set_rig", {{"name", "side"}, {"position", {7.0, 2.0, 0.0}}}},
         {{"camera.add", {{"name", "side"}, {"position", {5.0, 2.0, 0.0}}, {"target", {0.0, 1.0, 0.0}}}}}},
        {{"camera.remove", {{"name", "side"}}},
         {{"camera.add", {{"name", "side"}, {"position", {5.0, 2.0, 0.0}}, {"target", {0.0, 1.0, 0.0}}}}}},
        {{"document.patch",
          {{"document", "scene"},
           {"patch", json::array({{{"op", "replace"}, {"path", "/environment/background"}, {"value", {1.0, 0.0, 0.0}}}})}}}},
        {{"scene.create_water",
          {{"name", "pond"}, {"look", "pond"}, {"ellipse", {{"center", {0.0, 0.0}}, {"size", {10.0, 8.0}}}}, {"level", 0.0}}}},
        {{"scene.set_water", {{"name", "pond"}, {"look", "lake"}}},
         {{"scene.create_water",
           {{"name", "pond"}, {"look", "pond"}, {"ellipse", {{"center", {0.0, 0.0}}, {"size", {10.0, 8.0}}}}, {"level", 0.0}}}}},
        {{"world.generate", {{"recipe", "glowmere-dense"}}}},
    };
    return all;
}

// Tools that edit the project and not the scene, and where a save keeps what they do.
const std::map<std::string, std::string>& notTheScene() {
    static const std::map<std::string, std::string> all = {
        {"project.restore_snapshot", "puts an earlier state back; its own case below"},
        {"project.localize_assets", "copies files and names the copies; it saves the project itself"},
        {"project.apply_fix", "runs the other tools' repairs"},
        {"material.set_textures", "writes through document.patch; its own save test is in test_material_set_textures.cpp"},
        {"asset.import_audio", "assets.audio"},
        {"audio.import_stem", "assets.stems"},
        {"audio.remove_stem", "assets.stems"},
        {"audio.set_feeds", "the audio blocks"},
        {"audio.apply_sections", "the song's sections"},
        {"audio.use_analysis", "the song's analysis"},
        {"sequence.add_marker", "sequence"},
        {"sequence.add_shot", "sequence"},
        {"sequence.add_overlay", "sequence"},
        {"sequencer.add_keyframe", "timeline"},
        {"sequencer.remove_track", "timeline"},
        {"sequencer.move_key", "timeline"},
        {"sequencer.delete_key", "timeline"},
        {"camera.set_path", "timeline"},
        {"camera.direct", "timeline, cameraShotSpans, cameraAimFollow"},
        {"camera.direct_disable", "parkedDirector"},
        {"camera.direct_resume", "parkedDirector"},
        {"camera.direct_discard", "parkedDirector"},
        {"modulation.create", "routes"},
        {"project.set_live_mode", "the project's sonic block"},
        {"midi.add_mapping", "the control block"},
        {"midi.add_key_mappings", "the control block"},
        {"midi.set_mapping", "the control block"},
        {"midi.remove_mapping", "the control block"},
        {"midi.set_channel", "the control block"},
        {"midi.remove_channel", "the control block"},
        {"harmony.set", "harmony"},
        {"harmony.remove", "harmony"},
        {"modulation.create_many", "routes"},
        {"modulation.set_depth", "routes"},
        {"modulation.set_route", "routes"},
        {"modulation.remove", "routes"},
        {"signal.create_source", "sources"},
        {"signal.set_source", "sources"},
        {"signal.remove_source", "sources"},
        {"project.set_creative_direction", "creativeDirection"},
        {"project.write_creative_direction", "creativeDirection"},
        {"nav.build", "builds from the scene and changes nothing in it"},
        {"timeline.create_group", "the timeline's groups"},
        {"timeline.move", "the timeline's groups"},
        {"timeline.rename_group", "the timeline's groups"},
        {"timeline.color_group", "the timeline's groups"},
        {"timeline.delete_group", "the timeline's groups"},
        {"timeline.organise", "the timeline's groups"},
        {"shader.add", "shaders"},
        {"shader.set", "shaders"},
        {"shader.remove", "shaders"},
        {"overlay.text", "composition"},
        {"overlay.shape", "composition"},
        {"overlay.picture", "composition"},
        {"overlay.remove", "composition"},
        {"look_picker.set", "lookPickers"},
        {"look_picker.remove", "lookPickers"},
        {"look_picker.save_favourite", "lookPickers"},
    };
    return all;
}

fs::path freshFolder() {
    static int next = 0;
    const fs::path dir = testsupport::processTempDir() / ("scene_edits_" + std::to_string(next++));
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

// What a person would call the scene: its document, and the value every parameter was set to.
json state(app::Engine& engine) {
    json scene = engine.composition() != nullptr ? engine.composition()->toJson() : json();
    if (scene.is_object() && scene.contains("nodes")) {
        // By name: a node put back by an undo is last in the list, and the order means nothing.
        std::sort(scene["nodes"].begin(), scene["nodes"].end(),
                  [](const json& a, const json& b) { return a.at("name") < b.at("name"); });
        for (json& node : scene["nodes"]) {
            if (node.contains("asset")) { // absolute in a world just generated, relative to its file once saved
                node["asset"] = fs::path(node["asset"].get<std::string>()).filename().string();
            }
        }
        if (std::any_of(scene["nodes"].begin(), scene["nodes"].end(),
                        [](const json& n) { return n.at("kind") == "terrain"; })) {
            scene.erase("materialPrograms"); // the ground's own, built with the terrain
        }
    }
    json values = json::object();
    for (const params::IParameter* p : engine.params().ordered()) {
        json base = json::array();
        for (std::size_t i = 0; i < p->componentCount(); ++i) {
            base.push_back(p->baseComponent(i));
        }
        if (!p->path().starts_with("material/terrain_ground/")) { // as above
            values[p->path()] = std::move(base);
        }
    }
    return {{"scene", std::move(scene)}, {"parameters", std::move(values)}};
}

struct Rig {
    fs::path root = freshFolder();
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    Rig() {
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {root, fs::path(AVGEN_SOURCE_DIR) / "examples", fs::path(AVGEN_SOURCE_DIR) / "assets"};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void ok(const Step& step, const api::CallOptions& o = {}) {
        const auto r = s->call(step.tool, step.args, o);
        INFO(step.tool << " " << step.args.dump() << ": " << (r.error ? r.error->message : std::string("ok")));
        REQUIRE(r.success);
    }
    [[nodiscard]] json scene() { return state(engine); }
    [[nodiscard]] fs::path project() const { return root / "piece" / "piece.json"; }

    // A saved project whose scene is a file of its own, with something in it for each edit to act on.
    void build() {
        ok({"project.create", {{"path", "piece/"}, {"scene", "empty"}}});
        std::vector<testsupport::GlbMesh> meshes(1);
        meshes[0].node = "Body";
        meshes[0].material = "Stone";
        testsupport::appendBox(meshes[0], {-0.5f, 0.0f, -0.5f}, {0.5f, 2.0f, 0.5f});
        const fs::path model = testsupport::writeMeshesGlb("scene_edits_" + root.filename().string(), meshes);
        fs::copy_file(model, root / "box.glb", fs::copy_options::overwrite_existing);
        const auto imported = s->call("asset.import", json{{"file", (root / "box.glb").string()}});
        REQUIRE(imported.success);
        const json asset = imported.result.at("id");
        const json member{{"name", "m"}, {"kind", "gltf"}, {"asset", asset}, {"animation", {{"crowd", "walkers"}}}};
        const json loose{{"name", "b"}, {"kind", "gltf"}, {"asset", asset}};
        const json crowd{{"walls", json::array({{{"points", json::array({xz(0, -5), xz(0, -1)})}}})},
                         {"portals", json::array({{{"a", xz(0, -1)}, {"b", xz(0, 1)}}})},
                         {"groups", json::array({{{"name", "walkers"}, {"seed", 3}}, {{"name", "spare"}, {"seed", 4}}})},
                         {"schedule", json::array({{{"at", 1.0}, {"group", "walkers"}, {"command", "hold"}}})}};
        ok({"document.patch",
            {{"document", "scene"},
             {"patch", json::array({{{"op", "add"}, {"path", "/nodes"},
                                     {"value", json::array({{{"name", "a"}, {"kind", "group"}},
                                                            loose, member,
                                                            {{"name", "p"}, {"kind", "procedural"},
                                                             {"procedural", {{"source", {{"kind", "box"}}}}}}})}},
                                    {{"op", "add"}, {"path", "/lights"},
                                     {"value", json::array({{{"name", "sun"}, {"type", "directional"},
                                                             {"direction", {-0.35f, -0.88f, -0.31f}}, {"intensity", 2.0}}})}},
                                    {{"op", "add"}, {"path", "/crowd"}, {"value", crowd}}})}}});
        save();
        REQUIRE_FALSE(engine.compositionPath().empty());
        REQUIRE_FALSE(engine.sceneDocumentEdited());
    }
    void save() { ok({"project.save", json::object()}); }
};

// What a project file gives an engine that opens it.
json opened(const fs::path& project) {
    app::Engine engine(app::EngineMode::Offline);
    const auto r = engine.loadProject(project);
    INFO((r ? std::string("ok") : r.error().message));
    REQUIRE(r.has_value());
    REQUIRE(engine.composition() != nullptr);
    return state(engine);
}

// The differences, in a line each.
std::string differences(const json& want, const json& got) {
    std::string out;
    for (const json& op : json::diff(want, got)) {
        out += op.dump().substr(0, 200) + "\n";
    }
    return out;
}

} // namespace

TEST_CASE("Every tool that edits the project is known to keep its work in a save", "[api][project][adr3276]") {
    Rig rig;
    std::set<std::string> tested;
    for (const Edit& e : edits()) {
        tested.insert(e.step.tool);
    }
    for (const auto& tool : rig.s->tools().all()) {
        const std::string& name = tool->definition.name;
        if (tool->definition.annotations.mutatesProject) {
            INFO(name << " edits the project: add it to edits() when it can change the scene, else to notTheScene()");
            CHECK(tested.contains(name) != notTheScene().contains(name));
        }
    }
}

TEST_CASE("An untouched project reopens as it was saved", "[api][project][adr3276]") {
    Rig rig;
    rig.build();
    CHECK(differences(rig.scene(), opened(rig.project())) == "");
}

TEST_CASE("What a tool changes in the scene is there after a save and a reopen, and in a render's copy",
          "[api][project][adr3276]") {
    for (const Edit& e : edits()) {
        DYNAMIC_SECTION(e.step.tool) {
            Rig rig;
            rig.build();
            for (const Step& step : e.first) {
                rig.ok(step);
            }
            rig.save();
            const json document = rig.engine.composition()->toJson();
            const json before = rig.scene();
            rig.ok(e.step);
            const json after = rig.scene();
            CHECK(before != after); // or the case shows nothing
            CHECK(rig.engine.revisions().dirty()); // what autosave asks before it saves

            // What a render and a validation load, before anything is saved.
            const fs::path copy = rig.root / "scratch" / "copy.json";
            fs::create_directories(copy.parent_path());
            REQUIRE(rig.engine.writeProjectCopy(copy).has_value());
            {
                INFO("a render's copy");
                CHECK(differences(after, opened(copy)) == "");
            }
            SECTION("project.save, which Studio's Save and autosave call") {
                rig.save();
                CHECK(differences(after, opened(rig.project())) == "");
            }
            SECTION("the engine's own save, which the unsaved-changes question uses") {
                REQUIRE(rig.engine.saveProject(rig.project()).has_value());
                CHECK(differences(after, opened(rig.project())) == "");
            }
            SECTION("undone after the save") {
                rig.ok({"project.save", json::object()});
                const auto restored = ai::SnapshotStore::applyDocument(rig.engine, [&] {
                    json doc = ai::SnapshotStore::captureDocument(rig.engine);
                    doc["composition"] = document;
                    return doc;
                }());
                REQUIRE(restored.has_value());
                const json now = rig.scene();
                rig.save();
                CHECK(differences(now, opened(rig.project())) == "");
            }
        }
    }
}

TEST_CASE("An edit that was rolled back leaves nothing for a save to write", "[api][project][adr3276]") {
    for (const Edit& e : edits()) {
        if (e.step.tool == "world.generate") {
            continue; // a new world, not an edit of this one
        }
        DYNAMIC_SECTION(e.step.tool) {
            Rig rig;
            rig.build();
            for (const Step& step : e.first) {
                rig.ok(step);
            }
            rig.save();
            const auto begun = rig.s->call("transaction.begin", json{{"label", "try"}});
            REQUIRE(begun.success);
            api::CallOptions in;
            in.transaction = begun.result.at("id").get<std::string>();
            rig.ok(e.step, in);
            rig.ok({"transaction.rollback", {{"id", *in.transaction}}});
            CHECK_FALSE(rig.engine.sceneDocumentEdited());
            const auto saved = rig.s->call("project.save", json::object());
            REQUIRE(saved.success);
            CHECK(saved.result.at("scene").is_null());
        }
    }
}

namespace {

// A saved project under Studio's edit history, for what a person does by hand.
struct Studio : Rig {
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    Studio() {
        build();
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
    }
    ~Studio() { REQUIRE(s->setTransactionSink(nullptr).has_value()); }

    // Saves and expects the reopened project to be the live one.
    void keeps(const char* when) {
        save();
        INFO(when);
        CHECK(differences(scene(), opened(project())) == "");
    }
    void keepsUndoAndRedo(const json& before) {
        const json after = scene();
        keeps("the edit");
        REQUIRE(edits.history().undo(engine).ok());
        CHECK(differences(before, scene()) == "");
        keeps("its undo, after the save");
        REQUIRE(edits.history().redo(engine).ok());
        CHECK(differences(after, scene()) == "");
        keeps("its redo, after that save");
    }
};

} // namespace

TEST_CASE("A tool's edit undone and redone in Studio after a save is saved again", "[api][project][undo][adr3276]") {
    for (const Edit& e : edits()) {
        DYNAMIC_SECTION(e.step.tool) {
            Studio studio;
            for (const Step& step : e.first) {
                studio.ok(step);
            }
            studio.save();
            const json before = studio.scene();
            const std::size_t entries = studio.edits.history().undoSize();
            studio.ok(e.step);
            REQUIRE(studio.edits.history().undoSize() == entries + 1);
            studio.keepsUndoAndRedo(before);
        }
    }
}

namespace {

struct HandEdit {
    const char* name;
    std::function<void(Studio&)> make;
    std::function<void(Studio&)> first = {};
    bool step = true;
};

// Through the calls the panels make.
const std::vector<HandEdit>& handEdits() {
    static const std::vector<std::string> b{"b"};
    static const std::vector<HandEdit> all = {
        {"grouped", [](Studio& s) { s.edits.history().push(ui::groupNodes(s.engine, b, "set")); }},
        {"ungrouped", [](Studio& s) {
             s.edits.history().push(ui::ungroupNode(s.engine, "a"));
             REQUIRE(s.engine.composition()->findNode("b")->parent.empty());
         }, [](Studio& s) {
             s.ok({"scene.set_parent", {{"name", "b"}, {"parent", "a"}}});
             s.ok({"project.save_as", {{"path", s.project().string()}, {"ifExists", "overwrite"}}});
             REQUIRE_FALSE(s.engine.sceneDocumentEdited());
         }},
        {"deleted", [](Studio& s) { s.edits.history().push(ui::deleteNodes(s.engine, b)); }},
        {"locked", [](Studio& s) {
             ui::Selection selection;
             ui::WorldEditor editor(selection);
             editor.attachEdits(s.edits);
             editor.setNodesLocked(s.engine, b, true);
             s.edits.removeContext(editor);
         }, {}, false},
        {"given a wind body", [](Studio& s) { s.edits.history().push(ui::giveWindBody(s.engine, "a")); }},
        {"given a deformer", [](Studio& s) {
             scene::Deformer bend;
             bend.kind = scene::DeformerKind::Bend;
             bend.amount = 0.5f;
             auto bent = ui::setDeformers(s.engine, "p", {bend});
             REQUIRE(bent.has_value());
             s.edits.history().push(std::move(*bent));
         }},
        {"generated in the World Builder", [](Studio& s) {
             const auto world = app::composeFromRecipeFile(fs::path(AVGEN_SOURCE_DIR) / "examples" / "recipes" /
                                                           "glowmere-low.recipe.json");
             REQUIRE(world.has_value());
             s.edits.history().push(ui::measuredEdit(s.engine, "Generate", [&] { REQUIRE(app::installWorld(s.engine, *world).has_value()); }));
         }},
    };
    return all;
}

} // namespace

TEST_CASE("What a person edits by hand in the scene is there after a save and a reopen", "[project][undo][adr3276]") {
    for (const HandEdit& e : handEdits()) {
        DYNAMIC_SECTION(e.name) {
            Studio studio;
            if (e.first) {
                e.first(studio);
            }
            const json before = studio.scene();
            e.make(studio);
            CHECK(studio.scene() != before);
            SECTION("Save") {
                if (e.step) {
                    studio.keepsUndoAndRedo(before);
                } else {
                    studio.keeps("the edit");
                }
            }
            SECTION("Save As") {
                const fs::path other = studio.root / "other" / "other.json";
                fs::create_directories(other.parent_path());
                studio.ok({"project.save_as", {{"path", other.string()}}});
                CHECK(differences(studio.scene(), opened(other)) == "");
            }
        }
    }
}

TEST_CASE("An undo leaves a padlock set since as it is", "[project][undo][adr3242]") {
    Studio studio;
    studio.ok({"document.patch", {{"document", "scene"}, {"patch", json::array({{{"op", "add"}, {"path", "/nodes/1/tags"}, {"value", {"hero"}}}})}}});
    const std::string name = studio.scene().at("scene").at("nodes").at(1).at("name");
    ui::Selection selection;
    ui::WorldEditor editor(selection);
    editor.attachEdits(studio.edits);
    editor.setNodesLocked(studio.engine, std::vector<std::string>{name}, true);
    studio.edits.removeContext(editor);
    const std::size_t steps = studio.edits.history().undoSize();
    REQUIRE(studio.edits.history().undo(studio.engine).ok());
    CHECK(studio.edits.history().undoSize() == steps - 1);
    CHECK_FALSE(studio.scene().at("scene").at("nodes").at(1).contains("tags"));
    CHECK(studio.engine.composition()->findNode(name)->locked);
    REQUIRE(studio.edits.history().redo(studio.engine).ok());
    CHECK(studio.scene().at("scene").at("nodes").at(1).contains("tags"));
    CHECK(studio.engine.composition()->findNode(name)->locked);
}

TEST_CASE("A delete undone leaves nothing for a save to write to the scene file", "[project][undo][adr3276]") {
    Studio studio;
    studio.edits.history().push(ui::deleteNodes(studio.engine, std::vector<std::string>{"b"}));
    CHECK_FALSE(studio.engine.sceneDocumentEdited());
    REQUIRE(studio.edits.history().undo(studio.engine).ok());
    CHECK_FALSE(studio.engine.sceneDocumentEdited());
}

TEST_CASE("A value set back after its scene was written is saved", "[api][project][adr3276]") {
    // The scene file is written with the value 4, 5, 6 in it; the opening value is then an edit like any other.
    Rig rig;
    rig.build();
    const auto place = [&](double x, double y, double z) {
        rig.ok({"parameter.set", {{"path", "nodes/a/position"}, {"value", {x, y, z}}}});
    };
    place(4.0, 5.0, 6.0);
    SECTION("by a save, for an edit the project cannot carry") {
        rig.ok({"nav.remove_wall", {{"index", 0}}});
        rig.save();
        REQUIRE_FALSE(rig.engine.sceneDocumentEdited());
    }
    SECTION("by Save As") {
        rig.ok({"project.save_as", {{"path", rig.project().string()}, {"ifExists", "overwrite"}}});
    }
    place(0.0, 0.0, 0.0);
    rig.save();
    CHECK(differences(rig.scene(), opened(rig.project())) == "");
}

namespace {

// What can hide a node while the piece plays.
struct Run {
    const char* name;
    std::function<void(Rig&)> author; // before the project is saved
};

// A scenario that hides node b at half a second and shows it again after `seconds`.
void stageHide(Rig& rig, double seconds) {
    const json steps = json::array({{{"kind", "wait"}, {"name", "w"}, {"duration", 0.5}},
                                    {{"kind", "hide"}, {"name", "h"}},
                                    {{"kind", "wait"}, {"name", "x"}, {"duration", seconds}},
                                    {{"kind", "show"}, {"name", "s"}}});
    const json beat{{"name", "go"}, {"cues", json::array({{{"role", "actor"}, {"steps", steps}}})}};
    const json staging{{"actors", json::array({{{"name", "ghost"}, {"body", "b"}}})},
                       {"scenarios", json::array({{{"name", "vanish"}, {"actor", "ghost"}, {"autoStart", true}, {"maxCycles", 1},
                                                   {"beats", json::array({beat})}}})}};
    rig.ok({"document.patch",
            {{"document", "scene"},
             {"patch", json::array({{{"op", "add"}, {"path", "/entities"},
                                     {"value", json::array({{{"name", "b"}, {"node", "b"}}})}},
                                    {{"op", "add"}, {"path", "/staging"}, {"value", staging}}})}}});
}

const std::vector<Run>& runs() {
    const auto cue = [](double morphSeconds) {
        return [morphSeconds](Rig& rig) {
            params::Preset gone;
            gone.name = "gone";
            gone.values = {{"nodes/b/visible", {0.0f}}, {"nodes/a/position", {9.0f, 9.0f, 9.0f}}, {"nodes/b/emissiveBoost", {5.0f}},
                           {"nodes/b/opacity", {0.5f}}, {"lights/sun/azimuth", {80.0f}}, {"lights/sun/intensity", {7.0f}}};
            rig.engine.presets().add(gone);
            params::Cue cue;
            cue.time = 0.5;
            cue.name = "out";
            cue.preset = "gone";
            cue.morphSeconds = morphSeconds;
            rig.engine.timeline().addCue(cue);
        };
    };
    // Two states: the piece opens in "day" and goes to "night", which hides node b, by itself.
    const auto state = [](double seconds) {
        return [seconds](Rig& rig) {
            params::Preset day;
            day.name = "day";
            params::Preset night;
            night.name = "night";
            night.values = {{"nodes/b/visible", {0.0f}}, {"nodes/a/position", {9.0f, 9.0f, 9.0f}}, {"nodes/b/emissiveBoost", {5.0f}},
                           {"nodes/b/opacity", {0.5f}}, {"lights/sun/azimuth", {80.0f}}, {"lights/sun/intensity", {7.0f}}};
            rig.engine.presets().add(day);
            rig.engine.presets().add(night);
            app::SceneState first;
            first.name = first.preset = "day";
            app::SceneState second;
            second.name = second.preset = "night";
            second.transition.seconds = seconds;
            app::StateTrigger after;
            after.kind = app::TriggerKind::Elapsed;
            after.threshold = 0.3f;
            after.fromState = "day";
            second.triggers = {after};
            rig.engine.states().states = {first, second};
            rig.engine.states().initial = "day";
            rig.engine.states().reset(rig.engine.params(), rig.engine.presets());
        };
    };
    static const std::vector<Run> all = {
        {"keyframes", [](Rig& rig) {
             rig.ok({"sequencer.add_keyframe",
                     {{"target", "nodes/b/visible"}, {"time", 0.0}, {"value", 1.0}, {"interp", "step"}}});
             rig.ok({"sequencer.add_keyframe",
                     {{"target", "nodes/b/visible"}, {"time", 0.5}, {"value", 0.0}, {"interp", "step"}}});
         }},
        {"a cue", cue(0.0)},
        {"a cue that is still morphing", cue(1.5)},
        {"a state", state(0.0)},
        {"a state on its way in", state(1.5)},
        {"a scenario", [](Rig& rig) { stageHide(rig, 60.0); }},
    };
    return all;
}

constexpr int kFps = 30;

// Plays the frames from `from` to `to` seconds.
void play(app::Engine& engine, double to, double from = 0.0, const std::function<void()>& eachFrame = {}) {
    for (int i = static_cast<int>(from * kFps); i <= static_cast<int>(to * kFps); ++i) {
        FrameTime time;
        time.renderTime = static_cast<double>(i) / kFps;
        time.deltaTime = i == 0 ? 0.0 : 1.0 / kFps;
        time.frameIndex = static_cast<std::uint64_t>(i);
        engine.transport().seek(time.renderTime);
        engine.update(time);
        if (eachFrame) {
            eachFrame();
        }
    }
}
constexpr double kFrame = 1.0 / kFps + 1e-6; // `play(e, b, a + kFrame)` goes on from `play(e, a)`

bool shown(app::Engine& engine) { return engine.params().find("nodes/b/visible")->finalComponent(0) >= 0.5f; }

// Every value the picture is drawn from.
json picture(app::Engine& engine) {
    json out = json::object();
    for (const params::IParameter* p : engine.params().ordered()) {
        for (std::size_t c = 0; c < p->componentCount(); ++c) {
            out[p->path()].push_back(p->finalComponent(c));
        }
    }
    return out;
}

} // namespace

TEST_CASE("A save in the middle of the piece writes the scene as it was made, not the moment", "[api][project][adr3276]") {
    for (const Run& run : runs()) {
        DYNAMIC_SECTION("hidden by " << run.name) {
            Rig rig;
            rig.build();
            run.author(rig);
            rig.save();
            const json made = opened(rig.project());
            REQUIRE(made.at("parameters").at("nodes/b/visible") == json::array({1.0f}));

            play(rig.engine, 1.5);
            REQUIRE(rig.engine.params().find("nodes/b/visible")->finalComponent(0) < 0.5f); // or the case shows nothing
            const auto expect = [&](const fs::path& project, bool wall) {
                json got = opened(project);
                CHECK(got.at("scene").at("crowd").contains("walls") == wall);
                got["scene"]["crowd"] = made.at("scene").at("crowd");
                CHECK(differences(made, got) == "");
            };
            SECTION("Save") {
                rig.save();
                expect(rig.project(), true);
            }
            SECTION("Save, with an edit that writes the scene") {
                rig.ok({"nav.remove_wall", {{"index", 0}}});
                rig.save();
                expect(rig.project(), false);
                CHECK(rig.engine.params().find("nodes/b/visible")->finalComponent(0) < 0.5f); // the picture stays
            }
            SECTION("Save As") {
                const fs::path other = rig.root / "other" / "other.json";
                fs::create_directories(other.parent_path());
                const auto values = [](const fs::path& project) {
                    return json::parse(std::ifstream(project)).value("parameters", json::object());
                };
                const json before = values(rig.project());
                rig.ok({"project.save_as", {{"path", other.string()}}});
                expect(other, true);
                CHECK(differences(before, values(other)) == ""); // no value of the scene's is pinned in the project
            }
            SECTION("a render's copy") {
                const fs::path copy = rig.root / "scratch" / "copy.json";
                fs::create_directories(copy.parent_path());
                rig.ok({"nav.remove_wall", {{"index", 0}}});
                REQUIRE(rig.engine.writeProjectCopy(copy).has_value());
                expect(copy, false);
            }
            SECTION("Save, after a patch of the scene") {
                rig.ok({"document.patch",
                        {{"document", "scene"}, {"patch", json::array({{{"op", "remove"}, {"path", "/crowd/walls"}}})}}});
                rig.save();
                expect(rig.project(), false);
            }
            SECTION("Save, of what somebody set after it played") {
                const std::map<std::string, json> set = {{"nodes/b/visible", {1.0f}}, {"nodes/a/position", {1.0f, 2.0f, 3.0f}},
                                                         {"nodes/b/emissiveBoost", {2.0f}}, {"nodes/b/roughnessScale", {0.25f}},
                                                         {"nodes/b/opacity", {0.75f}}, {"lights/sun/azimuth", {40.0f}},
                                                         {"lights/sun/intensity", {3.0f}}};
                for (const auto& [path, value] : set) {
                    rig.ok({"parameter.set", {{"path", path}, {"value", value.size() == 1 ? value[0] : value}}});
                }
                for (const double playedTo : {0.0, 3.0}) {
                    if (playedTo > 0.0) {
                        play(rig.engine, playedTo, 1.5 + kFrame);
                        rig.ok({"nav.remove_wall", {{"index", 0}}}); // the second save writes the scene as well
                    }
                    rig.save();
                    const json got = opened(rig.project());
                    for (const auto& [path, value] : set) {
                        INFO(path << ", played on to " << playedTo);
                        CHECK(got.at("parameters").at(path) == value);
                    }
                }
            }
            SECTION("Save, after an edit that was rolled back") {
                const auto begun = rig.s->call("transaction.begin", json{{"label", "try"}});
                REQUIRE(begun.success);
                api::CallOptions in;
                in.transaction = begun.result.at("id").get<std::string>();
                rig.ok({"nav.remove_wall", {{"index", 0}}}, in);
                rig.ok({"transaction.rollback", {{"id", *in.transaction}}});
                rig.save();
                expect(rig.project(), true);
            }
        }
    }
}

TEST_CASE("A value somebody sets after a cue wrote it is saved", "[api][project][adr3276]") {
    Rig rig;
    rig.build();
    runs().at(1).author(rig);
    rig.save();
    play(rig.engine, 1.0);
    rig.ok({"parameter.set", {{"path", "nodes/a/position"}, {"value", {1.0, 2.0, 3.0}}}});
    rig.save();
    const json got = opened(rig.project());
    CHECK(got.at("parameters").at("nodes/a/position") == json::array({1.0f, 2.0f, 3.0f}));
    CHECK(got.at("parameters").at("nodes/b/visible") == json::array({1.0f}));
}

TEST_CASE("A state somebody picks is saved, and one the piece recalls is not", "[api][project][adr3276]") {
    Rig rig;
    rig.build();
    runs().at(3).author(rig);
    rig.save();
    play(rig.engine, 1.0);
    REQUIRE_FALSE(shown(rig.engine));
    SECTION("recalled") {
        rig.save();
        CHECK(opened(rig.project()).at("parameters").at("nodes/b/visible") == json::array({1.0f}));
    }
    SECTION("picked, though the piece was already in it") {
        REQUIRE(rig.engine.goToState("night", true));
        rig.save();
        CHECK(opened(rig.project()).at("parameters").at("nodes/b/visible") == json::array({0.0f}));
    }
}

TEST_CASE("An edit made in the middle of a scenario is undone and redone without its moment", "[api][project][undo][adr3276]") {
    Studio studio;
    stageHide(studio, 1.0);
    studio.save();
    const json made = opened(studio.project());
    play(studio.engine, 1.0);
    REQUIRE_FALSE(shown(studio.engine));
    const auto expect = [&](const char* when, const char* parent) {
        INFO(when);
        CHECK(shown(studio.engine));
        studio.save();
        json got = opened(studio.project());
        for (json& node : got["scene"]["nodes"]) {
            if (node.at("name") == "b") {
                CHECK(node.value("parent", "") == parent);
                node.erase("parent");
            }
        }
        CHECK(differences(made, got) == "");
    };
    SECTION("in Studio") {
        studio.ok({"scene.set_parent", {{"name", "b"}, {"parent", "a"}}});
        play(studio.engine, 4.0, 1.0 + kFrame);
        expect("after the scenario", "a");
        REQUIRE(studio.edits.history().undo(studio.engine).ok());
        expect("undone", "");
        REQUIRE(studio.edits.history().redo(studio.engine).ok());
        expect("redone", "a");
        play(studio.engine, 7.0, 4.0 + kFrame);
        expect("and played on", "a");
    }
    SECTION("a snapshot put back") {
        const json snapshot = ai::SnapshotStore::captureDocument(studio.engine);
        play(studio.engine, 4.0, 1.0 + kFrame);
        REQUIRE(ai::SnapshotStore::applyDocument(studio.engine, snapshot).has_value());
        expect("put back", "");
    }
}

TEST_CASE("An undo while the piece plays puts none of its moments into the project", "[api][project][undo][adr3242][adr3276]") {
    const auto drag = [](Studio& s) { // as a slider or a gizmo writes
        s.edits.history().beginDrag(s.engine, "Move", {"nodes/a/position", "nodes/b/opacity"});
        REQUIRE(ui::setBaseComponents(s.engine, "nodes/a/position", {1.0f, 2.0f, 3.0f}));
        REQUIRE(ui::setBaseComponents(s.engine, "nodes/b/opacity", {0.75f}));
        s.edits.history().commitDrag(s.engine);
    };
    const std::vector<std::pair<const char*, std::function<void(Studio&)>>> made = {
        {"a drag", drag},
        {"an instant tool", [](Studio& s) { s.ok({"parameter.set", {{"path", "nodes/a/position"}, {"value", {1.0, 2.0, 3.0}}}}); }},
        {"a part of the scene", [](Studio& s) { s.ok({"nav.remove_wall", {{"index", 0}}}); }},
        {"a patch", [](Studio& s) {
             s.ok({"document.patch", {{"document", "scene"}, {"patch", json::array({{{"op", "add"}, {"path", "/environment/background"}, {"value", {1.0, 0.0, 0.0}}}})}}});
         }},
        {"a tool's delete", [](Studio& s) { s.ok({"scene.delete_node", {{"name", "b"}}}); }},
        {"a delete by hand", [](Studio& s) { s.edits.history().push(ui::deleteNodes(s.engine, std::vector<std::string>{"b"})); }},
    };
    for (const Run& run : runs()) {
        for (const auto& [name, edit] : made) {
            DYNAMIC_SECTION(name << ", in " << run.name) {
                Studio studio;
                run.author(studio);
                studio.save();
                const json before = opened(studio.project());
                play(studio.engine, 1.2);
                edit(studio);
                play(studio.engine, 1.5, 1.2 + kFrame);
                REQUIRE(studio.edits.history().undo(studio.engine).ok());
                studio.save();
                CHECK(differences(before, opened(studio.project())) == "");
                play(studio.engine, 1.8, 1.5 + kFrame);
                studio.save();
                CHECK(differences(before, opened(studio.project())) == "");
            }
        }
    }
}

TEST_CASE("Edits held together, refused halfway or made while the piece plays are measured from where they began",
          "[api][project][undo][adr3276]") {
    for (const Run& run : runs()) {
        for (const bool kept : {true, false}) {
            DYNAMIC_SECTION((kept ? "kept" : "rolled back") << ", in " << run.name) {
                Studio studio;
                run.author(studio);
                studio.save();
                const json before = opened(studio.project());
                play(studio.engine, 1.2);
                const std::size_t steps = studio.edits.history().undoSize();
                const auto begun = studio.s->call("transaction.begin", json{{"label", "several"}});
                REQUIRE(begun.success);
                api::CallOptions in;
                in.transaction = begun.result.at("id").get<std::string>();
                const auto refused = [&](const Step& step) { REQUIRE_FALSE(studio.s->call(step.tool, step.args, in).success); };

                studio.ok({"scene.create_node", {{"name", "first"}, {"kind", "group"}}}, in);
                refused({"scene.create_node", {{"name", "first"}, {"kind", "group"}}});
                play(studio.engine, 1.5, 1.2 + kFrame);
                studio.ok({"parameter.set", {{"path", "nodes/a/position"}, {"value", {4.0, 5.0, 6.0}}}}, in);
                studio.ok({"scene.delete_node", {{"name", "p"}}}, in);
                refused({"document.patch", {{"document", "scene"}, {"patch", json::array({{{"op", "remove"}, {"path", "/nodes/99"}}})}}});
                studio.ok({"document.patch", {{"document", "scene"}, {"patch", json::array({{{"op", "add"}, {"path", "/environment/background"}, {"value", {1.0, 0.0, 0.0}}}})}}}, in);
                studio.ok({"scene.create_node", {{"name", "p"}, {"kind", "group"}, {"parent", "first"}}}, in);
                studio.ok({"parameter.set", {{"path", "nodes/p/position"}, {"value", {1.0, 1.0, 1.0}}}}, in);
                play(studio.engine, 1.8, 1.5 + kFrame);
                studio.ok({kept ? "transaction.commit" : "transaction.rollback", {{"id", *in.transaction}}});
                CHECK(studio.edits.history().undoSize() == steps + (kept ? 1 : 0));
                if (kept) {
                    studio.save();
                    const json after = opened(studio.project());
                    CHECK(differences(before, after) != "");
                    CHECK(after.at("parameters").at("nodes/p/position") == json::array({1.0f, 1.0f, 1.0f}));
                    REQUIRE(studio.edits.history().undo(studio.engine).ok());
                    studio.save();
                    CHECK(differences(before, opened(studio.project())) == "");
                    REQUIRE(studio.edits.history().redo(studio.engine).ok());
                    studio.save();
                    CHECK(differences(after, opened(studio.project())) == "");
                    REQUIRE(studio.edits.history().undo(studio.engine).ok());
                }
                play(studio.engine, 2.1, 1.8 + kFrame);
                studio.save();
                CHECK(differences(before, opened(studio.project())) == "");
            }
        }
    }
}

TEST_CASE("A save while the piece plays changes nothing in what follows", "[api][project][adr3276]") {
    std::vector<Run> all = runs();
    all.push_back({"a scenario that ends", [](Rig& rig) { stageHide(rig, 1.0); }});
    for (const Run& run : all) {
        DYNAMIC_SECTION(run.name) {
            const auto frames = [&](bool save) {
                Rig rig;
                rig.build();
                run.author(rig);
                rig.save();
                std::vector<json> out;
                const auto keep = [&] { out.push_back(picture(rig.engine)); };
                play(rig.engine, 1.0, 0.0, keep);
                rig.ok({"nav.remove_wall", {{"index", 0}}}); // so that the save writes the scene file as well
                if (save) {
                    rig.save();
                    CHECK(picture(rig.engine) == out.back());
                }
                play(rig.engine, 3.0, 1.0 + kFrame, keep);
                return out;
            };
            const std::vector<json> without = frames(false);
            const std::vector<json> with = frames(true);
            REQUIRE(without.size() == 91);
            REQUIRE(with.size() == without.size());
            for (std::size_t i = 0; i < with.size(); ++i) {
                INFO("frame " << i);
                REQUIRE(differences(without[i], with[i]) == "");
            }
        }
    }
}

TEST_CASE("What somebody edits on a node in the middle of its scenario is theirs", "[api][project][adr3276]") {
    Rig rig;
    rig.build();
    SECTION("hidden by the scene, shown by hand") { // the scenario's hide is then what differs from the edit
        rig.ok({"scene.set_node_visible", {{"name", "b"}, {"visible", false}}});
    }
    SECTION("shown by the scene") {}
    stageHide(rig, 60.0);
    rig.save();
    play(rig.engine, 1.0);
    REQUIRE_FALSE(shown(rig.engine));
    rig.ok({"scene.set_node_visible", {{"name", "b"}, {"visible", true}}});
    rig.ok({"scene.set_node_transform", {{"name", "b"}, {"position", {4.0, 0.0, 6.0}}}});
    const auto theirs = [&](const char* when) {
        INFO(when);
        CHECK(rig.engine.params().find("nodes/b/visible")->baseComponent(0) == 1.0f);
        CHECK(rig.engine.params().find("nodes/b/position")->baseComponent(0) == 4.0f);
        rig.save();
        const json got = opened(rig.project());
        CHECK(got.at("parameters").at("nodes/b/visible") == json::array({1.0f}));
        CHECK(got.at("parameters").at("nodes/b/position") == json::array({4.0f, 0.0f, 6.0f}));
    };
    theirs("while it runs");
    rig.engine.composition()->director().reset(&rig.engine.composition()->entityWorld(), &rig.engine.params());
    theirs("after it stops");
    play(rig.engine, 0.0);
    theirs("back at the start");
}

TEST_CASE("A node that takes the name of a removed one is saved as itself", "[api][project][adr3276]") {
    Rig rig;
    rig.build();
    const auto remove = [&] { rig.ok({"scene.delete_node", {{"name", "b"}}}); };
    const auto replace = [&] { rig.ok({"scene.create_node", {{"name", "b"}, {"kind", "group"}}}); };
    SECTION("at once") {
        remove();
        replace();
        rig.save();
        CHECK(differences(rig.scene(), opened(rig.project())) == "");
    }
    SECTION("at once, with Save As") {
        remove();
        replace();
        const fs::path other = rig.root / "other" / "other.json";
        fs::create_directories(other.parent_path());
        rig.ok({"project.save_as", {{"path", other.string()}}});
        CHECK(differences(rig.scene(), opened(other)) == "");
    }
    SECTION("after a save") {
        remove();
        rig.save();
        CHECK_FALSE(rig.engine.sceneDocumentEdited());
        replace();
        rig.save();
        CHECK(differences(rig.scene(), opened(rig.project())) == "");
    }
    SECTION("after a reopen") {
        remove();
        rig.save();
        REQUIRE(rig.engine.loadProject(rig.project()).has_value());
        replace();
        rig.save();
        CHECK(differences(rig.scene(), opened(rig.project())) == "");
    }
}

TEST_CASE("An edit the project carries itself leaves the scene file alone", "[api][project][adr3276]") {
    // Two projects may name one scene file, so a save writes a scene of its own only for what it could not keep.
    const std::set<std::string> carried = {"scene.create_node", "scene.delete_node", "scene.set_node_transform",
                                           "scene.set_node_visible", "parameter.set", "parameter.reset",
                                           "environment.set", "camera.set", "camera.add", "camera.set_rig",
                                           "camera.remove"};
    for (const Edit& e : edits()) {
        if (!carried.contains(e.step.tool)) {
            continue;
        }
        DYNAMIC_SECTION(e.step.tool) {
            Rig rig;
            rig.build();
            for (const Step& step : e.first) {
                rig.ok(step);
            }
            rig.ok(e.step);
            CHECK_FALSE(rig.engine.sceneDocumentEdited());
        }
    }
}
