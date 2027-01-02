#include "api/named_files.hpp"

#include "api/gltf_sidecars.hpp"
#include "app/world_builder.hpp"
#include "scene/scene_files.hpp"
#include "world/world_recipe.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>

namespace avgen::api {
namespace {

namespace fs = std::filesystem;
using ai::ToolErrorCode;
using nlohmann::json;
using Body = scene::SceneFileRef::Body;
using Base = scene::SceneFileRef::Base;

// Texts for a person to read, never opened.
constexpr std::array<std::string_view, 11> kWords{"text",   "name",        "label",   "notes", "note", "description",
                                                  "title",  "lyrics",      "comment", "words", "sourceFile"};

template <class Visit> void eachText(const json& value, const Visit& visit) {
    if (value.is_string()) {
        visit(value.get_ref<const std::string&>());
    } else if (value.is_array()) {
        for (const json& item : value) {
            eachText(item, visit);
        }
    } else if (value.is_object()) {
        for (const auto& [key, child] : value.items()) {
            if (!child.is_string() || std::ranges::find(kWords, key) == kWords.end()) {
                eachText(child, visit);
            }
        }
    }
}

std::string extensionOf(const fs::path& file) {
    std::string ext = file.extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

class Check {
public:
    Check(const assets::AssetRegistry* registry, const PathPolicy& paths) : registry_(registry), paths_(paths) {}

    std::optional<ai::ToolError> refused;

    // Every text of `doc` that is not in `known`.
    void document(const json& doc, const fs::path& folder, const std::unordered_set<std::string>& known) {
        std::unordered_set<std::string> seen;
        eachText(doc, [&](const std::string& text) {
            if (!refused && !known.contains(text) && seen.insert(text).second) {
                named(text, folder);
            }
        });
        if (refused) {
            return;
        }
        // The profile library is read by the walk below, so it is judged above, as the text it is.
        json walked = doc;
        scene::forEachSceneFile(walked, folder, [&](const scene::SceneFileRef& ref) {
            if (const auto& text = ref.value.get_ref<const std::string&>(); !known.contains(text)) {
                file(at(ref, folder), ref.body, text);
            }
        });
    }

    void model(const fs::path& path) {
        if (const auto sidecars = gltfSidecars(path, paths_, SidecarUse::Look); !sidecars) {
            // A document that does not read is the loader's to report; one that names what it may not is refused here.
            if (sidecars.error().details.is_object() && sidecars.error().details.contains("uri")) {
                refused = sidecars.error();
            }
        }
    }

    void file(const fs::path& path, Body body, const std::string& text) {
        if (refused) {
            return;
        }
        const auto may = paths_.forRead(path.string());
        if (!may) {
            if (may.error().code == ToolErrorCode::PermissionDenied) {
                refused = ai::ToolError{ToolErrorCode::PermissionDenied,
                                        fmt::format("'{}' is outside the open project, and what a project uses must be inside it", text),
                                        may.error().recovery, json{{"field", "sandbox"}, {"path", text}}};
            }
            return;
        }
        std::error_code ec;
        const std::string ext = extensionOf(*may);
        const bool isModel = ext == ".gltf" || ext == ".glb";
        // The same name comes once as a text and once as what it is for: only the second says that a scene is to be read.
        if (!fs::is_regular_file(*may, ec) || (!isModel && (body == Body::Plain || body == Body::Model)) ||
            !seen_.insert(may->string()).second) {
            return;
        }
        if (isModel) {
            model(*may);
            return;
        }
        std::ifstream in(*may);
        json doc = json::parse(in, nullptr, false);
        if (!doc.is_object() && !doc.is_array()) {
            return;
        }
        const fs::path folder = may->parent_path();
        const auto each = [&](const scene::SceneFileRef& ref) {
            file(at(ref, folder), ref.body, ref.value.get<std::string>());
        };
        switch (body) {
        case Body::Scene: document(doc, folder, {}); break;
        case Body::Graph: scene::forEachGraphFile(doc, each); break;
        case Body::Material: scene::forEachMaterialFile(doc, each); break;
        case Body::AssetList: scene::forEachAssetListFile(doc, each); break;
        case Body::Plain:
        case Body::Model: break;
        }
    }

private:
    [[nodiscard]] fs::path at(const scene::SceneFileRef& ref, const fs::path& folder) const {
        const fs::path given(ref.value.get_ref<const std::string&>());
        return ref.base == Base::NamingFile && given.is_relative() && registry_ != nullptr &&
                       !given.generic_string().starts_with("asset://")
                   ? (folder / given).lexically_normal()
               : registry_ != nullptr ? registry_->resolve(given)
                                      : (given.is_absolute() ? given : folder / given).lexically_normal();
    }

    void named(const std::string& text, const fs::path& folder) {
        if (text.empty() || text.size() > 4096 || text.find_first_of(std::string_view("\n\r\0", 3)) != std::string::npos) {
            return;
        }
        const fs::path given(text);
        std::error_code ec;
        if (given.is_absolute()) {
            // "/nodes/3" is a place in a document; a path starts at a folder the disk has.
            const auto first = std::next(given.begin());
            if (first != given.end() && fs::exists(given.root_path() / *first, ec)) {
                file(given, Body::Plain, text);
            }
            return;
        }
        const bool climbs = std::ranges::any_of(given, [](const fs::path& part) { return part == ".."; });
        for (const fs::path& full : {registry_->resolve(given), (folder / given).lexically_normal()}) {
            if (climbs || fs::exists(full, ec)) {
                file(full, Body::Plain, text);
            }
        }
    }

    const assets::AssetRegistry* registry_;
    const PathPolicy& paths_;
    std::set<std::string> seen_;
};

} // namespace

std::optional<ai::ToolError> refusedSceneFiles(const json& before, const json& patched, const assets::AssetRegistry& registry,
                                               const PathPolicy& paths) {
    if (!paths.hasReadableFolders()) {
        return std::nullopt;
    }
    std::unordered_set<std::string> known;
    eachText(before, [&](const std::string& text) { known.insert(text); });
    Check check(&registry, paths);
    check.document(patched, registry.resolve("."), known);
    return check.refused;
}

std::optional<ai::ToolError> refusedModelFiles(const fs::path& model, const PathPolicy& paths) {
    const std::string ext = extensionOf(model);
    if (!paths.hasReadableFolders() || (ext != ".gltf" && ext != ".glb")) {
        return std::nullopt;
    }
    Check check(nullptr, paths);
    check.model(model);
    return check.refused;
}

std::optional<ai::ToolError> refusedRecipeFiles(const fs::path& recipe, const PathPolicy& paths) {
    if (!paths.hasReadableFolders()) {
        return std::nullopt;
    }
    const auto read = world::WorldRecipe::loadFile(recipe);
    if (!read) {
        return std::nullopt; // the composer's to report
    }
    const fs::path library = app::recipeLibrary(*read, recipe);
    Check check(nullptr, paths);
    check.file(library, Body::AssetList, library.string());
    return check.refused;
}

std::optional<ai::ToolError> refusedProjectFile(const fs::path& file, const PathPolicy& paths) {
    const fs::path folder = paths.projectFolder();
    if (!paths.hasReadableFolders() || folder.empty() || !pathInside(file, folder / "art")) {
        return std::nullopt;
    }
    return ai::ToolError{ToolErrorCode::PermissionDenied,
                         fmt::format("'{}' is in the project's art folder, where scripts write; a project there is not opened", file.string()),
                         "work in the open project; the person can open that file themselves",
                         json{{"field", "sandbox"}, {"path", file.string()}}};
}

} // namespace avgen::api
