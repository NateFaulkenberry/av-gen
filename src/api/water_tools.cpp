// scene.create_water and scene.set_water (ADR-3171): the engine's water, placed where an agent says.
//
// The engine draws water for a gltf node's named material (ADR-2020, `waterMaterials`): ripples, a shoreline that fades
// out against the ground it meets, reflections of what stands around it, colour with depth. Until these tools an agent
// that wanted a pond had to bring a model with a sheet of the right material in it, and when it had none it drew a flat
// glossy box instead. create_water makes the sheet itself from an outline, an ellipse or a centreline, writes it into the
// project as a small model, and sets the node up the way the scene file would; set_water changes the look afterwards.
// Both write the scene through the same patch machinery as document.patch, so each is one undo step and saves with the
// project.

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/open_for_write.hpp"
#include "api/path_policy.hpp"
#include "api/schema_types.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "scene/composition.hpp"
#include "scene/water_sheet.hpp"
#include "scene/water_surface.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <set>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;
namespace fs = std::filesystem;

namespace {

// A stream made from a path runs at this unless told otherwise: an ordinary brook, metres per second.
constexpr float kDefaultStreamFlow = 0.5f;

json anything(std::string description) { return json{{"description", std::move(description)}}; }

ai::ToolResult refuse(ai::ToolErrorCode code, std::string message, std::string recovery, json details = nullptr) {
    return ai::ToolResult::failure(code, std::move(message), std::move(recovery), std::move(details));
}

// The keys of a water object this tool takes. The scene reader ignores a key it does not know without a word, which
// is how a misspelt `clarty` would pass; here it is refused with the near names. (The stylised flow streaks and the
// seam "tears" are reachable through document.patch.)
const std::set<std::string>& waterKeys() {
    static const std::set<std::string> keys = {
        "enabled",       "shallow",       "shallowColor",   "deepColor",    "roughness",       "emissiveIntensity",
        "emissiveColor", "clarity",       "maxOpacity",     "edgeFade",     "fresnel",         "reflectionTint",
        "reflection",    "specular",      "ripple",         "rippleScale",  "rippleSpeed",     "chop",
        "foam",          "foamWidth",     "foamColor",      "refraction",   "glow",            "glowColor",
        "glowScale",     "glowCoverage",  "glowDepth",      "sparkle",      "sparkleColor",    "swell",
        "ssr",           "ssrDistance",   "ssrSteps",       "ssrGain",      "transmission",    "absorption",
        "undulation",    "undulationScale", "roughnessVariation", "reflectionRays", "skyMirror", "ssrTint",
        "ssrBlur",       "ssrEdgeFade",   "reflectBlended", "flow", "whitewater", "wakeLength", "cascade", "splash"};
    return keys;
}

std::size_t editDistance(const std::string& a, const std::string& b) {
    std::vector<std::size_t> row(b.size() + 1);
    for (std::size_t j = 0; j <= b.size(); ++j) {
        row[j] = j;
    }
    for (std::size_t i = 1; i <= a.size(); ++i) {
        std::size_t diagonal = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= b.size(); ++j) {
            const std::size_t up = row[j];
            const bool same = std::tolower(static_cast<unsigned char>(a[i - 1])) == std::tolower(static_cast<unsigned char>(b[j - 1]));
            row[j] = std::min({row[j] + 1, row[j - 1] + 1, diagonal + (same ? 0 : 1)});
            diagonal = up;
        }
    }
    return row[b.size()];
}

std::vector<std::string> nearKeys(const std::string& given) {
    std::vector<std::pair<std::size_t, std::string>> scored;
    for (const std::string& k : waterKeys()) {
        const std::size_t d = editDistance(given, k);
        if (d * 3 <= std::max(given.size(), k.size())) {
            scored.emplace_back(d, k);
        }
    }
    std::sort(scored.begin(), scored.end());
    std::vector<std::string> out;
    for (std::size_t i = 0; i < scored.size() && i < 3; ++i) {
        out.push_back(scored[i].second);
    }
    return out;
}

// The starting looks. Daylight-first values: the engine's own defaults are tuned for a night river, so a pond made with
// none of them reads as black glass in a lit scene. Each is a starting point to override with `water`.
json lookJson(const std::string& look) {
    if (look == "lake") {
        return json{{"shallowColor", {0.06, 0.20, 0.22}}, {"deepColor", {0.01, 0.06, 0.09}}, {"shallow", 3.0}, {"clarity", 3.0},
                    {"edgeFade", 0.5}, {"maxOpacity", 0.97}, {"fresnel", 0.08}, {"reflection", 1.0},
                    {"reflectionTint", {0.8, 0.9, 1.0}}, {"specular", 1.5}, {"roughness", 0.04}, {"ripple", 0.45},
                    {"rippleScale", 0.35}, {"rippleSpeed", 0.6}, {"chop", 0.3}, {"foam", 0.2}, {"foamWidth", 0.3},
                    {"refraction", 0.12}};
    }
    if (look == "stream") {
        return json{{"shallowColor", {0.08, 0.20, 0.17}}, {"deepColor", {0.015, 0.06, 0.06}}, {"shallow", 0.8}, {"clarity", 1.6},
                    {"edgeFade", 0.12}, {"maxOpacity", 0.9}, {"fresnel", 0.08}, {"reflection", 1.0},
                    {"reflectionTint", {0.8, 0.9, 1.0}}, {"specular", 2.0}, {"roughness", 0.06}, {"ripple", 0.3},
                    {"rippleScale", 1.4}, {"rippleSpeed", 1.0}, {"chop", 0.3}, {"foam", 0.45}, {"foamWidth", 0.12},
                    {"refraction", 0.1}, {"whitewater", 1.0}, {"wakeLength", 2.5}, {"cascade", 1.2},
                    {"splash", 1.0}};
    }
    // pond
    return json{{"shallowColor", {0.07, 0.17, 0.13}}, {"deepColor", {0.012, 0.045, 0.045}}, {"shallow", 1.2}, {"clarity", 1.0},
                {"edgeFade", 0.3}, {"maxOpacity", 0.95}, {"fresnel", 0.09}, {"reflection", 1.0},
                {"reflectionTint", {0.8, 0.9, 1.0}}, {"specular", 1.5}, {"roughness", 0.05}, {"ripple", 0.22},
                {"rippleScale", 0.8}, {"rippleSpeed", 0.5}, {"chop", 0.3}, {"foam", 0.2}, {"foamWidth", 0.15},
                {"refraction", 0.08}};
}

