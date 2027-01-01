#include "ui/edit/inspector_sections.hpp"

#include "ui/edit/param_tree.hpp"
#include "ui/kit/property_row_logic.hpp"
#include "ui/ui_logic.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <span>

namespace avgen::ui::edit {

using nlohmann::json;

namespace {

bool startsWith(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool contains(std::string_view s, std::string_view part) {
    return s.find(part) != std::string_view::npos;
}

std::string leafOf(const std::string& path, const std::string& prefix) {
    return startsWith(path, prefix) ? path.substr(prefix.size()) : path;
}

// A group named `title`, created on first use and kept in first-use order.
Group& groupNamed(std::vector<Group>& groups, const std::string& title) {
    for (Group& g : groups) {
        if (g.title == title) {
            return g;
        }
    }
    groups.push_back(Group{.title = title});
    return groups.back();
}

void dropEmpty(InspectorSection& s) {
    s.groups.erase(std::remove_if(s.groups.begin(), s.groups.end(), [](const Group& g) { return g.rows.empty(); }),
                   s.groups.end());
}

RowSpec row(std::string path, std::string label = {}, std::string note = {}, bool logarithmic = false) {
    RowSpec r;
    r.path = std::move(path);
    r.label = std::move(label);
    r.note = std::move(note);
    r.logarithmic = logarithmic;
    return r;
}

} // namespace

const char* sectionName(SectionId id) {
    switch (id) {
    case SectionId::Node: return "Node";
    case SectionId::Material: return "Material";
    case SectionId::Light: return "Light";
    case SectionId::Environment: return "Environment";
    case SectionId::Camera: return "Camera";
    }
    return "InspectorSection";
}

std::size_t InspectorSection::rowCount() const {
    std::size_t n = 0;
    for (const Group& g : groups) {
        n += g.rows.size();
    }
    return n;
}

std::vector<std::string> InspectorSection::paths() const {
    std::vector<std::string> out;
    for (const Group& g : groups) {
        if (!g.gate.empty()) {
            out.push_back(g.gate);
        }
        for (const RowSpec& r : g.rows) {
            if (r.path != g.gate) {
                out.push_back(r.path);
            }
        }
    }
    return out;
}

Owner ownerOf(std::string_view path) {
    const auto segment = [&](std::string_view prefix) -> std::string {
        if (!startsWith(path, prefix)) {
            return {};
        }
        const std::string_view rest = path.substr(prefix.size());
        const std::size_t slash = rest.find('/');
        return std::string(slash == std::string_view::npos ? rest : rest.substr(0, slash));
    };
    if (startsWith(path, "nodes/")) {
        return {OwnerKind::Node, segment("nodes/")};
    }
    if (startsWith(path, "lights/")) {
        return {OwnerKind::Light, segment("lights/")};
    }
    if (startsWith(path, "camera/")) {
        return {OwnerKind::Camera, {}};
    }
    if (startsWith(path, "env/") || startsWith(path, "scene/")) {
        return {OwnerKind::Environment, {}};
    }
    return {};
}

// ---- the node ----------------------------------------------------------------------------------------------------

std::string nodePrefix(const std::string& node) { return "nodes/" + node + "/"; }

InspectorSection nodeSection(const std::string& node) {
    const std::string p = nodePrefix(node);
    InspectorSection s;
    s.id = SectionId::Node;
    s.title = "Placement";
    Group g;
    g.rows.push_back(row(p + "position"));
    g.rows.push_back(row(p + "rotation", curatedName(p + "rotation")));
    g.rows.push_back(row(p + "scale"));
    g.rows.push_back(row(p + "visible"));
    g.rows.push_back(row(p + "journey/distance", curatedName(p + "journey/distance")));
    s.groups.push_back(std::move(g));
    return s;
}

namespace {

std::string materialGroup(const std::string& leaf) {
    if (contains(leaf, "emissive")) {
        return "Emission";
    }
    if (contains(leaf, "thinFilm")) {
        return "Thin film";
    }
    if (contains(leaf, "anisotropy")) {
        return "Anisotropy";
    }
    if (contains(leaf, "roughness") || contains(leaf, "metallic") || contains(leaf, "baseColor") || contains(leaf, "tint") ||
        contains(leaf, "opacity")) {
        return "Surface";
    }
    return "Other";
}

std::string leafName(std::string_view path) { return std::string(ui::parameterLeaf(path)); }

// The heading of one value of many parts, as the engine's label for it says it.
std::string partsTitle(const std::string& leaf) { return leaf == "emissiveFieldAmount" ? "Light wave" : kit::humaniseName(leaf); }

} // namespace

InspectorSection materialSection(const std::string& node, const std::vector<std::string>& materialPaths) {
    InspectorSection s;
    s.id = SectionId::Material;
    s.title = "Material";
    s.empty = "This node has no material controls.";
    const std::string prefix = nodePrefix(node);
    static constexpr std::array<std::string_view, 5> kOrder{"Surface", "Emission", "Thin film", "Anisotropy", "Other"};
    std::map<std::string, std::vector<RowSpec>> by;
    for (const std::string& path : materialPaths) {
        if (!startsWith(path, prefix)) {
            continue; // material.list matches by name fragment: another node's path is not this node's
        }
        if (startsWith(leafOf(path, prefix), "light")) {
            continue; // lightIntensity matches "tint" by accident: a node's own light is an exposed parameter
        }
        by[materialGroup(leafOf(path, prefix))].push_back(row(path));
    }
    for (const std::string_view name : kOrder) {
        if (const auto it = by.find(std::string(name)); it != by.end()) {
            Group g;
            g.title = std::string(name);
            // The same value of many parts of the object ("fungi/emissiveFieldAmount", "reeds/emissiveFieldAmount") is a
            // group of its own, a row for each part: twelve rows that all said "Light wave" told nobody which was which.
            std::map<std::string, std::size_t> alike;
            for (const RowSpec& r : it->second) {
                ++alike[leafName(r.path)];
            }
            std::vector<Group> parts;
            for (RowSpec& r : it->second) {
                const std::string leaf = leafName(r.path);
                const std::string part = leafName(r.path.substr(0, r.path.size() - leaf.size() - 1));
                if (alike[leaf] < 2) {
                    g.rows.push_back(std::move(r));
                    continue;
                }
                const std::string title = partsTitle(leaf);
                auto at = std::find_if(parts.begin(), parts.end(), [&](const Group& p) { return p.title == title; });
                if (at == parts.end()) {
                    parts.push_back({});
                    at = std::prev(parts.end());
                    at->title = title;
                    at->open = false;
                }
                r.label = kit::humaniseName(part);
                at->rows.push_back(std::move(r));
            }
            if (!g.rows.empty()) {
                s.groups.push_back(std::move(g));
            }
            for (Group& p : parts) {
                s.groups.push_back(std::move(p));
            }
        }
    }
    return s;
}

// ---- a light -----------------------------------------------------------------------------------------------------

std::string lightIdOf(const std::string& name) {
    std::string id = name;
    for (char& c : id) {
        if (c == '/' || c == ' ' || c == '.') {
            c = '_';
        }
    }
    return id;
}

std::string lightPrefix(const std::string& id) { return "lights/" + id + "/"; }

std::string intensityLabel(const std::string& type) {
    if (type == "directional") {
        return "Intensity (lux)";
    }
    if (type == "point" || type == "spot") {
        return "Intensity (cd)";
    }
    return "Intensity (nits)";
}

namespace {

bool isArea(const std::string& type) {
    return type == "rect" || type == "disk" || type == "tube" || type == "sphere";
}

} // namespace

InspectorSection lightSection(const std::string& id, const std::string& type, const std::vector<std::string>& hits) {
    const std::string prefix = lightPrefix(id);
    InspectorSection s;
    s.id = SectionId::Light;
    s.title = "Light";
    s.empty = "This light has no values to set here.";
    const std::set<std::string> present(hits.begin(), hits.end());
    const auto have = [&](const std::string& leaf) { return present.contains(prefix + leaf); };

    Group top;
    if (have("enabled")) {
        top.rows.push_back(row(prefix + "enabled"));
    }
    s.groups.push_back(std::move(top));

    const auto add = [&](const std::string& title, const std::vector<RowSpec>& wanted, std::string note = {}) {
        Group g;
        g.title = title;
        for (const RowSpec& r : wanted) {
            if (have(r.path)) { // `r.path` is a leaf here; made absolute below
                RowSpec full = r;
                full.path = prefix + r.path;
                if (full.label.empty()) {
                    full.label = curatedName(full.path);
                }
                g.rows.push_back(std::move(full));
            }
        }
        if (!g.rows.empty() && !note.empty()) {
            g.rows.back().note = std::move(note);
        }
        s.groups.push_back(std::move(g));
    };

    add("Emission",
        {row("intensity", intensityLabel(type), {}, true), row("color"), row("temperature"),
         row("tint")},
        "Colour and temperature multiply: 6500 K is neutral and leaves the colour alone.");
    std::string where;
    if (type == "directional" || type == "spot") {
        where = "Where the light comes FROM, in world space.";
    }
    if (type == "directional") {
        where += " A directional light's position does not shade; it is where the gizmo sits.";
    }
    add("Placement", {row("position"), row("azimuth"), row("elevation")}, where);
    std::string shape;
    if (type == "spot") {
        shape = "The renderer clamps both cone angles at 90 degrees.";
    } else if (isArea(type)) {
        shape = "Rect uses width x height; Disk and Sphere use radius; Tube uses both. Intensity is nits over that area.";
    } else if (type != "directional") {
        shape = "A range of 0 is no cutoff: the inverse square is the falloff.";
    }
    add("Shape",
        {row("range"), row("innerCone"), row("outerCone"), row("width"), row("height"), row("radius")},
        shape);
    std::string shadow = "Angular size is the source's apparent diameter and drives the penumbra.";
    if (type == "directional") {
        shadow += " Only one directional light casts a cascaded shadow per frame.";
    } else if (isArea(type)) {
        shadow += " An area light shadows through a cube map and competes for the same eight shadow views.";
    }
    add("Shadows",
        {row("castsShadow"), row("shadowStrength"), row("angularSize"), row("shadowBias"), row("contactShadow")},
        shadow);
    add("Atmosphere", {row("volumetric")}, "How much this light lights the fog.");

    // Anything the engine registered that the table does not know: shown, never dropped.
    std::set<std::string> shown;
    for (const Group& g : s.groups) {
        for (const RowSpec& r : g.rows) {
            shown.insert(r.path);
        }
    }
    Group other;
    other.title = "Other";
    for (const std::string& path : hits) {
        if (startsWith(path, prefix) && !shown.contains(path)) {
            other.rows.push_back(row(path));
        }
    }
    s.groups.push_back(std::move(other));
    dropEmpty(s);
    return s;
}

json addLightPatch(const std::string& type, const std::string& name, const float position[3], const float direction[3],
                   bool firstLight) {
    json value = {{"name", name},
                  {"type", type},
                  {"position", {position[0], position[1], position[2]}},
                  {"direction", {direction[0], direction[1], direction[2]}},
                  {"color", {1.0f, 1.0f, 1.0f}}};
    // The unit is per kind, so the default that makes the light visible is too (the legacy panel's makeLight).
    if (type == "directional") {
        value["intensity"] = 3.0f;
        value["castsShadow"] = true;
    } else if (type == "point") {
        value["intensity"] = 40.0f;
    } else if (type == "spot") {
        value["intensity"] = 120.0f;
        value["innerCone"] = 16.0f;
        value["outerCone"] = 28.0f;
        value["castsShadow"] = true;
    } else {
        value["intensity"] = 12.0f;
        value["width"] = 2.0f;
        value["height"] = 1.2f;
    }
    if (firstLight) {
        return json::array({json{{"op", "add"}, {"path", "/lights"}, {"value", json::array({std::move(value)})}}});
    }
    return json::array({json{{"op", "add"}, {"path", "/lights/-"}, {"value", std::move(value)}}});
}

json removeLightPatch(const json& lights, const std::string& name) {
    if (!lights.is_array()) {
        return json::array();
    }
    for (std::size_t i = 0; i < lights.size(); ++i) {
        const json& l = lights[i];
        if (l.is_object() && l.value("name", std::string{}) == name) {
            const std::string at = "/lights/" + std::to_string(i);
            return json::array({json{{"op", "test"}, {"path", at + "/name"}, {"value", name}},
                                json{{"op", "remove"}, {"path", at}}});
        }
    }
    return json::array();
}

// ---- the environment ------------------------------------------------------------------------------------------------

namespace {

struct EnvRow {
    const char* path;
    const char* label;
    const char* note;
    bool log;
};

// The legacy Environment panel's "Sky and fog" rows, in its order, with its words.
constexpr EnvRow kSkyAndFog[] = {
    {"scene/volumeDensity", "Fog density", "", false},
    {"scene/fogColor", "Fog colour", "The colour of the air. Fog takes sky overrides it with the sky's colour in the far distance.", false},
    {"scene/fogSky", "Fog takes sky",
     "At 1 the far distance fades into the sky behind it, aurora included, instead of into the fog colour.", false},
    {"scene/fogSkyDistance", "Fog takes sky from (m)", "Where the fog has become the sky: nearer air keeps the fog colour. 0 is automatic.", false},
    {"scene/fogHeight", "Fog height (m)", "", false},
    {"scene/fogHeightFalloff", "Fog height falloff", "", false},
    {"scene/fogUpperDensity", "Fog upper density", "", false},
    {"scene/fogHeightCurve", "Fog height curve", "", false},
    {"scene/fogGroundFollow", "Fog follows ground",
     "0 is the flat plane at Fog height; 1 measures that height from the ground under each point. Inert in a scene with no terrain.", false},
    {"scene/fogPooling", "Fog pools in valleys",
     "The layer pools in the basins. At 1 it is measured from the basins alone and Fog follows ground has no effect.", false},
    {"scene/horizonDensity", "Horizon density", "The air grows denser with distance from the eye: 1 doubles it a kilometre out.", false},
    {"scene/volumeShadowSteps", "Fog shadow steps",
     "A bank lights from a direction and casts a shaft. The cost scales with how many lights light the fog: about +10 ms per light at 4 steps.", false},
    {"scene/volumeShadowStrength", "Fog shadow strength", "", false},
    {"scene/volumeLocalLights", "Local lights in fog", "", false},
    {"scene/volumeMaxDistance", "Fog march distance (m)", "", true},
    {"scene/fogHeightAmount", "Surface fog follows layer",
     "At 0 the distance fog is a uniform slab; at 1 a ridge standing clear of the mist is seen through the air between it and the eye.", false},
    {"env/intensity", "Ambient", "", false},
    {"env/sky/intensity", "Sky intensity", "", false},
};

// The rest of environment.get's vocabulary: what the legacy Parameters list showed under env/ and scene/ that the
// legacy Environment panel did not.
constexpr EnvRow kSky[] = {
    {"env/sky/enabled", "Sky", "", false},
    {"env/sky/background", "Show sky as background", "", false},
    {"env/sky/zenithColor", "Zenith colour", "", false},
    {"env/sky/horizonColor", "Horizon colour", "", false},
    {"env/sky/groundColor", "Ground colour", "", false},
    {"env/sky/sunColor", "Sun colour", "", false},
    {"env/sky/sunIntensity", "Sun intensity", "", false},
    {"env/sky/sunSize", "Sun size", "", false},
    {"env/sky/sunGlow", "Sun glow", "", false},
    {"env/sky/haze", "Haze", "", false},
    {"env/rotation", "Environment rotation", "", false},
    {"scene/brightness", "Scene brightness", "", false},
    {"scene/keyLight", "Key light scale", "", false},
    {"scene/volumeScattering", "Fog scattering", "", false},
    {"scene/stylized", "Stylized", "", false},
};

constexpr EnvRow kWind[] = {
    {"scene/windSpeed", "Wind speed", "", false},
    {"scene/windDirection", "Wind direction (radians)", "", false},
    {"scene/wind/gustAmount", "Gust amount", "", false},
    {"scene/wind/gustScale", "Gust scale (m)", "", false},
    {"scene/wind/gustSpeed", "Gust speed (m/s)", "", false},
    {"scene/wind/gustSharpness", "Gust sharpness", "", false},
    {"scene/wind/turbulence", "Turbulence (radians)", "", false},
    {"scene/wind/turbulenceScale", "Turbulence scale (m)", "", false},
    {"scene/wind/turbulenceSpeed", "Turbulence speed (m/s)", "", false},
    {"scene/wind/regionScale", "Region scale (m)", "", false},
    {"scene/wind/regionAmount", "Region amount", "", false},
    {"scene/wind/regionDrift", "Region drift", "", false},
    {"scene/wind/flutterScale", "Flutter scale (m)", "", false},
};

constexpr const char* kWindGate = "scene/wind/enabled";

struct LeafName {
    std::string_view leaf;
    std::string_view name;
};
constexpr LeafName kLightNames[] = {
    {"color", "Colour"},          {"azimuth", "Azimuth (deg)"},      {"elevation", "Elevation (deg)"},
    {"range", "Range (m)"},       {"innerCone", "Inner cone (deg)"}, {"outerCone", "Outer cone (deg)"},
    {"width", "Width (m)"},       {"height", "Height (m)"},          {"radius", "Radius (m)"},
    {"castsShadow", "Cast shadows"}, {"angularSize", "Angular size (deg)"}, {"volumetric", "In-scatter"},
};
constexpr LeafName kNodeNames[] = {{"rotation", "Rotation (degrees)"}, {"journey/distance", "Journey anchor"}};

} // namespace

std::string curatedName(std::string_view path) {
    // What is left of an object's or a light's path after its name.
    const auto leafUnder = [&](std::string_view root) -> std::string_view {
        if (!startsWith(path, root)) {
            return {};
        }
        const std::size_t slash = path.find('/', root.size());
        return slash == std::string_view::npos ? std::string_view{} : path.substr(slash + 1);
    };
    const auto find = [](std::span<const LeafName> names, std::string_view leaf) -> std::string {
        const auto at = std::find_if(names.begin(), names.end(), [&](const LeafName& n) { return n.leaf == leaf; });
        return at == names.end() ? std::string{} : std::string(at->name);
    };
    if (const std::string_view leaf = leafUnder("lights/"); !leaf.empty()) {
        return find(kLightNames, leaf);
    }
    if (const std::string_view leaf = leafUnder("nodes/"); !leaf.empty()) {
        return find(kNodeNames, leaf);
    }
    if (startsWith(path, "scene/") || startsWith(path, "env/")) {
        for (const std::span<const EnvRow> table : {std::span<const EnvRow>(kSkyAndFog), std::span<const EnvRow>(kSky), std::span<const EnvRow>(kWind)}) {
            for (const EnvRow& r : table) {
                if (path == r.path) {
                    return r.label;
                }
            }
        }
    }
    return {};
}

std::string_view curatedExtraWords(std::string_view path) {
    return startsWith(path, "lights/") && path.ends_with("/intensity") ? " (lux) (cd) (nits)" : "";
}

std::vector<std::string> environmentPaths() {
    std::vector<std::string> out;
    for (const EnvRow& r : kSkyAndFog) {
        out.push_back(r.path);
    }
    for (const EnvRow& r : kSky) {
        out.push_back(r.path);
    }
    out.push_back(kWindGate);
    for (const EnvRow& r : kWind) {
        out.push_back(r.path);
    }
    return out;
}

InspectorSection environmentSection(const std::function<bool(const std::string&)>& absent) {
    InspectorSection s;
    s.id = SectionId::Environment;
    s.title = "Environment";
    s.empty = "This scene registers no environment values.";
    const auto missing = [&](const char* path) { return absent && absent(path); };
    const auto build = [&](const std::string& title, const EnvRow* rows, std::size_t n) {
        Group g;
        g.title = title;
        for (std::size_t i = 0; i < n; ++i) {
            if (!missing(rows[i].path)) {
                g.rows.push_back(row(rows[i].path, withoutHeadings(rows[i].label, {title}), rows[i].note, rows[i].log));
            }
        }
        return g;
    };
    s.groups.push_back(build("Sky and fog", kSkyAndFog, std::size(kSkyAndFog)));
    s.groups.push_back(build("Sky", kSky, std::size(kSky)));
    Group wind = build("Wind", kWind, std::size(kWind));
    if (!missing("scene/windSpeed") && !missing(kWindGate)) {
        wind.gate = kWindGate;
        wind.rows.insert(wind.rows.begin(), row(kWindGate, "Enabled"));
    }
    s.groups.push_back(std::move(wind));
    dropEmpty(s);
    return s;
}

// ---- the camera ----------------------------------------------------------------------------------------------------

const char* cameraModeName(int mode) {
    return mode == 0 ? "orbit" : (mode == 1 ? "free" : "spline");
}

InspectorSection cameraSection(int mode, bool explicitFov, const std::vector<std::string>& hits) {
    InspectorSection s;
    s.id = SectionId::Camera;
    s.title = "Camera";
    s.empty = "This scene exposes no camera values.";
    static constexpr std::array<std::string_view, 6> kOrder{"Placement", "Lens", "Exposure", "Focus", "Motion", "Other"};
    std::map<std::string, std::vector<RowSpec>> by;
    std::set<std::string> toldAlready; // the ignored-because note and its fix are shown once per cause, on the first row
    for (const std::string& path : hits) {
        if (!startsWith(path, "camera/")) {
            continue;
        }
        const std::string leaf = path.substr(7);
        std::string group = "Other";
        if (startsWith(leaf, "lens/") || leaf == "fov" || leaf == "near" || leaf == "far") {
            group = "Lens";
        } else if (startsWith(leaf, "exposure/")) {
            group = "Exposure";
        } else if (startsWith(leaf, "focus/")) {
            group = "Focus";
        } else if (startsWith(leaf, "shake/") || startsWith(leaf, "breath/") || startsWith(leaf, "journey/")) {
            group = "Motion";
        } else if (leaf == "mode" || leaf == "position" || leaf == "target" || leaf == "distance" || leaf == "height" ||
                   leaf == "orbitSpeed" || startsWith(leaf, "orbitPivot") || startsWith(leaf, "spline") || leaf == "lookAhead" ||
                   leaf == "roll") {
            group = "Placement";
        }
        RowSpec r = row(path, path == "camera/mode" ? "Mode" : "");
        const ParameterInertness inert = parameterInertness(path, mode, explicitFov);
        if (inert.inert) {
            r.ignored = true;
            const std::string why = std::string(inert.because) + ", and this belongs to " + std::string(inert.belongsTo);
            if (toldAlready.insert(why).second) {
                r.ignoredWhy = why;
                r.fix = RowFix{std::string(inert.fixPath), inert.fixValue, std::string(inert.fixLabel)};
            }
        }
        by[group].push_back(std::move(r));
    }
    for (const std::string_view name : kOrder) {
        if (const auto it = by.find(std::string(name)); it != by.end()) {
            Group g;
            g.title = std::string(name);
            g.rows = it->second;
            if (name == "Placement") {
                // The mode first: it decides which of the rest the picture uses.
                std::stable_partition(g.rows.begin(), g.rows.end(), [](const RowSpec& r) { return r.path == "camera/mode"; });
            }
            s.groups.push_back(std::move(g));
        }
    }
    return s;
}

} // namespace avgen::ui::edit
