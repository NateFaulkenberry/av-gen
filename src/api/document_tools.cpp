// The document tools (ADR-2157, Engine API stage S4): `document.get`, `document.validate`,
// `document.patch` and `project.validate`.
//
// One coherent contract for structural scene editing instead of a tool per scene object: a client reads
// the scene document, sends an RFC 6902 JSON Patch against it, and the engine rebuilds the composition
// from the result. Everything rides on the two functions that already define the scene document --
// `Composition::toJson` (lossless since ADR-2151) and `Engine::setCompositionJson` (the assistant's
// rollback path) -- so a patch inherits what they keep, and there is no second writer.
//
// `document.patch`, in order (02-session-api.md section 7):
//   1. D0 = toJson();
//   2. D1 = D0 patched (`nlohmann::json::patch`, one operation at a time so a failure names its op);
//   3. refuse what the API path refuses: a NEW schema error or a NEW unknown key (one D0 did not already
//      have) is INVALID_ARGUMENTS with `details.pointer`. Files on disk stay warn-only (ADR-278);
//   4. capture the session's parameter overrides (`params::overrideParameters` against the basis) and
//      the routes, which `installComposition` clears;
//   5. `setCompositionJson(D1)`;
//   6. put the routes back and re-apply the overrides -- except where the patch decided the value: an
//      override is re-applied only when doing so leaves the document the patch produced unchanged. A
//      value the document carries (a node's rotation, a light's intensity) is the patch's to set; a
//      value it does not carry (`post`, which toJson writes as read) is the session's. That rule needs
//      no table of which parameter lives where, and it is decided by the same toJson that defines D1;
//   7. return the changed paths, the parameters that appeared and disappeared, and what happened to
//      each override.
// `dryRun` stops after 3, plus a parse on a private Offline engine with its own AssetRegistry, and
// changes nothing. A failed parse leaves the old composition installed (fromJson fails before the
// install); a failure inside the install puts the pre-patch document back from a snapshot, so in both
// cases the scene's hash is what it was. The call runs in the Session's transaction, implicit or the
// caller's, whose snapshot already covers the composition (ADR-2153).

#include "app/project_package.hpp"
#include "api/named_files.hpp"
#include "api/version.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "ai/transaction.hpp"
#include "api/asset_root.hpp"
#include "api/cpu_jobs.hpp"
#include "api/describe.hpp"
#include "api/patch_guidance.hpp"
#include "api/session.hpp"
#include "api/warning_codes.hpp"
#include "api/open_for_write.hpp"
#include "graph/detail.hpp"
#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "core/hash.hpp"
#include "entity/action.hpp"
#include "entity/script_walk.hpp"
#include "core/log.hpp"
#include "params/serialization.hpp"
#include "scene/composition.hpp"
#include "scene/route_liveness.hpp"

#include <fmt/format.h>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <optional>
#include <atomic>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

namespace avgen::api {
namespace {

// How many of each list document.patch's answer carries unless `detail` is set (compactPatchAnswer).
constexpr std::size_t kPatchListCap = 20;

namespace fs = std::filesystem;
using nlohmann::json;
namespace schema = ai::schema;
using ai::ToolErrorCode;
using ai::ToolResult;

// ---- findings ------------------------------------------------------------------------------------

std::string escapePointerToken(std::string_view token) {
    std::string out;
    for (const char c : token) {
        if (c == '~') {
            out += "~0";
        } else if (c == '/') {
            out += "~1";
        } else {
            out += c;
        }
    }
    return out;
}

struct Finding {
    FindingCode code;
    std::string pointer;
    std::string message;
    std::string document; // "scene" or "project"
    // ADR-2680: what the refusal teaches (didYouMean, elsewhere, validKeys, shape, example), merged into the finding.
    json guidance = nullptr;

