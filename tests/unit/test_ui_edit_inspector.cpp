// ADR-2422 (Phase E, E-3): the Edit inspector's sections (which rows, in which order, under which heading) and the
// Session behaviour they rely on: a row's drag is a VALUES-scope transaction with one history entry, a reader learns
// which parameters the scene does not register, and a light is added, renamed, duplicated and removed by
// `document.patch`, one undo entry each.

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "ui/edit/effects_logic.hpp"
#include "ui/edit/inspector_sections.hpp"
#include "ui/edit/param_tree.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/kit/row_session.hpp"
#include "ui/session/gesture_transaction.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "world/effects/effect_params.hpp"
#include "world/effects/effect_registry.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <set>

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

fs::path lightsScene() { return fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "fiber-field" / "p1-curl.scene.json"; }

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
    // The same value of several parts is a group of its own, a row for each part.
    const ed::InspectorSection many = ed::materialSection(
        "valley", {"nodes/valley/emissiveBoost", "nodes/valley/fungi/emissiveFieldAmount", "nodes/valley/tallReeds/emissiveFieldAmount"});
    REQUIRE(groupNamed(many, "Light wave") != nullptr);
    CHECK(groupNamed(many, "Light wave")->rows[0].label == "Fungi");
    CHECK(groupNamed(many, "Light wave")->rows[1].label == "Tall reeds");
    CHECK(groupNamed(many, "Emission")->rows.size() == 1);
    CHECK(mat.rowCount() == 4); // another node's path (material.list matches by fragment) is not this node's

    std::set<std::string> skip;
    for (const auto& p : node.paths()) {
        skip.insert(p);
    }
    for (const auto& p : mat.paths()) {
        skip.insert(p);
    }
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
    // A scene with no lights has no list to append to: the first light makes it.
    const json first = ed::addLightPatch("point", "Point Light", pos, dir, true);
    REQUIRE(first.size() == 1);
    CHECK(first[0]["path"] == "/lights");
    CHECK(first[0]["value"].is_array());
    CHECK(first[0]["value"][0]["name"] == "Point Light");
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

TEST_CASE("The camera's ignored note and its fix appear once, not on every row", "[ui][edit][inspector]") {
    const std::vector<std::string> hits{"camera/mode", "camera/distance", "camera/height", "camera/orbitSpeed", "camera/position"};
    const ed::InspectorSection freeCam = ed::cameraSection(1, true, hits);
    int told = 0;
    int ignored = 0;
    int fixes = 0;
    for (const ed::Group& g : freeCam.groups) {
        for (const ed::RowSpec& r : g.rows) {
            ignored += r.ignored ? 1 : 0;
            told += r.ignoredWhy.empty() ? 0 : 1;
            fixes += r.fix ? 1 : 0;
            CHECK(r.note.find("0 orbit") == std::string::npos); // the mode is a menu now
        }
    }
    CHECK(ignored == 3);
    CHECK(told == 1);
    CHECK(fixes == 1);
}

TEST_CASE("Camera mode is a menu of the named modes, in the engine's order", "[ui][edit][inspector]") {
    const auto choices = avgen::ui::kit::rowChoices("camera/mode");
    REQUIRE(choices.size() == 3);
    for (int i = 0; i < 3; ++i) {
        std::string expected = ed::cameraModeName(i);
        expected[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(expected[0])));
        CHECK(choices[static_cast<std::size_t>(i)] == expected);
    }
    CHECK(avgen::ui::kit::rowChoices("camera/fov").empty());
}

