#pragma once

// ADR-3278: every place a scene document names a file, in one list. Whatever moves a scene, copies it or checks it walks
// the document through this, so a file one of them carries is not a file another forgets.

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <utility>

namespace avgen::scene {

struct SceneFileRef {
    // What the string is resolved against. Two rules exist in the scene reader: most files go through the asset registry
    // (the folder of the scene that was opened, for a nested scene too), the rest sit beside the file that names them.
    enum class Base { Registry, NamingFile };
    // Whether the file names further files.
    enum class Body { Plain, Model, Scene, Graph, Material, AssetList };

    nlohmann::json& value; // the string, to read or to replace
    Base base = Base::Registry;
    Body body = Body::Plain;
    const char* kind = "";   // "models", "textures", ...: the folder under assets/ a copy goes into
    bool nodeAsset = false;  // a node's own `asset`, which a save writes as an asset://project/ id when it can
};

using SceneFileVisitor = std::function<void(const SceneFileRef&)>;

// `namingFolder` is the folder the document is in; the entity profile library is read from there, because an entity's
// `profile` is a name of that library before it is a file, and a name is not visited.
void forEachSceneFile(nlohmann::json& scene, const std::filesystem::path& namingFolder, const SceneFileVisitor& visit);

// Names to write in place of those a scene was read with, where a save has moved it and it is not read again: because a file
// it needs is missing, or because only the names of its entities' profiles changed.
struct SceneFileNames {
    std::filesystem::path folder; // where the names it was read with are found from
    std::map<std::pair<SceneFileRef::Base, std::string>, std::string> names;

    void apply(nlohmann::json& scene) const;
};

// The same for the other documents that name files. A graph's `subgraph` that is a library name is visited too; the
// caller finds no such file and leaves it.
void forEachGraphFile(nlohmann::json& graph, const SceneFileVisitor& visit);
void forEachMaterialFile(nlohmann::json& program, const SceneFileVisitor& visit);
void forEachAssetListFile(nlohmann::json& manifest, const SceneFileVisitor& visit);

} // namespace avgen::scene