    [[nodiscard]] json toJson() const {
        const FindingCodeInfo& info = findingCode(code);
        json out{{"severity", std::string(findingSeverityName(info.severity))},
                 {"code", std::string(info.code)},
                 {"pointer", pointer},
                 {"message", message},
                 {"document", document}};
        if (guidance.is_object()) {
            for (const auto& [k, v] : guidance.items()) {
                out[k] = v;
            }
        }
        return out;
    }
    [[nodiscard]] bool isError() const { return findingCode(code).severity == FindingSeverity::Error; }
    [[nodiscard]] bool sameAs(const Finding& o) const { return code == o.code && pointer == o.pointer; }
};

json findingsJson(const std::vector<Finding>& findings) {
    json out = json::array();
    for (const Finding& f : findings) {
        out.push_back(f.toJson());
    }
    return out;
}

bool anyError(const std::vector<Finding>& findings) {
    return std::any_of(findings.begin(), findings.end(), [](const Finding& f) { return f.isError(); });
}

// The document's content hash: sha256 of its canonical text (nlohmann objects are key-sorted).
std::string contentHash(const json& doc) { return "sha256:" + sha256Hex(doc.dump()); }

// ---- schema validation, as findings --------------------------------------------------------------

// The validator's location text ("scene.nodes[0].tint", seeded with `seed`) as a JSON pointer.
std::string pointerFromValidatorPath(std::string_view text, std::string_view seed) {
    std::string_view path = text.substr(0, text.find(' '));
    if (path.starts_with(seed)) {
        path.remove_prefix(seed.size());
    }
    std::string out;
    std::size_t i = 0;
    while (i < path.size()) {
        if (path[i] == '.') {
            const std::size_t end = path.find_first_of(".[", i + 1);
            out += "/" + escapePointerToken(path.substr(i + 1, end == std::string_view::npos ? end : end - i - 1));
            i = end == std::string_view::npos ? path.size() : end;
        } else if (path[i] == '[') {
            const std::size_t end = path.find(']', i);
            if (end == std::string_view::npos) {
                break;
            }
            out += "/" + std::string(path.substr(i + 1, end - i - 1));
            i = end + 1;
        } else {
            break;
        }
    }
    return out;
}

FindingCode classifySchemaError(const ai::ToolError& e) {
    const std::string& m = e.message;
    if (e.code == ToolErrorCode::OutOfRange) {
        return FindingCode::SchemaRange;
    }
    if (m.find("matches none of") != std::string::npos) {
        return FindingCode::SchemaInvalid;
    }
    if (m.find("missing required field") != std::string::npos) {
        return FindingCode::SchemaRequired;
    }
    if (m.find("must be one of:") != std::string::npos) {
        return FindingCode::SchemaEnum;
    }
    if (m.find(" (got ") != std::string::npos || m.find("must be a finite number") != std::string::npos) {
        return FindingCode::SchemaType;
    }
    return FindingCode::SchemaInvalid;
}

// The generated document schema's verdict on `doc`, one finding per top-level key at most (the
// validator stops at the first problem it meets inside a block).
void schemaFindings(const json& docSchema, const json& doc, const std::string& document, std::vector<Finding>& out) {
    if (!doc.is_object()) {
        out.push_back({FindingCode::SchemaType, "", fmt::format("the {} document must be an object", document), document});
        return;
    }
    json envelope{{"type", "object"}};
    if (docSchema.contains("required")) {
        envelope["required"] = docSchema.at("required");
    }
    if (auto e = ai::validateAgainstSchema(envelope, doc, document)) {
        out.push_back({classifySchemaError(*e), pointerFromValidatorPath(e->message, document), e->message, document});
    }
    const json& props = docSchema.at("properties");
    for (const auto& [key, value] : doc.items()) {
        const auto sub = props.find(key);
        if (sub == props.end() || value.is_null()) {
            continue;
        }
        const std::string seed = document + "." + key;
        if (auto e = ai::validateAgainstSchema(standaloneSchema(*sub, docSchema), value, seed)) {
            if (e->code == ToolErrorCode::Internal) {
                log::warn("document schema: {}", e->message);
                continue;
            }
            std::string pointer = "/" + escapePointerToken(key) + pointerFromValidatorPath(e->message, seed);
            out.push_back({classifySchemaError(*e), std::move(pointer), e->message, document});
        }
    }
}

// ---- unknown keys, against the schema ------------------------------------------------------------
//
// The schema's `properties` are the parsers' key lists (ADR-2152), so a key outside them is one the
// engine does not read. Walked wherever the schema types an object: an `x-avgen-untyped` block, and a
// node whose kind is not typed, are not judged. `_` keys are notes (ADR-278) and always allowed.

void unknownKeysIn(const json& root, const json& s, const json& value, const std::string& pointer,
                   std::set<std::string>& out) {
    std::vector<const json*> views;
    const bool matched = schemaViews(root, s, value, views);
    bool untyped = !matched;
    for (const json* v : views) {
        untyped = untyped || v->value("x-avgen-untyped", false);
    }
    if (untyped) {
        return;
    }
    if (value.is_object()) {
        bool listed = false;
        for (const json* v : views) {
            listed = listed || v->contains("properties");
        }
        for (const auto& [key, child] : value.items()) {
            const json* sub = nullptr;
            for (const json* v : views) {
                if (const auto props = v->find("properties"); props != v->end() && props->contains(key)) {
                    sub = &props->at(key);
                    break;
                }
            }
            const std::string childPointer = pointer + "/" + escapePointerToken(key);
            if (sub == nullptr) {
                if (listed && !key.starts_with("_")) {
                    out.insert(childPointer);
                }
                continue;
            }
            unknownKeysIn(root, *sub, child, childPointer, out);
        }
    } else if (value.is_array()) {
        for (const json* v : views) {
            if (const auto items = v->find("items"); items != v->end() && items->is_object()) {
                for (std::size_t i = 0; i < value.size(); ++i) {
                    unknownKeysIn(root, *items, value[i], pointer + "/" + std::to_string(i), out);
                }
                break;
            }
        }
    }
}

// The schema describes this key and its value: the engine reads it, so a value it does not write back is its own.
bool describedValue(const json& schema, const json& doc, const json::json_pointer& pointer) {
    std::vector<std::string> tokens;
    for (auto p = pointer; !p.empty(); p = p.parent_pointer()) {
        tokens.push_back(p.back());
    }
    const json* s = &schema;
    json value = doc;
    for (auto token = tokens.rbegin();; ++token) {
        std::vector<const json*> views;
        if (!schemaViews(schema, *s, value, views) ||
            std::any_of(views.begin(), views.end(), [](const json* v) { return v->value("x-avgen-untyped", false); })) {
            return false;
        }
        if (token == tokens.rend()) {
            return true;
        }
        const json* next = nullptr;
        for (const json* v : views) {
            if (value.is_array()) {
                if (const auto items = v->find("items"); items != v->end() && items->is_object()) {
                    next = &*items;
                }
            } else if (const auto props = v->find("properties"); props != v->end() && props->contains(*token)) {
                next = &props->at(*token);
            }
        }
        if (next == nullptr) {
            return false;
        }
        s = next;
        const json::json_pointer step = json::json_pointer() / *token;
        json below = value.is_structured() && value.contains(step) ? value.at(step) : json(nullptr);
        value = std::move(below);
    }
}

// Everything `given` says is in `held`. Numbers as the engine keeps them (single precision); `_` keys are notes.
bool holds(const json& held, const json& given) {
    if (given.is_object()) {
        if (!held.is_object()) {
            return false;
        }
        for (const auto& [key, value] : given.items()) {
            if (!key.starts_with("_") && (!held.contains(key) || !holds(held.at(key), value))) {
                return false;
            }
        }
        return true;
    }
    if (given.is_array()) {
        if (!held.is_array() || held.size() != given.size()) {
            return false;
        }
        for (std::size_t i = 0; i < given.size(); ++i) {
            if (!holds(held[i], given[i])) {
                return false;
            }
        }
        return true;
    }
    if (given.is_number() && held.is_number()) {
        const double a = held.get<double>(), b = given.get<double>();
        return std::abs(a - b) <= 1e-6 * std::max(1.0, std::abs(b));
    }
    return held == given;
}

std::set<std::string> unknownSceneKeys(const json& sceneSchemaDoc, const json& doc) {
    std::set<std::string> out;
    unknownKeysIn(sceneSchemaDoc, sceneSchemaDoc, doc, "", out);
    return out;
}

const json& cachedSceneSchema() {
    static const json s = sceneSchema();
    return s;
}
const json& cachedProjectSchema() {
    static const json s = projectSchema();
    return s;
}

// ADR-2680: a refusal that teaches. An unknown key's finding names the near keys at that object, where else the key
// is read, the object's keys and a minimal example; a scene-loader refusal names its block's shape and an example.
Finding unknownKeyFinding(const json& doc, const std::string& pointer) {
    KeyAdvice a = unknownKeyAdvice(cachedSceneSchema(), doc, pointer);
    json g{{"didYouMean", a.didYouMean}, {"elsewhere", a.elsewhere}, {"validKeys", a.validKeys}};
    if (a.validKeysTruncated) {
        g["validKeysTruncated"] = true;
    }
    if (a.example.is_object()) {
        g["example"] = a.example;
    }
    return {FindingCode::SceneUnknownKey, pointer, std::move(a.message), "scene", std::move(g)};
}

// What is wrong with `patched` and was not with `before`. Both checks take one top-level block at a time and judge it by
// its own content, never by what another block names (a name that leads nowhere is the loader's to refuse, on the whole
// document), so a block that is the same on both sides has the same findings on both and is left out, unless `whole`
// (ADR-3245). Whether a required block is there is asked of the whole document.
std::vector<Finding> newSceneFindings(const json& before, const json& patched, bool whole) {
    const json& schema = cachedSceneSchema();
    json was = before;
    json now = patched;
    if (!whole && before.is_object() && patched.is_object()) {
        const json& required = schema.contains("required") ? schema.at("required") : json::array();
        for (const auto& [key, value] : before.items()) {
            const auto other = patched.find(key);
            if (other != patched.end() && *other == value && std::find(required.begin(), required.end(), key) == required.end()) {
                was.erase(key);
                now.erase(key);
            }
        }
    }
    std::vector<Finding> wasFindings;
    std::vector<Finding> nowFindings;
    schemaFindings(schema, was, "scene", wasFindings);
    schemaFindings(schema, now, "scene", nowFindings);
    std::vector<Finding> out;
    for (const Finding& f : nowFindings) {
        const bool old = std::any_of(wasFindings.begin(), wasFindings.end(), [&](const Finding& w) { return w.sameAs(f); });
        if (f.isError() && !old) {
            out.push_back(f);
        }
    }
    const std::set<std::string> unknownBefore = unknownSceneKeys(schema, was);
    for (const std::string& pointer : unknownSceneKeys(schema, now)) {
        if (!unknownBefore.contains(pointer)) {
            out.push_back(unknownKeyFinding(patched, pointer));
        }
    }
    return out;
}

Finding sceneParseFinding(const std::string& loaderMessage) {
    LoaderAdvice a = loaderAdvice(loaderMessage);
    json g = nullptr;
    if (!a.shape.empty()) {
        g = json{{"shape", a.shape}, {"example", a.example}};
    }
    return {FindingCode::SceneParse, std::move(a.pointer), std::move(a.message), "scene", std::move(g)};
}

// ---- private engines -------------------------------------------------------------------------------

// A scratch folder of this process's own, removed when it goes out of scope.
struct ScratchDir {
    fs::path path;
    ScratchDir() {
        static std::atomic<std::uint64_t> next{1};
        path = fs::temp_directory_path() /
               fmt::format("avgen-validate-{}-{}", static_cast<long>(getpid()), next.fetch_add(1));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~ScratchDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;
};

// Every node asset the scene document names, checked against `registry` (the asset ids and relative
// paths resolve as the engine's own load would resolve them).
void nodeAssetFindings(const json& doc, const assets::AssetRegistry& registry, std::vector<Finding>& out) {
    const auto nodes = doc.find("nodes");
    if (nodes == doc.end() || !nodes->is_array()) {
        return;
    }
    for (std::size_t i = 0; i < nodes->size(); ++i) {
        const json& node = (*nodes)[i];
        if (!node.is_object() || !node.contains("asset") || !node.at("asset").is_string()) {
            continue;
        }
        const std::string asset = node.at("asset").get<std::string>();
        if (asset.empty()) {
            continue;
        }
        const fs::path resolved = registry.resolve(fs::path(asset));
        std::error_code ec;
        if (!fs::exists(resolved, ec)) {
            out.push_back({FindingCode::AssetMissing, fmt::format("/nodes/{}/asset", i),
                           fmt::format("node '{}': '{}' does not exist (resolved to '{}'); the node is skipped at "
                                       "load and kept on save",
                                       node.value("name", std::string{}), asset, resolved.string()),
                           "scene"});
        }
    }
}

// Builds a composition from `doc` on a private Offline engine whose registry resolves exactly as
// `like`'s does and shares the models `like` has loaded. Appends `scene.parse` on refusal. Returns the private engine's
// parameter paths, or nothing when the parse failed.
std::optional<std::set<std::string>> privateSceneParse(const json& doc, const assets::AssetRegistry& like,
                                                      std::vector<Finding>& out) {
    app::Engine scratch(app::EngineMode::Offline);
    scratch.setLiveControl(false);
    scratch.assets().setBaseDirectory(like.baseDirectory());
    scratch.assets().adopt(like); // ADR-3358: the models the open project has, as the edit itself would find them
    if (auto r = scratch.setCompositionJson(doc); !r) {
        out.push_back(sceneParseFinding(r.error().message));
        return std::nullopt;
    }
    std::set<std::string> paths;
    for (const params::IParameter* p : scratch.params().ordered()) {
        paths.insert(p->path());
    }
    return paths;
}

// ---- project.validate ------------------------------------------------------------------------------

json readJson(const fs::path& path) {
    std::ifstream in(path);
    if (!in) {
        return nullptr;
    }
    json j = json::parse(in, nullptr, false);
    return j.is_discarded() ? json(nullptr) : j;
}

// The asset references a project document names, as (pointer, path): the shapes `readAssetRef` reads.
void projectAssetRefs(const json& doc, std::vector<std::pair<std::string, std::string>>& out) {
    const auto pathOf = [](const json& ref) -> std::string {
        if (ref.is_string()) {
            return ref.get<std::string>();
        }
        if (ref.is_object() && ref.contains("path") && ref.at("path").is_string()) {
            return ref.at("path").get<std::string>();
        }
        return {};
    };
    const auto assetsIt = doc.find("assets");
    if (assetsIt == doc.end() || !assetsIt->is_object()) {
        return;
    }
    const json& a = *assetsIt;
    for (const char* key : {"audio", "environment"}) {
        if (a.contains(key)) {
            if (std::string p = pathOf(a.at(key)); !p.empty()) {
                out.emplace_back(fmt::format("/assets/{}", key), p);
            }
        }
    }
    if (a.contains("scene") && a.at("scene").is_object() && a.at("scene").contains("path")) {
        if (std::string p = pathOf(a.at("scene").at("path")); !p.empty()) {
            out.emplace_back("/assets/scene/path", p);
        }
    }
    if (a.contains("audioClips") && a.at("audioClips").is_array()) {
        for (std::size_t i = 0; i < a.at("audioClips").size(); ++i) {
            const json& clip = a.at("audioClips")[i];
            const json& ref = clip.is_object() && clip.contains("file") ? clip.at("file") : clip;
            if (std::string p = pathOf(ref); !p.empty()) {
                out.emplace_back(clip.is_object() && clip.contains("file") ? fmt::format("/assets/audioClips/{}/file", i)
                                                                           : fmt::format("/assets/audioClips/{}", i),
                                 p);
            }
        }
    }
    if (a.contains("stems") && a.at("stems").is_array()) {
        for (std::size_t i = 0; i < a.at("stems").size(); ++i) {
            const json& stem = a.at("stems")[i];
            if (stem.is_object() && stem.contains("file")) {
                if (std::string p = pathOf(stem.at("file")); !p.empty()) {
                    out.emplace_back(fmt::format("/assets/stems/{}/file", i), p);
                }
            }
        }
    }
}

std::string auditPointer(const char* list, const scene::AuditEntry& e) {
    const std::string origin = e.detail.is_object() ? e.detail.value("origin", std::string{}) : std::string{};
    if (std::string_view(list) == "routes" && (origin.empty() || origin == "project")) {
        return fmt::format("/routes/{}", e.index);
    }
    if (std::string_view(list) == "tracks") {
        return fmt::format("/timeline/tracks/{}", e.index);
    }
    return {};
}

// Validates the project file at `file` on a private Offline engine. `displayFile` is what the result
// names (the scratch copy's path means nothing to a client).
// ADR-2443: `stage` is told what the validation is about to do (0..1, in words) and answers whether to stop; the
// default does neither. A stopped validation returns null.
using ValidateStage = std::function<bool(double, const char*)>;
json validateProjectFile(const fs::path& file, const std::string& displayFile, const ValidateStage& stage = {}) {
    const auto proceed = [&](double fraction, const char* phase) { return !stage || stage(fraction, phase); };
    if (!proceed(0.05, "reading the project")) return nullptr;
    std::vector<Finding> findings;
    const json doc = readJson(file);
    if (doc.is_null()) {
        findings.push_back({FindingCode::ProjectParse, "", fmt::format("'{}' is not readable JSON", displayFile),
                            "project"});
        return json{{"valid", false},
                    {"file", displayFile},
                    {"findings", findingsJson(findings)},
                    {"counts", json{{"error", 1}, {"warning", 0}, {"info", 0}}},
                    {"loaded", nullptr}};
    }
    schemaFindings(cachedProjectSchema(), doc, "project", findings);
    if (doc.is_object()) {
        for (const auto& [key, _] : doc.items()) {
            if (!key.starts_with("_") && !app::Engine::isProjectKey(key)) {
                findings.push_back({FindingCode::ProjectUnknownKey, "/" + escapePointerToken(key),
                                    fmt::format("'{}' is not a project key this build reads; it is kept on save", key),
                                    "project"});
            }
        }
    }

    if (!proceed(0.15, "loading the project on a private engine")) return nullptr;
    graph::detail::PrivateSourceDirectory ownGraphFolder; // ADR-3356: what the load sets is this thread's own
    app::Engine engine(app::EngineMode::Offline);
    engine.setLiveControl(false);
    json summary = nullptr;
    if (auto r = engine.loadProject(file); !r) {
        findings.push_back({FindingCode::ProjectParse, "", r.error().message, "project"});
    } else {
        const std::vector<std::string>& warnings = engine.projectWarnings();
        // ADR-2164: every reference the load could not resolve -- the engine's own list, which a save keeps as
        // written -- is an error with its pointer.
        std::set<std::string> reported;
        for (const app::Engine::UnresolvedReference& u : engine.unresolvedReferences()) {
            reported.insert(u.pointer);
            findings.push_back({FindingCode::AssetMissing, u.pointer,
                                fmt::format("{} '{}' did not resolve ({}); it is kept as written on save", u.kind,
                                            u.path, u.reason),
                                "project"});
        }
        // Asset references: a missing file the loader relinked is reported as relinked, not missing.
        const fs::path dir = fs::absolute(file).parent_path();
        std::vector<std::pair<std::string, std::string>> refs;
        projectAssetRefs(doc, refs);
        for (const auto& [pointer, given] : refs) {
            if (reported.contains(pointer)) {
                continue;
            }
            const fs::path p(given);
            const fs::path resolved = p.is_absolute() ? p : dir / p;
            std::error_code ec;
            if (fs::exists(resolved, ec)) {
                continue;
            }
            const bool relinked = std::any_of(warnings.begin(), warnings.end(), [&](const std::string& w) {
                return w.starts_with("relinked ") && w.find(given) != std::string::npos;
            });
            if (!relinked) {
                findings.push_back({FindingCode::AssetMissing, pointer,
                                    fmt::format("'{}' does not exist (resolved to '{}')", given, resolved.string()),
                                    "project"});
            }
        }
        if (!proceed(0.6, "checking the scene")) return nullptr;
        if (auto r2 = engine.requireProjectScene(); !r2) {
            findings.push_back({FindingCode::SceneMissing, "/assets/scene", r2.error().message, "project"});
        }
        for (const std::string& w : warnings) {
            if (w.starts_with("relinked ")) {
                findings.push_back({FindingCode::AssetRelinked, "", w, "project"});
            } else if (!engine.projectSceneError().empty() && w == "scene: " + engine.projectSceneError()) {
                continue; // reported above as scene.missing
            } else {
                findings.push_back({FindingCode::ProjectWarning, "", w, "project"});
            }
        }
        for (const std::string& path : engine.parameterBasis().unknownAtLoad) {
            findings.push_back({FindingCode::ParameterUnknown, "/parameters/" + escapePointerToken(path),
                                fmt::format("no parameter answers '{}'; it is not applied and is kept on save", path),
                                "project"});
        }
        // The scene: its file against the schema (unknown keys are warnings on disk), its node assets.
        if (const scene::Composition* comp = engine.composition(); comp != nullptr) {
            if (!engine.compositionPath().empty()) {
                const json sceneFile = readJson(engine.compositionPath());
                if (sceneFile.is_object()) {
                    std::vector<Finding> sceneSchemaFindings;
                    schemaFindings(cachedSceneSchema(), sceneFile, "scene", sceneSchemaFindings);
                    findings.insert(findings.end(), sceneSchemaFindings.begin(), sceneSchemaFindings.end());
                    for (const std::string& pointer : unknownSceneKeys(cachedSceneSchema(), sceneFile)) {
                        findings.push_back({FindingCode::SceneUnknownKey, pointer,
                                            "the engine does not read this key; it is warned about at load", "scene"});
                    }
                }
            }
            nodeAssetFindings(comp->toJson(), engine.assetRegistry(), findings);
        }
        // The route audit (ADR-902), as `avgen --audit-routes` runs it.
        if (!proceed(0.8, "auditing the routes")) return nullptr;
        const scene::RouteAudit audit = engine.auditRoutes();
        const auto report = [&](const char* list, const std::vector<scene::AuditEntry>& entries) {
            for (const scene::AuditEntry& e : entries) {
                if (e.verdict == params::liveness::Verdict::Live) {
                    continue;
                }
                const bool dead = e.verdict == params::liveness::Verdict::Dead;
                std::string rule;
                for (const auto& f : e.findings) {
                    if (f.verdict == e.verdict) {
                        rule = f.rule;
                        break;
                    }
                }
                findings.push_back({dead ? FindingCode::RouteDead : FindingCode::RouteHazard, auditPointer(list, e),
                                    fmt::format("{} [{}] {}: {}", list, rule, e.label, scene::auditReason(e)),
                                    "project"});
            }
        };
        report("routes", audit.routes);
        report("tracks", audit.tracks);
        report("effectDefaultRoutes", audit.effectDefaultRoutes);
        report("effects", audit.effects);
        summary = json{{"parameters", engine.params().ordered().size()},
                       {"routes", audit.routes.size()},
                       {"hasComposition", engine.composition() != nullptr}};
    }
    std::map<std::string, int> tally{{"error", 0}, {"warning", 0}, {"info", 0}};
    for (const Finding& f : findings) {
        ++tally[std::string(findingSeverityName(findingCode(f.code).severity))];
    }
    json counts = tally;
    return json{{"valid", !anyError(findings)},
                {"file", displayFile},
                {"findings", findingsJson(findings)},
                {"counts", std::move(counts)},
                {"loaded", std::move(summary)}};
}

// ---- document.patch ---------------------------------------------------------------------------------

std::set<std::string> parameterPaths(const params::ParameterSet& params) {
    std::set<std::string> out;
    for (const params::IParameter* p : params.ordered()) {
        out.insert(p->path());
    }
    return out;
}

// The common reason a patch operation does not apply, in plain words: its path (or the parent an add needs) is not in
// the document yet. Empty when this is not that case, so the caller keeps the library's text.
std::string missingPathText(const json& doc, const std::string& verb, const std::string& where) {
    if (where.empty() || where[0] != '/' || (verb != "add" && verb != "replace" && verb != "remove")) {
        return {};
    }
    std::vector<std::string> tokens;
    for (std::size_t from = 1; from <= where.size();) {
        std::size_t to = where.find('/', from);
        to = to == std::string::npos ? where.size() : to;
        std::string t = where.substr(from, to - from);
        for (std::size_t at = t.find("~1"); at != std::string::npos; at = t.find("~1", at)) {
            t.replace(at, 2, "/");
        }
        for (std::size_t at = t.find("~0"); at != std::string::npos; at = t.find("~0", at)) {
            t.replace(at, 2, "~");
        }
        tokens.push_back(std::move(t));
        from = to + 1;
    }
    const json* node = &doc;
    std::string prefix;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const bool last = i + 1 == tokens.size();
        const std::string& t = tokens[i];
        if (node->is_object()) {
            const auto it = node->find(t);
            if (it == node->end()) {
                if (last && verb == "add") {
                    return {}; // an add of a new key applies; the failure is something else
                }
                const std::string full = prefix + "/" + t;
                if (last) {
                    return fmt::format("'{}' does not exist in this document yet; use add to create it (add the whole "
                                       "value at '{}'), and see document.schema for its shape",
                                       full, full);
                }
                return fmt::format("'{}' does not exist in this document yet; add it first (add '{}' with its whole "
                                   "value), then change '{}'; see document.schema for its shape",
                                   full, full, where);
            }
            node = &*it;
        } else if (node->is_array()) {
            const bool numeric = !t.empty() && t.find_first_not_of("0123456789") == std::string::npos;
            if (!numeric) {
                return {};
            }
            const std::size_t n = std::stoull(t);
            const std::size_t size = node->size();
            if (n >= size && !(last && verb == "add" && n == size)) {
                return fmt::format("index {} is past the end of '{}', which has {} item{}; use an index below {} (or '-' "
                                   "with add to append)",
                                   n, prefix.empty() ? "/" : prefix, size, size == 1 ? "" : "s", size);
            }
            node = &(*node)[n];
        } else {
            return fmt::format("'{}' holds a single value, not an object or list, so nothing can be added or changed "
                               "inside it",
                               prefix.empty() ? "/" : prefix);
        }
        prefix += "/" + t;
    }
    return {};
}

// Why one patch operation did not apply, in plain words. nlohmann's text for a failed "test" op dumps the whole
// operation; the agent needs the path and the two values, and the code to look it up by.
std::string patchFailureText(const json& doc, const json& op, std::size_t index, const json::exception& e) {
    const std::string verb = op.is_object() ? op.value("op", std::string("?")) : std::string("?");
    const std::string where = op.is_object() ? op.value("path", std::string{}) : std::string{};
    const auto brief = [](const json& v) {
        std::string t = v.dump();
        return t.size() > 60 ? t.substr(0, 57) + "..." : t;
    };
    if (verb == "test" && op.contains("value")) {
        std::string actual = "nothing there";
        try {
            const json::json_pointer ptr(where);
            if (doc.contains(ptr)) {
                actual = brief(doc.at(ptr));
            }
        } catch (const json::exception&) {
        }
        return fmt::format("patch operation {} (test {}) failed [json.exception.other_error.{}]: expected {}, found {}", index,
                           where, e.id, brief(op.at("value")), actual);
    }
    if (const std::string plain = missingPathText(doc, verb, where); !plain.empty()) {
        return fmt::format("patch operation {} ({} {}) does not apply: {}", index, verb, where, plain);
    }
    return fmt::format("patch operation {} ({} {}) does not apply: {}", index, verb, where, e.what());
}

ToolResult invalidPatch(std::string message, std::string pointer, json findings = nullptr,
                        std::string recovery = "fix the patch; nothing was changed") {
    json details{{"pointer", std::move(pointer)}};
    if (!findings.is_null()) {
        details["findings"] = std::move(findings);
    }
    return ToolResult::failure(ToolErrorCode::InvalidArguments, std::move(message), std::move(recovery),
                               std::move(details));
}

json changedPaths(const json& before, const json& after) {
    json out = json::array();
    for (const json& op : json::diff(before, after)) {
        out.push_back(json{{"op", op.at("op")}, {"path", op.at("path")}});
    }
    return out;
}

struct OverrideOutcome {
    json kept = json::array();     // re-applied over the rebuilt document
    json yielded = json::array();  // the patch set the value the document carries
    json dropped = json::array();  // the parameter no longer exists
};

// Steps 4-6 after the rebuild: the routes back, then each override re-applied unless the patch decided
// the value (see the header). `overrides` is path -> value as `overrideParameters` wrote it.
// Three angles spell one turn in more than one way: 180, 71, 180 is 0, 109, 0.
bool sameTurn(const glm::vec3& a, const glm::vec3& b) {
    const glm::dquat x(glm::radians(glm::dvec3(a)));
    const glm::dquat y(glm::radians(glm::dvec3(b)));
    return 1.0 - std::abs(glm::dot(x, y)) < 1e-12;
}

Result<OverrideOutcome> reapplyOverrides(app::Engine& engine, const json& overrides, const json& routes) {
    OverrideOutcome outcome;
    const scene::Composition* comp = engine.composition();
    for (const auto& [path, value] : overrides.items()) {
        // ADR-3249: a rebuild spells every rotation its own way. One that turns the same way is as the session had it.
        if (!path.starts_with("nodes/") || !path.ends_with("/rotation")) {
            continue;
        }
        if (auto* rotation = engine.params().findAs<glm::vec3>(path); rotation != nullptr) {
            const glm::vec3 now = rotation->base();
            if (!params::parameterFromJson(*rotation, value) || !sameTurn(now, rotation->base())) {
                rotation->setBase(now);
            }
        }
    }
    const json rebuilt = comp != nullptr ? comp->toJson() : json();
    json candidates = json::object(); // path -> the live value before the patch
    json rebuiltValues = json::object();
    for (const auto& [path, value] : overrides.items()) {
        params::IParameter* p = engine.params().find(path);
        if (p == nullptr) {
            outcome.dropped.push_back(path);
            continue;
        }
        const json now = params::parameterToJson(*p);
        if (now == value) {
            outcome.kept.push_back(path); // the rebuilt document already holds it
            continue;
        }
        candidates[path] = value;
        rebuiltValues[path] = now;
    }
    json routesDoc{{"format", params::kProjectFormatName},
                   {"version", params::kProjectFormatVersion},
                   {"routes", routes.is_array() ? routes : json::array()}};
    routesDoc["parameters"] = candidates;
    if (auto r = params::loadProject(routesDoc, engine.params(), engine.modulator(), nullptr, nullptr); !r) {
        return std::unexpected(r.error());
    }
    const auto set = [&](const std::string& path, const json& value) {
        if (params::IParameter* p = engine.params().find(path); p != nullptr) {
            (void)params::parameterFromJson(*p, value);
        }
    };
    if (comp != nullptr && !candidates.empty() && comp->toJson() != rebuilt) {
        // Some override changes what the patch wrote. Decide each one alone, from the rebuilt state.
        for (const auto& [path, value] : rebuiltValues.items()) {
            set(path, value);
        }
        for (const auto& [path, value] : candidates.items()) {
            set(path, value);
            if (comp->toJson() == rebuilt) {
                outcome.kept.push_back(path);
            } else {
                set(path, rebuiltValues.at(path));
                outcome.yielded.push_back(path);
            }
        }
    } else {
        for (const auto& [path, _] : candidates.items()) {
            outcome.kept.push_back(path);
        }
    }
    engine.rebind();
    engine.modulator().resetState();
    return outcome;
}

// Every object of a scene document that has a name or an id, by that name: what a parameter's path calls its owner.
void namedObjects(const json& node, std::map<std::string, std::vector<const json*>>& out) {
    if (node.is_object()) {
        for (const char* key : {"name", "id"}) {
            if (const auto it = node.find(key); it != node.end() && (it->is_string() || it->is_number_integer())) {
                out[it->is_string() ? it->get<std::string>() : it->dump()].push_back(&node);
            }
        }
    }
    if (node.is_structured() && !(node.is_array() && !node.empty() && node.front().is_primitive())) { // not a list of numbers
        for (const json& child : node) {
            namedObjects(child, out);
        }
    }
}

// The names of what a patch changed, added or removed: its named objects, and the document's single sections (`fog`).
std::set<std::string> namesChanged(const json& before, const json& patched) {
    std::map<std::string, std::vector<const json*>> was;
    std::map<std::string, std::vector<const json*>> is;
    for (const json& section : before) { // not the scene itself, whose name owns no parameter
        namedObjects(section, was);
    }
    for (const json& section : patched) {
        namedObjects(section, is);
    }
    std::set<std::string> out;
    const auto differ = [&](const auto& from, const auto& to) {
        for (const auto& [name, objects] : from) {
            const auto other = to.find(name);
            if (other == to.end() || !std::ranges::equal(objects, other->second, [](const json* a, const json* b) { return *a == *b; })) {
                out.insert(name);
            }
        }
    };
    differ(was, is);
    differ(is, was);
    const auto sections = [&](const json& from, const json& to) {
        for (const auto& [key, value] : from.items()) {
            if (const auto other = to.find(key); value.is_object() && (other == to.end() || *other != value)) {
                out.insert(key);
            }
        }
    };
    sections(before, patched);
    sections(patched, before);
    return out;
}

bool belongsTo(const std::string& path, const std::set<std::string>& names) {
    std::size_t at = 0;
    while (at <= path.size()) {
        const std::size_t end = std::min(path.find('/', at), path.size());
        if (names.contains(path.substr(at, end - at))) {
            return true;
        }
        at = end + 1;
    }
    return false;
}

// ADR-3357: the values somebody had set that the rebuilt scene has no parameter for. One that went with something the
// patch changed is named; any other is a loss the patch did not ask for, and a warning.
struct LostValues {
    std::string text;
    json warnings = json::array();
};

LostValues lostValues(const json& dropped, const json& before, const json& patched) {
    constexpr std::size_t kNamed = 8;
    LostValues out;
    if (dropped.empty()) {
        return out;
    }
    const std::set<std::string> names = namesChanged(before, patched);
    std::size_t unasked = 0;
    std::string listed;
    for (std::size_t i = 0; i < dropped.size(); ++i) {
        const std::string path = dropped[i].get<std::string>();
        if (i < kNamed) {
            listed += (i == 0 ? "" : ", ") + path;
        }
        if (!belongsTo(path, names) && ++unasked <= kNamed) {
            out.warnings.push_back(fmt::format("the value set for {} is lost: the rebuilt scene does not have that "
                                               "parameter, and this edit did not remove it",
                                               path));
        }
    }
    if (unasked > kNamed) {
        out.warnings.push_back(fmt::format("{} more set values are lost the same way (overrides.dropped)", unasked - kNamed));
    }
    out.text = fmt::format("; {} set value(s) gone with their parameters: {}{}", dropped.size(), listed,
                           dropped.size() > kNamed ? fmt::format(" and {} more", dropped.size() - kNamed) : std::string{});
    return out;
}

// ADR-3357: the open project's parameters that a private engine lacks because it holds the scene alone, not because the
// patch removes them. Those the last rebuild registered are known to be the project's or the scene's; one registered since
// is the scene's when something the patch changed owns it.
std::vector<std::string> notTheScenes(app::Engine& engine, const std::set<std::string>& read, const json& before, const json& patched) {
    const app::Engine::RebuildMark& mark = engine.rebuildMark();
    const auto& all = engine.params().ordered();
    const std::uint64_t since = std::min<std::uint64_t>(engine.params().registrations() - mark.registrations, all.size());
    std::vector<std::string> out;
    std::optional<std::set<std::string>> changed;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const std::string& path = all[i]->path();
        if (read.contains(path)) {
            continue;
        }
        bool beside = mark.project.contains(path);
        if (!beside && i >= all.size() - since) {
            if (!changed) {
                changed = namesChanged(before, patched);
            }
            beside = !belongsTo(path, *changed);
        }
        if (beside) {
            out.push_back(path);
        }
    }
    return out;
}

double rounded(double v) { return std::round(v * 1000.0) / 1000.0; }

const json* entityNamed(const json& scene, const std::string& name) {
    if (const auto all = scene.find("entities"); all != scene.end() && all->is_array()) {
        for (const json& e : *all) {
            if (e.is_object() && e.value("name", std::string{}) == name) {
                return &e;
            }
        }
    }
    return nullptr;
}

bool hasWalk(const json& entity) {
    const auto clips = entity.find("clips");
    return clips != entity.end() && clips->is_object() && clips->contains("walk");
}

// ADR-3253: a character a patch adds starts its walks foot by foot, unless the patch says whether it does. One the scene had
// is left as it was. (One that a motion provider poses has no use for it.)
void startNewWalkers(const json& before, json& patched) {
    const auto all = patched.find("entities");
    if (all == patched.end() || !all->is_array()) {
        return;
    }
    for (json& e : *all) {
        if (!e.is_object() || !hasWalk(e) || (e.contains("proceduralMotion") && e["proceduralMotion"] == true) ||
            (e.contains("gait") && (!e["gait"].is_object() || e["gait"].contains("firstStep")))) {
            continue;
        }
        const json* was = entityNamed(before, e.value("name", std::string{}));
        if (was == nullptr || !hasWalk(*was)) {
            e["gait"]["firstStep"] = true;
        }
    }
}

// The scripted walks that end later than written because they gain their speed, of the characters this patch changed.
json lateArrivals(const json& before, const json& patched) {
    json out = json::array();
    const auto all = patched.find("entities");
    if (all == patched.end() || !all->is_array()) {
        return out;
    }
    for (const json& e : *all) {
        if (!e.is_object() || !e.contains("gait") || !e.contains("behaviors") || !e["behaviors"].is_array()) {
            continue;
        }
        const std::string name = e.value("name", std::string{});
        const json* was = entityNamed(before, name);
        if (was != nullptr && was->value("gait", json()) == e["gait"] && was->value("behaviors", json()) == e["behaviors"]) {
            continue;
        }
        const auto gait = entity::gaitFromJson(e["gait"]);
        if (!gait || !gait->firstStep) {
            continue;
        }
        for (const json& b : e["behaviors"]) {
            if (!b.is_object() || b.value("kind", std::string{}) != "motionScript") {
                continue;
            }
            bool loop = false;
            const std::vector<entity::ScriptSegment> segments = entity::scriptSegments(b, loop);
            const std::vector<entity::ScriptLeg> legs = entity::scriptLegs(segments, loop, *gait);
            double written = 0.0;
            for (std::size_t i = 0; i < legs.size(); ++i) {
                written += segments[i].seconds;
                if (legs[i].late > 0.001 && std::abs(segments[i].speed) > 0.05f) {
                    out.push_back(json{{"entity", name}, {"segment", i}, {"written", rounded(written)},
                                       {"arrives", rounded(legs[i].start + legs[i].seconds)}});
                }
            }
        }
    }
    return out;
}

std::string arrivalsText(const json& late) {
    if (late.empty()) {
        return {};
    }
    const json& first = late.front();
    std::string text = fmt::format("; '{}' arrives at {} s, not {} s: its walk gains speed first", first["entity"].get<std::string>(),
                                   first["arrives"].get<double>(), first["written"].get<double>());
    if (late.size() > 1) {
        text += fmt::format(" (and {} more late arrivals, in `arrivals`)", late.size() - 1);
    }
    return text;
}

ToolResult patchScene(const json& args, ai::ToolContext& ctx, bool noteChanges = true) {
    app::Engine& engine = ctx.engine();
    scene::Composition* comp = engine.composition();
    if (comp == nullptr) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition, "no composition is loaded",
                                   "project.create {scene: \"empty\"} or project.open a project with a scene first");
    }
    const json& patch = args.at("patch");
    const bool dryRun = args.value("dryRun", false);

    // 1-2. The current document, patched one operation at a time so a failure names its operation.
    const json before = comp->toJson();
    const std::string hashBefore = contentHash(before);
    json patched = before;
    for (std::size_t i = 0; i < patch.size(); ++i) {
        const json& op = patch[i];
        const std::string where = op.is_object() ? op.value("path", std::string{}) : std::string{};
        try {
            patched = patched.patch(json::array({op}));
        } catch (const json::exception& e) {
            return invalidPatch(patchFailureText(patched, op, i, e), where, nullptr,
                                "read the document with document.get and patch against it; nothing was changed");
        }
    }

    startNewWalkers(before, patched);

    // 3. What the API path refuses: new schema errors and new unknown keys.
    const std::vector<Finding> refused = newSceneFindings(before, patched, false);
    if (!refused.empty()) {
        const Finding& first = refused.front();
        return invalidPatch(fmt::format("the patched scene is refused at '{}': {}", first.pointer, first.message),
                            first.pointer, findingsJson(refused),
                            "fix the patch: each finding's didYouMean, elsewhere and example say what the engine reads "
                            "(document.schema looks up any object's keys); nothing was changed");
    }

    if (auto refusedFile = refusedSceneFiles(before, patched, engine.assetRegistry(), ctx.paths())) {
        return ToolResult::failure(std::move(*refusedFile));
    }

    const std::set<std::string> pathsBefore = parameterPaths(engine.params());
    const auto diffPaths = [&](const std::set<std::string>& after) {
        json appeared = json::array();
        json disappeared = json::array();
        for (const std::string& p : after) {
            if (!pathsBefore.contains(p)) {
                appeared.push_back(p);
            }
        }
        for (const std::string& p : pathsBefore) {
            if (!after.contains(p)) {
                disappeared.push_back(p);
            }
        }
        return std::pair{std::move(appeared), std::move(disappeared)};
    };

    if (dryRun) {
        std::vector<Finding> parse;
        const auto paths = privateSceneParse(patched, engine.assetRegistry(), parse);
        nodeAssetFindings(patched, engine.assetRegistry(), parse);
        if (!paths) {
            return invalidPatch(fmt::format("the engine refuses the patched scene: {}", parse.front().message),
                                parse.front().pointer, findingsJson(parse),
                                "fix the patch from the finding's shape and example; nothing was changed");
        }
        std::set<std::string> predicted = *paths;
        for (std::string& kept : notTheScenes(engine, *paths, before, patched)) {
            predicted.insert(std::move(kept));
        }
        auto [appeared, disappeared] = diffPaths(predicted);
        json out{{"dryRun", true},
                 {"applied", false},
                 {"hashBefore", hashBefore},
                 {"hashAfter", hashBefore},
                 {"predictedHash", contentHash(patched)},
                 {"changed", changedPaths(before, patched)},
                 {"parametersAdded", std::move(appeared)},
                 {"parametersRemoved", std::move(disappeared)},
                 {"findings", findingsJson(parse)}};
        json late = lateArrivals(before, patched);
        std::string text = fmt::format("dry run: {} operation(s) would apply{}", patch.size(), arrivalsText(late));
        out["arrivals"] = std::move(late);
        return ToolResult::ok(std::move(out), std::move(text));
    }

    // 4. The session's overrides and the routes, which the rebuild clears.
    const json overrides = [&] {
        const scene::Composition::AuthoredValues authored(*engine.composition()); // ADR-3276: not what a scenario left
        json set = params::overrideParameters(engine.params(), engine.parameterBasis());
        // What the project's file has for a parameter this build does not know (ADR-2132) is kept beside the session, not
        // in it: a rebuild neither re-applies nor loses it.
        for (auto it = set.begin(); it != set.end();) {
            it = pathsBefore.contains(it.key()) ? std::next(it) : set.erase(it);
        }
        return set;
    }();
    const json routes = params::saveProject(engine.params(), engine.modulator()).value("routes", json::array());
    const json snapshot = ai::SnapshotStore::captureDocument(engine);

    // 5. The rebuild, unless the scene can take the change where it stands.
    const bool inPlace = comp->takeInPlace(before, patched);
    if (auto r = inPlace ? Result<void>{} : engine.setCompositionJson(patched); !r) {
        if (engine.composition() != comp) {
            // The install had begun: put the pre-patch project back, so a failure changes nothing.
            if (auto restored = ai::SnapshotStore::applyDocument(engine, snapshot); !restored) {
                return ToolResult::failure(ToolErrorCode::Internal,
                                           fmt::format("the patched scene failed to install ({}), and restoring the "
                                                       "previous one failed too: {}",
                                                       r.error().message, restored.error().message),
                                           "roll back the transaction this call ran in");
            }
        }
        const Finding parse = sceneParseFinding(r.error().message);
        return invalidPatch(fmt::format("the engine refuses the patched scene: {}", parse.message), parse.pointer,
                            findingsJson({parse}), "fix the patch from the finding's shape and example; nothing was changed");
    }

    // 6. Routes, then overrides.
    auto outcome = [&]() -> Result<OverrideOutcome> {
        if (!inPlace) {
            return reapplyOverrides(engine, overrides, routes);
        }
        OverrideOutcome untouched;
        for (const auto& [path, value] : overrides.items()) {
            untouched.kept.push_back(path);
        }
        return untouched;
    }();
    if (!outcome) {
        (void)ai::SnapshotStore::applyDocument(engine, snapshot);
        return ToolResult::failure(ToolErrorCode::Internal,
                                   fmt::format("the session's parameters did not re-apply after the rebuild: {}",
                                               outcome.error().message),
                                   "nothing was changed; report this");
    }

    if (!inPlace) {
        engine.settleRereadScene(); // ADR-3242: the characters stay where the playhead has them
    }

    // 7. What changed.
    const json after = engine.composition()->toJson();
    auto [appeared, disappeared] = diffPaths(parameterPaths(engine.params()));
    json changed = changedPaths(before, after);
    // ADR-2170: the session's scene is now a document its file does not hold; the next save writes it.
    if (!changed.empty()) {
        engine.noteSceneDocumentEdited(before);
    }
    // The envelope's changes name the first 20 paths and count the rest: a rebuild can touch every node's rotation.
    if (noteChanges) {
        for (std::size_t i = 0; i < changed.size() && i < kPatchListCap; ++i) {
            ctx.changes().note("scene" + changed[i].at("path").get<std::string>(), changed[i].at("op").get<std::string>());
        }
        if (changed.size() > kPatchListCap) {
            ctx.changes().note("scene", fmt::format("and {} more path(s)", changed.size() - kPatchListCap));
        }
    }
    const std::size_t changedCount = changed.size();
    json out{{"dryRun", false},
             {"applied", true},
             {"hashBefore", hashBefore},
             {"hashAfter", contentHash(after)},
             {"changed", std::move(changed)},
             {"parametersAdded", std::move(appeared)},
             {"parametersRemoved", std::move(disappeared)},
             {"overrides", json{{"kept", outcome->kept}, {"yielded", outcome->yielded}, {"dropped", outcome->dropped}}},
             {"findings", json::array()}};
    LostValues lost = lostValues(outcome->dropped, before, patched);
    json warnings = std::move(lost.warnings);
    // ADR-278's rule holds: `_` keys are notes. Anything else that was written and left no trace is said.
    std::vector<Finding> idle;
    for (const json& op : patch) {
        const std::string kind = op.value("op", std::string{});
        const std::string path = op.value("path", std::string{});
        if ((kind != "add" && kind != "replace") || path.empty() || path.find("/_") != std::string::npos ||
            path.ends_with("/-")) {
            continue;
        }
        const json::json_pointer pointer(path);
        const bool traced = std::any_of(out["changed"].begin(), out["changed"].end(), [&](const json& c) {
            const std::string changedPath = c.value("path", std::string{});
            return changedPath == path || changedPath.starts_with(path + "/");
        });
        const bool present = after.contains(pointer);
        if (traced || (present && holds(after.at(pointer), op.value("value", json())))) {
            continue;
        }
        idle.push_back({FindingCode::SceneNoEffect, path,
                        !present && describedValue(cachedSceneSchema(), patched, pointer)
                            ? fmt::format("'{}' is what the engine does there anyway, so the scene does not hold it: "
                                          "nothing changed", path)
                            : fmt::format("the engine does not read '{}' as given, or it says what the engine does "
                                          "anyway: nothing changed", path),
                        "scene"});
    }
    const std::size_t idleCount = idle.size();
    out["findings"] = findingsJson(idle);
    // A tint that was just written and will not show is said, not left for a render to find.
    std::set<std::size_t> nodesSeen;
    for (const json& change : out["changed"]) {
        if (!after.contains("nodes")) {
            break;
        }
        const std::string path = change.value("path", std::string{});
        if (!path.starts_with("/nodes/")) {
            continue;
        }
        std::size_t index = 0;
        const char* begin = path.data() + 7;
        const auto [end, error] = std::from_chars(begin, path.data() + path.size(), index);
        const std::string_view rest(end, static_cast<std::size_t>(path.data() + path.size() - end));
        if (error != std::errc{} || !(rest.empty() || rest.starts_with("/tint")) || index >= after["nodes"].size() ||
            !after["nodes"][index].contains("tint") || !nodesSeen.insert(index).second) {
            continue;
        }
        if (auto why = engine.composition()->tintWithoutEffect(after["nodes"][index].value("name", std::string{}))) {
            warnings.push_back(std::move(*why));
        }
    }
    if (!warnings.empty()) {
        out["warnings"] = std::move(warnings);
    }
    json late = lateArrivals(before, patched);
    std::string text = fmt::format("patched the scene: {} operation(s), {} path(s) changed{}{}", patch.size(), changedCount, lost.text,
                                   arrivalsText(late));
    out["arrivals"] = std::move(late);
    if (idleCount != 0) {
        text += fmt::format("; {} operation(s) changed nothing, see findings", idleCount);
    }
    return ToolResult::ok(std::move(out), std::move(text));
}

