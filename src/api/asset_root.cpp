// ADR-2208 (contract 4.1 §2, §4): the asset-root report. See asset_root.hpp.

#include "api/asset_root.hpp"

#include "ai/tool_api.hpp"
#include "api/schema_types.hpp"
#include "app/engine.hpp"

#include <filesystem>
#include <set>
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

// True when `file` is `dir` or under it (both already canonical).
bool under(const fs::path& file, const fs::path& dir) {
    const fs::path rel = file.lexically_relative(dir);
    return !rel.empty() && *rel.begin() != "..";
}

} // namespace

const char* referenceScopeName(ReferenceScope scope) {
    switch (scope) {
    case ReferenceScope::Project: return "project";
    case ReferenceScope::ProjectUnmanaged: return "project-unmanaged";
    case ReferenceScope::External: return "external";
    case ReferenceScope::Builtin: return "builtin";
    }
    return "external";
}

ClassifiedReference classifyReference(const fs::path& projectFolder, const fs::path& file, std::string_view written) {
    ClassifiedReference out;
    if (written.starts_with("builtin:")) {
        out.scope = ReferenceScope::Builtin;
        out.path = std::string(written);
        return out;
    }
    std::error_code ec;
    const fs::path folder = fs::weakly_canonical(projectFolder, ec);
    const fs::path f = fs::weakly_canonical(file, ec);
    const fs::path assets = folder / "assets";
    if (!projectFolder.empty() && under(f, assets)) {
        out.scope = ReferenceScope::Project;
        out.path = f.lexically_relative(assets).generic_string();
    } else if (!projectFolder.empty() && under(f, folder)) {
        out.scope = ReferenceScope::ProjectUnmanaged;
        out.path = f.lexically_relative(folder).generic_string();
    } else {
        out.scope = ReferenceScope::External;
        out.path = f.string();
    }
    return out;
}

json assetRootReport(const app::Engine& engine, const PathPolicy& paths) {
    const fs::path folder = paths.projectFolder();
    json out{{"projectFolder", nullptr}, {"assetRoot", nullptr},    {"assetRootState", "none"},
             {"degraded", false},        {"unresolvedCount", 0},     {"unresolved", json::array()},
             {"externalCount", 0},       {"external", json::array()}, {"unmanagedCount", 0},
             {"unmanaged", json::array()}};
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
    // §4: the working references outside the store, by count and the first 50. Never degrading.
    json external = json::array();
    json unmanaged = json::array();
    std::size_t externalCount = 0;
    std::size_t unmanagedCount = 0;
    std::set<fs::path> listed; // one row per file: the music is the track and its clip, a stem may be both
    for (const app::Engine::FileReference& r : engine.fileReferences()) {
        std::error_code e2;
        if (!fs::exists(r.file, e2)) {
            continue; // broken: that is unresolved[]'s
        }
        const ClassifiedReference c = classifyReference(folder, r.file);
        if (!listed.insert(fs::weakly_canonical(r.file, e2)).second) {
            continue;
        }
        const auto bytes = fs::is_regular_file(r.file, e2) ? json(fs::file_size(r.file, e2)) : json(nullptr);
        json entry{{"pointer", r.pointer}, {"path", c.path}, {"kind", r.kind}, {"bytes", bytes}};
        if (c.scope == ReferenceScope::External) {
            if (++externalCount <= kAssetListCap) external.push_back(std::move(entry));
        } else if (c.scope == ReferenceScope::ProjectUnmanaged) {
            if (++unmanagedCount <= kAssetListCap) unmanaged.push_back(std::move(entry));
        }
    }
    out["externalCount"] = externalCount;
    out["external"] = std::move(external);
    out["unmanagedCount"] = unmanagedCount;
    out["unmanaged"] = std::move(unmanaged);
    // A missing folder alone is no fault: a project that uses nothing from it does not need it, and a file that should be
    // in it is one of the unresolved.
    out["degraded"] = count > 0 || std::string_view(state) == "unwritable";
    return out;
}

json assetRootReportSchema() {
    namespace schema = ai::schema;
    const auto anyRef = [] {
        return schema::object({{"pointer", schema::string("JSON pointer into the project document")},
                               {"path", schema::string("Where the file is")},
                               {"kind", schema::string("audio, audioClip, stem, environment, picture or shader")},
                               {"bytes", typing::anyOf({json{{"type", "null"}}, schema::integer("size")}, "Its size")}},
                              {}, true);
    };
    json item = schema::object({{"pointer", schema::string("JSON pointer into the project document")},
                                {"path", schema::string("The reference as the document has it")},
                                {"kind", schema::string("scene, audio, audioClip, stem, environment, picture or shader")},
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
         {"degraded", schema::boolean("unresolvedCount > 0 or assetRootState is unwritable")},
         {"unresolvedCount", schema::integer("Broken references, in all")},
         {"unresolved", schema::array(item, "The first 50 broken references")},
         {"externalCount", schema::integer("Working references outside the project folder, in all (never degrading)")},
         {"external", schema::array(anyRef(), "The first 50: {pointer, path (absolute), kind, bytes}")},
         {"unmanagedCount", schema::integer("Working references inside the project folder but outside assets/")},
         {"unmanaged", schema::array(anyRef(), "The first 50: {pointer, path (relative to the project folder), kind, "
                                                "bytes}")}},
        {}, true);
}

} // namespace avgen::api
