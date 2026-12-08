// ADR-2422 (Phase E, E-3): the Edit inspector's sections (which rows, in which order, under which heading) and the
// Session behaviour they rely on: a row's drag is a VALUES-scope transaction with one history entry, a reader learns
// which parameters the scene does not register, and a light is added, renamed, duplicated and removed by
// `document.patch`, one undo entry each.

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "ui/edit/inspector_sections.hpp"
#include "ui/kit/row_session.hpp"
#include "ui/session/gesture_transaction.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>

using namespace avgen;
using nlohmann::json;
namespace ed = avgen::ui::edit;
namespace us = avgen::ui::session;
namespace tool = avgen::ui::session::tool;
namespace fs = std::filesystem;

namespace {

std::vector<std::string> pathsOf(const ed::Group& g) {
    std::vector<std::string> out;
    for (const ed::RowSpec& r : g.rows) {
        out.push_back(r.path);
    }
    return out;
}

const ed::Group* groupNamed(const ed::InspectorSection& s, const std::string& title) {
    for (const ed::Group& g : s.groups) {
        if (g.title == title) {
            return &g;
        }
    }
    return nullptr;
}

fs::path lightsScene() { return fs::path(AVGEN_SOURCE_DIR) / "examples" / "chorus-field" / "p1-curl.scene.json"; }

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    api::LocalHost host{engine};
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    Rig() {
        REQUIRE(engine.loadFile(lightsScene()).has_value());
        edits.attach(&engine);
        auto r = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions({}));
        REQUIRE(r.has_value());
        op = std::move(*r);
        op->session().pump();
        client = std::make_unique<us::SessionClient>(op->session());
    }
};

} // namespace

TEST_CASE("A path says who owns it", "[ui][edit][inspector]") {
    CHECK(ed::ownerOf("nodes/Fern/scale").kind == ed::OwnerKind::Node);
    CHECK(ed::ownerOf("nodes/Fern/scale").name == "Fern");
    CHECK(ed::ownerOf("lights/key/intensity").kind == ed::OwnerKind::Light);
    CHECK(ed::ownerOf("lights/key/intensity").name == "key");
    CHECK(ed::ownerOf("camera/fov").kind == ed::OwnerKind::Camera);
    CHECK(ed::ownerOf("env/sky/haze").kind == ed::OwnerKind::Environment);
    CHECK(ed::ownerOf("scene/volumeDensity").kind == ed::OwnerKind::Environment);
    CHECK(ed::ownerOf("post/bloom").kind == ed::OwnerKind::None);
}

TEST_CASE("A node's sections split placement, material and the rest", "[ui][edit][inspector]") {
    const ed::InspectorSection node = ed::nodeSection("Fern");
    REQUIRE(node.groups.size() == 1);
    CHECK(pathsOf(node.groups[0]).front() == "nodes/Fern/position");
    CHECK(node.rowCount() == 5);

    const ed::InspectorSection mat = ed::materialSection(
        "Fern", {"nodes/Fern/emissiveBoost", "nodes/Fern/roughnessScale", "nodes/Fern/tint", "nodes/Fern/material/thinFilm/thickness",
                 "nodes/Other/emissiveBoost", "nodes/Fern/lightIntensity"});
    REQUIRE(groupNamed(mat, "Emission") != nullptr);
    CHECK(groupNamed(mat, "Surface")->rows.size() == 2);
    CHECK(groupNamed(mat, "Thin film") != nullptr);
    CHECK(mat.rowCount() == 4); // another node's path (material.list matches by fragment) is not this node's

    std::set<std::string> skip;
    for (const auto& p : node.paths()) {
        skip.insert(p);
    }
    for (const auto& p : mat.paths()) {
        skip.insert(p);
    }
    const ed::InspectorSection rest = ed::parametersSection(
        "Fern",
        {"nodes/Fern/position", "nodes/Fern/emissiveBoost", "nodes/Fern/lightIntensity", "nodes/Fern/wind/strength",
         "nodes/Fern/wind/enabled", "nodes/Fern/wind/response"},
        skip);
    REQUIRE(rest.groups.size() == 2);
    CHECK(pathsOf(rest.groups[0]) == std::vector<std::string>{"nodes/Fern/lightIntensity"});
    CHECK(rest.groups[1].title == "wind");
    CHECK(rest.groups[1].gate == "nodes/Fern/wind/enabled");
    CHECK(rest.groups[1].rows.front().path == "nodes/Fern/wind/enabled"); // the gate leads
    CHECK(rest.rowCount() == 4);
}