// How much of the world the surface reflects. `scene`: the frame's own reflection by a march (trees, banks and sky all
// show) plus the sky mirror and the bed seen through the water; roughly 2-3 ms at 1080p for half a frame of water.
// `sky`: the environment alone, the cheapest.
void applyReflections(json& water, const std::string& mode, float extent) {
    if (mode == "sky") {
        for (const char* k : {"ssr", "skyMirror", "transmission"}) {
            water[k] = 0.0;
        }
        return;
    }
    water["ssr"] = 1.0;
    water["ssrDistance"] = std::clamp(extent * 3.0f, 40.0f, 400.0f);
    water["ssrSteps"] = 64;
    water["skyMirror"] = 1.0;
    water["transmission"] = 0.7;
    water["reflectBlended"] = true;
}

// A `water` object the caller gave, checked key by key, laid over `into`.
std::optional<ai::ToolResult> mergeWater(json& into, const json& given) {
    if (!given.is_object()) {
        return refuse(ai::ToolErrorCode::InvalidArguments, "water must be an object of water settings",
                      "see docs/water.md for the keys, e.g. {\"clarity\": 2.0, \"ripple\": 0.3}", json{{"field", "water"}});
    }
    for (const auto& [key, value] : given.items()) {
        if (!waterKeys().contains(key)) {
            const auto near = nearKeys(key);
            std::string list;
            for (const std::string& n : near) {
                list += (list.empty() ? "'" : ", '") + n + "'";
            }
            return refuse(ai::ToolErrorCode::InvalidArguments,
                          fmt::format("'{}' is not a water setting{}", key, near.empty() ? "" : "; did you mean " + list + "?"),
                          "the keys are listed under water in the tool description; a misspelt one would be ignored by the scene",
                          json{{"field", "water." + key}, {"didYouMean", near}});
        }
        into[key] = value;
    }
    return std::nullopt;
}

// The materials of a model that can be drawn as water (a posed mesh cannot), in the order the file has them.
std::vector<std::string> modelMaterials(const scene::CompositionNode& node) {
    std::vector<std::string> out;
    if (node.kind != scene::NodeKind::Gltf || !node.sceneAsset) {
        return out;
    }
    const scene::Scene& model = node.sceneAsset->scene;
    for (const scene::Entity& e : model.entities) {
        const bool posed = e.rig != scene::kInvalidRig || (e.mesh < model.meshes.size() && model.meshes[e.mesh].skinned());
        if (!e.materialName.empty() && !posed && std::find(out.begin(), out.end(), e.materialName) == out.end()) {
            out.push_back(e.materialName);
        }
    }
    return out;
}

std::string quotedList(const std::vector<std::string>& names) {
    std::string out;
    for (std::size_t i = 0; i < names.size() && i < 12; ++i) {
        out += (out.empty() ? "'" : ", '") + names[i] + "'";
    }
    return names.size() > 12 ? out + fmt::format(" and {} more", names.size() - 12) : out;
}

// What a model's own material says about its water, laid over a look: its colour, its roughness, and what its glass
// absorbs. Returns the settings it gave. A colour that comes from a picture, or plain white, says nothing.
json laysModelMaterial(json& water, const scene::CompositionNode& node, const std::string& material) {
    json took = json::array();
    const scene::Material* m = nullptr;
    for (const scene::Entity& e : node.sceneAsset->scene.entities) {
        if (e.materialName == material) {
            m = &e.material;
            break;
        }
    }
    if (m == nullptr) {
        return took;
    }
    const auto rgb = [](const glm::vec3& c) { return json::array({c.r, c.g, c.b}); };
    if (!m->baseColorTexture.valid() && std::min({m->baseColor.r, m->baseColor.g, m->baseColor.b}) < 0.9f) {
        water["shallowColor"] = rgb(m->baseColor);
        water["deepColor"] = rgb(m->baseColor * 0.3f);
        took.insert(took.end(), {"shallowColor", "deepColor"});
    }
    if (!m->metallicRoughnessTexture.valid()) {
        water["roughness"] = std::clamp(m->roughness, 0.02f, 0.4f);
        took.push_back("roughness");
    }
    const glm::vec3 absorbed = m->refraction.absorption;
    const float mean = (absorbed.r + absorbed.g + absorbed.b) / 3.0f;
    if (mean > 1e-4f) {
        water["absorption"] = rgb(absorbed);
        water["clarity"] = std::clamp(1.0f / mean, 0.2f, 20.0f);
        took.insert(took.end(), {"absorption", "clarity"});
    }
    return took;
}

