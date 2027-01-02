#include "api/gltf_sidecars.hpp"

#include "assets/asset_probe.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <string>

namespace avgen::api {
namespace {

namespace fs = std::filesystem;
using ai::ToolErrorCode;
using nlohmann::json;

// A glTF URI is percent-encoded ("my%20tex.png" names "my tex.png"); the loader decodes it, and so must the check.
std::string percentDecode(const std::string& in) {
    std::string out;
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
            out += static_cast<char>(std::stoi(in.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

} // namespace

std::expected<std::vector<GltfSidecar>, ai::ToolError> gltfSidecars(const fs::path& model, const PathPolicy& paths,
                                                                    SidecarUse use) {
    const auto doc = assets::readGltfDocument(model);
    if (!doc) {
        return std::unexpected(ai::ToolError{ToolErrorCode::Unsupported, "the model does not load: " + doc.error().message,
                                             "check the file opens in a glTF viewer; nothing was changed", nullptr});
    }
    std::vector<GltfSidecar> out;
    for (const char* key : {"buffers", "images"}) {
        const auto list = doc->find(key);
        if (list == doc->end() || !list->is_array()) {
            continue;
        }
        for (const json& item : *list) {
            if (!item.is_object() || !item.contains("uri") || !item.at("uri").is_string()) {
                continue;
            }
            const std::string uri = item.at("uri").get<std::string>();
            if (uri.starts_with("data:")) {
                continue;
            }
            const std::string decoded = percentDecode(uri.substr(0, uri.find_first_of("#?")));
            const fs::path rel = fs::path(decoded).lexically_normal();
            const bool climbs = !rel.empty() && *rel.begin() == "..";
            if (rel.empty() || rel.is_absolute() || decoded.find_first_of(std::string_view(":\\\0", 3)) != std::string::npos ||
                (climbs && use == SidecarUse::Copy)) {
                return std::unexpected(ai::ToolError{ToolErrorCode::Unsupported,
                                                     fmt::format("the glTF names a resource outside its own folder: {}", uri),
                                                     "export with embedded or adjacent resources, or as GLB",
                                                     json{{"uri", uri}}});
            }
            // A path the glTF names is read under the same rules as the file itself.
            const auto file = paths.forImport((model.parent_path() / rel).string());
            std::error_code ec;
            if (!file || !fs::is_regular_file(*file, ec)) {
                if (!file && file.error().code != ToolErrorCode::NotFound) {
                    ai::ToolError refused = file.error();
                    refused.message = fmt::format("the glTF names a file this session may not read ({}): {}", uri, refused.message);
                    if (!refused.details.is_object()) {
                        refused.details = json::object();
                    }
                    refused.details["uri"] = uri;
                    return std::unexpected(std::move(refused));
                }
                if (use == SidecarUse::Look) {
                    continue;
                }
                return std::unexpected(ai::ToolError{ToolErrorCode::NotFound, "missing glTF dependency: " + uri,
                                                     "the model's folder must hold every file it names", json{{"uri", uri}}});
            }
            if (std::none_of(out.begin(), out.end(), [&](const GltfSidecar& s) { return s.uri == rel; })) {
                out.push_back({*file, rel});
            }
        }
    }
    return out;
}

bool modelLeavesFolder(const fs::path& model, const fs::path& folder) {
    const auto doc = assets::readGltfDocument(model);
    if (!doc) {
        return false;
    }
    for (const char* key : {"buffers", "images"}) {
        const auto list = doc->find(key);
        if (list == doc->end() || !list->is_array()) {
            continue;
        }
        for (const json& item : *list) {
            if (!item.is_object() || !item.contains("uri") || !item.at("uri").is_string()) {
                continue;
            }
            const std::string uri = item.at("uri").get<std::string>();
            if (uri.starts_with("data:")) {
                continue;
            }
            const std::string decoded = percentDecode(uri.substr(0, uri.find_first_of("#?")));
            const fs::path rel(decoded);
            if (rel.is_absolute() || decoded.find_first_of(std::string_view(":\\\0", 3)) != std::string::npos ||
                !pathInside(model.parent_path() / rel, folder)) {
                return true;
            }
        }
    }
    return false;
}

} // namespace avgen::api