TEST_CASE("Values print without scientific notation, and a temperature reads in kelvin", "[ui][edit][inspector]") {
    CHECK(avgen::ui::kit::rowValueFormat({.path = "lights/key/temperature"}, {6500.0f}) == "%.0f K");
    CHECK(avgen::ui::kit::rowValueFormat({.path = "scene/volumeMaxDistance"}, {12000.0f}) == "%.0f");
    CHECK(avgen::ui::kit::rowValueFormat({.path = "scene/x"}, {0.42f}) == "%.3g");
    CHECK(avgen::ui::kit::rowValueFormat({.path = "scene/x"}, {0.00002f}) == "%.6f");
    CHECK(avgen::ui::kit::formatRowValue(6500.0f) == "6500");
    for (const float v : {0.0f, 1.0f, 999.0f, 1000.0f, 65000.0f, 1.0e6f, 0.0003f, 2.5e-6f}) {
        CHECK(avgen::ui::kit::formatRowValue(v).find('e') == std::string::npos);
    }
    nlohmann::json p = {{"path", "lights/key/temperature"}, {"value", 6500.0}, {"modulatedValue", 7000.0}};
    const auto facts = avgen::ui::kit::parseRowFacts(p);
    REQUIRE(facts.has_value());
    CHECK(avgen::ui::kit::rowView(*facts).base == "6500 K");
    CHECK(avgen::ui::kit::rowView(*facts).modulated == "7000 K");
    p = {{"path", "camera/mode"}, {"value", 1.0}};
    CHECK(avgen::ui::kit::rowView(*avgen::ui::kit::parseRowFacts(p)).base == "Free");
}

TEST_CASE("The engine's label, which is the internal name, is replaced by a readable one", "[ui][edit][inspector]") {
    CHECK(avgen::ui::kit::readableLabel("roughnessScale", "nodes/metal-0/roughnessScale") == "Roughness scale");
    CHECK(avgen::ui::kit::readableLabel("lightIntensity", "nodes/a/lightIntensity") == "Light intensity");
    CHECK(avgen::ui::kit::readableLabel("position", "nodes/a/position") == "Position");
    CHECK(avgen::ui::kit::readableLabel("fov", "camera/fov") == "Field of view");
    CHECK(avgen::ui::kit::readableLabel("Fog density", "scene/volumeDensity") == "Fog density"); // an authored label stays
    CHECK(avgen::ui::kit::readableLabel({}, "scene/fog_height") == "Fog height");
}

TEST_CASE("Every parameter the engine registers has a readable name", "[ui][edit][inspector]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadFile(lightsScene()).has_value());
    std::size_t checked = 0;
    for (const auto* p : engine.params().ordered()) {
        const std::string label = avgen::ui::kit::readableLabel(p->label(), p->path());
        INFO(p->path() << " -> '" << label << "'");
        REQUIRE_FALSE(label.empty());
        CHECK((std::isupper(static_cast<unsigned char>(label[0])) != 0 || std::isdigit(static_cast<unsigned char>(label[0])) != 0));
        CHECK(label.find('/') == std::string::npos);
        CHECK(label.find('_') == std::string::npos);
        for (std::size_t i = 1; i < label.size(); ++i) { // no camelCase left: a capital never follows a lower-case letter
            const bool camel = std::isupper(static_cast<unsigned char>(label[i])) != 0 &&
                               std::islower(static_cast<unsigned char>(label[i - 1])) != 0;
            CHECK_FALSE(camel);
        }
        ++checked;
    }
    CHECK(checked > 100);
}

// ---- one value, one name (ADR-3443) -----------------------------------------------------------------------------------

namespace {

// A row as a selection's sections show it.
struct ShownRow {
    std::string path;
    std::string heading; // its group's
    std::string label;
    bool part = false;   // one value of many parts of an object, a row for each part under the value's name
};

std::string lowered(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}
std::string withoutUnit(const std::string& s) { return lowered(s.substr(0, s.find(" ("))); }

// Two names say the same when they do, or when one is the other with what its heading says before it.
bool sameName(const std::string& a, const std::string& b) {
    const std::string x = withoutUnit(a);
    const std::string y = withoutUnit(b);
    return x == y || x.ends_with(" " + y) || y.ends_with(" " + x);
}

} // namespace