std::string fileStem(const std::string& name) {
    std::string out;
    for (const char c : name) {
        out += (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') ? c : '_';
    }
    return out.empty() ? std::string("water") : out;
}

ai::ToolAnnotations editAnnotations(const char* why) {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.idempotent = false;
    a.undoable = true;
    a.requiresMainThread = true;
    a.permissions = {"read"};
    a.requirements = {"composition"};
    a.executionClass = ai::ExecutionClass::Structural;
    return ai::withLive(a, ai::LiveShow::Never, why);
}

std::optional<glm::vec2> xz(const json& p) {
    if (!p.is_array() || p.size() != 2 || !p[0].is_number() || !p[1].is_number()) {
        return std::nullopt;
    }
    return glm::vec2(p[0].get<float>(), p[1].get<float>());
}

std::string keyList() {
    std::string out;
    for (const std::string& k : waterKeys()) {
        out += (out.empty() ? "" : ", ") + k;
    }
    return out;
}

// How many surfaces the scene already draws, from terrains and from every node's waterMaterials.
std::size_t waterSurfacesInScene(const scene::Composition& comp, const std::string& except) {
    std::size_t count = 0;
    for (const auto& n : comp.nodes()) {
        if (!n || n->name == except) {
            continue;
        }
        if (n->kind == scene::NodeKind::Terrain && n->terrain.water.enabled) {
            ++count;
        }
        for (const auto& wm : n->waterMaterials) {
            count += wm.settings.enabled ? 1 : 0;
        }
    }
    return count;
}

std::size_t nodeIndexInDocument(const json& doc, const std::string& name) {
    const json& nodes = doc.at("nodes");
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].value("name", std::string{}) == name) {
            return i;
        }
    }
    return nodes.size();
}

} // namespace