// ---- document.patch {document: "project"} (ADR-2397, E1) ---------------------------------------------------------
//
// The patch applies to the project document with every patchable block written by `Engine::projectBlock` (one
// function per block, shared with the save), and an absent block present empty, so `/feeds/beat` can be added to a
// project that has no feeds. The blocks the patch changed are checked by the readers `loadProject` uses
// (`Engine::checkProjectBlock`), refused as a whole when any fails, and installed together
// (`Engine::applyProjectBlocks`: all or nothing). Everything outside the table is refused, with the tool that owns it.

// What a patch against `document.get {project}` may touch, as the document's keys.
const char* const kBlockKeys[] = {"live", "feeds", "assets.stems", "assets.audio", "transport", "render", "pathtrace",
                                  "cameraShotSpans", "parkedDirector", "autoDirector", "palette", "effects", "sources",
                                  "sequence", "timelineGroups", "performControls"};

// Where a block lives in the document. `assets.audio` is two keys, `audio` and `audioClips`, never both.
json& blockSlot(json& doc, const std::string& key) {
    if (key.starts_with("assets.")) {
        return doc["assets"][key.substr(7)];
    }
    return doc[key];
}

json readBlock(const json& doc, const std::string& key) {
    if (key == "assets.audio") {
        json out = json::object();
        if (const auto assets = doc.find("assets"); assets != doc.end() && assets->is_object()) {
            for (const char* k : {"audio", "audioClips"}) {
                if (const auto it = assets->find(k); it != assets->end()) {
                    if (it->is_array() && it->empty()) {
                        continue;
                    }
                    out[k] = *it;
                }
            }
        }
        return out.empty() ? json() : out;
    }
    json out;
    if (key.starts_with("assets.")) {
        const auto assets = doc.find("assets");
        if (assets == doc.end() || !assets->is_object()) {
            return json();
        }
        const auto it = assets->find(key.substr(7));
        out = it == assets->end() ? json() : *it;
    } else {
        const auto it = doc.find(key);
        out = it == doc.end() ? json() : *it;
    }
    if ((out.is_object() || out.is_array()) && out.empty() && key != "effects" && key != "sources") {
        return json(); // an empty block is an absent one
    }
    return out;
}