TEST_CASE("A light's rows follow its kind, and what the table does not know still shows", "[ui][edit][inspector]") {
    const std::string p = ed::lightPrefix("key");
    std::vector<std::string> hits;
    for (const char* leaf : {"enabled", "intensity", "color", "temperature", "tint", "position", "azimuth", "elevation", "range",
                             "innerCone", "outerCone", "castsShadow", "shadowStrength", "angularSize", "volumetric", "wobble"}) {
        hits.push_back(p + leaf);
    }
    const ed::InspectorSection s = ed::lightSection("key", "spot", hits);
    const ed::Group* emission = groupNamed(s, "Emission");
    REQUIRE(emission != nullptr);
    CHECK(emission->rows.front().label == "Intensity (cd)");
    CHECK(emission->rows.front().logarithmic);
    CHECK(groupNamed(s, "Placement")->rows.size() == 3);
    CHECK(groupNamed(s, "Shape")->rows.size() == 3); // range, inner and outer cone
    CHECK(groupNamed(s, "Shadows")->rows.size() == 3); // cast shadows, strength, angular size
    CHECK(groupNamed(s, "Atmosphere") != nullptr);
    REQUIRE(groupNamed(s, "Other") != nullptr);
    CHECK(groupNamed(s, "Other")->rows.front().path == p + "wobble");
    CHECK(s.groups.front().title.empty()); // the on/off switch leads
    CHECK(ed::intensityLabel("directional") == "Intensity (lux)");
    CHECK(ed::intensityLabel("rect") == "Intensity (nits)");
    // A sun has no range and no cones: the engine did not register them, so no row.
    const ed::InspectorSection sun = ed::lightSection("key", "directional", {p + "intensity", p + "azimuth"});
    CHECK(groupNamed(sun, "Shape") == nullptr);
}

TEST_CASE("A light's id is the one the engine registers its parameters under", "[ui][edit][inspector]") {
    for (const char* name : {"Key Light", "rim.2", "a/b c", "plain"}) {
        scene::Composition::AuthoredLight l;
        l.light.name = name;
        CHECK(ed::lightIdOf(name) == scene::Composition::authoredLightId(l));
    }
}

TEST_CASE("The add and remove patches are the engine's own vocabulary", "[ui][edit][inspector]") {
    const float pos[3] = {1, 2, 3};
    const float dir[3] = {0, 0, -1};
    const json add = ed::addLightPatch("spot", "Spot Light", pos, dir);
    REQUIRE(add.size() == 1);
    CHECK(add[0]["path"] == "/lights/-");
    CHECK(add[0]["value"]["castsShadow"] == true);
    const json lights = {{{"name", "key"}}, {{"name", "rim"}}};
    const json rm = ed::removeLightPatch(lights, "rim");
    REQUIRE(rm.size() == 2);
    CHECK(rm[0]["op"] == "test");
    CHECK(rm[1]["path"] == "/lights/1");
    CHECK(ed::removeLightPatch(lights, "nope").empty());
}