void registerWaterTools(ai::ToolRegistry& registry) {
    {
        ai::Tool tool;
        tool.definition.name = "scene.create_water";
        tool.definition.title = "Create a body of water";
        tool.definition.description =
            "Put the engine's real water in the scene: a pond, a lake, or a stream that flows. Use this, "
            "never a flat box or plane with a glossy material: it has ripples, a shoreline that fades out where the "
            "surface meets the ground, colour that deepens with depth, and it reflects the trees and sky around it. "
            "Give the shape one of three ways. `outline`: the bank as [x, z] points in metres, in order round the "
            "water (3 to 500, a simple loop that does not cross itself; a natural pond is an irregular loop of 8 to 20 "
            "points). `ellipse`: {center: [x, z], size: [width, depth]} for a round pool. `path`: a centreline of "
            "[x, z] or [x, y, z] points with a `width` in metres, for a stream or river, given from upstream to "
            "downstream: it is smoothed into a bending channel and a bend tighter than the width is refused. A point "
            "may carry its own width as [x, y, z, width] for a stream that narrows and widens. y per point lets the "
            "surface step down along the run, and the height between points never rises before a drop. A path's water "
            "flows: ripples and foam travel down the channel at `flow` metres per second (default 0.5; 0.2 a lazy "
            "brook, 1 to 1.5 a lively stream, 2 and up a torrent; 0 still), faster where the path is steeper or the "
            "channel narrower, slower at the banks. `level` is the water's height in world metres (y), for an outline or an ellipse and for a path whose "
            "points have no y. Set it a little above the lowest part of the ground you want it to fill (0.1 to 0.4 m "
            "over the bed), and below the banks: where the ground rises through the surface the water ends, softly, "
            "so the outline only has to be roughly right and may run under the bank (make it wider than the visible "
            "pool by a metre or two). The ground must dip below the level there, or no water shows: shape the "
            "terrain or the model first, then lay the water in the hollow. An outline or an ellipse is still water. `look` picks the starting colours and ripples (pond: green-brown and calm; lake: "
            "clear and open; stream: clear, shallow, busy ripples), `reflections` how much of the world it mirrors "
            "(scene: the surrounding objects and sky, the default, about 2-3 ms a frame at 1080p for half a frame of "
            "water; sky: the sky alone, the cheapest). `water` overrides any of these settings: " +
            keyList() +
            ". Colours are linear [r, g, b]; clarity is metres of water the bed shows through; ripple and rippleScale "
            "(cycles per metre) are the surface's movement; fresnel 0.05-0.15 in daylight, 0.25-0.35 at night. "
            "Moving water makes its own foam (the stream look has it on): `whitewater` (0 none, 1 the stream look, up "
            "to 4) is the foam a current piles against rocks, posts and banks standing in it and trails behind them for "
            "`wakeLength` metres, and the froth on fast water; `cascade` whitens any reach steeper than about 20 "
            "degrees; `splash` (0 none, 1 the stream look, up to 4) is what a falls does where it lands: foam and rings "
            "spreading on the water at its foot, and spray, bigger for a taller drop. For a small falls, give the path two points close together (half a metre to a metre apart) "
            "with the second lower by the drop, over ground that steps down there too: the water pours down the "
            "face white, boils at its foot and throws up spray. Still water has no whitewater whatever it is set to. A scene "
            "draws at most 8 water surfaces in all. The tool writes the sheet into the project (assets/water/) as a "
            "model and adds a node for it at the surface's centre; change it later with scene.set_water, move it "
            "with scene.set_node_transform (its y is the level), delete it with scene.delete_node. The edit is one "
            "undo step and saves with the project. `dryRun` checks and reports and changes nothing.";
        tool.definition.inputSchema = schema::object(
            {{"name", schema::string("Node name; must not already exist")},
             {"outline", schema::array(schema::array(schema::number("metres"), "[x, z]", 2, 2), "The bank, in order", 3, 500)},
             {"ellipse", schema::object({{"center", schema::array(schema::number("metres"), "[x, z]", 2, 2)},
                                         {"size", schema::array(schema::number("metres"), "[width, depth]", 2, 2)}},
                                        {"center", "size"})},
             {"path", schema::array(anything("[x, z], [x, y, z] or [x, y, z, width]"), "The stream's centreline, upstream first", 2, 120)},
             {"width", schema::number("For a path: the channel's width in metres (a point given as [x, y, z, width] has its own)", 0.1, 2000)},
             {"flow", schema::number("For a path: the current's ordinary speed, metres per second (default 0.5; 0 = still)", 0, 20)},
             {"level", schema::number("The surface's height in world metres (y)", -10000, 10000)},
             {"look", schema::string("Starting colours and ripples (default pond)", {"pond", "lake", "stream"})},
             {"reflections", schema::string("scene (default) or sky", {"scene", "sky"})},
             {"water", anything("Water settings that override the look (see the description for the keys)")},
             {"dryRun", schema::boolean("Check only; write nothing and change nothing")}},
            {"name"});
        tool.definition.outputSchema = schema::object(
            {{"name", schema::string("The node")},
             {"level", schema::number("The surface's height (world y); the lowest point, when a path steps down")},
             {"areaSquareMetres", schema::number("The surface's area")},
             {"triangles", schema::integer("Triangles in the sheet")},
             {"bounds", anything("{min, max}: the sheet's world extent in metres")},
             {"look", schema::string("The look used")},
             {"flow", schema::number("The current's ordinary speed, metres per second (0 = still)")},
             {"speeds", anything("For a path: {ordinary, fastest, slowest} midstream speeds in metres per second along the run")},
             {"asset", schema::string("The sheet's model in the project, when written")},
             {"waterSurfaces", schema::integer("Water surfaces the scene now draws (at most 8)")},
             {"warnings", schema::array(schema::string("warning"), "Things worth a look; the call still went ahead")},
             {"dryRun", schema::boolean("Nothing was changed")},
             {"changed", schema::boolean("The scene was edited")}},
            {"name", "dryRun", "changed"}, true);
        tool.definition.annotations = editAnnotations("rebuilds the scene to draw the new surface, which stalls the live frame");
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            using ai::ToolErrorCode;
            app::Engine& engine = ctx.engine();
            scene::Composition* comp = engine.composition();
            if (comp == nullptr) {
                return refuse(ToolErrorCode::FailedPrecondition, "this session has no composition to put water in",
                              "create a project with a scene (project.create {scene: \"empty\"}) or open one that has a scene");
            }
            const std::string name = args.value("name", std::string{});
            const bool dryRun = args.value("dryRun", false);
            if (name.empty()) {
                return refuse(ToolErrorCode::InvalidArguments, "a body of water needs a name", "pass `name`, such as \"pond\"");
            }
            if (comp->findNode(name) != nullptr) {
                return refuse(ToolErrorCode::Conflict, fmt::format("a node called '{}' already exists", name),
                              "names address nodes everywhere else in this API; use scene.set_water to change that one");
            }
            const int shapes = int(args.contains("outline")) + int(args.contains("ellipse")) + int(args.contains("path"));
            if (shapes != 1) {
                return refuse(ToolErrorCode::InvalidArguments,
                              shapes == 0 ? "give the water a shape: outline, ellipse or path" : "give one shape, not several",
                              "outline [[x, z], ...] for a pond, ellipse {center, size} for a round pool, or path [[x, z], ...] with a "
                              "width for a stream bed");
            }
            const std::string look = args.value("look", std::string(args.contains("path") ? "stream" : "pond"));
            const std::string reflections = args.value("reflections", std::string("scene"));
            if (look != "pond" && look != "lake" && look != "stream") {
                return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a look", look), "pond, lake or stream",
                              json{{"field", "look"}});
            }
            if (reflections != "scene" && reflections != "sky") {
                return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a reflections mode", reflections),
                              "scene or sky", json{{"field", "reflections"}});
            }
            const bool hasLevel = args.contains("level") && args.at("level").is_number();
            if (args.contains("level") && !hasLevel) {
                return refuse(ToolErrorCode::InvalidArguments, "level must be a number (world y, metres)", "e.g. -0.5",
                              json{{"field", "level"}});
            }
            const float level = hasLevel ? args.at("level").get<float>() : 0.0f;

            // ADR-3182: how fast a stream runs. A path carries the direction, so only a path takes it.
            float flow = 0.0f;
            if (args.contains("flow")) {
                if (!args.at("flow").is_number() || !(args.at("flow").get<float>() >= 0.0f) || args.at("flow").get<float>() > 20.0f) {
                    return refuse(ToolErrorCode::InvalidArguments, "flow must be a speed in metres per second, 0 to 20",
                                  "0.2 a lazy brook, 0.5 a stream, 1 to 1.5 a lively one, 2 and up a torrent; 0 is still",
                                  json{{"field", "flow"}});
                }
                if (!args.contains("path")) {
                    return refuse(ToolErrorCode::InvalidArguments, "flow needs a path: an outline or an ellipse has no downstream",
                                  "make a stream with path and width; a pond or a lake is still", json{{"field", "flow"}});
                }
                flow = args.at("flow").get<float>();
            } else if (args.contains("path")) {
                flow = kDefaultStreamFlow;
            }

            // The ring (and, for a path, the flowing strip it outlines).
            std::vector<glm::vec3> ring;
            std::optional<scene::WaterChannelMesh> channel;
            if (args.contains("outline")) {
                if (!hasLevel) {
                    return refuse(ToolErrorCode::InvalidArguments, "an outline needs a level (the surface's world y)",
                                  "pass `level`, a little above the lowest ground the water should fill", json{{"field", "level"}});
                }
                const json& o = args.at("outline");
                if (!o.is_array()) {
                    return refuse(ToolErrorCode::InvalidArguments, "outline must be an array of [x, z] points", "e.g. [[0,0],[5,0],[5,4]]",
                                  json{{"field", "outline"}});
                }
                for (std::size_t i = 0; i < o.size(); ++i) {
                    const auto p = xz(o[i]);
                    if (!p) {
                        return refuse(ToolErrorCode::InvalidArguments, fmt::format("outline point {} is not [x, z]", i),
                                      "each point is two numbers, metres", json{{"field", "outline"}});
                    }
                    ring.emplace_back(p->x, level, p->y);
                }
                if (auto ok = scene::checkWaterRing(ring, "the outline"); !ok) {
                    return refuse(ToolErrorCode::InvalidArguments, ok.error().message,
                                  "give a simple loop of points round the water, in order, that does not cross itself", json{{"field", "outline"}});
                }
            } else if (args.contains("ellipse")) {
                if (!hasLevel) {
                    return refuse(ToolErrorCode::InvalidArguments, "an ellipse needs a level (the surface's world y)",
                                  "pass `level`", json{{"field", "level"}});
                }
                const json& e = args.at("ellipse");
                const auto c = xz(e.value("center", json{}));
                const auto s = xz(e.value("size", json{}));
                if (!c || !s) {
                    return refuse(ToolErrorCode::InvalidArguments, "ellipse needs center [x, z] and size [width, depth]",
                                  "e.g. {center: [2, -3], size: [6, 4]}", json{{"field", "ellipse"}});
                }
                auto made = scene::waterEllipseRing(*c, *s, level, 48);
                if (!made) {
                    return refuse(ToolErrorCode::InvalidArguments, made.error().message, "sizes are metres, above 0", json{{"field", "ellipse"}});
                }
                ring = std::move(*made);
            } else {
                const json& pj = args.at("path");
                const bool hasWidth = args.contains("width") && args.at("width").is_number();
                const float width = hasWidth ? args.at("width").get<float>() : 0.0f;
                std::vector<scene::WaterChannelPoint> line;
                const auto allNumbers = [](const json& p) {
                    return std::all_of(p.begin(), p.end(), [](const json& v) { return v.is_number(); });
                };
                for (std::size_t i = 0; pj.is_array() && i < pj.size(); ++i) {
                    const json& p = pj[i];
                    if (!p.is_array() || p.size() < 2 || p.size() > 4 || !allNumbers(p)) {
                        return refuse(ToolErrorCode::InvalidArguments,
                                      fmt::format("path point {} is not [x, z], [x, y, z] or [x, y, z, width]", i), "metres",
                                      json{{"field", "path"}});
                    }
                    scene::WaterChannelPoint point;
                    if (p.size() == 2) {
                        if (!hasLevel) {
                            return refuse(ToolErrorCode::InvalidArguments,
                                          fmt::format("path point {} has no y and no level was given", i),
                                          "pass `level`, or give each point as [x, y, z]", json{{"field", "level"}});
                        }
                        point.position = glm::vec3(p[0].get<float>(), level, p[1].get<float>());
                    } else {
                        point.position = glm::vec3(p[0].get<float>(), p[1].get<float>(), p[2].get<float>());
                    }
                    if (p.size() == 4) {
                        point.width = p[3].get<float>();
                    } else if (hasWidth) {
                        point.width = width;
                    } else {
                        return refuse(ToolErrorCode::InvalidArguments, "a path needs a width (metres)",
                                      "pass `width`, such as 3, or give each point its own as [x, y, z, width]",
                                      json{{"field", "width"}});
                    }
                    line.push_back(point);
                }
                auto made = scene::buildWaterChannel(line);
                if (!made) {
                    return refuse(ToolErrorCode::InvalidArguments, made.error().message,
                                  "fewer, wider-spaced points, or a narrower channel", json{{"field", "path"}});
                }
                ring = made->ring;
                channel = std::move(*made);
            }

            // The node sits at the ring's centre in x and z, at the lowest height of the ring.
            glm::vec3 lo = ring.front();
            glm::vec3 hi = ring.front();
            for (const glm::vec3& p : ring) {
                lo = glm::min(lo, p);
                hi = glm::max(hi, p);
            }
            const glm::vec3 origin(0.5f * (lo.x + hi.x), lo.y, 0.5f * (lo.z + hi.z));
            auto glb = channel ? scene::buildWaterMeshGlb(channel->positions, channel->normals, channel->uvs, channel->indices, origin)
                               : scene::buildWaterSheetGlb(ring, origin);
            if (!glb) {
                return refuse(ToolErrorCode::InvalidArguments, glb.error().message, "simplify the outline");
            }
            auto triangles = channel ? Result<std::vector<std::uint32_t>>(channel->indices) : scene::triangulateWaterRing(ring);
            const float extent = std::max(hi.x - lo.x, hi.z - lo.z);

            json water = lookJson(look);
            applyReflections(water, reflections, extent);
            if (channel) {
                water["flow"] = flow;
            }
            if (args.contains("water")) {
                if (auto bad = mergeWater(water, args.at("water"))) {
                    return *bad;
                }
            }

            json warnings = json::array();
            if (channel && channel->runsUphill) {
                warnings.push_back("the path's last point is higher than its first; water runs from the first point to the last, "
                                   "so give the points from upstream to downstream");
            }
            const std::size_t others = waterSurfacesInScene(*comp, name);
            if (others + 1 > scene::kMaxWaterSurfaces) {
                return refuse(ToolErrorCode::OutOfRange,
                              fmt::format("the scene already draws {} water surfaces and at most {} are allowed", others,
                                          scene::kMaxWaterSurfaces),
                              "delete one with scene.delete_node, or make this body part of an existing outline");
            }
            if (others + 1 >= scene::kMaxWaterSurfaces - 1) {
                warnings.push_back(fmt::format("the scene now draws {} of at most {} water surfaces", others + 1, scene::kMaxWaterSurfaces));
            }
            if (hi.y - lo.y > 0.001f && args.contains("outline")) {
                warnings.push_back("the outline's points are at different heights; the sheet follows them");
            }
            if (extent > 600.0f && reflections == "scene") {
                warnings.push_back("a surface this large with scene reflections costs more per frame; reflections \"sky\" is the cheap mode");
            }
            const float area = std::abs(scene::waterRingArea2(ring)) * 0.5f;

            json out{{"name", name},
                     {"level", lo.y},
                     {"areaSquareMetres", area},
                     {"triangles", triangles ? triangles->size() / 3 : 0},
                     {"bounds", json{{"min", {lo.x, lo.y, lo.z}}, {"max", {hi.x, hi.y, hi.z}}}},
                     {"look", look},
                     {"waterSurfaces", others + 1},
                     {"flow", water.value("flow", 0.0)},
                     {"dryRun", dryRun},
                     {"changed", false}};
            if (dryRun) {
                out["warnings"] = warnings;
                return ai::ToolResult::ok(std::move(out), fmt::format("dry run: '{}' would be {:.0f} m2 of water at y {:.2f}", name, area, lo.y));
            }

            // The sheet, written into the project (compensated if the call fails or its transaction rolls back).
            const fs::path folder = ctx.paths().projectFolder();
            if (folder.empty()) {
                return refuse(ToolErrorCode::FailedPrecondition, "water is written into the open project, and none is open",
                              "project.create or project.open first");
            }
            const auto dir = ctx.paths().forWrite((folder / "assets" / "water").string());
            if (!dir) {
                return ai::ToolResult::failure(dir.error());
            }
            std::error_code ec;
            fs::create_directories(*dir, ec);
            const fs::path target = *dir / (fileStem(name) + ".glb");
            const fs::path staging = *dir / ("." + fileStem(name) + ".glb.tmp");
            {
                std::ofstream f(staging, std::ios::binary);
                f.write(reinterpret_cast<const char*>(glb->data()), static_cast<std::streamsize>(glb->size()));
                if (!f) {
                    return refuse(ToolErrorCode::Unavailable, "cannot write the water sheet into the project", "check the project folder is writable");
                }
            }
            const bool existed = fs::exists(target, ec);
            const auto copied = copyFileAtomic(staging, target);
            fs::remove(staging, ec);
            if (!copied) {
                return refuse(ToolErrorCode::Unavailable, copied.error().message, "check the project folder is writable");
            }
            if (existed) {
                ctx.noteOverwrittenFile(target);
            } else {
                ctx.noteCreatedFile(target);
            }
            const std::string assetId = ctx.paths().assetIdFor(target);
            std::error_code same;
            const bool idReadsBack = !assetId.empty() && !engine.assetRegistry().baseDirectory().empty() &&
                                     engine.assetRegistry().baseDirectory().is_absolute() &&
                                     fs::equivalent(engine.assetRegistry().resolve(assetId), target, same);
            const std::string assetRef = idReadsBack ? assetId : target.generic_string();

            json node{{"name", name},
                      {"kind", "gltf"},
                      {"asset", assetRef},
                      {"position", {origin.x, origin.y, origin.z}},
                      {"waterMaterials", json{{scene::kWaterSheetMaterial, water}}}};
            const json before = comp->toJson();
            json ops = json::array({json{{"op", "add"}, {"path", fmt::format("/nodes/{}", before.at("nodes").size())}, {"value", node}}});
            ai::ToolResult patched = applySceneDocumentPatch(ops, false, ctx);
            if (!patched.success) {
                return patched;
            }
            for (const std::string& problem : comp->waterMaterialProblems()) {
                if (problem.find(name) != std::string::npos) {
                    warnings.push_back(problem);
                }
            }
            if (channel) {
                float slowest = scene::kWaterLaneHeadroom;
                for (const scene::WaterChannelSample& sample : channel->samples) {
                    slowest = std::min(slowest, sample.speed);
                }
                const float f = water.value("flow", 0.0f);
                out["speeds"] = json{{"ordinary", f}, {"fastest", f * channel->fastest}, {"slowest", f * slowest}};
            }
            out["asset"] = assetRef;
            out["warnings"] = warnings;
            out["changed"] = true;
            ctx.changes().note("nodes/" + name, "created water");
            return ai::ToolResult::ok(std::move(out), fmt::format("created '{}': {:.0f} m2 of {} water at y {:.2f}", name, area, look, lo.y));
        };
        registry.add(std::move(tool));
    }

    {
        ai::Tool tool;
        tool.definition.name = "scene.set_water";
        tool.definition.title = "Change a body of water";
        tool.definition.description =
            "Change the look of water made by scene.create_water, or of any glTF node's water material "
            "(scene.get_node shows a `water` entry on a material that is drawn as water). To turn an imported model's own "
            "water into the engine's, pass the node and `material`, the name of the model's water material: it starts "
            "from `look` (pond by default) in the model's own colour, roughness and clearness where the material states "
            "them (`fromModel` in the answer lists which), and anything you give goes over that. Then, only what you give changes: "
            "`flow` sets how fast the current runs, metres per second (0 still; a stream made from a path keeps its "
            "direction and its faster and slower reaches, all scaled together; a model's sheet runs downhill where it slopes; "
            "level water with no path drifts one way), "
            "`water` overrides settings one by one (a misspelt key is refused, with the near names), `look` starts over from "
            "pond, lake or stream, and `reflections` sets how much of the world it mirrors (scene or sky). `level` moves "
            "the whole surface to a new world height; the shape does not change (to reshape it, delete the node and "
            "create it again). `material` names the glTF material when the node has more than one water material (the "
            "water made by scene.create_water has one, \"Water\"). The edit is one undo step and saves with the project. "
            "`dryRun` checks and changes nothing.";
        tool.definition.inputSchema = schema::object(
            {{"name", schema::string("The water node, or a model with water in it")},
             {"material", schema::string("The glTF material: which one, when the node has several water materials, or the "
                                         "one to turn into water")},
             {"look", schema::string("Start over from this look", {"pond", "lake", "stream"})},
             {"reflections", schema::string("scene or sky", {"scene", "sky"})},
             {"water", anything("Water settings to change (the keys scene.create_water lists)")},
             {"flow", schema::number("The current's ordinary speed, metres per second (0 = still)", 0, 20)},
             {"level", schema::number("Move the surface to this world height (y)", -10000, 10000)},
             {"dryRun", schema::boolean("Check only; change nothing")}},
            {"name"});
        tool.definition.outputSchema = schema::object(
            {{"name", schema::string("The node")},
             {"material", schema::string("The material changed")},
             {"water", anything("The material's water settings now")},
             {"fromModel", schema::array(schema::string("setting"), "Settings taken from the model's material, when this "
                                                                    "call turned it into water")},
             {"level", schema::number("The node's y, when this call moved it")},
             {"warnings", schema::array(schema::string("warning"), "Things worth a look")},
             {"dryRun", schema::boolean("Nothing was changed")},
             {"changed", schema::boolean("The scene was edited")}},
            {"name", "material", "dryRun", "changed"}, true);
        tool.definition.annotations = editAnnotations("rebuilds the scene to redraw the water, which stalls the live frame");
        tool.definition.annotations.idempotent = true;
        tool.definition.since = kApiLevel;
        tool.execute = [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            using ai::ToolErrorCode;
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return refuse(ToolErrorCode::FailedPrecondition, "this session has no composition to edit",
                              "create a project with a scene, or open one that has a scene");
            }
            const std::string name = args.value("name", std::string{});
            const bool dryRun = args.value("dryRun", false);
            const scene::CompositionNode* node = comp->findNode(name);
            if (node == nullptr) {
                return refuse(ToolErrorCode::NotFound, fmt::format("no node named '{}'", name),
                              "scene.find_nodes {kind: gltf} lists the nodes");
            }
            const json existing = node->waterMaterialsJson.is_object() ? node->waterMaterialsJson : json::object();
            const std::vector<std::string> inModel = modelMaterials(*node);
            std::string material = args.value("material", std::string{});
            if (existing.empty() && inModel.empty()) {
                return refuse(ToolErrorCode::InvalidArguments,
                              fmt::format("'{}' has no water material; scene.create_water makes one", name),
                              "a terrain's own water is edited through its node parameters (parameter.search water)");
            }
            const bool turns = !material.empty() && !existing.contains(material); // a model's own material, made water now
            if (material.empty()) {
                if (existing.empty()) {
                    return refuse(ToolErrorCode::InvalidArguments, fmt::format("nothing in '{}' is drawn as water yet", name),
                                  "pass `material`, the one that should be: " + quotedList(inModel),
                                  json{{"field", "material"}, {"materials", inModel}});
                }
                if (existing.size() != 1) {
                    std::string names;
                    for (const auto& [k, v] : existing.items()) {
                        names += (names.empty() ? "'" : ", '") + k + "'";
                    }
                    return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' has several water materials: {}", name, names),
                                  "pass `material`", json{{"field", "material"}});
                }
                material = existing.begin().key();
            } else if (turns && std::find(inModel.begin(), inModel.end(), material) == inModel.end()) {
                return refuse(ToolErrorCode::NotFound, fmt::format("'{}' has no material '{}'", name, material),
                              inModel.empty() ? "scene.get_node lists the materials; one with a `water` entry is water"
                                              : "its materials: " + quotedList(inModel),
                              json{{"field", "material"}, {"materials", inModel}});
            }
            if (turns) {
                std::size_t drawn = waterSurfacesInScene(*comp, name);
                for (const auto& wm : node->waterMaterials) {
                    drawn += wm.settings.enabled ? 1 : 0;
                }
                if (drawn + 1 > scene::kMaxWaterSurfaces) {
                    return refuse(ToolErrorCode::OutOfRange,
                                  fmt::format("the scene already draws {} water surfaces and at most {} are allowed", drawn,
                                              scene::kMaxWaterSurfaces),
                                  "delete one with scene.delete_node first");
                }
            }
            if (!turns && !args.contains("water") && !args.contains("look") && !args.contains("reflections") && !args.contains("level") &&
                !args.contains("flow")) {
                return refuse(ToolErrorCode::InvalidArguments, "nothing to change: no water, look, reflections, flow or level given",
                              "pass `water` {clarity: 2}, `look`, `reflections`, `flow` or `level`");
            }
            json water = turns ? lookJson(args.value("look", std::string("pond"))) : existing.at(material);
            json fromModel = json::array();
            if (turns) {
                fromModel = laysModelMaterial(water, *node, material);
            } else if (args.contains("look")) {
                const std::string look = args.at("look").get<std::string>();
                const json keep = water.value("flow", json());
                water = lookJson(look);
                if (!keep.is_null()) {
                    water["flow"] = keep; // a new look is a new colour, not a new current
                }
            }
            if (args.contains("flow")) {
                if (!args.at("flow").is_number() || !(args.at("flow").get<float>() >= 0.0f) || args.at("flow").get<float>() > 20.0f) {
                    return refuse(ToolErrorCode::InvalidArguments, "flow must be a speed in metres per second, 0 to 20",
                                  "0.2 a lazy brook, 0.5 a stream, 1 to 1.5 a lively one, 2 and up a torrent; 0 is still",
                                  json{{"field", "flow"}});
                }
                water["flow"] = args.at("flow").get<float>();
            }
            const scene::WorldBounds bounds = comp->nodeBounds(name);
            if (args.contains("reflections")) {
                const std::string mode = args.at("reflections").get<std::string>();
                if (mode != "scene" && mode != "sky") {
                    return refuse(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a reflections mode", mode), "scene or sky",
                                  json{{"field", "reflections"}});
                }
                applyReflections(water, mode, bounds.valid ? std::max(bounds.size().x, bounds.size().z) : 50.0f);
            } else if (turns || args.contains("look")) {
                applyReflections(water, "scene", bounds.valid ? std::max(bounds.size().x, bounds.size().z) : 50.0f);
            }
            if (args.contains("water")) {
                if (auto bad = mergeWater(water, args.at("water"))) {
                    return *bad;
                }
            }
            const json before = comp->toJson();
            const std::size_t index = nodeIndexInDocument(before, name);
            if (index == before.at("nodes").size()) {
                return refuse(ToolErrorCode::Internal, "the node is in the scene but not in its document", "report this");
            }
            json block = existing;
            block[material] = water;
            json ops = json::array({json{{"op", "add"}, {"path", fmt::format("/nodes/{}/waterMaterials", index)}, {"value", block}}});
            json out{{"name", name}, {"material", material}, {"water", water}, {"dryRun", dryRun}, {"changed", false}};
            if (turns) {
                out["fromModel"] = fromModel;
            }
            if (args.contains("level")) {
                if (!args.at("level").is_number()) {
                    return refuse(ToolErrorCode::InvalidArguments, "level must be a number (world y, metres)", "e.g. -0.5", json{{"field", "level"}});
                }
                if (!node->parent.empty()) {
                    return refuse(ToolErrorCode::InvalidArguments, "this water sits under a parent, so its y is relative to it",
                                  "set the node's position with scene.set_node_transform");
                }
                const float level = args.at("level").get<float>();
                // The node's origin sits at the sheet's lowest point, so its y is the level of that point.
                const glm::vec3 p = node->transform.position;
                ops.push_back(json{{"op", "replace"}, {"path", fmt::format("/nodes/{}/position", index)}, {"value", {p.x, level, p.z}}});
                out["level"] = level;
            }
            out["warnings"] = json::array();
            if (dryRun) {
                ai::ToolResult patched = applySceneDocumentPatch(ops, true, ctx);
                if (!patched.success) {
                    return patched;
                }
                return ai::ToolResult::ok(std::move(out), fmt::format("dry run: '{}' water would change", name));
            }
            ai::ToolResult patched = applySceneDocumentPatch(ops, false, ctx);
            if (!patched.success) {
                return patched;
            }
            out["changed"] = true;
            ctx.changes().note(fmt::format("nodes/{}/waterMaterials/{}", name, material), "water changed");
            return ai::ToolResult::ok(std::move(out), fmt::format("'{}' water changed", name));
        };
        registry.add(std::move(tool));
    }
}

} // namespace avgen::api