void writeBlock(json& doc, const std::string& key, const json& value) {
    if (key == "assets.audio") {
        json& assets = doc["assets"];
        assets.erase("audio");
        assets.erase("audioClips");
        if (value.is_object()) {
            for (const auto& [k, v] : value.items()) {
                assets[k] = v;
            }
        }
        return;
    }
    if (value.is_null()) {
        if (key.starts_with("assets.")) {
            doc["assets"].erase(key.substr(7));
        } else {
            doc.erase(key);
        }
        return;
    }
    blockSlot(doc, key) = value;
}

// The document a project patch applies to: the save's document, the blocks as the engine writes them, empty ones present.
json projectPatchBase(app::Engine& engine) {
    const ScratchDir scratch;
    const fs::path at = engine.projectPath().empty() ? scratch.path / "project.json" : engine.projectPath();
    json doc = engine.projectDocument(at);
    for (const char* k : kBlockKeys) {
        const std::string key = k;
        json value = engine.projectBlock(key);
        if (value.is_null()) {
            // Present and empty, so a patch can add into it; `readBlock` reads an empty block as absent again.
            if (key == "live" || key == "feeds" || key == "transport") {
                value = json::object();
            } else if (key == "assets.stems" || key == "cameraShotSpans" || key == "performControls") {
                value = json::array();
            } else if (key == "assets.audio") {
                value = json::object({{"audioClips", json::array()}});
            } else {
                writeBlock(doc, key, json());
                continue;
            }
        }
        writeBlock(doc, key, value);
    }
    return doc;
}

