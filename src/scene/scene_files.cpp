// See scene_files.hpp.

#include "scene/scene_files.hpp"

#include "entity/entity.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace avgen::scene {

namespace {

using nlohmann::json;
using Base = SceneFileRef::Base;
using Body = SceneFileRef::Body;

std::string extensionOf(const std::string& path) {
    std::string ext = std::filesystem::path(path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

json* find(json& object, std::string_view key) {
    if (!object.is_object()) {
        return nullptr;
    }
    const auto it = object.find(key);
    return it == object.end() ? nullptr : &*it;
}

struct Walk {
    const SceneFileVisitor& visit;

    void one(json* value, Base base, Body body, const char* kind, bool nodeAsset = false) const {
        if (value != nullptr && value->is_string() && !value->get_ref<const std::string&>().empty()) {
            visit(SceneFileRef{*value, base, body, kind, nodeAsset});
        }
    }

    // Every `asset` in the document, wherever it sits (a procedural source, a scatter or ecology layer, a material map):
    // a list of the places a mesh can be named went stale each time somebody added one. `node` is true for the nodes'
    // own objects.
    void assets(json& value, bool node = false) const {
        if (value.is_array()) {
            for (json& item : value) {
                assets(item);
            }
            return;
        }
        if (!value.is_object()) {
            return;
        }
        for (auto& [key, child] : value.items()) {
            if (key != "asset" || !child.is_string()) {
                assets(child);
                continue;
            }
            const std::string ext = extensionOf(child.get<std::string>());
            if (node && value.value("kind", std::string()) == "scene") {
                one(&child, Base::Registry, Body::Scene, "scenes", true);
            } else if (ext == ".gltf" || ext == ".glb") {
                one(&child, Base::Registry, Body::Model, "models", node);
            } else if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" || ext == ".exr" || ext == ".hdr") {
                one(&child, Base::Registry, Body::Plain, "textures", node);
            } else {
                one(&child, Base::Registry, Body::Plain, "models", node);
            }
        }
    }
};

} // namespace

void forEachMaterialFile(json& program, const SceneFileVisitor& visit) {
    if (json* textures = find(program, "textures"); textures != nullptr && textures->is_array()) {
        for (json& texture : *textures) {
            Walk{visit}.one(find(texture, "path"), Base::NamingFile, Body::Plain, "textures");
        }
    }
}

void forEachGraphFile(json& graph, const SceneFileVisitor& visit) {
    if (json* nodes = find(graph, "nodes"); nodes != nullptr && nodes->is_array()) {
        for (json& node : *nodes) {
            Walk{visit}.one(find(node, "subgraph"), Base::NamingFile, Body::Graph, "graphs");
        }
    }
}

void forEachAssetListFile(json& manifest, const SceneFileVisitor& visit) {
    // The list in either shape the reader takes: entries under `assets`, flat or grouped by category and tag.
    const std::function<void(json&)> walk = [&](json& value) {
        if (value.is_array()) {
            for (json& item : value) {
                walk(item);
            }
        } else if (value.is_object()) {
            for (auto& [key, child] : value.items()) {
                if (key == "file" && child.is_string()) {
                    const std::string ext = extensionOf(child.get<std::string>());
                    Walk{visit}.one(&child, Base::NamingFile, ext == ".gltf" || ext == ".glb" ? Body::Model : Body::Plain, "models");
                } else {
                    walk(child);
                }
            }
        }
    };
    walk(manifest);
}

void forEachSceneFile(json& scene, const std::filesystem::path& namingFolder, const SceneFileVisitor& visit) {
    if (!scene.is_object()) {
        return;
    }
    const Walk walk{visit};

    walk.one(find(scene, "lightRig"), Base::Registry, Body::Plain, "lightrigs");
    if (json* environment = find(scene, "environment")) {
        walk.one(find(*environment, "map"), Base::Registry, Body::Plain, "environments");
        walk.one(find(*environment, "lightRig"), Base::Registry, Body::Plain, "lightrigs");
        if (json* dayNight = find(*environment, "dayNight")) {
            walk.one(find(*dayNight, "dayMap"), Base::Registry, Body::Plain, "environments");
            walk.one(find(*dayNight, "nightMap"), Base::Registry, Body::Plain, "environments");
        }
    }

    // A profile is a name of the scene's library first and a file second.
    std::optional<entity::ProfileLibrary> library;
    bool libraryUnread = false;
    if (json* profiles = find(scene, "entityProfiles"); profiles != nullptr && profiles->is_string()) {
        if (auto read = entity::loadProfileLibrary(namingFolder / profiles->get<std::string>())) {
            library = std::move(*read);
        } else {
            libraryUnread = true;
        }
        walk.one(profiles, Base::NamingFile, Body::Plain, "entities");
    }
    if (json* entities = find(scene, "entities"); entities != nullptr && entities->is_array()) {
        for (json& entity : *entities) {
            json* profile = find(entity, "profile");
            if (profile == nullptr || !profile->is_string()) {
                continue;
            }
            const auto& name = profile->get_ref<const std::string&>();
            const bool isName = (library && library->find(name) != nullptr) || (libraryUnread && extensionOf(name) != ".json");
            if (!isName) {
                walk.one(profile, Base::NamingFile, Body::Plain, "entities");
            }
        }
    }

    if (json* programs = find(scene, "materialPrograms"); programs != nullptr && programs->is_array()) {
        for (json& program : *programs) {
            if (program.is_string()) {
                walk.one(&program, Base::NamingFile, Body::Material, "materials");
            } else {
                forEachMaterialFile(program, visit);
            }
        }
    }

    const auto portal = [&](json& block) {
        if (json* world = find(block, "world"); world != nullptr && world->is_string() && *world != "@root") {
            walk.one(world, Base::NamingFile, Body::Scene, "scenes");
        }
    };
    if (json* first = find(scene, "portal")) {
        portal(*first);
    }
    if (json* later = find(scene, "portals"); later != nullptr && later->is_array()) {
        for (json& block : *later) {
            portal(block);
        }
    }

    if (json* clouds = find(scene, "clouds")) {
        walk.one(find(*clouds, "lobes"), Base::NamingFile, Body::Plain, "clouds");
    }
    if (json* ecosystem = find(scene, "ecosystem")) {
        if (json* layers = find(*ecosystem, "layers"); layers != nullptr && layers->is_array()) {
            for (json& layer : *layers) {
                walk.one(find(layer, "template"), Base::NamingFile, Body::Plain, "templates");
            }
        }
    }
    if (json* graph = find(scene, "graph")) {
        if (graph->is_string()) {
            walk.one(graph, Base::NamingFile, Body::Graph, "graphs");
        } else {
            forEachGraphFile(*graph, visit);
        }
    }
    if (json* grids = find(scene, "grids"); grids != nullptr && grids->is_array()) {
        for (json& grid : *grids) {
            walk.one(find(grid, "initialFile"), Base::Registry, Body::Plain, "volumes");
            walk.one(find(grid, "framesFile"), Base::Registry, Body::Plain, "volumes");
        }
    }

    if (json* nodes = find(scene, "nodes"); nodes != nullptr && nodes->is_array()) {
        for (json& node : *nodes) {
            walk.one(find(node, "cityLibrary"), Base::Registry, Body::AssetList, "libraries");
            if (json* world = find(node, "world"); world != nullptr && world->is_object()) {
                walk.one(find(*world, "heightImage"), Base::Registry, Body::Plain, "textures");
            }
            walk.assets(node, true);
        }
    }
    // `asset` outside the nodes (heroes, ecology).
    for (auto& [key, value] : scene.items()) {
        if (key != "nodes") {
            walk.assets(value);
        }
    }
}

void SceneFileNames::apply(nlohmann::json& scene) const {
    if (names.empty()) {
        return;
    }
    forEachSceneFile(scene, folder, [&](const SceneFileRef& ref) {
        if (const auto it = names.find({ref.base, ref.value.get<std::string>()}); it != names.end()) {
            ref.value = it->second;
        }
    });
}

} // namespace avgen::scene