TEST_CASE("A value is found by every name it is shown under, and has one name", "[ui][edit][inspector][param-tree][adr3443]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.loadFile(lightsScene()).has_value());
    // One effect of every kind.
    std::vector<world::EffectInstance> effects;
    for (const world::EffectSchema* schema : world::effectSchemas()) {
        world::EffectInstance e;
        e.kind = schema->kind;
        e.id = "effect" + std::to_string(effects.size());
        effects.push_back(e);
    }
    REQUIRE(effects.size() > 5);
    params::ParameterSet effectParams;
    (void)world::registerEffectParameters(effectParams, effects);

    std::vector<ed::ParamEntry> entries;
    std::set<std::string> present;
    const auto add = [&](const std::string& path, const std::string& label) {
        if (present.insert(path).second) {
            entries.push_back({path, label});
        }
    };
    for (const auto* p : engine.params().ordered()) {
        add(p->path(), p->label());
    }
    for (const auto* p : effectParams.ordered()) {
        add(p->path(), p->label());
    }
    for (const std::string& path : ed::environmentPaths()) {
        add(path, path.substr(path.rfind('/') + 1)); // as the engine labels what nobody named
    }
    std::vector<std::string> light;
    for (const char* leaf : {"enabled", "intensity", "color", "temperature", "tint", "position", "azimuth", "elevation", "range",
                             "innerCone", "outerCone", "width", "height", "radius", "castsShadow", "shadowStrength", "angularSize",
                             "shadowBias", "contactShadow", "volumetric"}) {
        light.push_back("lights/Lamp/" + std::string(leaf));
        add(light.back(), leaf);
    }
    for (const char* leaf : {"position", "rotation", "scale", "visible", "journey/distance"}) {
        add("nodes/Meadow/" + std::string(leaf), std::string(leaf).substr(std::string(leaf).rfind('/') + 1));
    }
    std::vector<std::string> material;
    for (const char* leaf : {"roughness", "fungi/emissiveFieldAmount", "reeds/emissiveFieldAmount"}) {
        material.push_back("nodes/Meadow/" + std::string(leaf));
        add(material.back(), std::string(leaf).ends_with("FieldAmount") ? "light wave" : leaf);
    }
    const ed::ParamTree tree = ed::ParamTree::build(entries);

    std::vector<ShownRow> rows;
    const auto take = [&](const ed::InspectorSection& section) {
        for (const ed::Group& g : section.groups) {
            for (const ed::RowSpec& r : g.rows) {
                if (r.path == g.gate) {
                    continue; // the heading's switch
                }
                const auto e = std::find_if(entries.begin(), entries.end(), [&](const ed::ParamEntry& p) { return p.path == r.path; });
                REQUIRE(e != entries.end());
                rows.push_back({r.path, g.title, r.label.empty() ? avgen::ui::kit::readableLabel(e->label, r.path) : r.label,
                                r.path.ends_with("emissiveFieldAmount")});
            }
        }
    };
    take(ed::environmentSection([](const std::string&) { return false; }));
    take(ed::cameraSection(1, false, tree.under("camera/")));
    for (const char* type : {"directional", "spot", "rect"}) {
        take(ed::lightSection("Lamp", type, light));
    }
    take(ed::nodeSection("Meadow"));
    take(ed::materialSection("Meadow", material));
    for (const world::EffectInstance& e : effects) {
        for (const ed::EffectRow& r : ed::effectRows(e)) {
            if (!r.path.ends_with("/enabled")) {
                rows.push_back({r.path, "", avgen::ui::kit::readableLabel(r.label, r.path), false}); // as its row does
            }
        }
    }
    REQUIRE(rows.size() > 150);

    const auto finds = [&](const std::string& words, const std::string& path) {
        ed::TreeLinesOptions o;
        o.search = words;
        for (const ed::TreeLine& l : ed::treeLines(tree, o).lines) {
            if (l.kind == ed::TreeLine::Kind::Value ? l.row.path == path : l.gate == path) {
                return true;
            }
        }
        return false;
    };
    std::map<std::string, std::string> named; // path -> the tree's name
    for (const auto& v : tree.values()) {
        named[v.path] = v.label;
    }
    for (const ShownRow& r : rows) {
        INFO(r.path << ": \"" << r.heading << "\" > \"" << r.label << "\", in the tree \"" << named[r.path] << "\"");
        CHECK(finds(r.label, r.path));
        CHECK(finds(r.path, r.path));
        CHECK(finds(named[r.path], r.path));
        if (r.heading == "Wind" || r.part) {
            CHECK(finds(r.heading + " " + r.label, r.path)); // read with its heading
        }
        if (!r.part) {
            CHECK(sameName(r.label, named[r.path]));
        }
    }
    // The ones that were reported.
    CHECK(finds("fog density", "scene/volumeDensity"));
    CHECK(finds("fog", "scene/volumeDensity"));
}
