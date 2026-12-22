// material.set_textures: point one material of a model that is already in the scene at texture images in the project.
//
// A Substance Designer or Painter material reaches a model through its maps (baseColor, an ORM packed map, normal,
// emissive). Until this tool the only route in was a GLB with the maps embedded, which meant a Blender export for every
// change of texture. The tool writes the node's `materialTextures` key (scene/composition.hpp) through the same patch
// machinery as document.patch, so the edit is one undo step, survives a save and a reload, and a Save As copies the
// files into the project.

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/asset_root.hpp"
#include "api/path_policy.hpp"
#include "api/schema_types.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "scene/composition.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;
namespace fs = std::filesystem;

namespace {

constexpr const char* kSlots[] = {"baseColor", "normal", "orm", "occlusion", "roughness", "metallic", "emissive", "height"};
constexpr std::uint32_t kMaxSide = 8192;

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

// The names nearest `given`, best first: within a third of the longer name, or one contains the other.
std::vector<std::string> nearNames(const std::string& given, const std::vector<std::string>& names) {
    std::vector<std::pair<std::size_t, std::string>> scored;
    for (const std::string& n : names) {
        const std::size_t d = editDistance(given, n);
        std::string lg = given, ln = n;
        std::transform(lg.begin(), lg.end(), lg.begin(), [](unsigned char c) { return std::tolower(c); });
        std::transform(ln.begin(), ln.end(), ln.begin(), [](unsigned char c) { return std::tolower(c); });
        const bool contains = !lg.empty() && (ln.find(lg) != std::string::npos || lg.find(ln) != std::string::npos);
        if (contains || d * 3 <= std::max(given.size(), n.size())) {
            scored.emplace_back(d, n);
        }
    }
    std::sort(scored.begin(), scored.end());
    std::vector<std::string> out;
    for (std::size_t i = 0; i < scored.size() && i < 3; ++i) {
        out.push_back(scored[i].second);
    }
    return out;
}

std::string quoted(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& n : names) {
        out += (out.empty() ? "'" : ", '") + n + "'";
    }
    return out;
}

ai::ToolResult refuse(ai::ToolErrorCode code, std::string message, std::string recovery, json details = nullptr) {
    return ai::ToolResult::failure(code, std::move(message), std::move(recovery), std::move(details));
}

// A scatter is a procedural node that copies an imported model (its mesh source) to many placements.
bool isScatter(const scene::CompositionNode& node) {
    return node.kind == scene::NodeKind::Procedural && node.proceduralRest.source.kind == scene::PrimitiveKind::Mesh &&
           !node.proceduralRest.source.asset.empty();
}

// A material name the model's own entities carry, in file order.
std::vector<std::string> materialsOf(const scene::CompositionNode& node) {
    std::vector<std::string> names;
    if (isScatter(node)) {
        return node.materialPartNames;
    }
    if (node.sceneAsset) {
        for (const scene::Entity& e : node.sceneAsset->scene.entities) {
            if (!e.materialName.empty() && std::ranges::find(names, e.materialName) == names.end()) {
                names.push_back(e.materialName);
            }
        }
    }
    return names;
}

ai::ToolAnnotations editAnnotations() {
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.idempotent = true;
    a.undoable = true;
    a.requiresMainThread = true;
    a.permissions = {"read"};
    a.requirements = {"composition"};
    a.executionClass = ai::ExecutionClass::Structural;
    return ai::withLive(a, ai::LiveShow::Never, "rebuilds the scene to load the new maps, which stalls the live frame");
}

} // namespace