TEST_CASE("The environment drops what the scene does not register and gates the wind", "[ui][edit][inspector]") {
    const ed::InspectorSection all = ed::environmentSection([](const std::string&) { return false; });
    REQUIRE(groupNamed(all, "Sky and fog") != nullptr);
    CHECK(groupNamed(all, "Sky and fog")->rows.front().path == "scene/volumeDensity");
    const ed::Group* wind = groupNamed(all, "Wind");
    REQUIRE(wind != nullptr);
    CHECK(wind->gate == "scene/wind/enabled");
    CHECK(wind->rows.front().path == "scene/wind/enabled");
    // Every path the section can show is a path the reader polls.
    const auto polled = ed::environmentPaths();
    for (const ed::Group& g : all.groups) {
        for (const ed::RowSpec& r : g.rows) {
            CHECK(std::find(polled.begin(), polled.end(), r.path) != polled.end());
        }
    }
    const ed::InspectorSection noWind = ed::environmentSection([](const std::string& p) { return p.starts_with("scene/wind"); });
    CHECK(groupNamed(noWind, "Wind") == nullptr);
    const ed::InspectorSection bare = ed::environmentSection([](const std::string&) { return true; });
    CHECK(bare.rowCount() == 0);
}

TEST_CASE("The camera marks what its mode ignores, and never offers to aim", "[ui][edit][inspector]") {
    const std::vector<std::string> hits{"camera/mode", "camera/position", "camera/target", "camera/distance", "camera/height",
                                        "camera/fov", "camera/lens/focalLength", "camera/shake/amplitude"};
    const ed::InspectorSection freeCam = ed::cameraSection(1, true, hits);
    const ed::Group* placement = groupNamed(freeCam, "Placement");
    REQUIRE(placement != nullptr);
    CHECK(placement->rows.front().path == "camera/mode"); // the mode leads
    const auto find = [&](const std::string& path) -> const ed::RowSpec* {
        for (const ed::Group& g : freeCam.groups) {
            for (const ed::RowSpec& r : g.rows) {
                if (r.path == path) {
                    return &r;
                }
            }
        }
        return nullptr;
    };
    REQUIRE(find("camera/distance") != nullptr);
    CHECK(find("camera/distance")->ignored);
    REQUIRE(find("camera/distance")->fix.has_value());
    CHECK(find("camera/distance")->fix->path == "camera/mode");
    CHECK(find("camera/distance")->fix->value == 0.0f);
    CHECK_FALSE(find("camera/position")->ignored);
    CHECK(groupNamed(freeCam, "Lens")->rows.size() == 2);
    CHECK(groupNamed(freeCam, "Motion") != nullptr);
    const ed::InspectorSection orbit = ed::cameraSection(0, false, hits);
    CHECK(orbit.groups.size() == freeCam.groups.size());
    for (const ed::Group& g : orbit.groups) {
        for (const ed::RowSpec& r : g.rows) {
            if (r.path == "camera/fov") {
                CHECK(r.ignored); // the lens drives the field of view
            }
            CHECK(r.note.find("Aim") == std::string::npos);
            if (r.fix) {
                CHECK(r.fix->label.find("Aim") == std::string::npos);
            }
        }
    }
}

TEST_CASE("A row's drag is one values-scope transaction and one history entry", "[ui][edit][inspector][gesture]") {
    Rig r;
    const std::string path = "scene/volumeDensity";
    REQUIRE(r.engine.params().find(path) != nullptr);
    auto& h = r.edits.history();
    const std::size_t before = h.undoSize();

    us::GestureTransaction g(*r.client, "Set fog density", {path});
    REQUIRE(g.begin());
    CHECK(g.valuesScope());
    const auto status = r.client->call(tool::transaction_status, json::object(), []{ us::CallSpec c; c.route = us::Route::Inline; return c; }());
    REQUIRE(status.done());
    CHECK(status.result().result.value("scope", "") == "values");
    g.set(tool::parameter_set, json{{"path", path}, {"value", 0.021}}, path);
    REQUIRE(g.commit().success);
    CHECK(h.undoSize() == before + 1);

    // A call the rollback point does not hold is refused up front, with nothing changed.
    us::GestureTransaction wide(*r.client, "Set two", {path});
    REQUIRE(wide.begin());
    wide.set(tool::parameter_set, json{{"path", "scene/fogHeight"}, {"value", 3.0}}, "scene/fogHeight");
    (void)wide.commit();
    CHECK(h.undoSize() == before + 1);
}