const char* ownerOf(const std::string& key) {
    static const std::map<std::string, const char*> owners = {
        {"parameters", "parameter.set (and its siblings): parameter values have their own tools"},
        {"routes", "modulation.create, modulation.set_depth and modulation.remove"},
        {"timeline", "sequencer.add_keyframe and sequencer.remove_track"},
        {"assets", "asset.import, asset.import_audio and project.open: the scene and the environment are not edited "
                   "here, only assets.stems and assets.audio/audioClips"},
        {"format", "nothing: the document's identity is not patchable"},
        {"version", "nothing: the document's identity is not patchable"},
        {"app", "nothing: the document's identity is not patchable"},
        {"heroes", "document.patch {document: scene}"},
        {"lights", "document.patch {document: scene}"},
        {"sceneNodes", "document.patch {document: scene}"},
        {"cameraDirection", "document.patch {document: scene}"},
        {"shaders", "shader.add, shader.set and shader.remove (a layer is checked on the GPU before it joins)"},
        {"sonic", "project.set_live_mode (live: true or false)"},
        {"control", "midi.add_mapping, midi.set_mapping, midi.remove_mapping, midi.set_channel and midi.remove_channel "
                    "(OSC settings and devices are the person's)"},
        {"composition", "overlay.text, overlay.shape, overlay.picture and overlay.remove"},
        {"creativeDirection", "project.set_creative_direction (an agent drafts; the person's own text is never changed by an agent)"},
        {"approved", "project.approve and project.withdraw_approval"},
        {"songAnalysis", "audio.use_analysis (it writes the answers audio.analyze_song found; document.patch cannot)"},
    };
    const auto it = owners.find(key);
    return it == owners.end() ? "no tool: this block is not writable through the API yet" : it->second;
}

ToolResult patchProject(const json& args, ai::ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const json& patch = args.at("patch");
    const bool dryRun = args.value("dryRun", false);

    const json before = projectPatchBase(engine);
    const std::string hashBefore = contentHash(before);
    json patched = before;
    for (std::size_t i = 0; i < patch.size(); ++i) {
        const json& op = patch[i];
        const std::string where = op.is_object() ? op.value("path", std::string{}) : std::string{};
        try {
            patched = patched.patch(json::array({op}));
        } catch (const json::exception& e) {
            return invalidPatch(patchFailureText(patched, op, i, e), where, nullptr,
                                "read the document with document.get {document: project} and patch against it; nothing "
                                "was changed");
        }
    }
    if (!patched.is_object()) {
        return invalidPatch("the patch left something other than an object", "");
    }

    // 1. Nothing outside the table moved.
    json beforeRest = before;
    json patchedRest = patched;
    for (const char* k : kBlockKeys) {
        const std::string key = k;
        if (key.starts_with("assets.")) {
            continue;
        }
        beforeRest.erase(key);
        patchedRest.erase(key);
    }
    for (json* d : {&beforeRest, &patchedRest}) {
        if (d->contains("assets") && (*d)["assets"].is_object()) {
            for (const char* k : {"stems", "audio", "audioClips"}) {
                (*d)["assets"].erase(k);
            }
        }
    }
    if (beforeRest != patchedRest) {
        for (const json& op : json::diff(beforeRest, patchedRest)) {
            const std::string pointer = op.at("path").get<std::string>();
            const std::string top = pointer.size() > 1 ? pointer.substr(1, pointer.find('/', 1) - 1) : std::string{};
            return invalidPatch(fmt::format("'{}' cannot be patched here: use {}", pointer, ownerOf(top)), pointer,
                                nullptr, "patch only the blocks this tool lists; nothing was changed");
        }
    }

    // 2. What the API path refuses: a new schema error.
    std::vector<Finding> wasFindings;
    std::vector<Finding> nowFindings;
    schemaFindings(cachedProjectSchema(), before, "project", wasFindings);
    schemaFindings(cachedProjectSchema(), patched, "project", nowFindings);
    for (const Finding& f : nowFindings) {
        const bool old = std::any_of(wasFindings.begin(), wasFindings.end(), [&](const Finding& w) { return w.sameAs(f); });
        if (f.isError() && !old) {
            return invalidPatch(fmt::format("the patched project is refused at '{}': {}", f.pointer, f.message), f.pointer,
                                findingsJson({f}), "fix the patch; nothing was changed");
        }
    }

    // 3. The blocks that changed, checked by the load's readers.
    std::map<std::string, json> changedBlocks;
    json blocks = json::array();
    for (const char* k : kBlockKeys) {
        const std::string key = k;
        const json was = readBlock(before, key);
        const json now = readBlock(patched, key);
        if (was == now) {
            continue;
        }
        if (auto r = engine.checkProjectBlock(key, now); !r) {
            return invalidPatch(fmt::format("the patched '{}' is refused: {}", key, r.error().message),
                                key.starts_with("assets.") ? "/assets/" + key.substr(7) : "/" + key, nullptr,
                                "fix the patch; nothing was changed");
        }
        json paths = json::array();
        json a = json::object({{"b", was}});
        json b = json::object({{"b", now}});
        for (const json& op : json::diff(a, b)) {
            paths.push_back(json{{"op", op.at("op")}, {"path", op.at("path").get<std::string>().substr(2)}});
        }
        blocks.push_back(json{{"key", key}, {"changed", std::move(paths)}});
        changedBlocks.emplace(key, now);
    }
    // ADR-2972: the groups as their arranger leaves them; an agent's patch may not change what the owner arranged.
    if (const auto tg = changedBlocks.find("timelineGroups"); tg != changedBlocks.end() && !dryRun) {
        if (auto refused = arrangeTimelineGroups(ctx, engine.timelineGroups(), tg->second)) {
            return *refused;
        }
    }

    // 3b. Owner, 2026-12-14: a project is self-contained. A patch may keep a file the project already names, but it
    // cannot name a new one from outside the project folder -- import it first (asset.import_audio,
    // audio.import_stem, project.localize_assets) and name the copy.
    if (const fs::path folder = ctx.paths().projectFolder(); !folder.empty() && !changedBlocks.empty()) {
        std::vector<std::pair<std::string, std::string>> wasRefs;
        std::vector<std::pair<std::string, std::string>> nowRefs;
        projectAssetRefs(before, wasRefs);
        projectAssetRefs(patched, nowRefs);
        for (const auto& [pointer, path] : nowRefs) {
            const bool file = pointer.starts_with("/assets/audio") || pointer.starts_with("/assets/stems");
            if (!file || std::any_of(wasRefs.begin(), wasRefs.end(), [&](const auto& w) { return w.second == path; })) {
                continue;
            }
            const fs::path given(path);
            const auto at = given.is_absolute() ? given : folder / given;
            if (classifyReference(folder, at).scope == ReferenceScope::External) {
                return invalidPatch(fmt::format("'{}' is outside the project folder; a project keeps its own copies", path),
                                    pointer, nullptr,
                                    "import the file first (asset.import_audio, audio.import_stem or project.localize_assets) "
                                    "and name the copy; nothing was changed");
            }
        }
    }

    if (dryRun || changedBlocks.empty()) {
        json out{{"dryRun", dryRun},
                 {"applied", false},
                 {"hashBefore", hashBefore},
                 {"hashAfter", hashBefore},
                 {"predictedHash", contentHash(patched)},
                 {"blocks", std::move(blocks)},
                 {"changed", json::array()},
                 {"parametersAdded", json::array()},
                 {"parametersRemoved", json::array()},
                 {"findings", json::array()}};
        return ToolResult::ok(std::move(out), dryRun ? fmt::format("dry run: {} block(s) would change", changedBlocks.size())
                                                     : std::string("the patch changes no block"));
    }

    // 4. Installed together.
    if (auto r = engine.applyProjectBlocks(changedBlocks); !r) {
        return invalidPatch(fmt::format("the engine refuses the patched project: {}", r.error().message), "", nullptr,
                            "the blocks this call touched were put back; nothing was changed");
    }
    // ADR-2462: "+ Add Effect" from Edit. Only when the request names them, so the generic path (a restore, an agent that writes
    // `effects` and `routes` together, a rollback) never gets routes on top of the ones it brings.
    if (const auto it = args.find("defaultRoutesFor"); it != args.end() && it->is_array()) {
        for (const json& id : *it) {
            if (id.is_string()) {
                engine.addDefaultEffectRoutes(id.get<std::string>());
            }
        }
    }
    engine.bumpProjectRevision();
    for (const json& b : blocks) {
        ctx.changes().note("project/" + b.at("key").get<std::string>(), "replace");
    }
    const json after = projectPatchBase(engine);
    json out{{"dryRun", false},
             {"applied", true},
             {"hashBefore", hashBefore},
             {"hashAfter", contentHash(after)},
             {"blocks", blocks},
             {"changed", json::array()},
             {"parametersAdded", json::array()},
             {"parametersRemoved", json::array()},
             {"findings", json::array()}};
    return ToolResult::ok(std::move(out), fmt::format("patched the project: {} block(s) changed", blocks.size()));
}

