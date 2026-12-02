// ADR-2208 (contract 4.1 §2, §4): the asset-root report. See asset_root.hpp.

#include "api/asset_root.hpp"

#include "ai/tool_api.hpp"
#include "api/schema_types.hpp"
#include "app/engine.hpp"

#include <filesystem>
#include <system_error>

#include <unistd.h>

namespace avgen::api {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

// The closed reason set (§4) from ADR-2164's free-text reason.
const char* unresolvedReason(const std::string& text) {
    if (text.find("not found") != std::string::npos || text.find("No such file") != std::string::npos ||
        text.find("missing") != std::string::npos) {
        return "missing";
    }
    if (text.find("outside") != std::string::npos || text.find("refused") != std::string::npos) {
        return "refused";
    }
    return "undecodable";
}

} // namespace

json assetRootReport(const app::Engine& engine, const PathPolicy& paths) {
    const fs::path folder = paths.projectFolder();
    json out{{"projectFolder", nullptr}, {"assetRoot", nullptr}, {"assetRootState", "none"}, {"degraded", false},
             {"unresolvedCount", 0},     {"unresolved", json::array()}};
    if (folder.empty() || engine.projectPath().empty()) {
        return out;
    }
    const fs::path root = folder / "assets";
    out["projectFolder"] = folder.string();
    out["assetRoot"] = root.string();
    // One stat and one access check: the folder may simply not exist yet (a project with nothing imported), which is
    // "missing" -- not an error, and the first import creates it.
    std::error_code ec;
    const char* state = "ok";
    if (!fs::is_directory(root, ec)) {
        state = "missing";
    } else if (::access(root.c_str(), W_OK) != 0) {
        state = "unwritable";
    }
    out["assetRootState"] = state;
    json unresolved = json::array();
    std::size_t count = 0;
    for (const app::Engine::UnresolvedReference& u : engine.unresolvedReferences()) {
        ++count;
        if (unresolved.size() < kAssetListCap) {
            unresolved.push_back(json{{"pointer", u.pointer},
                                      {"path", u.path},
                                      {"kind", u.kind},
                                      {"reason", unresolvedReason(u.reason)},
                                      {"message", u.reason}});
        }
    }
    out["unresolvedCount"] = count;
    out["unresolved"] = std::move(unresolved);
    out["degraded"] = count > 0 || std::string_view(state) != "ok";
    return out;
}

json assetRootReportSchema() {
    namespace schema = ai::schema;
    json item = schema::object({{"pointer", schema::string("JSON pointer into the project document")},
                                {"path", schema::string("The reference as the document has it")},
                                {"kind", schema::string("scene, audio, audioClip, stem, environment or shader")},
                                {"reason", schema::string("Why it did not resolve", {"missing", "undecodable", "refused"})},
                                {"message", schema::string("The loader's own words")}},
                               {}, true);
    return schema::object(
        {{"projectFolder", typing::anyOf({json{{"type", "null"}}, schema::string("absolute")},
                                         "The project folder: the containment and grant root; null with no project")},
         {"assetRoot", typing::anyOf({json{{"type", "null"}}, schema::string("absolute")},
                                     "The asset store, <projectFolder>/assets; null with no project")},
         {"assetRootState", schema::string("none (no project), ok, missing (nothing imported yet) or unwritable",
                                           {"none", "ok", "missing", "unwritable"})},
         {"degraded", schema::boolean("unresolvedCount > 0 or assetRootState is not ok")},
         {"unresolvedCount", schema::integer("Broken references, in all")},
         {"unresolved", schema::array(item, "The first 50 broken references")}},
        {}, true);
}

} // namespace avgen::api