void registerMaterialTools(ai::ToolRegistry& registry) {
    const json file = json::object({{"description", std::string("An image in the project: a project-relative path (art/materials/rock/rock_baseColor.png) or an "
                                     "asset://project/ id; null clears the slot")}});
    ai::Tool tool;
    tool.definition.name = "material.set_textures";
    tool.definition.title = "Set a material's textures";
    tool.definition.description =
        "Point one material of a model in the scene at texture images in the project, so maps from Substance Designer or "
        "Painter apply without a re-export from Blender. `node` is a glTF node or a scatter of a model (scene.find_nodes), "
        "`material` one of the "
        "names its model gives its materials (scene.get_node lists them). `maps` takes baseColor (sRGB), normal, orm "
        "(packed: R occlusion, G roughness, B metallic) or the three single-channel maps occlusion, roughness and metallic "
        "(packed for you; one size), and emissive (sRGB). A slot you name takes the map as its whole value, replacing "
        "the model's own texture and its factor; a slot you leave out keeps what it had. `normalConvention` is opengl "
        "(default, Y+, what glTF and Designer's OpenGL output use) or directx (flipped on load). `uvScale` tiles a "
        "tileable material across the model's UVs. Images must be 8-bit PNG, JPEG or TGA inside the project, at most "
        "8192 pixels a side. `height` is a height map, white high and black low: the surface is drawn "
        "with depth, its grooves hiding and shadowing each other up close, and `heightDepth` is how many metres its black "
        "sits below its white (default 0.02, at most 0.5; real depth of the grooves, whatever the tiling). Use it for "
        "surface detail such as bark, rock, cobbles and forest floor; it does not change the model's outline. "
        "`clear: true` puts the model's own material back. `dryRun` checks and reports and changes "
        "nothing. The edit is one undo step and saves with the project. "
        "On a scatter the maps apply to every instance; maps set on a model node also reach a scatter made from the same "
        "model file, unless the scatter has its own. "
        "A TERRAIN node takes the same call with `material` \"ground\" or \"rock\": the ground is drawn from these maps, "
        "triplanar in world space, ground everywhere and rock where the slope is steep (`slope` [low, high] on rock, default "
        "[0.28, 0.5]). Slots are baseColor, normal, orm and height (at most 4 maps across ground and rock, not counting "
        "height maps, e.g. ground colour+normal+ORM and rock colour, or both with colour+normal). `tileMetres` is one "
        "tile's size in metres (default 4), `antiTiling` 0..1 hides repetition (default 0.6). A terrain set's `height` "
        "map needs its baseColor too; with height maps, rock meets ground by height as well as slope (its high spots "
        "show first, ground fills the hollows) and the ground is drawn with depth up close. On rock, `cover` 0..1 lets "
        "rock show through flat ground where its height map stands above the ground's (default 0: slopes only; try 0.3 "
        "to 0.5 for stones in a forest floor), and `blendSoftness` 0.01..1 is how soft the edge is (default 0.15). This "
        "replaces the terrain's biome colours and groundGlow/groundMottle; clear: true on both sets brings them back.";
    tool.definition.inputSchema = schema::object(
        {{"node", schema::string("The glTF node's name")},
         {"material", schema::string("The material's name in that node's model")},
         {"maps", schema::object({{"baseColor", file},
                                  {"normal", file},
                                  {"orm", file},
                                  {"occlusion", file},
                                  {"roughness", file},
                                  {"metallic", file},
                                  {"emissive", file},
                                  {"height", file}},
                                 {}, true)}, // a slot that is not one is refused by the handler, with didYouMean
         {"normalConvention", schema::string("opengl (default) or directx", {"opengl", "directx"})},
         {"uvScale", json{{"description", "Tiles per UV unit: a number, or [u, v] (models)"}}},
         {"heightDepth", json{{"description", "Metres from the height map's white to its black (0 to 0.5, default 0.02)"}}},
         {"cover", json{{"description", "Terrain rock only: 0 to 1, how much rock shows through flat ground where its height map is high (default 0)"}}},
         {"blendSoftness", json{{"description", "Terrain rock only: 0.01 to 1, how soft the edge where rock meets ground is (default 0.15)"}}},
         {"tileMetres", json{{"description", "Terrain: the size of one tile in metres (0.1 to 1000, default 4)"}}},
         {"antiTiling", json{{"description", "Terrain: 0 to 1, how strongly repetition is hidden (default 0.6; 0 is a plain repeat)"}}},
         {"slope", json{{"description", "Terrain rock only: [low, high] steepness over which ground gives way to rock (default [0.28, 0.5])"}}},
         {"clear", schema::boolean("Remove this material's textures, restoring the model's own")},
         {"dryRun", schema::boolean("Check only; change nothing")}},
        {"node", "material"});
    tool.definition.outputSchema = schema::object(
        {{"node", schema::string("The node")},
         {"material", schema::string("The material")},
         {"set", json{{"description", "slot -> \"<file> <width>x<height>\" for each slot this call set"}}},
         {"cleared", schema::array(schema::string("slot"), "Slots this call emptied")},
         {"textures", schema::array(schema::string("slot"), "Every slot the material now takes from a map")},
         {"uvScale", json{{"description", "[u, v] when not 1"}}},
         {"tileMetres", json{{"description", "Terrain tile size, when set"}}},
         {"antiTiling", json{{"description", "Terrain, when set"}}},
         {"slope", json{{"description", "Terrain rock, when set"}}},
         {"cover", json{{"description", "Terrain rock, when set"}}},
         {"blendSoftness", json{{"description", "Terrain rock, when set"}}},
         {"normalConvention", schema::string("opengl or directx")},
         {"heightDepth", json{{"description", "Metres from the height map's white to its black, when it has one"}}},
         {"warnings", schema::array(schema::string("warning"), "Things worth a look; the call still went ahead")},
         {"dryRun", schema::boolean("Nothing was changed")},
         {"changed", schema::boolean("The scene was edited")}},
        {"node", "material", "dryRun", "changed"}, true);
    tool.definition.annotations = editAnnotations();
    tool.definition.since = kApiLevel;
    tool.execute = [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
        using ai::ToolErrorCode;
        app::Engine& engine = ctx.engine();
        scene::Composition* comp = engine.composition();
        if (comp == nullptr) {
            return refuse(ToolErrorCode::FailedPrecondition, "this session has no composition to edit",
                          "create a project with a scene, or open one that has a scene");
        }
        const std::string nodeName = args.at("node").get<std::string>();
        const std::string material = args.at("material").get<std::string>();
        const bool dryRun = args.value("dryRun", false);
        const bool clear = args.value("clear", false);

        const scene::CompositionNode* node = comp->findNode(nodeName);
        if (node == nullptr) {
            std::vector<std::string> gltfNodes;
            for (const auto& n : comp->nodes()) {
                if (n && (n->kind == scene::NodeKind::Gltf || n->kind == scene::NodeKind::Terrain || isScatter(*n))) {
                    gltfNodes.push_back(n->name);
                }
            }
            const auto near = nearNames(nodeName, gltfNodes);
            return refuse(ToolErrorCode::NotFound,
                          fmt::format("no node named '{}'{}", nodeName, near.empty() ? "" : "; did you mean " + quoted(near) + "?"),
                          "scene.find_nodes {kind: gltf}, {kind: scatter} or {kind: terrain} lists the nodes", json{{"didYouMean", near}});
        }
        if (node->kind != scene::NodeKind::Gltf && node->kind != scene::NodeKind::Terrain && !isScatter(*node)) {
            return refuse(ToolErrorCode::InvalidArguments,
                          fmt::format("'{}' is a {} node; only a node made from a model, a scatter of a model, or a terrain, has "
                                      "materials to re-texture",
                                      nodeName, scene::nodeKindName(node->kind)),
                          "pick a gltf node (scene.find_nodes {kind: gltf}), a scatter or a terrain");
        }
        const bool terrain = node->kind == scene::NodeKind::Terrain;
        const std::vector<std::string> available = terrain ? std::vector<std::string>{"ground", "rock"} : materialsOf(*node);
        if (std::ranges::find(available, material) == available.end()) {
            const auto near = nearNames(material, available);
            return refuse(ToolErrorCode::InvalidArguments,
                          fmt::format("'{}' has no material '{}'{}. Its materials: {}", nodeName, material,
                                      near.empty() ? "" : "; did you mean " + quoted(near) + "?",
                                      available.empty() ? "none (the model names no materials)" : quoted(available)),
                          "use one of the model's own material names", json{{"field", "material"}, {"didYouMean", near}});
        }

        // The material's current set, then this call's changes over it.
        scene::CompositionNode::MaterialTextures set;
        set.material = material;
        for (const auto& m : node->materialTextures) {
            if (m.material == material) {
                set = m;
            }
        }
        std::set<std::string> slotsGiven;
        json report = json::object();
        json clearedList = json::array();
        json warnings = json::array();
        const auto slotOf = [](scene::CompositionNode::MaterialTextures& m, const std::string& slot) -> std::string* {
            if (slot == "baseColor") return &m.baseColor;
            if (slot == "normal") return &m.normal;
            if (slot == "orm") return &m.orm;
            if (slot == "occlusion") return &m.occlusion;
            if (slot == "roughness") return &m.roughness;
            if (slot == "metallic") return &m.metallic;
            if (slot == "height") return &m.height;
            return &m.emissive;
        };
        if (clear) {
            set = scene::CompositionNode::MaterialTextures{};
            set.material = material;
        }
        if (terrain && (args.contains("uvScale"))) {
            return refuse(ToolErrorCode::InvalidArguments, "uvScale is for models; a terrain's tiling is tileMetres",
                          "pass tileMetres, the size of one tile in metres (default 4)", json{{"field", "uvScale"}});
        }
        if (!terrain && (args.contains("tileMetres") || args.contains("antiTiling") || args.contains("slope") ||
                         args.contains("cover") || args.contains("blendSoftness"))) {
            const char* field = args.contains("tileMetres")   ? "tileMetres"
                                : args.contains("antiTiling") ? "antiTiling"
                                : args.contains("slope")      ? "slope"
                                : args.contains("cover")      ? "cover"
                                                              : "blendSoftness";
            return refuse(ToolErrorCode::InvalidArguments,
                          "tileMetres, antiTiling, slope, cover and blendSoftness are for a terrain's ground and rock",
                          "use uvScale to tile a model's material", json{{"field", field}});
        }
        for (const char* key : {"slope", "cover", "blendSoftness"}) {
            if (args.contains(key) && material != "rock") {
                return refuse(ToolErrorCode::InvalidArguments,
                              fmt::format("{} belongs to the rock set: it is how rock meets the ground", key),
                              "set it with material \"rock\"", json{{"field", key}});
            }
        }
        if (args.contains("maps")) {
            const json& maps = args.at("maps");
            for (const auto& [slot, value] : maps.items()) {
                if (terrain && (slot == "occlusion" || slot == "roughness" || slot == "metallic" || slot == "emissive")) {
                    return refuse(ToolErrorCode::InvalidArguments,
                                  fmt::format("a terrain set takes baseColor, normal, orm and height; '{}' is not one of them{}", slot,
                                              slot == "emissive" ? "" : " (put it in orm)"),
                                  "name baseColor, normal, orm or height", json{{"field", "maps." + slot}});
                }
                if (std::ranges::find(kSlots, slot) == std::end(kSlots)) {
                    const auto near = nearNames(slot, std::vector<std::string>(std::begin(kSlots), std::end(kSlots)));
                    return refuse(ToolErrorCode::InvalidArguments,
                                  fmt::format("'{}' is not a map slot{}; the slots are baseColor, normal, orm, occlusion, "
                                              "roughness, metallic, emissive, height",
                                              slot, near.empty() ? "" : "; did you mean " + quoted(near) + "?"),
                                  "name a slot from that list", json{{"field", "maps." + slot}, {"didYouMean", near}});
                }
                std::string* target = slotOf(set, slot);
                if (value.is_null()) {
                    if (!target->empty()) {
                        clearedList.push_back(slot);
                    }
                    target->clear();
                    continue;
                }
                const auto resolved = ctx.paths().forRead(value.get<std::string>());
                if (!resolved) {
                    return ai::ToolResult::failure(resolved.error());
                }
                const fs::path folder = ctx.paths().projectFolder();
                std::error_code ec;
                if (folder.empty() || !ctx.paths().namedInside(*resolved) ||
                    classifyReference(folder, *resolved).scope == ReferenceScope::External) {
                    return refuse(ToolErrorCode::PermissionDenied,
                                  fmt::format("'{}' is outside the project; a material takes maps from the project's own files", value.get<std::string>()),
                                  "put the image in the project first (asset.import copies one into assets/textures), then name it",
                                  json{{"path", value.get<std::string>()}, {"field", "maps." + slot}});
                }
                if (!fs::is_regular_file(*resolved, ec)) {
                    return refuse(ToolErrorCode::NotFound, fmt::format("'{}' is not a file", value.get<std::string>()),
                                  "name an existing image in the project", json{{"path", value.get<std::string>()}});
                }
                std::string ext = resolved->extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
                if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".tga") {
                    return refuse(ToolErrorCode::InvalidArguments,
                                  fmt::format("'{}' is not a PNG, JPEG or TGA image", value.get<std::string>()),
                                  "export the map as an 8-bit PNG", json{{"field", "maps." + slot}});
                }
                const auto facts = assets::probeImage(*resolved);
                if (!facts) {
                    return refuse(ToolErrorCode::InvalidArguments,
                                  fmt::format("'{}' did not decode: {}", value.get<std::string>(), facts.error().message),
                                  "re-export the map; it must be an 8-bit PNG, JPEG or TGA", json{{"field", "maps." + slot}});
                }
                if (facts->hdr || facts->bitDepth != 8) {
                    return refuse(ToolErrorCode::InvalidArguments,
                                  fmt::format("'{}' is not an 8-bit image", value.get<std::string>()),
                                  "export the map as an 8-bit PNG", json{{"field", "maps." + slot}});
                }
                if (facts->width == 0 || facts->height == 0 || facts->width > kMaxSide || facts->height > kMaxSide) {
                    return refuse(ToolErrorCode::OutOfRange,
                                  fmt::format("'{}' is {}x{}; a map must be between 1 and {} pixels a side",
                                              value.get<std::string>(), facts->width, facts->height, kMaxSide),
                                  "export the map at 4096 or smaller", json{{"field", "maps." + slot}});
                }
                // The written form: the project asset id when it reads back, else the path from the scene's folder.
                std::string id = ctx.paths().assetIdFor(*resolved);
                std::string written = id;
                if (written.empty() || engine.assetRegistry().baseDirectory().empty() || !engine.assetRegistry().baseDirectory().is_absolute() ||
                    !fs::equivalent(engine.assetRegistry().resolve(written), *resolved, ec)) {
                    written = engine.assetRegistry().relativise(*resolved).generic_string();
                }
                *target = written;
                slotsGiven.insert(slot);
                report[slot] = fmt::format("{} {}x{}", written, facts->width, facts->height);
                if ((slot == "baseColor" || slot == "emissive") && facts->channels == 1) {
                    warnings.push_back(fmt::format("{} is a single-channel image; it will read as grey", slot));
                }
            }
        }
        if (!set.orm.empty() && (!set.occlusion.empty() || !set.roughness.empty() || !set.metallic.empty())) {
            // The newer of the two forms wins: naming one clears the other.
            if (slotsGiven.contains("orm")) {
                for (const char* s : {"occlusion", "roughness", "metallic"}) {
                    if (!slotOf(set, s)->empty()) {
                        clearedList.push_back(s);
                    }
                    slotOf(set, s)->clear();
                }
            } else {
                clearedList.push_back("orm");
                set.orm.clear();
            }
        }
        if (args.contains("normalConvention")) {
            set.normalDirectX = args.at("normalConvention").get<std::string>() == "directx";
        }
        if (args.contains("uvScale")) {
            const json& u = args.at("uvScale");
            if (u.is_number()) {
                set.uvScale = glm::vec2(u.get<float>());
            } else if (u.is_array() && u.size() == 2 && u[0].is_number() && u[1].is_number()) {
                set.uvScale = glm::vec2(u[0].get<float>(), u[1].get<float>());
            } else {
                return refuse(ToolErrorCode::InvalidArguments, "uvScale must be a number or [u, v]", "e.g. 4 or [4, 2]",
                              json{{"field", "uvScale"}});
            }
            if (!(set.uvScale.x > 0.0f && set.uvScale.y > 0.0f && set.uvScale.x <= 1024.0f && set.uvScale.y <= 1024.0f)) {
                return refuse(ToolErrorCode::OutOfRange, "uvScale must be above 0 and at most 1024", "try 1 to 16",
                              json{{"field", "uvScale"}});
            }
        }
        if (args.contains("heightDepth")) {
            const json& d = args.at("heightDepth");
            if (!d.is_number() || !(d.get<float>() >= 0.0f && d.get<float>() <= scene::kMaxHeightDepth)) {
                return refuse(ToolErrorCode::OutOfRange, "heightDepth must be a number of metres from 0 to 0.5",
                              "bark and rock grooves are about 0.01 to 0.05; 0 draws the surface flat",
                              json{{"field", "heightDepth"}});
            }
            set.heightDepth = d.get<float>();
        }
        if (args.contains("tileMetres")) {
            const json& t = args.at("tileMetres");
            if (!t.is_number() || !(t.get<float>() >= 0.1f && t.get<float>() <= 1000.0f)) {
                return refuse(ToolErrorCode::OutOfRange, "tileMetres must be a number from 0.1 to 1000", "try 2 to 8",
                              json{{"field", "tileMetres"}});
            }
            set.tileMetres = t.get<float>();
        }
        if (args.contains("antiTiling")) {
            const json& t = args.at("antiTiling");
            if (!t.is_number() || !(t.get<float>() >= 0.0f && t.get<float>() <= 1.0f)) {
                return refuse(ToolErrorCode::OutOfRange, "antiTiling must be a number from 0 to 1", "try 0.6; 0 is a plain repeat",
                              json{{"field", "antiTiling"}});
            }
            set.antiTiling = t.get<float>();
        }
        if (args.contains("slope")) {
            const json& t = args.at("slope");
            if (!t.is_array() || t.size() != 2 || !t[0].is_number() || !t[1].is_number() || !(t[0].get<float>() >= 0.0f) ||
                !(t[1].get<float>() > t[0].get<float>()) || t[1].get<float>() > 4.0f) {
                return refuse(ToolErrorCode::OutOfRange, "slope must be [low, high] with 0 <= low < high <= 4 (steepness; 0.28 to 0.5 is the default)",
                              "e.g. [0.3, 0.6]", json{{"field", "slope"}});
            }
            set.slope = glm::vec2(t[0].get<float>(), t[1].get<float>());
        }
        if (args.contains("cover")) {
            const json& t = args.at("cover");
            if (!t.is_number() || !(t.get<float>() >= 0.0f && t.get<float>() <= 1.0f)) {
                return refuse(ToolErrorCode::OutOfRange, "cover must be a number from 0 to 1",
                              "0 keeps rock to the slopes; 0.3 to 0.5 shows stones through a forest floor",
                              json{{"field", "cover"}});
            }
            set.cover = t.get<float>();
        }
        if (args.contains("blendSoftness")) {
            const json& t = args.at("blendSoftness");
            if (!t.is_number() || !(t.get<float>() >= 0.01f && t.get<float>() <= 1.0f)) {
                return refuse(ToolErrorCode::OutOfRange, "blendSoftness must be a number from 0.01 to 1",
                              "0.15 is the default; smaller is a crisper edge", json{{"field", "blendSoftness"}});
            }
            set.blendSoftness = t.get<float>();
        }
        if (terrain && !set.height.empty() && set.baseColor.empty()) {
            return refuse(ToolErrorCode::InvalidArguments,
                          fmt::format("the {} set's height map rides in its colour map, so it needs a baseColor too", material),
                          "pass maps.baseColor with the height map", json{{"field", "maps.height"}});
        }
        if (terrain && !clear) { // the ground material reads at most this many maps in all
            int maps = 0;
            for (const auto& m : node->materialTextures) {
                const auto& use = m.material == material ? set : m;
                maps += int(!use.baseColor.empty()) + int(!use.normal.empty()) + int(!use.orm.empty());
            }
            bool present = false;
            for (const auto& m : node->materialTextures) {
                present = present || m.material == material;
            }
            if (!present) {
                maps += int(!set.baseColor.empty()) + int(!set.normal.empty()) + int(!set.orm.empty());
            }
            if (maps > 4) {
                return refuse(ToolErrorCode::OutOfRange,
                              fmt::format("the ground and rock together would use {} maps; the ground material reads at most 4", maps),
                              "for example ground colour, normal and ORM with rock colour, or both sets with colour and normal; "
                              "clear a slot with null");
            }
        }
        const bool terrainOnly = args.contains("tileMetres") || args.contains("antiTiling") || args.contains("slope") ||
                                 args.contains("cover") || args.contains("blendSoftness");
        if (!clear && slotsGiven.empty() && clearedList.empty() && !args.contains("normalConvention") && !args.contains("uvScale") &&
            !args.contains("heightDepth") && !terrainOnly) {
            return refuse(ToolErrorCode::InvalidArguments, "nothing to set: no maps, normalConvention, uvScale, heightDepth or clear given",
                          "pass maps {baseColor, orm, normal, emissive}, or clear: true");
        }
        if (set.empty() && !clear && (args.contains("normalConvention") || args.contains("uvScale") || terrainOnly) && slotsGiven.empty()) {
            warnings.push_back("this material has no maps, so normalConvention and uvScale have nothing to apply to yet");
        }
        if (set.height.empty() && args.contains("heightDepth")) {
            warnings.push_back("heightDepth is kept, but this material has no height map for it to apply to yet");
        }
        if (!set.height.empty() && slotsGiven.contains("height") && node->sceneAsset) {
            for (const scene::Entity& e : node->sceneAsset->scene.entities) {
                if (e.materialName == material && e.material.alphaMode != scene::AlphaMode::Opaque) {
                    warnings.push_back("this material is cut out or see-through, so it is drawn flat with its normal map; "
                                       "the height map takes effect on opaque materials only");
                    break;
                }
            }
        }

        // The patch: the node's whole key replaced by the new set of sets, found by the node's index in the document.
        const json before = comp->toJson();
        std::size_t index = before.at("nodes").size();
        for (std::size_t i = 0; i < before.at("nodes").size(); ++i) {
            if (before.at("nodes")[i].value("name", std::string{}) == nodeName) {
                index = i;
            }
        }
        if (index == before.at("nodes").size()) {
            return refuse(ToolErrorCode::Internal, "the node is in the scene but not in its document", "report this");
        }
        json block = before.at("nodes")[index].contains("materialTextures") ? before.at("nodes")[index].at("materialTextures")
                                                                           : json::object();
        const bool emptyAfter = set.empty();
        if (emptyAfter) {
            block.erase(material);
        } else {
            scene::CompositionNode::MaterialTextures one = set;
            std::vector<scene::CompositionNode::MaterialTextures> list{one};
            json single = json::object();
            for (const char* slot : kSlots) {
                if (const std::string* p = slotOf(one, slot); p != nullptr && !p->empty()) {
                    single[slot] = json{{"asset", *p}};
                }
            }
            if (one.uvScale != glm::vec2(1.0f)) {
                single["uvScale"] = json::array({one.uvScale.x, one.uvScale.y});
            }
            if (one.normalDirectX) {
                single["normalConvention"] = "directx";
            }
            if (one.heightDepth >= 0.0f) {
                single["heightDepth"] = one.heightDepth;
            }
            if (one.tileMetres > 0.0f) {
                single["tileMetres"] = one.tileMetres;
            }
            if (one.antiTiling >= 0.0f) {
                single["antiTiling"] = one.antiTiling;
            }
            if (one.slope.x >= 0.0f) {
                single["slope"] = json::array({one.slope.x, one.slope.y});
            }
            if (one.cover >= 0.0f) {
                single["cover"] = one.cover;
            }
            if (one.blendSoftness >= 0.0f) {
                single["blendSoftness"] = one.blendSoftness;
            }
            block[material] = std::move(single);
        }
        const std::string pointer = fmt::format("/nodes/{}/materialTextures", index);
        json ops = json::array();
        const bool had = before.at("nodes")[index].contains("materialTextures");
        if (block.empty()) {
            if (had) {
                ops.push_back(json{{"op", "remove"}, {"path", pointer}});
            }
        } else {
            ops.push_back(json{{"op", had ? "replace" : "add"}, {"path", pointer}, {"value", block}});
        }

        json out{{"node", nodeName}, {"material", material}};
        out["set"] = report;
        out["cleared"] = clearedList;
        json active = json::array();
        for (const char* slot : kSlots) {
            if (!slotOf(set, slot)->empty()) {
                active.push_back(slot);
            }
        }
        out["textures"] = active;
        if (set.uvScale != glm::vec2(1.0f)) {
            out["uvScale"] = json::array({set.uvScale.x, set.uvScale.y});
        }
        out["normalConvention"] = set.normalDirectX ? "directx" : "opengl";
        if (!set.height.empty()) {
            out["heightDepth"] = set.heightDepth >= 0.0f ? set.heightDepth : scene::kDefaultHeightDepth;
        }
        if (set.tileMetres > 0.0f) {
            out["tileMetres"] = set.tileMetres;
        }
        if (set.antiTiling >= 0.0f) {
            out["antiTiling"] = set.antiTiling;
        }
        if (set.slope.x >= 0.0f) {
            out["slope"] = json::array({set.slope.x, set.slope.y});
        }
        if (set.cover >= 0.0f) {
            out["cover"] = set.cover;
        }
        if (set.blendSoftness >= 0.0f) {
            out["blendSoftness"] = set.blendSoftness;
        }
        out["warnings"] = warnings;
        out["dryRun"] = dryRun;
        out["changed"] = false;

        if (ops.empty()) {
            return ai::ToolResult::ok(std::move(out), fmt::format("{}: nothing to change", material));
        }
        ai::ToolResult patched = applySceneDocumentPatch(ops, dryRun, ctx);
        if (!patched.success) {
            return patched;
        }
        // The loader may have kept a map from loading; say so rather than let it pass as applied.
        if (!dryRun) {
            if (const scene::Composition* after = engine.composition()) {
                for (const std::string& problem : after->waterMaterialProblems()) {
                    if (problem.find("materialTextures '" + material + "'") != std::string::npos ||
                        problem.find("material '" + material + "': map") != std::string::npos) {
                        out["warnings"].push_back(problem);
                    }
                }
            }
            out["changed"] = true;
            std::string slots;
            for (const json& s : active) {
                slots += (slots.empty() ? "" : ", ") + s.get<std::string>();
            }
            ctx.changes().note(fmt::format("nodes/{}/materialTextures/{}", nodeName, material),
                               emptyAfter ? std::string("textures cleared") : fmt::format("textures: {}", slots));
        }
        std::string slots;
        for (const json& s : active) {
            slots += (slots.empty() ? "" : ", ") + s.get<std::string>();
        }
        return ai::ToolResult::ok(std::move(out), dryRun ? fmt::format("dry run: {} would take {}", material, emptyAfter ? "no maps" : slots)
                                                         : emptyAfter ? fmt::format("{}: textures cleared", material)
                                                                      : fmt::format("{}: {}", material, slots));
    };
    registry.add(std::move(tool));
}

} // namespace avgen::api