// ---- document.patch's answer ----------------------------------------------------------------------------
//
// One group node added to a big project answered 148,070 characters: `overrides.kept` named every one of the session's
// ~6,000 parameter overrides, all of them re-applied unchanged. The answer now carries the first 20 of each list and
// `counts` with every list's length; `detail: true` gives the lists in full. A refusal's findings are cut the same way.

// Cuts `list` to its first kPatchListCap, recording its length under `name` in `counts`.
void capList(json& list, const std::string& name, json& counts) {
    if (!list.is_array()) {
        return;
    }
    counts[name] = list.size();
    if (list.size() > kPatchListCap) {
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(kPatchListCap), list.end());
    }
}

ToolResult compactPatchAnswer(ToolResult r) {
    if (!r.success) {
        if (r.error && r.error->details.is_object()) {
            json& details = r.error->details;
            if (const auto it = details.find("findings"); it != details.end() && it->is_array() &&
                                                         it->size() > kPatchListCap) {
                details["findingsCount"] = it->size();
                it->erase(it->begin() + static_cast<std::ptrdiff_t>(kPatchListCap), it->end());
            }
        }
        return r;
    }
    if (!r.value.is_object()) {
        return r;
    }
    json counts = json::object();
    for (const char* key : {"changed", "parametersAdded", "parametersRemoved", "findings"}) {
        if (const auto it = r.value.find(key); it != r.value.end()) {
            capList(*it, key, counts);
        }
    }
    if (const auto it = r.value.find("overrides"); it != r.value.end() && it->is_object()) {
        for (const char* key : {"kept", "yielded", "dropped"}) {
            if (const auto list = it->find(key); list != it->end()) {
                capList(*list, std::string("overrides.") + key, counts);
            }
        }
    }
    if (const auto it = r.value.find("blocks"); it != r.value.end() && it->is_array()) {
        std::size_t blockChanges = 0;
        json ignored = json::object();
        for (json& block : *it) {
            if (block.is_object() && block.contains("changed") && block["changed"].is_array()) {
                blockChanges += block["changed"].size();
                capList(block["changed"], "changed", ignored);
            }
        }
        capList(*it, "blocks", counts);
        counts["blocks.changed"] = blockChanges;
    }
    r.value["counts"] = std::move(counts);
    return r;
}

// ---- registration -------------------------------------------------------------------------------------

json anything(std::string description) { return json{{"description", std::move(description)}}; }

json findingsSchema() {
    std::vector<std::string> codes;
    for (const FindingCodeInfo& f : kFindingCodes) {
        codes.emplace_back(f.code);
    }
    return schema::array(
        schema::object({{"severity", schema::string("error, warning or info", {"error", "warning", "info"})},
                        {"code", schema::string("A finding code (docs/api/errors.md)", codes)},
                        {"pointer", schema::string("A JSON pointer into `document`; empty for the whole document")},
                        {"message", schema::string("What was found, in a sentence")},
                        {"document", schema::string("scene or project", {"scene", "project"})},
                        {"didYouMean", schema::array(schema::string("key"), "scene.unknownKey: the near keys the engine "
                                                                           "reads at that object, best first")},
                        {"elsewhere", schema::array(schema::string("schema pointer"),
                                                    "scene.unknownKey: where in the scene the key (or a near one) is "
                                                    "read, best first; `*` is every element of an array")},
                        {"validKeys", schema::array(schema::string("key"), "scene.unknownKey: the object's keys, sorted, "
                                                                           "at most 40")},
                        {"validKeysTruncated", schema::boolean("validKeys was cut at 40")},
                        {"shape", schema::string("scene.parse: what the refused block needs")},
                        {"example", anything("{pointer, value}: a minimal value the engine accepts there")}},
                       {"severity", "code", "pointer", "message", "document"}),
        "Structured findings");
}

ai::ToolAnnotations readAnnotations(std::vector<std::string> permissions = {}) {
    ai::ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = true;
    a.permissions = std::move(permissions);
    return ai::withLive(a, ai::LiveShow::Safe); // ADR-2411
}

// A validator builds a whole private engine (a composition, a project load with its audio analysis): seconds on
// a large world, on the host thread. Classed as a job, so a live host refuses it during a show, as it refuses
// the Director's scratch-copy evaluations.
ai::ToolAnnotations validatorAnnotations(std::vector<std::string> permissions = {}) {
    ai::ToolAnnotations a = readAnnotations(std::move(permissions));
    a.expensive = true;
    a.executionClass = ai::ExecutionClass::Job;
    return ai::withLive(a, ai::LiveShow::Never, ai::kLiveWhyJob);
}

void add(ai::ToolRegistry& r, std::string name, std::string title, std::string description, json input,
         ai::ToolAnnotations annotations, json output, ai::ToolFn fn) {
    ai::Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = std::move(annotations);
    tool.definition.since = tool.definition.name == "document.read" ? kApiLevel : 2;
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

// The scene or project document as the engine would write it now. A value: the refusal, when there is none.
std::optional<ToolResult> currentDocument(const std::string& which, ai::ToolContext& ctx, json& content) {
    app::Engine& engine = ctx.engine();
    if (which == "scene") {
        const scene::Composition* comp = engine.composition();
        if (comp == nullptr) {
            return ToolResult::failure(ToolErrorCode::FailedPrecondition, "no composition is loaded",
                                       "project.create {scene: \"empty\"} or open a project with a scene");
        }
        content = comp->toJson();
        return std::nullopt;
    }
    // Built for the project's own path (asset paths relative to its folder), or a scratch path when it was never saved.
    // projectDocument writes nothing.
    const ScratchDir scratch;
    const fs::path at = engine.projectPath().empty() ? scratch.path / "project.json" : engine.projectPath();
    content = engine.projectDocument(at);
    // The effects a patch applies to are the engine's whole list, every owner's. The save writes the key only when the
    // list differs from the scene's own, so a read that took the saved document alone would hide an effect the scene file
    // declares, and a whole-list patch built from it would drop that effect.
    if (const json live = engine.projectBlock("effects"); live.is_array() && !live.empty()) {
        content["effects"] = live;
    }
    return std::nullopt;
}

// ---- document.read ----------------------------------------------------------------------------------------------------

constexpr std::size_t kMaxReadPointers = 32;
constexpr std::size_t kShortMember = 200; // a member this small is shown inside a shortened object or array
constexpr std::size_t kFirstItems = 20;   // the items a shortened array shows

std::size_t jsonSize(const json& v) { return v.dump(-1, ' ', false, json::error_handler_t::replace).size(); }

// At most `n` bytes of `text`, cut between UTF-8 characters.
std::string cutText(const std::string& text, std::size_t n) {
    if (text.size() <= n) {
        return text;
    }
    while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0U) == 0x80U) {
        --n;
    }
    return text.substr(0, n) + " ...";
}

// What stands for a member too long to show: what it is, and its name when it has one.
json memberNote(const json& v) {
    if (v.is_object()) {
        const auto name = v.find("name");
        return name != v.end() && name->is_string()
                   ? fmt::format("<object '{}', {} keys>", cutText(name->get<std::string>(), 60), v.size())
                   : fmt::format("<object, {} keys>", v.size());
    }
    if (v.is_array()) {
        return fmt::format("<array, {} items>", v.size());
    }
    return cutText(v.get<std::string>(), kShortMember);
}

std::string escapeKey(const std::string& key) {
    std::string out;
    for (const char c : key) {
        out += c == '~' ? std::string("~0") : c == '/' ? std::string("~1") : std::string(1, c);
    }
    return out;
}

json readPointer(const json& document, const std::string& pointer, std::size_t budget) {
    json out{{"pointer", pointer}, {"found", false}};
    const json* at = &document;
    std::string reached;
    for (std::size_t from = 0; from < pointer.size();) {
        const std::size_t next = std::min(pointer.find('/', from + 1), pointer.size());
        const std::string written = pointer.substr(from + 1, next - from - 1);
        std::string token;
        for (std::size_t i = 0; i < written.size(); ++i) {
            if (written[i] == '~' && i + 1 < written.size()) {
                token += written[++i] == '1' ? '/' : '~';
            } else {
                token += written[i];
            }
        }
        const json* child = nullptr;
        if (at->is_object()) {
            if (const auto it = at->find(token); it != at->end()) {
                child = &*it;
            }
        } else if (at->is_array() && !token.empty() && token.size() < 10 &&
                   token.find_first_not_of("0123456789") == std::string::npos) {
            if (const std::size_t i = std::stoul(token); i < at->size()) {
                child = &(*at)[i];
            }
        }
        if (child == nullptr) {
            out["reached"] = reached;
            out["nearest"] = reached;
            if (at->is_object()) {
                std::vector<std::string> all;
                json keys = json::array();
                std::size_t used = 0;
                for (const auto& [key, value] : at->items()) {
                    all.push_back(key);
                    if ((used += key.size() + 3) <= budget) {
                        keys.push_back(key);
                    }
                }
                if (const auto near = nearKeys(all, token); !near.empty()) {
                    out["nearest"] = reached + "/" + escapeKey(near.front());
                }
                out["keys"] = std::move(keys);
            } else if (at->is_array()) {
                out["length"] = at->size();
            }
            return out;
        }
        at = child;
        reached = pointer.substr(0, next);
        from = next;
    }
    out["found"] = true;
    out["type"] = at->is_object()    ? "object"
                  : at->is_array()   ? "array"
                  : at->is_string()  ? "string"
                  : at->is_boolean() ? "boolean"
                  : at->is_number()  ? "number"
                                     : "null";
    if (at->is_array()) {
        out["length"] = at->size();
    }
    if (jsonSize(*at) <= budget) {
        out["value"] = *at;
        return out;
    }
    out["shortened"] = true;
    std::size_t used = 0;
    const auto member = [&](const json& v) { return jsonSize(v) <= std::min(kShortMember, budget) ? v : memberNote(v); };
    if (at->is_string()) {
        out["length"] = at->get_ref<const std::string&>().size();
        out["value"] = cutText(at->get<std::string>(), budget);
    } else if (at->is_array()) {
        json names = json::array();
        for (const json& item : *at) {
            const auto name = item.is_object() ? item.find("name") : item.end();
            if (!item.is_object() || name == item.end() || !name->is_string()) {
                break;
            }
            json entry = cutText(name->get<std::string>(), 60);
            if ((used += jsonSize(entry) + 1) > budget / 2) {
                break;
            }
            names.push_back(std::move(entry));
        }
        if (!names.empty()) {
            out["names"] = std::move(names);
        }
        json first = json::array();
        for (std::size_t i = 0; i < at->size() && i < kFirstItems; ++i) {
            json shown = member((*at)[i]);
            if ((used += jsonSize(shown) + 1) > budget) {
                break;
            }
            first.push_back(std::move(shown));
        }
        out["value"] = std::move(first);
    } else if (at->is_object()) {
        json shown = json::object();
        std::size_t left = 0;
        for (const auto& [key, value] : at->items()) {
            json v = member(value);
            const std::size_t cost = key.size() + jsonSize(v) + 4;
            if (used + cost > budget) {
                ++left;
                continue;
            }
            used += cost;
            shown[key] = std::move(v);
        }
        if (left > 0) {
            out["keysNotShown"] = left;
        }
        out["value"] = std::move(shown);
    }
    return out;
}

} // namespace