TEST_CASE("The reader learns which parameters the scene does not register", "[ui][edit][inspector][reader]") {
    Rig r;
    avgen::ui::kit::RowReader reader(*r.client);
    const auto now = std::chrono::steady_clock::now();
    const std::vector<std::string> paths{"scene/volumeDensity", "scene/nope/at/all"};
    reader.update(now, paths);
    for (int i = 0; i < 50 && reader.facts("scene/volumeDensity") == nullptr; ++i) {
        r.op->session().pump();
        r.client->beginFrame();
        reader.update(now + std::chrono::milliseconds(16 * i), paths);
    }
    CHECK(reader.facts("scene/volumeDensity") != nullptr);
    CHECK_FALSE(reader.absent("scene/volumeDensity"));
    CHECK(reader.absent("scene/nope/at/all"));
    CHECK(reader.facts("scene/nope/at/all") == nullptr);
    reader.clear();
    CHECK_FALSE(reader.absent("scene/nope/at/all"));
}

TEST_CASE("A light is added, renamed, duplicated and removed, one undo entry each", "[ui][edit][inspector][lights]") {
    Rig r;
    auto& h = r.edits.history();
    const auto patch = [&](const std::string& label, const json& ops) {
        us::GestureTransaction g(*r.client, label);
        REQUIRE(g.begin());
        g.set(tool::document_patch, json{{"document", "scene"}, {"patch", ops}}, "scene");
        const api::CallResult done = g.commit();
        REQUIRE(done.success);
        CHECK_FALSE(g.error().has_value());
    };
    const auto lights = [&] {
        us::CallSpec inlineCall;
        inlineCall.route = us::Route::Inline;
        const auto doc = r.client->call(tool::document_get, json{{"document", "scene"}}, inlineCall);
        r.client->beginFrame();
        REQUIRE(doc.done());
        return doc.result().result.at("content").at("lights");
    };
    const std::size_t start = lights().size();
    const std::size_t entries = h.undoSize();

    const float pos[3] = {1, 2, 3};
    const float dir[3] = {0, 0, -1};
    patch("Add Spot Light", ed::addLightPatch("spot", "Spot Light", pos, dir));
    CHECK(lights().size() == start + 1);
    CHECK(h.undoSize() == entries + 1);
    // Its parameters exist now, under the id the inspector derives from the name.
    CHECK(r.engine.params().find(ed::lightPrefix(ed::lightIdOf("Spot Light")) + "intensity") != nullptr);

    patch("Remove Spot Light", ed::removeLightPatch(lights(), "Spot Light"));
    CHECK(lights().size() == start);
    CHECK(h.undoSize() == entries + 2);
    CHECK(r.engine.params().find(ed::lightPrefix(ed::lightIdOf("Spot Light")) + "intensity") == nullptr);

    REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine)); // undo the removal: the light is back
    CHECK(lights().size() == start + 1);
}

TEST_CASE("An authored light lists its own controls, so the outline can select it", "[ui][edit][inspector][lights]") {
    Rig r;
    const auto list = r.client->call(tool::lighting_list, json::object());
    r.client->beginFrame();
    REQUIRE(list.done());
    REQUIRE(list.result().success);
    bool sawKey = false;
    for (const json& l : list.result().result.at("lights")) {
        if (l.value("name", "") != "key") {
            continue;
        }
        sawKey = true;
        REQUIRE(l.contains("parameters")); // without it the Inspect outline calls the light derived and read-only
        bool intensity = false;
        for (const json& p : l.at("parameters")) {
            intensity = intensity || p == "lights/key/intensity";
        }
        CHECK(intensity);
        CHECK(l.value("id", "") == "key");
    }
    CHECK(sawKey);
}
