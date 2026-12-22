#include "assets/asset_inspect.hpp"

#include "assets/asset_probe.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "audio/tempo_metadata.hpp"
#include "core/hash.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <functional>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <limits>
#include <set>

namespace avgen::assets {

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

bool isCancelled(const InspectControl& c) { return c.cancelled && c.cancelled(); }
void report(const InspectControl& c, double p, const std::string& phase) {
    if (c.progress) c.progress(p, phase);
}

std::string percentDecode(const std::string& in) {
    std::string out;
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() + 0 && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
            out.push_back(static_cast<char>(std::stoi(in.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

const json* at(const json& doc, const char* key, std::size_t index) {
    const auto it = doc.find(key);
    if (it == doc.end() || !it->is_array() || index >= it->size()) return nullptr;
    return &(*it)[index];
}

std::size_t countOf(const json& doc, const char* key) {
    const auto it = doc.find(key);
    return it != doc.end() && it->is_array() ? it->size() : 0;
}

std::uint64_t accessorCount(const json& doc, const json& index) {
    if (!index.is_number_integer()) return 0;
    const json* a = at(doc, "accessors", index.get<std::size_t>());
    return a != nullptr ? a->value("count", std::uint64_t{0}) : 0;
}

std::string lowerString(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string mimeFor(const json& image, const std::string& uri) {
    if (image.contains("mimeType") && image.at("mimeType").is_string()) return image.at("mimeType").get<std::string>();
    const std::string ext = lowerString(fs::path(uri).extension().string());
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    return {};
}

struct Slot {
    const char* name;
    bool srgb;
};

// A material's texture references: {slot, image, srgb, texCoord, transform}.
json materialTextures(const json& doc, const json& material, std::set<std::size_t>& srgbImages,
                      std::set<std::size_t>& linearImages) {
    json out = json::array();
    const auto add = [&](const json* info, const Slot& slot) {
        if (info == nullptr || !info->is_object() || !info->contains("index") || !info->at("index").is_number_integer()) return;
        const json* texture = at(doc, "textures", info->at("index").get<std::size_t>());
        if (texture == nullptr) return;
        json image = nullptr;
        if (texture->contains("source") && texture->at("source").is_number_integer()) {
            image = texture->at("source");
        } else if (texture->contains("extensions")) {
            for (const auto& [key, ext] : texture->at("extensions").items()) {
                if (ext.is_object() && ext.contains("source")) image = ext.at("source");
            }
        }
        if (image.is_number_integer()) {
            (slot.srgb ? srgbImages : linearImages).insert(image.get<std::size_t>());
        }
        const bool transform = info->contains("extensions") && info->at("extensions").contains("KHR_texture_transform");
        out.push_back(json{{"slot", slot.name}, {"image", image}, {"srgb", slot.srgb},
                           {"texCoord", info->value("texCoord", 0)}, {"transform", transform}});
    };
    const json pbr = material.value("pbrMetallicRoughness", json::object());
    const auto field = [](const json& o, const char* k) -> const json* { return o.contains(k) ? &o.at(k) : nullptr; };
    add(field(pbr, "baseColorTexture"), {"baseColor", true});
    add(field(pbr, "metallicRoughnessTexture"), {"metallicRoughness", false});
    add(field(material, "normalTexture"), {"normal", false});
    add(field(material, "occlusionTexture"), {"occlusion", false});
    add(field(material, "emissiveTexture"), {"emissive", true});
    return out;
}

constexpr const char* kSupportedExtensions[] = {"KHR_lights_punctual",      "KHR_materials_emissive_strength",
                                                "KHR_texture_transform",    "KHR_mesh_quantization",
                                                "KHR_materials_transmission", "KHR_materials_volume",
                                                "KHR_materials_ior"};

std::vector<std::string> stringList(const json& doc, const char* key) {
    std::vector<std::string> out;
    if (doc.contains(key) && doc.at(key).is_array()) {
        for (const json& v : doc.at(key)) {
            if (v.is_string()) out.push_back(v.get<std::string>());
        }
    }
    return out;
}

json fileFacts(const fs::path& p) {
    std::error_code ec;
    const bool exists = fs::is_regular_file(p, ec);
    return json{{"resolved", p.string()}, {"exists", exists},
                {"size", exists ? json(static_cast<std::uint64_t>(fs::file_size(p, ec))) : json(nullptr)}};
}

} // namespace

json describeGltfStructure(const json& doc, const fs::path& baseDir, std::size_t limit) {
    const std::size_t nodeCount = countOf(doc, "nodes");
    std::vector<int> parent(nodeCount, -1);
    for (std::size_t i = 0; i < nodeCount; ++i) {
        const json& n = doc.at("nodes")[i];
        if (n.contains("children") && n.at("children").is_array()) {
            for (const json& c : n.at("children")) {
                if (c.is_number_integer() && c.get<std::size_t>() < nodeCount) {
                    parent[c.get<std::size_t>()] = static_cast<int>(i);
                }
            }
        }
    }
    // Skins: the skin's own joints, and the rig's (the joints plus every ancestor above them: ADR-086).
    std::set<std::size_t> skinJoints;
    std::set<std::size_t> rigAncestors;
    json skins = json::array();
    for (std::size_t s = 0; s < countOf(doc, "skins"); ++s) {
        const json& skin = doc.at("skins")[s];
        std::set<std::size_t> joints;
        std::set<std::size_t> rig;
        json jointList = json::array();
        if (skin.contains("joints") && skin.at("joints").is_array()) {
            for (const json& j : skin.at("joints")) {
                if (!j.is_number_integer() || j.get<std::size_t>() >= nodeCount) continue;
                const std::size_t node = j.get<std::size_t>();
                joints.insert(node);
                rig.insert(node);
                for (int p = parent[node]; p >= 0; p = parent[static_cast<std::size_t>(p)]) {
                    if (!rig.insert(static_cast<std::size_t>(p)).second) break;
                }
                jointList.push_back(json{{"node", node}, {"name", doc.at("nodes")[node].value("name", std::string{})},
                                         {"isSkinJoint", true}});
            }
        }
        for (const std::size_t r : rig) {
            if (!joints.contains(r)) {
                rigAncestors.insert(r);
                jointList.push_back(json{{"node", r}, {"name", doc.at("nodes")[r].value("name", std::string{})},
                                         {"isSkinJoint", false}});
            }
        }
        skinJoints.insert(joints.begin(), joints.end());
        skins.push_back(json{{"name", skin.value("name", std::string{})},
                             {"skinJoints", joints.size()},
                             {"rigJoints", rig.size()},
                             {"joints", std::move(jointList)}});
    }

    json out = json::object();
    // Nodes.
    json nodes = json::array();
    std::size_t lights = 0;
    std::size_t cameras = 0;
    for (std::size_t i = 0; i < nodeCount; ++i) {
        const json& n = doc.at("nodes")[i];
        const bool hasMesh = n.contains("mesh");
        const bool hasLight = n.contains("extensions") && n.at("extensions").contains("KHR_lights_punctual");
        const bool hasCamera = n.contains("camera");
        lights += hasLight ? 1 : 0;
        cameras += hasCamera ? 1 : 0;
        std::string kind = "empty";
        if (hasMesh) kind = n.contains("skin") ? "skinned" : "mesh";
        else if (hasLight) kind = "light";
        else if (hasCamera) kind = "camera";
        if (nodes.size() < limit) {
            nodes.push_back(json{{"index", i},
                                 {"name", n.value("name", std::string{})},
                                 {"parent", parent[i]},
                                 {"children", n.value("children", json::array())},
                                 {"kind", kind},
                                 {"translation", n.value("translation", json::array({0, 0, 0}))},
                                 {"rotation", n.value("rotation", json::array({0, 0, 0, 1}))},
                                 {"scale", n.value("scale", json::array({1, 1, 1}))},
                                 {"isSkinJoint", skinJoints.contains(i)},
                                 {"isRigAncestor", rigAncestors.contains(i)}});
        }
    }
    out["nodes"] = std::move(nodes);
    out["nodeCount"] = nodeCount;

    // Meshes, with the totals and the (untransformed) POSITION bounds.
    std::uint64_t triangles = 0;
    std::uint64_t vertices = 0;
    std::uint64_t drawable = 0;
    double bmin[3] = {std::numeric_limits<double>::max(), std::numeric_limits<double>::max(),
                      std::numeric_limits<double>::max()};
    double bmax[3] = {std::numeric_limits<double>::lowest(), std::numeric_limits<double>::lowest(),
                      std::numeric_limits<double>::lowest()};
    bool haveBounds = false;
    json meshes = json::array();
    for (std::size_t m = 0; m < countOf(doc, "meshes"); ++m) {
        const json& mesh = doc.at("meshes")[m];
        json prims = json::array();
        if (mesh.contains("primitives") && mesh.at("primitives").is_array()) {
            for (const json& p : mesh.at("primitives")) {
                const json attrs = p.value("attributes", json::object());
                const std::uint64_t vcount = attrs.contains("POSITION") ? accessorCount(doc, attrs.at("POSITION")) : 0;
                const std::uint64_t icount = p.contains("indices") ? accessorCount(doc, p.at("indices")) : vcount;
                const int mode = p.value("mode", 4);
                const std::uint64_t tris = mode == 4 ? icount / 3 : ((mode == 5 || mode == 6) && icount > 2 ? icount - 2 : 0);
                const bool draco = p.contains("extensions") && p.at("extensions").contains("KHR_draco_mesh_compression");
                triangles += tris;
                vertices += vcount;
                drawable += tris > 0 ? 1 : 0;
                if (attrs.contains("POSITION") && attrs.at("POSITION").is_number_integer()) {
                    const json* a = at(doc, "accessors", attrs.at("POSITION").get<std::size_t>());
                    if (a != nullptr && a->contains("min") && a->contains("max") && a->at("min").size() >= 3 &&
                        a->at("max").size() >= 3) {
                        haveBounds = true;
                        for (int k = 0; k < 3; ++k) {
                            bmin[k] = std::min(bmin[k], a->at("min")[static_cast<std::size_t>(k)].get<double>());
                            bmax[k] = std::max(bmax[k], a->at("max")[static_cast<std::size_t>(k)].get<double>());
                        }
                    }
                }
                json names = json::array();
                for (const auto& [name, _] : attrs.items()) names.push_back(name);
                prims.push_back(json{{"triangles", tris}, {"vertices", vcount}, {"mode", mode},
                                     {"material", p.contains("material") ? p.at("material") : json(nullptr)},
                                     {"attributes", std::move(names)},
                                     {"skipped", draco ? json("draco") : json(nullptr)}});
            }
        }
        if (meshes.size() < limit) {
            meshes.push_back(json{{"name", mesh.value("name", std::string{})}, {"primitives", std::move(prims)}});
        }
    }
    out["meshes"] = std::move(meshes);

    // Materials and their texture slots.
    std::set<std::size_t> srgbImages;
    std::set<std::size_t> linearImages;
    json materials = json::array();
    for (std::size_t m = 0; m < countOf(doc, "materials"); ++m) {
        const json& mat = doc.at("materials")[m];
        json textures = materialTextures(doc, mat, srgbImages, linearImages);
        if (materials.size() >= limit) continue;
        const json ext = mat.value("extensions", json::object());
        materials.push_back(json{
            {"name", mat.value("name", std::string{})},
            {"alphaMode", mat.value("alphaMode", std::string("OPAQUE"))},
            {"doubleSided", mat.value("doubleSided", false)},
            {"unlit", ext.contains("KHR_materials_unlit")},
            {"emissiveStrength", ext.contains("KHR_materials_emissive_strength")
                                     ? ext.at("KHR_materials_emissive_strength").value("emissiveStrength", 1.0)
                                     : 1.0},
            {"transmission", ext.contains("KHR_materials_transmission")
                                 ? ext.at("KHR_materials_transmission").value("transmissionFactor", 0.0)
                                 : 0.0},
            {"textures", std::move(textures)}});
    }
    out["materials"] = std::move(materials);

    // Images and the files a .gltf depends on.
    json images = json::array();
    json dependencies = json::array();
    for (std::size_t i = 0; i < countOf(doc, "images"); ++i) {
        const json& im = doc.at("images")[i];
        const std::string uri = im.value("uri", std::string{});
        const bool embedded = uri.empty() || uri.starts_with("data:");
        json entry{{"index", i}, {"name", im.value("name", std::string{})},
                   {"source", embedded ? (uri.empty() ? "embedded" : "data") : "uri"},
                   {"mime", mimeFor(im, uri)},
                   {"usedAs", json{{"srgb", srgbImages.contains(i)}, {"linear", linearImages.contains(i)}}}};
        if (!embedded) {
            const fs::path resolved = (baseDir / percentDecode(uri)).lexically_normal();
            entry["uri"] = uri;
            const json facts = fileFacts(resolved);
            entry["resolved"] = facts.at("resolved");
            entry["exists"] = facts.at("exists");
            entry["header"] = nullptr;
            if (facts.at("exists").get<bool>()) {
                if (auto h = readImageHeader(resolved)) {
                    entry["header"] = h->toJson();
                } else {
                    entry["headerError"] = h.error().message;
                }
            }
            dependencies.push_back(json{{"uri", uri}, {"kind", "image"}, {"resolved", facts.at("resolved")},
                                        {"exists", facts.at("exists")}, {"size", facts.at("size")}});
        }
        if (images.size() < limit) images.push_back(std::move(entry));
    }
    for (std::size_t i = 0; i < countOf(doc, "buffers"); ++i) {
        const std::string uri = doc.at("buffers")[i].value("uri", std::string{});
        if (uri.empty() || uri.starts_with("data:")) continue;
        const fs::path resolved = (baseDir / percentDecode(uri)).lexically_normal();
        const json facts = fileFacts(resolved);
        dependencies.push_back(json{{"uri", uri}, {"kind", "buffer"}, {"resolved", facts.at("resolved")},
                                    {"exists", facts.at("exists")}, {"size", facts.at("size")}});
    }
    out["images"] = std::move(images);
    out["dependencies"] = std::move(dependencies);
    out["skins"] = std::move(skins);

    // ADR-3159: a node an animation can move on screen without a skin is one with a plain (unskinned) mesh at or below it.
    std::vector<signed char> meshBelow(nodeCount, -1);
    std::function<bool(std::size_t, std::size_t)> hasPlainMesh = [&](std::size_t node, std::size_t depth) {
        if (meshBelow[node] >= 0) {
            return meshBelow[node] == 1;
        }
        const json& n = doc.at("nodes")[node];
        bool found = n.contains("mesh") && !n.contains("skin");
        if (!found && depth < 256 && n.contains("children") && n.at("children").is_array()) {
            for (const json& c : n.at("children")) {
                if (c.is_number_integer() && c.get<std::size_t>() < nodeCount && hasPlainMesh(c.get<std::size_t>(), depth + 1)) {
                    found = true;
                    break;
                }
            }
        }
        meshBelow[node] = found ? 1 : 0;
        return found;
    };
    // Animations.
    json animations = json::array();
    for (std::size_t a = 0; a < countOf(doc, "animations"); ++a) {
        const json& anim = doc.at("animations")[a];
        double seconds = 0.0;
        if (anim.contains("samplers") && anim.at("samplers").is_array()) {
            for (const json& s : anim.at("samplers")) {
                if (!s.contains("input") || !s.at("input").is_number_integer()) continue;
                const json* acc = at(doc, "accessors", s.at("input").get<std::size_t>());
                if (acc != nullptr && acc->contains("max") && acc->at("max").is_array() && !acc->at("max").empty()) {
                    seconds = std::max(seconds, acc->at("max")[0].get<double>());
                }
            }
        }
        std::size_t channels = 0;
        std::size_t onJoints = 0;
        std::size_t onNodes = 0;
        if (anim.contains("channels") && anim.at("channels").is_array()) {
            for (const json& c : anim.at("channels")) {
                ++channels;
                const json target = c.value("target", json::object());
                if (target.contains("node") && target.at("node").is_number_integer()) {
                    const auto node = target.at("node").get<std::size_t>();
                    const std::string path = target.value("path", std::string{});
                    if (skinJoints.contains(node)) {
                        ++onJoints;
                    } else if (node < nodeCount && (path == "translation" || path == "rotation" || path == "scale") &&
                               hasPlainMesh(node, 0)) {
                        ++onNodes;
                    }
                }
            }
        }
        animations.push_back(json{{"name", anim.value("name", std::string{})},
                                  {"seconds", seconds},
                                  {"channels", channels},
                                  {"targets", json{{"joints", onJoints}, {"nodes", onNodes}, {"other", channels - onJoints - onNodes}}},
                                  {"imported", onJoints + onNodes > 0}}); // the loader keeps the clips that move a skin's joints or a node that carries a mesh
    }
    out["animations"] = std::move(animations);
    out["cameras"] = cameras;
    out["lights"] = lights;

    // Extensions.
    json unsupported = json::array();
    for (const std::string& e : stringList(doc, "extensionsRequired")) {
        if (std::none_of(std::begin(kSupportedExtensions), std::end(kSupportedExtensions),
                         [&](const char* s) { return e == s; })) {
            unsupported.push_back(e);
        }
    }
    out["extensions"] = json{{"used", stringList(doc, "extensionsUsed")},
                             {"required", stringList(doc, "extensionsRequired")},
                             {"unsupported", std::move(unsupported)}};
    out["totals"] = json{{"triangles", triangles}, {"vertices", vertices}, {"drawablePrimitives", drawable}};
    out["bounds"] = haveBounds
                        ? json{{"min", {bmin[0], bmin[1], bmin[2]}}, {"max", {bmax[0], bmax[1], bmax[2]}},
                               {"approximate", true},
                               {"note", "the POSITION accessors' own min and max, before any node transform; depth "
                                        "\"load\" reports the placed bounds"}}
                        : json(nullptr);
    out["truncated"] = nodeCount > limit || countOf(doc, "materials") > limit || countOf(doc, "images") > limit ||
                       countOf(doc, "meshes") > limit;
    return out;
}

// (declared in the header) ADR-2156: what the engine's own load of an imported model found -- `GltfLoadSummary`, plus the counts and
// names an author checks a file against (triangles, the clips and their lengths, the parts, the joints).
json importSummaryJson(const SceneAsset& asset) {
    const GltfLoadSummary& s = asset.summary;
    std::size_t triangles = 0;
    for (const auto& mesh : asset.scene.meshes) {
        triangles += mesh.indices.size() / 3;
    }
    const auto unique = [](std::vector<std::string> v) {
        std::vector<std::string> out;
        for (std::string& x : v) {
            if (!x.empty() && std::find(out.begin(), out.end(), x) == out.end() && out.size() < 256) {
                out.push_back(std::move(x));
            }
        }
        return out;
    };
    std::vector<std::string> entityNames;
    std::vector<std::string> materialNames;
    for (const auto& e : asset.scene.entities) {
        entityNames.push_back(e.name);
        materialNames.push_back(e.materialName);
    }
    json clips = json::array();
    json rigs = json::array();
    for (const auto& rig : asset.scene.rigs) {
        std::vector<std::string> joints;
        for (const auto& j : rig.skeleton.joints) {
            joints.push_back(j.name);
        }
        rigs.push_back(json{{"name", rig.name}, {"joints", unique(std::move(joints))}});
        for (const auto& clip : rig.clips) {
            clips.push_back(json{{"name", clip.name}, {"seconds", clip.length()}, {"rig", rig.name}});
        }
    }
    return json{{"meshes", s.meshes},
                {"entities", s.entities},
                {"materials", s.materials},
                {"textures", s.textures},
                {"lights", s.lights},
                {"cameras", s.cameras},
                {"rigs", s.rigs},
                {"joints", s.joints},
                {"clips", s.clips},
                {"triangles", triangles},
                {"bounds", json{{"min", {s.boundsMin.x, s.boundsMin.y, s.boundsMin.z}},
                                {"max", {s.boundsMax.x, s.boundsMax.y, s.boundsMax.z}}}},
                {"warnings", s.warnings},
                {"entityNames", unique(std::move(entityNames))},
                {"materialNames", unique(std::move(materialNames))},
                {"rigDetail", std::move(rigs)},
                {"clipDetail", std::move(clips)}};
}


namespace {

json modelInspect(const fs::path& file, const fs::path& anchor, bool load, std::size_t limit,
                  const InspectControl& control, InspectOutcome& outcome) {
    report(control, 0.1, "reading the glTF document");
    std::string container;
    auto doc = readGltfDocument(file, &container);
    if (!doc) {
        outcome.error = doc.error().message;
        return nullptr;
    }
    if (isCancelled(control)) {
        outcome.cancelled = true;
        return nullptr;
    }
    report(control, 0.4, "describing the structure");
    json model = describeGltfStructure(*doc, file.parent_path(), limit);
    model["container"] = container;
    model["generator"] = doc->at("asset").value("generator", std::string{});
    model["warnings"] = json::array();
    if (load) {
        report(control, 0.55, "loading the model with the engine's loader");
        AssetRegistry registry(anchor);
        auto loaded = registry.loadScene(file);
        if (!loaded) {
            // A file that parses as glTF but does not load is a result, not a failure of the job.
            model["engine"] = nullptr;
            model["loadError"] = loaded.error().message;
            model["warnings"].push_back(loaded.error().message);
        } else {
            model["engine"] = importSummaryJson(**loaded);
            model["warnings"] = json((*loaded)->summary.warnings);
            const GltfLoadSummary& s = (*loaded)->summary;
            model["bounds"] = json{{"min", {s.boundsMin.x, s.boundsMin.y, s.boundsMin.z}},
                                   {"max", {s.boundsMax.x, s.boundsMax.y, s.boundsMax.z}},
                                   {"size", {s.boundsMax.x - s.boundsMin.x, s.boundsMax.y - s.boundsMin.y,
                                             s.boundsMax.z - s.boundsMin.z}},
                                   {"approximate", false}};
        }
        if (isCancelled(control)) {
            outcome.cancelled = true;
            return nullptr;
        }
    }
    return model;
}

json imageInspect(const fs::path& file, const std::string& type, bool load, const InspectControl& control,
                  InspectOutcome& outcome) {
    report(control, 0.2, "reading the image header");
    json out = json::object();
    json notes = json::array();
    auto header = readImageHeader(file);
    if (!header) {
        out["header"] = nullptr;
        out["headerError"] = header.error().message;
        out["engineReadsAs"] = nullptr;
        out["notes"] = json::array({header.error().message});
        return out;
    }
    out["header"] = header->toJson();
    const bool env = type == "environment";
    out["engineReadsAs"] = header->hdr ? "rgba32Float" : "rgba8 (sRGB for a colour slot, unorm for a data slot)";
    if (header->bitDepth == 16) notes.push_back("a 16-bit source is read as 8-bit");
    if (header->container == "exr") {
        if (header->exrMultipart) notes.push_back("a multipart EXR: the engine reads RGBA from a single-part file only");
        const std::set<std::string> rgba{"R", "G", "B", "A"};
        const bool extra = std::any_of(header->exrChannels.begin(), header->exrChannels.end(),
                                       [&](const ImageHeader::ExrChannel& c) { return !rgba.contains(c.name); });
        if (extra) notes.push_back("the EXR has channels beyond RGBA; the engine reads RGBA only");
    }
    if (env) {
        if (!header->hdr) notes.push_back("an environment map must be HDR (.hdr or .exr); this file is LDR");
        if (header->height > 0 && std::abs(static_cast<double>(header->width) / header->height - 2.0) > 0.01) {
            notes.push_back(fmt::format("aspect {:.2f}:1, not 2:1: an equirectangular map expects 2:1",
                                        static_cast<double>(header->width) / std::max<std::uint32_t>(header->height, 1)));
        }
    }
    out["notes"] = std::move(notes);
    if (load) {
        report(control, 0.4, "decoding the image");
        auto decoded = loadImage(file, true);
        if (!decoded) {
            out["loadError"] = decoded.error().message;
            return out;
        }
        if (isCancelled(control)) {
            outcome.cancelled = true;
            return nullptr;
        }
        double lo = std::numeric_limits<double>::max();
        double hi = std::numeric_limits<double>::lowest();
        double sum = 0.0;
        std::uint64_t n = 0;
        std::uint64_t nonFinite = 0;
        const std::size_t pixels = static_cast<std::size_t>(decoded->width) * decoded->height;
        for (std::size_t i = 0; i < pixels; ++i) {
            for (int c = 0; c < 3; ++c) {
                double v;
                if (decoded->isHdr()) {
                    float f;
                    std::memcpy(&f, decoded->data.data() + (i * 4 + static_cast<std::size_t>(c)) * sizeof(float), sizeof f);
                    if (!std::isfinite(f)) {
                        ++nonFinite;
                        continue;
                    }
                    v = static_cast<double>(f);
                } else {
                    v = decoded->data[i * 4 + static_cast<std::size_t>(c)] / 255.0;
                }
                lo = std::min(lo, v);
                hi = std::max(hi, v);
                sum += v;
                ++n;
            }
        }
        out["stats"] = json{{"min", n ? lo : 0.0}, {"max", n ? hi : 0.0}, {"mean", n ? sum / static_cast<double>(n) : 0.0},
                            {"nonFinite", nonFinite}};
    }
    return out;
}

json audioInspect(const fs::path& file, bool load, const InspectControl& control, InspectOutcome& outcome) {
    json out = json::object();
    report(control, 0.2, "reading the audio header");
    auto header = readAudioHeader(file);
    if (!header) {
        out["header"] = nullptr;
        out["headerError"] = header.error().message;
        return out;
    }
    out["header"] = header->toJson();
    json tempo = nullptr;
    if (auto t = audio::readEmbeddedTempo(file); t && t->available) {
        tempo = json{{"bpm", t->bpm}, {"provenance", std::string(audio::tempoProvenanceToken(t->source))}};
    }
    out["embeddedTempo"] = tempo;
    if (load) {
        report(control, 0.4, "decoding the audio");
        double peak = 0.0;
        std::uint64_t nonFinite = 0;
        bool silent = true;
        bool stopped = false;
        auto format = audio::AudioFile::decode(file, [&](const audio::DecodeFormat&, std::span<const float> block) {
            if (stopped || isCancelled(control)) {
                stopped = true;
                return;
            }
            for (const float v : block) {
                if (!std::isfinite(v)) {
                    ++nonFinite;
                    continue;
                }
                peak = std::max(peak, static_cast<double>(std::fabs(v)));
                silent = silent && v == 0.0f;
            }
        });
        if (stopped) {
            outcome.cancelled = true;
            return nullptr;
        }
        if (!format) {
            out["loadError"] = format.error().message;
            return out;
        }
        out["frames"] = format->frames;
        out["durationSeconds"] = format->sampleRate > 0 ? static_cast<double>(format->frames) / format->sampleRate : 0.0;
        out["peak"] = peak;
        out["silent"] = silent && nonFinite == 0;
        out["nonFinite"] = nonFinite;
    }
    return out;
}

} // namespace

InspectOutcome inspectAsset(const fs::path& file, const std::string& type, const fs::path& anchor,
                            const std::string& depth, std::size_t limit, const InspectControl& control) {
    InspectOutcome outcome;
    const bool load = depth == "load";
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
        outcome.error = fmt::format("there is no file at '{}'", file.string());
        return outcome;
    }
    json out{{"path", file.string()}, {"kind", type}, {"depth", depth}};
    report(control, 0.02, "hashing the file");
    if (auto sha = sha256File(file)) {
        out["sha256"] = *sha;
    } else {
        out["sha256"] = nullptr;
    }
    out["size"] = static_cast<std::uint64_t>(fs::file_size(file, ec));
    if (isCancelled(control)) {
        outcome.cancelled = true;
        return outcome;
    }
    if (type == "model") {
        json model = modelInspect(file, anchor, load, std::max<std::size_t>(limit, 1), control, outcome);
        if (!outcome.error.empty() || outcome.cancelled) return outcome;
        out["model"] = std::move(model);
    } else if (type == "texture" || type == "environment") {
        json section = imageInspect(file, type, load, control, outcome);
        if (outcome.cancelled) return outcome;
        out[type] = std::move(section);
    } else if (type == "audio") {
        json section = audioInspect(file, load, control, outcome);
        if (outcome.cancelled) return outcome;
        out["audio"] = std::move(section);
    } else {
        outcome.error = fmt::format("'{}' is a {} file: asset.inspect reads models, textures, environments and audio",
                                    file.filename().string(), type.empty() ? "kind of" : type);
        return outcome;
    }
    report(control, 1.0, "done");
    outcome.value = std::move(out);
    return outcome;
}

} // namespace avgen::assets