ToolResult applySceneDocumentPatch(const json& patch, bool dryRun, ai::ToolContext& ctx) {
    return patchScene(json{{"patch", patch}, {"dryRun", dryRun}}, ctx, false);
}

void registerDocumentTools(ai::ToolRegistry& registry) {
    add(registry, "document.get", "Get a document",
        "The scene or project document as the engine would write it now, with a content hash to compare later "
        "reads with. `scene` is Composition::toJson: every key the scene reads, plus the keys it keeps without "
        "reading (`_` notes, unknown top-level keys); the shape is schemas/avgen-scene.schema.json, and it is "
        "what document.patch paths point into. `project` is the document a project save would write, built "
        "without writing anything. It is long: to read particular values use document.read.",
        schema::object({{"document", schema::string("Which document", {"scene", "project"})}}, {"document"}),
        ai::withLive(readAnnotations(), ai::LiveShow::Never, ai::kLiveWhyWholeDocument),
        schema::object({{"document", schema::string("scene or project")},
                        {"content", anything("The document")},
                        {"hash", schema::string("sha256:<hex> of the document's canonical JSON text")}},
                       {"document", "content", "hash"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            const std::string which = args.at("document").get<std::string>();
            json content;
            if (auto refusal = currentDocument(which, ctx, content)) {
                return std::move(*refusal);
            }
            std::string hash = contentHash(content);
            const std::string summary = fmt::format("{} document, {}", which, hash.substr(0, 19));
            return ToolResult::ok(json{{"document", which}, {"content", std::move(content)}, {"hash", std::move(hash)}},
                                  summary);
        });

    add(registry, "document.read", "Read values from a document",
        "The values at one or more JSON pointers of the scene (or project) document, as document.patch addresses them: "
        "\"/nodes/3/position\", \"/environment/fogDensity\", \"/lights\". Use it to read a value before or after a "
        "change. Ask for several pointers in one call. A long value comes shortened (`shortened` true): an object "
        "shows its short members and says what the others are, an array gives its `length`, the `names` of its items "
        "where they have them, and its first items; read a longer pointer (\"/nodes/3\", \"/nodes/3/material\") to go "
        "deeper. A pointer the document does not have answers `found` false with `nearest` (the closest key that exists) and "
        "the `keys` at that level; a key that is absent has its default (document.schema gives it). It reads the "
        "scene as it is now, saved or not. Read-only.",
        schema::object({{"pointers", schema::array(schema::string("A JSON pointer; \"\" is the whole document, shortened"),
                                                   "What to read", 1, kMaxReadPointers)},
                        {"document", schema::string("scene (the default) or project", {"scene", "project"})}},
                       {"pointers"}),
        ai::withLive(readAnnotations(), ai::LiveShow::Never, ai::kLiveWhyWholeDocument),
        schema::object({{"document", schema::string("scene or project")},
                        {"values", schema::array(anything("{pointer, found, type, value, shortened, length, names, "
                                                          "keysNotShown, reached, nearest, keys}"),
                                                 "One answer per pointer, in the order asked")}},
                       {"document", "values"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            const std::string which = args.value("document", std::string("scene"));
            const json& pointers = args.at("pointers");
            for (const json& p : pointers) {
                const std::string text = p.get<std::string>();
                if (!text.empty() && text.front() != '/') {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               fmt::format("'{}' is not a JSON pointer", text),
                                               "start it with '/' (\"/nodes/0/position\"), or send \"\" for the whole document");
                }
            }
            json content;
            if (auto refusal = currentDocument(which, ctx, content)) {
                return std::move(*refusal);
            }
            // The answer has to fit one reply (api::kMcpAnswerBudgetChars), however many pointers were asked for.
            const std::size_t each = std::min<std::size_t>(4000, 16000 / pointers.size());
            json values = json::array();
            std::size_t found = 0;
            for (const json& p : pointers) {
                values.push_back(readPointer(content, p.get<std::string>(), each));
                found += values.back().at("found").get<bool>() ? 1 : 0;
            }
            const std::string summary = fmt::format("{} document: {} of {} value(s)", which, found, pointers.size());
            return ToolResult::ok(json{{"document", which}, {"values", std::move(values)}}, summary);
        });

    // ADR-2681: the key lookup. What an object of the scene (or project) document takes, from the schema the refusals
    // are decided by, plus the guide table's examples and the engine's defaults.
    add(registry, "document.schema", "Look up a document's keys",
        "What keys an object of the scene (or project) document takes, before you patch it: each key's type, range, "
        "enum and description, which are required, the engine's defaults where it can say them, and a minimal example "
        "the engine accepts. `pointer` is a JSON pointer as document.patch uses it, with an array index or `*` for "
        "every element: \"/lights/*\" (a light), \"/clouds\" (clouds and their lobes), \"/environment\", "
        "\"/environment/volumetricLight\", \"\" (the scene's top level, with an example of a basic test scene). An "
        "array is described by its items. A key the document does not have is refused with the near keys and where "
        "it is read instead. Read-only; nothing is loaded.",
        schema::object({{"pointer", schema::string("A JSON pointer into the document; empty for the top level")},
                        {"document", schema::string("scene (the default) or project", {"scene", "project"})}}),
        readAnnotations(),
        schema::object({{"pointer", schema::string("The schema pointer described (`*` for an array's elements)")},
                        {"type", schema::string("The type at the pointer")},
                        {"description", schema::string("What it is")},
                        {"array", schema::boolean("The pointer was an array; its items are described")},
                        {"itemPointer", schema::string("The items' schema pointer")},
                        {"typedBySchema", schema::boolean("False for a block the schema leaves untyped: its keys "
                                                          "then come from the guide and the engine's defaults")},
                        {"keys", schema::array(anything("{key, type, description, enum, minimum, maximum, required, "
                                                        "default}"),
                                               "The keys, required first, then by name")},
                        {"required", schema::array(schema::string("key"), "The required keys")},
                        {"summary", schema::string("The block's shape, in a sentence or two")},
                        {"example", anything("{pointer, value}: a minimal value the engine accepts, and where a patch "
                                             "puts it")},
                        {"defaults", anything("The value of each key when it is absent, as the engine fills it in")},
                        {"note", schema::string("A caveat")}},
                       {"pointer", "type", "keys", "required"}, true),
        [](const json& args, ai::ToolContext&) -> ToolResult {
            const std::string pointer = args.value("pointer", std::string{});
            const std::string which = args.value("document", std::string("scene"));
            if (!pointer.empty() && pointer.front() != '/') {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           fmt::format("'{}' is not a JSON pointer", pointer),
                                           "start it with '/' (\"/lights/*\"), or send \"\" for the top level");
            }
            const json& root = which == "project" ? cachedProjectSchema() : cachedSceneSchema();
            KeyAdvice advice;
            auto described = describeSchemaAt(root, pointer, which == "scene", &advice);
            if (!described) {
                json details{{"pointer", pointer},
                             {"didYouMean", advice.didYouMean},
                             {"elsewhere", advice.elsewhere},
                             {"validKeys", advice.validKeys}};
                if (advice.example.is_object()) {
                    details["example"] = advice.example;
                }
                return ToolResult::failure(ToolErrorCode::NotFound, advice.message,
                                           "look up one of didYouMean or elsewhere", std::move(details));
            }
            const std::string summary = fmt::format("{} {}: {} key(s)", which,
                                                    described->at("pointer").get<std::string>().empty()
                                                        ? std::string("top level")
                                                        : described->at("pointer").get<std::string>(),
                                                    described->at("keys").size());
            return ToolResult::ok(std::move(*described), summary);
        });

    add(registry, "document.validate", "Validate a document",
        "Check a scene or project document without installing it. First against the generated schema "
        "(schemas/avgen-<document>.schema.json, with the engine's own validator), then by building it on a private "
        "offline engine with its own asset registry: a scene is parsed into a composition and its node assets are "
        "resolved as the session's scene resolves them; a project is loaded from a scratch copy whose relative "
        "paths are resolved against the open project's folder. Returns structured findings "
        "{severity, code, pointer, message, document}; valid is true when none is an error. Unknown scene keys "
        "are warnings here (a file on disk is only warned about); document.patch refuses a patch that adds one.",
        schema::object({{"document", schema::string("Which kind of document `content` is", {"scene", "project"})},
                        {"content", schema::object(json::object(), {}, true)}},
                       {"document", "content"}),
        validatorAnnotations(),
        schema::object({{"valid", schema::boolean("No finding is an error")},
                        {"document", schema::string("scene or project")},
                        {"hash", schema::string("sha256:<hex> of the content")},
                        {"findings", findingsSchema()},
                        {"parameters", schema::integer("scene: the parameters the parsed composition registers")}},
                       {"valid", "document", "hash", "findings"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string which = args.at("document").get<std::string>();
            const json& content = args.at("content");
            std::vector<Finding> findings;
            json out{{"document", which}, {"hash", contentHash(content)}};
            if (which == "scene") {
                schemaFindings(cachedSceneSchema(), content, "scene", findings);
                for (const std::string& pointer : unknownSceneKeys(cachedSceneSchema(), content)) {
                    findings.push_back(unknownKeyFinding(content, pointer)); // ADR-2680: with what it should be
                }
                if (const auto paths = privateSceneParse(content, engine.assetRegistry(), findings)) {
                    out["parameters"] = paths->size();
                }
                nodeAssetFindings(content, engine.assetRegistry(), findings);
            } else {
                // The content's relative paths mean the open project's folder, and it is loaded from a scratch
                // folder (nothing is written beside the person's files), so its asset references are made
                // absolute against that folder first.
                json copy = content;
                const fs::path base = ctx.paths().projectFolder();
                if (copy.is_object() && !base.empty()) {
                    std::vector<std::pair<std::string, std::string>> refs;
                    projectAssetRefs(copy, refs);
                    for (const auto& [pointer, given] : refs) {
                        if (fs::path(given).is_absolute()) {
                            continue;
                        }
                        const std::string absolute = (base / given).lexically_normal().string();
                        json& slot = copy.at(json::json_pointer(pointer));
                        if (slot.is_object()) {
                            slot["path"] = absolute;
                        } else {
                            slot = absolute;
                        }
                    }
                }
                const ScratchDir scratch;
                const fs::path file = scratch.path / "content.json";
                std::ofstream(file) << copy.dump(2) << '\n';
                json report = validateProjectFile(file, "(content)");
                for (const json& f : report.at("findings")) {
                    // Re-read into findings for one shape of result; the codes are the table's.
                    for (const FindingCodeInfo& info : kFindingCodes) {
                        if (info.code == f.at("code").get<std::string>()) {
                            findings.push_back({info.id, f.at("pointer").get<std::string>(),
                                                f.at("message").get<std::string>(), f.at("document").get<std::string>()});
                            break;
                        }
                    }
                }
            }
            out["valid"] = !anyError(findings);
            out["findings"] = findingsJson(findings);
            const auto summary = fmt::format("{} document {}: {} finding(s)", which,
                                             out["valid"].get<bool>() ? "valid" : "invalid", findings.size());
            return ToolResult::ok(std::move(out), summary);
        });

    ai::ToolAnnotations patchAnnotations;
    patchAnnotations.mutatesProject = true;
    patchAnnotations.undoable = true; // the transaction's snapshot covers the composition (captureDocument)
    patchAnnotations.requiresMainThread = true;
    patchAnnotations.executionClass = ai::ExecutionClass::Structural;
    patchAnnotations = ai::withLive(patchAnnotations, ai::LiveShow::Never, ai::kLiveWhyStructural);
    add(registry, "document.patch", "Patch the scene or project document",
        "Edit the scene by applying an RFC 6902 JSON Patch to its document (document.get {document: scene}), then "
        "rebuilding the composition from the result. One contract for every structural edit: add a light "
        "(`{op: add, path: /lights/-, value: {...}}`), a node (`/nodes/-`), change a node's tint "
        "(`/nodes/<i>/tint`), remove anything. Refused with INVALID_ARGUMENTS and details.pointer when an operation "
        "does not apply, when the result has a schema error it did not have before, or when it adds a key the "
        "engine does not read; nothing is changed then. Keys the patch does not touch are kept, including `_` "
        "notes and unknown top-level keys. The session's parameter overrides survive the rebuild: each is "
        "re-applied unless the patch set the value the document carries (overrides.yielded lists those). Routes "
        "are kept. dryRun checks the patch, builds the result on a private engine and changes nothing. It runs "
        "in the call's transaction, so transaction.rollback restores the pre-patch document. A rebuild restarts "
        "entity simulations; a live host refuses it while a show runs. A patched scene is unsaved work: renders "
        "read it as patched, and the next project.save writes the scene document beside the project "
        "(<project name>.scene.json) so the edit persists. "
        "`gait.firstStep` keeps a character's feet from sliding when it sets off from standing; leave it off for one that "
        "glides or has not two legs. A patch that adds a character with `clips.walk` turns it on unless the patch sets it. A "
        "`motionScript` walk then gains its speed at `gait.accel` and still arrives on time where the clip can keep up; "
        "`arrivals` gives the new time where it cannot. Crowds do not have it. "
        "`document: project` patches the project document the same way, block by block (ADR-2397): `live`, `feeds`, "
        "`assets.stems`, `assets.audioClips` / `assets.audio`, `transport` (loop, tempo override, beat anchor), "
        "`render`, `pathtrace`, `cameraShotSpans`, `parkedDirector` (the director's cut set aside, ADR-582), `autoDirector`, `effects`, `sources` (the source rack), `sequence` (an actor's clip cue takes `adjust`: fit, height or final, how far the scene may change the clip's pose) and `timelineGroups` (how the timeline's tracks are grouped: "
        "presentation only, replace the whole block; ADR-2900). Pointers are "
        "those of document.get {document: project}, where a block the project does not have yet is present and empty "
        "(add into it). Each changed block is read by the reader the project load uses, and a value the load would "
        "merely warn about is refused here; a patch that touches any other key (`parameters`, `routes`, `timeline`, "
        "the scene, the environment) is refused with the tool that owns it. All or nothing: the blocks installed "
        "before a failing one are put back. A transaction's rollback restores every block, the source rack "
        "included (files stay where they are). The result's `blocks` lists what changed. A project patch is refused "
        "while a show runs, for every client, a dry run included.",
        schema::object({{"document", schema::string("scene (RFC 6902 against its document) or project (against the project "
                                                    "document, patchable blocks only)",
                                                    {"scene", "project"})},
                        {"patch", schema::array(schema::object({{"op", schema::string("RFC 6902 operation",
                                                                                      {"add", "remove", "replace", "move",
                                                                                       "copy", "test"})},
                                                                {"path", schema::string("A JSON pointer into the scene")},
                                                                {"from", schema::string("move/copy: the source pointer")},
                                                                {"value", anything("add/replace/test: the value")}},
                                                               {"op", "path"}, true),
                                                "RFC 6902 operations, applied in order", 1, 256)},
                        {"dryRun", schema::boolean("Check and predict, change nothing")},
                        {"detail", schema::boolean("Every list in full: changed, parametersAdded, parametersRemoved, "
                                                   "findings, the overrides and each block's changes. Without it each "
                                                   "list carries its first 20 and `counts` gives every list's length")},
                        {"defaultRoutesFor", schema::array(schema::string("effect id"),
                                                           "project patches that add effects: the ids that also get the type's default "
                                                           "audio routes, as the Effects panel's Add gives them, in this same call. "
                                                           "Off unless named; an effect that already has routes is left alone")}},
                       {"document", "patch"}),
        patchAnnotations,
        schema::object({{"dryRun", schema::boolean("This was a dry run")},
                        {"applied", schema::boolean("The composition was rebuilt from the patched document")},
                        {"hashBefore", schema::string("The scene document's hash before")},
                        {"hashAfter", schema::string("Its hash after (equal to hashBefore on a dry run)")},
                        {"predictedHash", schema::string("dryRun: the hash of the patched document as sent")},
                        {"warnings", schema::array(schema::string("warning"), "What the patch wrote that will not show, and set values that were lost though the patch "
                                                     "did not remove what they belong to")},
                        {"changed", schema::array(anything("{op, path}: a JSON pointer that changed"),
                                                  "What changed in the scene document (scene patches)")},
                        {"blocks", schema::array(anything("{key, changed: [{op, path}]}: a project block this patch changed"),
                                                 "The project blocks changed (project patches)")},
                        {"parametersAdded", schema::array(schema::string("parameter path"),
                                                          "Parameters the rebuild registered that did not exist")},
                        {"parametersRemoved", schema::array(schema::string("parameter path"),
                                                            "Parameters that no longer exist")},
                        {"overrides", anything("{kept, yielded, dropped}: the session's overrides after the rebuild")},
                        {"findings", findingsSchema()},
                        {"arrivals", schema::array(anything("{entity, segment, written, arrives}: a `motionScript` walk that ends later "
                                                            "than written, and when, in script seconds"),
                                                   "Scripted walks this patch made late: move what is timed to them")},
                        {"counts", anything("Each list's full length, by its name (`overrides.kept`, `blocks.changed` "
                                            "for the blocks' changes together); a list longer than 20 is cut to its "
                                            "first 20 unless detail is set")}},
                       {"dryRun", "applied", "hashBefore", "hashAfter", "changed", "parametersAdded",
                        "parametersRemoved", "findings"},
                       true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            ToolResult r = args.at("document").get<std::string>() == "project" ? patchProject(args, ctx) : patchScene(args, ctx);
            return args.value("detail", false) ? r : compactPatchAnswer(std::move(r));
        });

    add(registry, "project.validate", "Validate a project",
        "Check a project without opening it in this session: it is loaded on a private offline engine with its "
        "own asset registry (Engine::loadProject, requireProjectScene, the route audit), checked against "
        "schemas/avgen-project.schema.json, its scene file against the scene schema, and every asset it and its "
        "scene name is resolved. Returns findings {severity, code, pointer, message, document} with codes such as "
        "asset.missing, asset.relinked, parameter.unknown, route.dead, scene.unknownKey and schema.*; valid is "
        "true when none is an error. `path` is a project file (resolved like project.open); without it, the "
        "session's own project as it is in memory, through a scratch copy (nothing of the person's is written).",
        schema::object({{"path", schema::string("A project .json; omit for the open project as it is now")}}),
        validatorAnnotations({"read"}),
        schema::object({{"valid", schema::boolean("No finding is an error")},
                        {"file", schema::string("The project validated, or (session) for the in-memory one")},
                        {"findings", findingsSchema()},
                        {"counts", anything("{error, warning, info}")},
                        {"loaded", anything("{parameters, routes, hasComposition} when the load succeeded, else null")}},
                       {"valid", "file", "findings", "counts"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            // ADR-3356: the load runs on the offline worker while the caller waits; the host thread only resolves the
            // path or takes the copy of the open project, so the window and the other tools are not held.
            const auto answer = [](json report) {
                const auto summary = fmt::format("{}: {} ({} error, {} warning)", report.at("file").get<std::string>(),
                                                 report.at("valid").get<bool>() ? "valid" : "invalid",
                                                 report.at("counts").at("error").get<int>(),
                                                 report.at("counts").at("warning").get<int>());
                return ToolResult::ok(std::move(report), summary);
            };
            if (args.contains("path")) {
                const auto file = ctx.paths().forRead(args.at("path").get<std::string>());
                if (!file) {
                    return ToolResult::failure(file.error());
                }
                if (auto refused = refusedProjectFile(*file, ctx.paths())) {
                    return ToolResult::failure(std::move(*refused));
                }
                return ctx.look([file = *file, answer](app::OfflineEnv& env) {
                    env.views.clear(); // one engine at a time: the kept look's goes before this one is built
                    return answer(validateProjectFile(file, file.string()));
                });
            }
            app::Engine& engine = ctx.engine();
            auto scratch = std::make_shared<ScratchDir>();
            const fs::path stem = engine.projectPath().empty() ? fs::path("session") : fs::path(app::package::shownName(engine.projectPath()));
            const fs::path copy = scratch->path / (stem.string() + ".json");
            auto document = std::make_shared<app::Engine::AutosaveSnapshot>(engine.recoveryDocument(copy));
            return ctx.look([scratch, copy, document, answer](app::OfflineEnv& env) {
                env.views.clear(); // one engine at a time: the kept look's goes before this one is built
                const std::string text = app::Engine::snapshotText(std::move(*document));
                *document = {};
                if (auto r = api::writeFileAtomic(copy, text); !r) {
                    return ToolResult::failure(ToolErrorCode::Unavailable, r.error().message);
                }
                return answer(validateProjectFile(copy, "(session)"));
            });
        });

    // ADR-2443: the same validation as a CPU job. The tool body does what needs the Engine (resolving the path, or
    // writing the scratch copy of the open project) and returns {job}; the load, the schema checks and the route audit
    // run on a worker thread against a private engine, cancellable between stages, with progress.
    ai::ToolAnnotations validateStart = validatorAnnotations({"read"});
    validateStart.readOnly = true;
    validateStart.supportsCancellation = true;
    validateStart.supportsProgress = true;
    validateStart.requiresMainThread = true; // the body writes the session's scratch copy; the work does not
    add(registry, "project.validate_start", "Validate a project in the background",
        "Start project.validate as a CPU job and return {job} at once: the host thread is not held while the project "
        "loads on a private engine. job.status reports the stage and progress, job.cancel stops it between stages, and "
        "the finished job's `result` is exactly project.validate's answer ({valid, file, findings, counts, loaded}). "
        "`path` is a project file (resolved like project.open); without it, the open project as it is in memory, "
        "through a scratch copy that the job removes when it ends. project.validate itself stays synchronous for "
        "one-shot clients.",
        schema::object({{"path", schema::string("A project .json; omit for the open project as it is now")}}),
        validateStart,
        schema::object({{"job", schema::string("job.wait for the result, job.status for progress, job.cancel to stop")},
                        {"state", schema::string("queued")},
                        {"kind", schema::string("validate")},
                        {"tool", schema::string("project.validate_start")}},
                       {"job", "state", "kind", "tool"}, true),
        [](const json& args, ai::ToolContext& ctx) -> ToolResult {
            Session* session = ctx.session();
            if (session == nullptr) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, "'project.validate_start' runs inside a session",
                                           "call it through api::Session::call");
            }
            fs::path file;
            std::string display;
            std::shared_ptr<ScratchDir> scratch; // owned by the job: the copy outlives this call
            if (args.contains("path")) {
                const auto resolved = ctx.paths().forRead(args.at("path").get<std::string>());
                if (!resolved) {
                    return ToolResult::failure(resolved.error());
                }
                if (auto refused = refusedProjectFile(*resolved, ctx.paths())) {
                    return ToolResult::failure(std::move(*refused));
                }
                file = *resolved;
                display = resolved->string();
            } else {
                app::Engine& engine = ctx.engine();
                scratch = std::make_shared<ScratchDir>();
                const fs::path stem = engine.projectPath().empty() ? fs::path("session") : fs::path(app::package::shownName(engine.projectPath()));
                file = scratch->path / (stem.string() + ".json");
                if (auto r = engine.writeProjectCopy(file); !r) {
                    return ToolResult::failure(ToolErrorCode::Unavailable, r.error().message);
                }
                display = "(session)";
            }
            json request{{"path", args.contains("path") ? args.at("path") : json(nullptr)}};
            return startCpuJob(*session, "project.validate_start", "validate", std::move(request),
                               [file, display, scratch](CpuJobContext& job) {
                                   CpuJobOutcome out;
                                   const json report = validateProjectFile(file, display, [&job](double p, const char* phase) {
                                       job.progress(p, phase);
                                       return !job.cancelled();
                                   });
                                   if (report.is_null()) {
                                       out.error = ai::ToolError{ToolErrorCode::Cancelled, "the validation was cancelled",
                                                                 "submit it again", nullptr};
                                       return out;
                                   }
                                   out.result = report;
                                   return out;
                               });
        });
}

json newSceneFindingsJson(const json& before, const json& patched, bool whole) {
    return findingsJson(newSceneFindings(before, patched, whole));
}

} // namespace avgen::api
