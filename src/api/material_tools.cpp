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

constexpr const char* kSlots[] = {"baseColor", "normal", "orm", "occlusion", "roughness", "metallic", "emissive"};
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

// A material name the model's own entities carry, in file order.
std::vector<std::string> materialsOf(const scene::CompositionNode& node) {
    std::vector<std::string> names;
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
        "Painter apply without a re-export from Blender. `node` is a glTF node (scene.find_nodes), `material` one of the "
        "names its model gives its materials (scene.get_node lists them). `maps` takes baseColor (sRGB), normal, orm "
        "(packed: R occlusion, G roughness, B metallic) or the three single-channel maps occlusion, roughness and metallic "
        "(packed for you; one size), and emissive (sRGB). A slot you name takes the map as its whole value, replacing "
        "the model's own texture and its factor; a slot you leave out keeps what it had. `normalConvention` is opengl "
        "(default, Y+, what glTF and Designer's OpenGL output use) or directx (flipped on load). `uvScale` tiles a "
        "tileable material across the model's UVs. Images must be 8-bit PNG, JPEG or TGA inside the project, at most "
        "8192 pixels a side. `clear: true` puts the model's own material back. `dryRun` checks and reports and changes "
        "nothing. The edit is one undo step and saves with the project.";
    tool.definition.inputSchema = schema::object(
        {{"node", schema::string("The glTF node's name")},
         {"material", schema::string("The material's name in that node's model")},
         {"maps", schema::object({{"baseColor", file},
                                  {"normal", file},
                                  {"orm", file},
                                  {"occlusion", file},
                                  {"roughness", file},
                                  {"metallic", file},
                                  {"emissive", file}},
                                 {}, true)}, // a slot that is not one is refused by the handler, with didYouMean
         {"normalConvention", schema::string("opengl (default) or directx", {"opengl", "directx"})},
         {"uvScale", json{{"description", "Tiles per UV unit: a number, or [u, v]"}}},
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
         {"normalConvention", schema::string("opengl or directx")},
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
                if (n && n->kind == scene::NodeKind::Gltf) {
                    gltfNodes.push_back(n->name);
                }
            }
            const auto near = nearNames(nodeName, gltfNodes);
            return refuse(ToolErrorCode::NotFound,
                          fmt::format("no node named '{}'{}", nodeName, near.empty() ? "" : "; did you mean " + quoted(near) + "?"),
                          "scene.find_nodes {kind: gltf} lists the model nodes", json{{"didYouMean", near}});
        }
        if (node->kind != scene::NodeKind::Gltf) {
            return refuse(ToolErrorCode::InvalidArguments,
                          fmt::format("'{}' is a {} node; only a node made from a model has materials to re-texture",
                                      nodeName, scene::nodeKindName(node->kind)),
                          "pick a gltf node (scene.find_nodes {kind: gltf})");
        }
        const std::vector<std::string> available = materialsOf(*node);
        if (std::ranges::find(available, material) == available.end()) {
            const auto near = nearNames(material, available);
            return refuse(ToolErrorCode::InvalidArguments,
                          fmt::format("the model of '{}' has no material '{}'{}. Its materials: {}", nodeName, material,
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
            return &m.emissive;
        };
        if (clear) {
            set = scene::CompositionNode::MaterialTextures{};
            set.material = material;
        }
        if (args.contains("maps")) {
            const json& maps = args.at("maps");
            for (const auto& [slot, value] : maps.items()) {
                if (std::ranges::find(kSlots, slot) == std::end(kSlots)) {
                    const auto near = nearNames(slot, std::vector<std::string>(std::begin(kSlots), std::end(kSlots)));
                    return refuse(ToolErrorCode::InvalidArguments,
                                  fmt::format("'{}' is not a map slot{}; the slots are baseColor, normal, orm, occlusion, "
                                              "roughness, metallic, emissive",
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
        if (!clear && slotsGiven.empty() && clearedList.empty() && !args.contains("normalConvention") && !args.contains("uvScale")) {
            return refuse(ToolErrorCode::InvalidArguments, "nothing to set: no maps, normalConvention, uvScale or clear given",
                          "pass maps {baseColor, orm, normal, emissive}, or clear: true");
        }
        if (set.empty() && !clear && (args.contains("normalConvention") || args.contains("uvScale")) && slotsGiven.empty()) {
            warnings.push_back("this material has no maps, so normalConvention and uvScale have nothing to apply to yet");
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
