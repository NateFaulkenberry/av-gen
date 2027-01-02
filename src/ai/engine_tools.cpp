#include "ai/engine_tools.hpp"
#include "app/project_package.hpp"
#include "ai/approval_tools.hpp"
#include "ai/context.hpp"
#include "core/american.hpp"
#include "ai/creative_direction_tools.hpp"
#include "ai/profile_answer.hpp"
#include "ai/signal_source_tools.hpp"
#include "ai/sound_rule.hpp"
#include "api/answer_parts.hpp"
#include "ai/file_access.hpp"
#include "api/asset_root.hpp"
#include "api/copy_place.hpp"
#include "api/gltf_sidecars.hpp"
#include "api/named_files.hpp"
#include "api/jobs.hpp"
#include "api/session.hpp"
#include "api/open_for_write.hpp"
#include "api/path_policy.hpp"
#include "api/project_places.hpp"
#include "assets/asset_catalog.hpp"
#include "assets/asset_inspect.hpp"
#include "assets/asset_notes.hpp"
#include "assets/asset_preview.hpp"
#include "assets/asset_probe.hpp"
#include "assets/asset_registry.hpp"
#include "assets/image.hpp"

#include "ai/capabilities.hpp"
#include "ai/tool_context.hpp"
#include "ai/transaction.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/camera_director.hpp"
#include "app/engine.hpp"
#include "app/offline_worker.hpp"
#include "app/timeline_items.hpp"
#include "app/world_builder.hpp"
#include "analysis/analysis_track.hpp"
#include "analysis/stem_analysis.hpp"
#include "audio/source_role.hpp"
#include "audio/stem_source.hpp"
#include "audio/tempo_metadata.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "music/calibration.hpp"
#include "params/serialization.hpp"
#include "scene/composition.hpp"
#include "scene/procedural.hpp"
#include "scene/route_liveness.hpp"
#include "params/liveness.hpp"
#include "entity/entity.hpp"
#include "entity/field.hpp"
#include "seq/sequence.hpp"
#include "seq/layers.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstddef>
#include <expected>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>

namespace avgen::ai {
namespace {

// ADR-2167: a profiling child renders on the GPU, beside the live frame: none starts while the host runs a show.
std::optional<ToolResult> refusedDuringShow(ToolContext& ctx, const char* what) {
    api::Session* session = ctx.session();
    if (session == nullptr) {
        return std::nullopt;
    }
    const api::ShowState show = session->host().showState();
    if (!show.active) {
        return std::nullopt;
    }
    nlohmann::json details{{"field", "show"}, {"reasons", show.reasonsJson()}};
    if (show.remainingSeconds && *show.remainingSeconds > 0.0) {
        details["retryAfterMs"] = static_cast<std::int64_t>(std::ceil(*show.remainingSeconds * 1000.0));
    }
    return ToolResult::failure(ToolErrorCode::Busy,
                               fmt::format("a show is running ({}): {} starts no GPU child process until it stops",
                                           show.reasonsText(), what),
                               "retry when the show stops", std::move(details));
}

using nlohmann::json;

// ---- shared helpers ---------------------------------------------------------------------------

constexpr std::size_t kDefaultLimit = 40;
constexpr std::size_t kMaxLimit = 200;
constexpr std::size_t kMaxRoutesAtOnce = 512; // modulation.create_many
// asset.list with source=project: the project's own files are never cut at the catalogue's cap.
constexpr std::size_t kMaxProjectAssets = 5000;

// A listing's page: as many of `items` from `offset` as fit `budget` characters of JSON (at least one), and where the
// next page starts. Claude Code saves an answer over its token limit to a file instead of handing it over, so a listing
// pages itself well inside the MCP answer budget (api/mcp_shaper.hpp) whatever `limit` asked for.
constexpr std::size_t kPageBudgetChars = 16'000;
using api::Page;
Page pageOf(const std::vector<json>& items, std::size_t offset, std::size_t limit, std::size_t budget = kPageBudgetChars) {
    return api::pageOf(items, offset, limit, budget);
}
// ADR-3420: a list this small is sent with every detail; a longer one as short rows, details on request.
constexpr std::size_t kDetailedListChars = 12'000;

std::size_t offsetOf(const json& args) {
    const double raw = args.value("offset", 0.0);
    return raw > 0.0 ? static_cast<std::size_t>(raw) : 0;
}

std::size_t limitOf(const json& args) {
    const auto raw = args.value("limit", static_cast<double>(kDefaultLimit));
    const auto clamped = std::clamp(raw, 1.0, static_cast<double>(kMaxLimit));
    return static_cast<std::size_t>(clamped);
}

std::string importTypeFor(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".glb" || ext == ".gltf") return "models";
    if (ext == ".hdr" || ext == ".exr") return "environments";
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga") return "textures";
    return {};
}

// ADR-3123: a placements file ({"points": [[px, py, pz, qx, qy, qz, qw, sx, sy, sz], ...]}) read for a scatter: at most
// kMaxBakedPoints, every entry ten finite numbers, a rotation that is a rotation, a scale that is not zero.
std::expected<json, ToolError> readPlacements(ToolContext& ctx, const std::string& given) {
    const auto bad = [](std::string message) {
        return std::unexpected(ToolError{ToolErrorCode::InvalidArguments, std::move(message),
                                         "write the placements with Houdini's avgen_export_points, or as "
                                         "{\"points\": [[px, py, pz, qx, qy, qz, qw, sx, sy, sz], ...]}",
                                         nullptr});
    };
    const auto readable = ctx.paths().forRead(given);
    if (!readable) {
        return std::unexpected(readable.error());
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(*readable, ec)) {
        return bad(fmt::format("'{}' is not a file", given));
    }
    constexpr std::uintmax_t kMaxBytes = 64ull << 20;
    if (std::filesystem::file_size(*readable, ec) > kMaxBytes) {
        return bad(fmt::format("'{}' is over 64 MB: a scatter holds at most {} placements", given, scene::kMaxBakedPoints));
    }
    std::ifstream in(*readable, std::ios::binary);
    const json doc = json::parse(in, nullptr, false);
    if (!doc.is_object() || !doc.contains("points") || !doc.at("points").is_array()) {
        return bad(fmt::format("'{}' is not a placements file: it needs {{\"points\": [[px, py, pz, qx, qy, qz, qw, sx, sy, sz], "
                    "...]}}",
                    given));
    }
    const json& points = doc.at("points");
    if (points.empty()) {
        return bad(fmt::format("'{}' has no placements", given));
    }
    if (points.size() > scene::kMaxBakedPoints) {
        return bad(fmt::format("'{}' has {} placements; one scatter holds at most {}: split them into several files (by area or "
                    "by variant) and make one scatter each",
                    given, points.size(), scene::kMaxBakedPoints));
    }
    json out = json::array();
    for (std::size_t i = 0; i < points.size(); ++i) {
        const json& e = points[i];
        bool ok = e.is_array() && e.size() == 10;
        for (std::size_t k = 0; ok && k < 10; ++k) {
            ok = e[k].is_number() && std::isfinite(e[k].get<double>());
        }
        if (!ok) {
            return bad(fmt::format("'{}': placement {} is not ten numbers [px, py, pz, qx, qy, qz, qw, sx, sy, sz]", given, i));
        }
        const glm::dvec4 q(e[3].get<double>(), e[4].get<double>(), e[5].get<double>(), e[6].get<double>());
        const double len = glm::length(q);
        if (len < 1e-6) {
            return bad(fmt::format("'{}': placement {} has no rotation (its quaternion is zero)", given, i));
        }
        for (std::size_t k = 7; k < 10; ++k) {
            if (std::abs(e[k].get<double>()) < 1e-9) {
                return bad(fmt::format("'{}': placement {} has a zero scale: it would draw nothing", given, i));
            }
        }
        out.push_back(json::array({e[0], e[1], e[2], q.x / len, q.y / len, q.z / len, q.w / len, e[7], e[8], e[9]}));
    }
    return out;
}

bool containsNoCase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    const auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                                [](char a, char b) {
                                    return std::tolower(static_cast<unsigned char>(a)) ==
                                           std::tolower(static_cast<unsigned char>(b));
                                });
    return it != haystack.end();
}

const char* paramKindName(params::ParamKind kind) {
    switch (kind) {
    case params::ParamKind::Float: return "float";
    case params::ParamKind::Int: return "int";
    case params::ParamKind::Bool: return "bool";
    case params::ParamKind::Vec2: return "vec2";
    case params::ParamKind::Vec3: return "vec3";
    case params::ParamKind::Vec4: return "vec4";
    case params::ParamKind::Color: return "color";
    }
    return "float";
}

std::vector<float> baseValues(const params::IParameter& p) {
    std::vector<float> out;
    out.reserve(p.componentCount());
    for (std::size_t i = 0; i < p.componentCount(); ++i) {
        out.push_back(p.baseComponent(i));
    }
    return out;
}

std::vector<float> finalValues(const params::IParameter& p) {
    std::vector<float> out;
    out.reserve(p.componentCount());
    for (std::size_t i = 0; i < p.componentCount(); ++i) {
        out.push_back(p.finalComponent(i));
    }
    return out;
}

// A scalar parameter reads back as a number, a vector as an array. Wrapping a float in a
// one-element array is technically uniform and practically an invitation to get it wrong.
json valueJson(const std::vector<float>& values) {
    if (values.size() == 1) {
        return values[0];
    }
    return values;
}

// Compact by default (§39): path, kind and value. `full` adds the metadata an agent needs before
// it decides what to write -- ranges, default, group, label.
// The parameter as evaluated without any live playing (ADR-3342).
// ADR-3443: whether a track of `path` has a key where the timeline stands, within half a frame.
bool keyAtPlayhead(const app::Engine& engine, const std::string& path) {
    const params::TimelineClock& clock = engine.timelineClock();
    const double fps = engine.transport().snapshot().frameRate.fps();
    const double halfFrame = 0.5 / (fps > 0.0 ? fps : 30.0);
    // A beat track's half frame in beats, by the tempo so far; a clock with no beats yet has only its first key.
    const double perSecond = clock.seconds > 0.0 ? clock.beats / clock.seconds : 0.0;
    for (const params::Track& t : engine.timeline().tracks()) {
        if (!t.enabled || t.target != path) {
            continue;
        }
        const bool beats = t.timeBase == params::TimeBase::Beats;
        const double near = std::max(1e-6, beats ? halfFrame * perSecond : halfFrame);
        const double now = t.localTime(clock.at(t.timeBase));
        if (std::any_of(t.keys.begin(), t.keys.end(), [&](const params::Key& k) { return std::abs(k.time - now) <= near; })) {
            return true;
        }
    }
    return false;
}

const params::IParameter* seenParam(ToolContext& ctx, const std::string& path) {
    return ctx.engine().seenByAgent().params().find(path);
}

// What is played, for a reader it is kept from: an agent. Null for a person's own read.
const params::PerformanceLayer* playedFor(ToolContext& ctx) {
    return ctx.engine().personReading() ? nullptr : &ctx.engine().performance();
}

// ADR-3342: what an agent is told instead of a value the person is playing.
constexpr const char* kHeldBack = "held back: live input";

// `seen`: the same parameter as an agent may see it evaluated (app::Engine::seenByAgent); null for `p` itself.
json paramJson(const params::IParameter& p, bool full, const params::PerformanceLayer* played = nullptr,
               const params::IParameter* seen = nullptr) {
    json j;
    j["path"] = p.path();
    j["kind"] = paramKindName(p.kind());
    j["value"] = valueJson(baseValues(p));
    const std::vector<float> fin = finalValues(seen != nullptr ? *seen : p);
    if (fin != baseValues(p) || (played != nullptr && played->holds(p.path()))) {
        // The modulated value this frame. Different from the base means something is driving it,
        // which is exactly the thing an agent must notice before it "sets" a value.
        if (played != nullptr && played->holds(p.path())) {
            j["modulatedValue"] = kHeldBack;
        } else {
            j["modulatedValue"] = valueJson(fin);
        }
    }
    if (full) {
        j["label"] = p.label();
        j["group"] = p.group();
        j["default"] = valueJson([&] {
            std::vector<float> d;
            for (std::size_t i = 0; i < p.componentCount(); ++i) {
                d.push_back(p.defaultComponent(i));
            }
            return d;
        }());
        j["hardMin"] = p.hardMin(0);
        j["hardMax"] = p.hardMax(0);
        j["softMin"] = p.softMin(0);
        j["softMax"] = p.softMax(0);
        j["modulatable"] = p.flags().modulatable;
        j["components"] = p.componentCount();
        for (const params::ParamChoice& c : p.choices()) { // present only when its values have names
            j["choices"].push_back({{"value", c.value}, {"name", c.name}});
        }
        if (!p.flags().exposed) {
            j["exposed"] = false; // an internal value: present only when false, so a client that never looks is unchanged
        }
    }
    return j;
}

// Everything that would overwrite a base value before it reaches the frame. This is guard (2) in
// the header: the difference between "I set it" and "I set it and it took effect".
std::vector<std::string> overridesFor(app::Engine& engine, const std::string& path, int component) {
    std::vector<std::string> notes;
    for (const params::Track& track : engine.timeline().tracks()) {
        if (track.target != path || !track.enabled || track.param == nullptr) {
            continue;
        }
        if (component >= 0 && track.component >= 0 && track.component != component) {
            continue;
        }
        if (track.mode == params::TrackMode::Replace && engine.timeline().enabled) {
            notes.push_back(fmt::format("the timeline sets '{}' on every frame, over this value", path));
        }
    }
    for (const params::ModRoute& route : engine.modulator().routes()) {
        if (route.target != path || !route.enabled || route.targetParam == nullptr) {
            continue;
        }
        if (component >= 0 && route.component >= 0 && route.component != component) {
            continue;
        }
        if (route.op == params::ModOp::Replace) {
            notes.push_back(fmt::format("modulation route '{}' -> '{}' replaces this value",
                                        route.source, path));
        } else if (route.op == params::ModOp::Multiply &&
                   std::abs(route.amount) > 0.0f) {
            notes.push_back(fmt::format("modulation route '{}' -> '{}' multiplies this value",
                                        route.source, path));
        }
    }
    return notes;
}

// Reads the argument as a value vector for a parameter of `count` components. Accepts a scalar for
// a scalar parameter, a scalar broadcast to a vector, or an array of exactly `count`.
// A value sent as text: the whole text must be one JSON number, true or false, or a list of numbers. Anything else
// stays text and is refused with the rest.
json fromText(const json& value) {
    if (!value.is_string()) {
        return value;
    }
    const json parsed = json::parse(value.get_ref<const std::string&>(), nullptr, false);
    const auto finite = [](const json& v) {
        return v.is_number() && std::isfinite(static_cast<float>(v.get<double>()));
    };
    if (parsed.is_boolean() || finite(parsed) ||
        (parsed.is_array() && !parsed.empty() && std::all_of(parsed.begin(), parsed.end(), finite))) {
        return parsed;
    }
    return value;
}

Result<std::vector<float>> readValueArg(const json& given, std::size_t count) {
    const json value = fromText(given);
    std::vector<float> out;
    if (value.is_number()) {
        out.assign(count, static_cast<float>(value.get<double>()));
        return out;
    }
    if (value.is_boolean()) {
        out.assign(count, value.get<bool>() ? 1.0f : 0.0f);
        return out;
    }
    if (value.is_array()) {
        if (value.size() != count) {
            return fail("expected {} component(s), got {}", count, value.size());
        }
        for (const auto& v : value) {
            if (!v.is_number()) {
                return fail("component values must be numbers");
            }
            out.push_back(static_cast<float>(v.get<double>()));
        }
        return out;
    }
    std::string got = given.dump(-1, ' ', false, json::error_handler_t::replace);
    if (got.size() > 80) {
        got = got.substr(0, 80) + "...";
    }
    std::string example = "0.5";
    if (count > 1) {
        example = "[0.5";
        for (std::size_t i = 1; i < count; ++i) {
            example += ", 0.5";
        }
        example += "]";
    }
    return fail("value must be a number, a boolean or an array of numbers; got {}; for example {} would work", got,
                example);
}

ToolResult notFoundParameter(const std::string& path) {
    return ToolResult::failure(
        ToolErrorCode::NotFound, fmt::format("no parameter '{}'", path),
        "call parameter.search with a fragment of the name to find the canonical path");
}

// The heart of guard (2) and the "read it back" rule: write, re-read, report what landed.
struct SetOutcome {
    std::vector<float> before;
    std::vector<float> after;
    bool clamped = false;
    std::vector<std::string> overrides;
};

SetOutcome setParameter(app::Engine& engine, params::IParameter& param,
                        const std::vector<float>& values, int component) {
    SetOutcome out;
    out.before = baseValues(param);
    for (std::size_t i = 0; i < param.componentCount(); ++i) {
        if (component >= 0 && static_cast<int>(i) != component) {
            continue;
        }
        param.setBaseComponent(i, values[i]);
    }
    out.after = baseValues(param);
    for (std::size_t i = 0; i < param.componentCount(); ++i) {
        if (component >= 0 && static_cast<int>(i) != component) {
            continue;
        }
        if (std::abs(out.after[i] - values[i]) > 1e-5f) {
            out.clamped = true;
        }
    }
    out.overrides = overridesFor(engine, param.path(), component);
    return out;
}

json outcomeJson(const params::IParameter& param, const SetOutcome& outcome) {
    json j;
    j["path"] = param.path();
    j["previous"] = valueJson(outcome.before);
    j["value"] = valueJson(outcome.after);
    if (outcome.clamped) {
        j["clamped"] = true;
        j["hardMin"] = param.hardMin(0);
        j["hardMax"] = param.hardMax(0);
    }
    if (!outcome.overrides.empty()) {
        // Not an error: overriding is what automation is for. It is reported because an agent that
        // does not know its write is being overwritten will report success for a change nobody
        // will ever see.
        j["overridden"] = outcome.overrides;
    }
    return j;
}

// Says, on the outcome of setting `nodes/<name>/tint`, when the tint will not show.
void noteTintWithoutEffect(app::Engine& engine, const std::string& path, json& outcome) {
    constexpr std::string_view prefix = "nodes/";
    constexpr std::string_view suffix = "/tint";
    const auto* comp = engine.composition();
    if (comp == nullptr || !path.starts_with(prefix) || !path.ends_with(suffix) ||
        path.size() <= prefix.size() + suffix.size()) {
        return;
    }
    if (auto why = comp->tintWithoutEffect(path.substr(prefix.size(), path.size() - prefix.size() - suffix.size()))) {
        outcome["warning"] = *why;
    }
}

// ---- node helpers ----------------------------------------------------------------------------

const scene::CompositionNode* findNode(app::Engine& engine, const std::string& name) {
    auto* comp = engine.composition();
    if (comp == nullptr) {
        return nullptr;
    }
    for (const auto& node : comp->nodes()) {
        if (node && node->name == name) {
            return node.get();
        }
    }
    return nullptr;
}

json nodeSummary(const scene::CompositionNode& node, bool full) {
    json j;
    j["name"] = node.name;
    j["kind"] = scene::nodeKindName(node.kind);
    if (!node.parent.empty()) {
        j["parent"] = node.parent;
    }
    j["visible"] = node.visible;
    j["parameterPrefix"] = "nodes/" + node.name + "/";
    if (full) {
        if (node.positionParam != nullptr) {
            j["position"] = valueJson(baseValues(*node.positionParam));
        }
        if (node.rotationParam != nullptr) {
            j["rotationDegrees"] = valueJson(baseValues(*node.rotationParam));
        }
        if (node.scaleParam != nullptr) {
            j["scale"] = valueJson(baseValues(*node.scaleParam));
        }
        if (node.emissiveParam != nullptr) {
            j["emissiveBoost"] = node.emissiveParam->base();
        }
        if (node.roughnessParam != nullptr) {
            j["roughnessScale"] = node.roughnessParam->base();
        }
        if (!node.asset.empty()) {
            j["asset"] = node.asset.generic_string();
        }
        if (!node.materialPartParams.empty()) {
            j["materialParts"] = node.materialPartParams.size();
        }
        if (node.kind == scene::NodeKind::Gltf && node.sceneAsset) {
            // The model's material names, each with the maps material.set_textures gave it (if any).
            json materials = json::array();
            std::vector<std::string> seen;
            for (const scene::Entity& e : node.sceneAsset->scene.entities) {
                if (e.materialName.empty() || std::ranges::find(seen, e.materialName) != seen.end()) {
                    continue;
                }
                seen.push_back(e.materialName);
                json m{{"name", e.materialName}};
                if (!node.waterMaterialsJson.is_null() && node.waterMaterialsJson.contains(e.materialName)) {
                    m["water"] = node.waterMaterialsJson.at(e.materialName); // ADR-3171: drawn as the engine's water
                }
                for (const auto& mt : node.materialTextures) {
                    if (mt.material != e.materialName) {
                        continue;
                    }
                    json maps = json::object();
                    const std::pair<const char*, const std::string*> slots[] = {
                        {"baseColor", &mt.baseColor}, {"normal", &mt.normal},       {"orm", &mt.orm},
                        {"occlusion", &mt.occlusion}, {"roughness", &mt.roughness}, {"metallic", &mt.metallic},
                        {"emissive", &mt.emissive},   {"height", &mt.height}};
                    for (const auto& [slot, path] : slots) {
                        if (!path->empty()) {
                            maps[slot] = *path;
                        }
                    }
                    m["textures"] = std::move(maps);
                    if (mt.uvScale != glm::vec2(1.0f)) {
                        m["uvScale"] = json::array({mt.uvScale.x, mt.uvScale.y});
                    }
                    if (mt.normalDirectX) {
                        m["normalConvention"] = "directx";
                    }
                    if (!mt.height.empty()) {
                        m["heightDepth"] = mt.heightDepth >= 0.0f ? mt.heightDepth : scene::kDefaultHeightDepth;
                    }
                }
                materials.push_back(std::move(m));
            }
            if (!materials.empty()) {
                j["materials"] = std::move(materials);
            }
        }
        if (node.kind == scene::NodeKind::Terrain && !node.materialTextures.empty()) {
            // The ground and rock maps material.set_textures gave this terrain.
            json materials = json::array();
            for (const auto& mt : node.materialTextures) {
                json maps = json::object();
                for (const auto& [slot, path] : {std::pair<const char*, const std::string*>{"baseColor", &mt.baseColor},
                                                 {"normal", &mt.normal}, {"orm", &mt.orm}, {"height", &mt.height}}) {
                    if (!path->empty()) {
                        maps[slot] = *path;
                    }
                }
                json m{{"name", mt.material}, {"textures", std::move(maps)}};
                m["tileMetres"] = mt.tileMetres > 0.0f ? mt.tileMetres : 4.0f;
                if (mt.slope.x >= 0.0f) {
                    m["slope"] = json::array({mt.slope.x, mt.slope.y});
                }
                if (!mt.height.empty()) {
                    m["heightDepth"] = mt.heightDepth >= 0.0f ? mt.heightDepth : scene::kDefaultHeightDepth;
                }
                if (mt.cover >= 0.0f) {
                    m["cover"] = mt.cover;
                }
                if (mt.blendSoftness >= 0.0f) {
                    m["blendSoftness"] = mt.blendSoftness;
                }
                materials.push_back(std::move(m));
            }
            j["materials"] = std::move(materials);
        }
    }
    return j;
}

// ---- registration ----------------------------------------------------------------------------

ToolAnnotations readOnly() {
    ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = true; // engine state is read by the frame loop; a read still needs the queue
    return withLive(a, LiveShow::Safe); // ADR-2411: a cheap read; the whole-document reads say Never where they are registered
}

ToolAnnotations mutating() {
    ToolAnnotations a;
    a.mutatesProject = true;
    a.idempotent = true;
    a.undoable = true; // the parameter domain is exactly what a snapshot covers (transaction.hpp)
    a.requiresMainThread = true;
    return withLive(a, LiveShow::Paused, kLiveWhySnapshot); // ADR-2411: until E40 a gesture snapshots the document
}


// Writing a project to disk, or opening one. Deliberately *not* `mutatesProject`: the snapshot
// domain is parameter state, and a snapshot cannot un-write a file or put back the session that
// opening another project replaced. Claiming otherwise would promise a rollback nothing keeps, so
// these say `mutatesSession` and `undoable = false`, which is the truth.
ToolAnnotations sessionWrite(bool destructive = false) {
    ToolAnnotations a;
    a.mutatesSession = true;
    a.destructive = destructive;
    a.idempotent = !destructive;
    a.undoable = false;
    a.requiresMainThread = true;
    // ADR-2411: a session write is a project call, an import or a seek until it says otherwise; the Safe ones state it.
    return withLive(a, LiveShow::Never, kLiveWhyProject);
}

// Replaces a large part of the project in one go -- an ecology, a scene -- but is still inside the
// snapshot domain, so it is undoable. `destructive` says the previous contents are gone if it is
// *not* rolled back, which is a different claim from "cannot be undone".
ToolAnnotations mutatingDestructive() {
    ToolAnnotations a = mutating();
    a.destructive = true;
    a.idempotent = false;
    a.executionClass = ExecutionClass::Structural;
    return withLive(a, LiveShow::Never, kLiveWhyStructural);
}

// ADR-2431: an import or removal of audio the project names (a stem, the track). The project document is the
// state -- `assets.stems` and `assets.audio` are in the snapshot's `projectBlocks` (ADR-2397) and in the edit
// capture -- so the call is one undoable edit. The FILE it copied is not state: it stays in the project's assets after
// an undo (the next redo or re-import finds it there), and a rolled-back transaction's compensation log deletes it
// when nothing names it. Never a show-time call: it changes what the audience hears.
ToolAnnotations projectAudio(bool destructive, std::string why) {
    ToolAnnotations a = mutating();
    a.destructive = destructive;
    a.idempotent = !destructive;
    a.executionClass = ExecutionClass::Rebind;
    a.permissions = {"read", "write"};
    return withLive(std::move(a), LiveShow::Never, std::move(why));
}

// ADR-2150: the stated exceptions to the derived execution class, and the session permissions a
// tool needs. Written where the tool is registered, so the catalogue says what the code does.
ToolAnnotations as(ToolAnnotations a, ExecutionClass c) {
    a.executionClass = c;
    // ADR-2411: a structural edit or a job is never run during a show; a rebind or an instant edit keeps its tier.
    if (c == ExecutionClass::Structural) {
        return withLive(std::move(a), LiveShow::Never, kLiveWhyStructural);
    }
    if (c == ExecutionClass::Job) {
        return withLive(std::move(a), LiveShow::Never, kLiveWhyJob);
    }
    return a;
}

ToolAnnotations needs(ToolAnnotations a, std::vector<std::string> permissions) {
    a.permissions = std::move(permissions);
    return a;
}

// ADR-2153: what the host must provide (kToolRequirements), so a session answers "available" per tool.
ToolAnnotations requiring(ToolAnnotations a, std::vector<std::string> requirements) {
    a.requirements = std::move(requirements);
    return a;
}

// A project name, used as a directory name. Refused rather than sanitised when it would escape the
// projects root: an agent that asked for "../../etc" has made a mistake worth reporting, and
// quietly rewriting it to something safe teaches it nothing and hides the bug.
[[nodiscard]] bool safeProjectName(std::string_view name) {
    if (name.empty() || name.size() > 120 || name.front() == '.') {
        return false;
    }
    if (name.find("..") != std::string_view::npos) {
        return false;
    }
    return name.find('/') == std::string_view::npos &&
           name.find('\\') == std::string_view::npos &&
           name.find('\0') == std::string_view::npos;
}

// ADR-2179: the output schemas of the read and edit tools clients call most (S8 and the clean-room S8 learned these
// shapes by trial). Kept beside `add`, so a tool's schema is found by its name; open (additionalProperties), with only
// the keys every successful result carries required. tests/unit/test_api_level3.cpp calls each tool and validates
// its result against the schema.
json outputSchemaFor(std::string_view name) {
    const auto any = [](std::string d) { return json{{"description", std::move(d)}}; };
    const auto obj = [](json props, std::vector<std::string> required) {
        return schema::object(std::move(props), std::move(required), true);
    };
    const json value = any("A number, a boolean, or an array of numbers (one per component)");
    const json param = obj({{"path", schema::string("Canonical parameter path")},
                            {"kind", schema::string("float, int, bool, vec2, vec3, vec4, color, enum")},
                            {"value", value},
                            {"modulatedValue", any("The value in effect this frame, when a route or track moves it; \"held back: live input\" while the person is playing it")},
                            {"label", schema::string("What it is")},
                            {"group", schema::string("Its group")},
                            {"default", value},
                            {"hardMin", schema::number("Hard minimum (component 0)")},
                            {"hardMax", schema::number("Hard maximum (component 0)")},
                            {"softMin", schema::number("Soft minimum (component 0)")},
                            {"softMax", schema::number("Soft maximum (component 0)")},
                            {"modulatable", schema::boolean("A modulation route may target it")},
                            {"components", schema::integer("Its component count")},
                            {"overridden", any("What overwrites it every frame (routes, tracks)")},
                            {"automated", schema::boolean("A timeline track drives it")},
                            {"keyAtPlayhead", schema::boolean("It has a key at the playhead (within half a frame); absent when it has not")}},
                           {"path", "kind", "value"});
    const json setOutcome = obj({{"path", schema::string("Canonical parameter path")},
                                 {"previous", value},
                                 {"value", value},
                                 {"clamped", schema::boolean("The value was clamped to the hard range")},
                                 {"overridden", any("Routes or tracks that overwrite it every frame")},
                                 {"warning", schema::string("Why the value set will not show")}},
                                {"path", "previous", "value"});
    const json route = obj({{"index", schema::integer("Its index (modulation.set_depth, modulation.set_route and modulation.remove take it)")},
                            {"source", schema::string("Signal")},
                            {"target", schema::string("Parameter path")},
                            {"component", schema::integer("-1: all components")},
                            {"amount", schema::number("Depth (-8..8)")},
                            {"op", schema::string("add, multiply, replace, min or max")},
                            {"polarity", schema::string("unipolar or bipolar")},
                            {"enabled", schema::boolean("On")},
                            {"bound", schema::boolean("Both ends resolved")},
                            {"lastOutput", schema::number("What it wrote in the last frame")},
                            {"owner", schema::string("A subsystem that made it (procedural graph, entity reaction)")},
                            {"chain", any("Its processor chain, in the project document's keys")},
                            {"liveness", any("The route audit's verdict: {verdict: live | dead | hazard, findings "
                                             "[{rule, verdict, reason}]}")}},
                           {"index", "source", "target", "amount", "op", "bound", "chain"});
    const json signal = obj({{"name", schema::string("Signal name")},
                             {"value", schema::number("Its value")},
                             {"min", schema::number("Declared minimum")},
                             {"max", schema::number("Declared maximum")},
                             {"isEvent", schema::boolean("A momentary event")},
                             {"fired", schema::boolean("An event that fired in the last evaluated frame")},
                             {"label", schema::string("What it is")},
                             {"cannotRun", schema::string("Why it holds still in this project as it stands; absent "
                                                          "when it can move")}},
                            {"name", "value", "isEvent"});
    const json node = obj({{"name", schema::string("Canonical node name")}, {"kind", schema::string("Node kind")}},
                          {"name", "kind"});
    const json vec3 = schema::array(schema::number("metres"), "x, y, z", 3, 3);
    const json camera = obj({{"position", vec3}, {"target", vec3}, {"fovDegrees", schema::number("Vertical")}},
                            {"position", "target"});
    if (name == "parameter.get") {
        return obj({{"parameters", schema::array(param, "The parameters found")},
                    {"notFound", schema::array(schema::string("path"), "Paths that do not exist")}},
                   {"parameters"});
    }
    if (name == "parameter.search") {
        json match = param; // with `names`, a path and a label alone
        match["required"] = json::array({"path"});
        return obj({{"parameters", schema::array(match, "Matches (without ranges: parameter.get has them)")},
                    {"matched", schema::integer("All matches")},
                    {"returned", schema::integer("Returned here")},
                    {"nextOffset", schema::integer("Pass as offset for the next page")}},
                   {"parameters", "matched", "returned"});
    }
    if (name == "parameter.list_groups") {
        return obj({{"groups", schema::array(obj({{"group", schema::string("Name")},
                                                  {"parameters", schema::integer("Count")}},
                                                 {"group", "parameters"}),
                                             "Largest first")},
                    {"total", schema::integer("Parameters in all")}},
                   {"groups", "total"});
    }
    if (name == "parameter.set" || name == "parameter.reset") {
        return setOutcome;
    }
    if (name == "signal.list") {
        return obj({{"signals", schema::array(signal, "Matches")},
                    {"matched", schema::integer("All matches")},
                    {"nextOffset", any("Pass as offset for the next signals; null when these are the last")},
                    {"detail", schema::boolean("Every field is here; false: short rows, without min, max, settings and parameters")},
                    {"sources", schema::array(any("{kind, name, editable, outputs, settings, parameters}"),
                                              "The signal sources (lfo, noise, ...) that match, with their settings and "
                                              "parameter values; signal.create_source makes one")},
                    {"sourcesMatched", schema::integer("All sources that match")},
                    {"sourcesNextOffset", any("Pass as sourcesOffset for the next sources; null when these are the last")}},
                   {"signals", "matched", "sources"});
    }
    if (name == "modulation.list") {
        json row = route; // a short row has no chain
        row["required"] = json::array({"index", "source", "target", "amount", "op", "bound"});
        row["properties"]["verdict"] = schema::string("In a short row, when it is not live: dead or hazard");
        return obj({{"routes", schema::array(row, "The routes, by index")},
                    {"total", schema::integer("Routes in all")},
                    {"matched", schema::integer("All matches")},
                    {"notLive", schema::integer("How many of the matches do nothing, or are a hazard")},
                    {"nextOffset", any("Pass as offset for the next page; null when these are the last")},
                    {"detail", schema::boolean("Every field is here; false: short rows, without chain, liveness and lastOutput")},
                    {"masterGain", schema::number("Multiplies every route's amount")}},
                   {"routes", "total"});
    }
    if (name == "modulation.create_many") {
        return obj({{"added", schema::integer("Routes added")},
                    {"firstIndex", schema::integer("The index of the first of them")},
                    {"total", schema::integer("Routes in all")},
                    {"live", schema::integer("How many of them are live")},
                    {"notLive", schema::array(schema::object(json::object(), {}, true),
                                              "{index, source, target, verdict, reason} for each that is not")}},
                   {"added", "firstIndex", "total", "live", "notLive"});
    }
    if (name == "modulation.create" || name == "modulation.set_depth" || name == "modulation.set_route") {
        return route;
    }
    if (name == "modulation.remove") {
        return obj({{"removed", any("{source, target}")}, {"remaining", schema::integer("Routes left")}},
                   {"removed", "remaining"});
    }
    if (name == "scene.get_summary") {
        return obj({{"nodes", schema::array(node, "The composition's nodes")},
                    {"counts", any("{meshes, entities, lights, particleSystems, procedurals, sdfs, splines, rigs}")},
                    {"bounds", any("{min, max}: the scene's world bounds")},
                    {"camera", camera},
                    {"environmentMapLoaded", schema::boolean("An HDR environment is loaded")}},
                   {"nodes", "counts", "bounds", "camera"});
    }
    if (name == "scene.find_nodes") {
        return obj({{"nodes", schema::array(node, "Matches")}, {"matched", schema::integer("All matches")}},
                   {"nodes", "matched"});
    }
    if (name == "scene.get_node") {
        json n = node;
        n["properties"]["parameters"] = schema::array(schema::string("path"), "The parameters that drive it");
        n["required"].push_back("parameters");
        n["properties"]["materials"] = schema::array(any("{name, water?: the water settings it is drawn with, textures?: slot -> file, uvScale?, normalConvention?}"),
                                                     "A model node's materials, with any maps material.set_textures gave them");
        return n;
    }
    if (name == "scene.set_node_transform") {
        return obj({{"name", schema::string("The node")},
                    {"position", setOutcome},
                    {"rotation", setOutcome},
                    {"scale", setOutcome}},
                   {"name"});
    }
    if (name == "scene.set_node_visible") {
        return obj({{"name", schema::string("The node")}, {"visible", schema::boolean("Drawn")}}, {"name", "visible"});
    }
    if (name == "camera.get") {
        return obj({{"mode", value},
                    {"position", value},
                    {"target", value},
                    {"fovDegrees", value},
                    {"effective", camera},
                    {"lens", any("{focalLengthMm, sensorHeightMm, aperture, focusDistance, shutterAngle, "
                                 "useExplicitFov}")},
                    {"exposure", any("{mode, aperture, shutterSeconds, iso, compensationEv}")},
                    {"focusDistance", schema::number("The tracked focus distance")},
                    {"cameras", schema::array(any("{id, name, main, live, reason?, eventName?, position, target, fovDegrees, "
                                                  "lensMm, autoDirector, follows, eventScenario, animated}"),
                                              "Every camera the scene has, the main camera first")},
                    {"director", any("{mode, steering, parked, hasCut, stale, summary, sections[]: {startSeconds, label, "
                                     "intent, lastCut?}}")}},
                   {"effective", "lens", "exposure"});
    }
    if (name == "camera.direct" || name == "camera.direct_disable" || name == "camera.direct_resume" ||
        name == "camera.direct_discard") {
        // G-9 D6 (ADR-2590): what the call did, and the cut's state after it.
        return obj({{"tracks", schema::integer("Camera tracks installed or put back (camera.direct, camera.direct_resume)")},
                    {"parkedTracks", schema::integer("Camera tracks set aside (camera.direct_disable)")},
                    {"removed", schema::integer("Items deleted (camera.direct_discard)")},
                    {"cut", any("{steering, parked, hasCut, stale, mode, shots, summary}: the cut after the call")},
                    {"director", any("camera.get's director block after the call")}},
                   {"cut", "director"});
    }
    if (name == "camera.set") {
        return obj({{"position", setOutcome},
                    {"target", setOutcome},
                    {"fovDegrees", setOutcome},
                    {"mode", schema::string("The mode it was set to")},
                    {"modeChangedTo", schema::string("free, when the camera was switched there")}},
                   {});
    }
    if (name == "camera.add") {
        return obj({{"id", schema::integer("Its id, stable for the life of the scene")},
                    {"name", schema::string("Its name")},
                    {"channels", schema::string("The parameter prefix its pose lives under")}},
                   {"id", "name"});
    }
    if (name == "camera.remove") {
        return obj({{"removed", schema::string("The camera that went")},
                    {"shotsRemoved", schema::integer("Camera-track shots that named it, removed with it")}},
                   {"removed"});
    }
    if (name == "camera.set_rig") {
        return obj({{"name", schema::string("The camera")},
                    {"position", setOutcome},
                    {"target", setOutcome},
                    {"lensMm", setOutcome},
                    {"autoDirector", schema::boolean("Whether the Auto-director may cut to it now")}},
                   {"name"});
    }
    if (name == "environment.get") {
        return obj({{"parameters", any("The environment parameters this scene has, path -> value")},
                    {"notInThisScene", any("Environment parameters this scene does not register")},
                    {"environmentMap", any("The HDR environment's file, or null")},
                    {"exposureCompensationEv", schema::number("Exposure compensation, EV")}},
                   {"parameters"});
    }
    if (name == "environment.set") {
        return obj({{"applied", any("path -> {previous, value, clamped?}")},
                    {"notFound", schema::array(schema::string("path"), "Paths that do not exist")}},
                   {"applied"});
    }
    if (name == "lighting.list") {
        return obj({{"lights", schema::array(any("{name, type, intensity, color, temperatureK, position, direction, "
                                                 "range, castsShadow, parameters?}"),
                                             "The lights the scene draws")}},
                   {"lights"});
    }
    if (name == "material.list") {
        return obj({{"materials", schema::array(any("A material control"), "Matches")},
                    {"matched", schema::integer("All matches")},
                    {"textureOverrides", schema::array(any("{node, material, textures[]}"), "Maps set by material.set_textures")}},
                   {"materials", "matched"});
    }
    if (name == "audio.get_analysis") {
        return obj({{"hasAudio", schema::boolean("The project has audio")},
                    {"hasFrame", schema::boolean("An analysis frame has been published")},
                    {"timeSeconds", schema::number("The frame's time")},
                    {"bands", schema::array(schema::number("0..1"), "bass, lowMid, mid, highMid, treble")},
                    {"tempoBpm", schema::number("The analysis frame's tempo")}},
                   {"hasAudio", "hasFrame"});
    }
    if (name == "sequence.get_state") {
        return obj({{"name", schema::string("The piece")},
                    {"durationSeconds", schema::number("Its length")},
                    {"audio", any("{hasAudio, file?, durationSeconds?, beatCount?, tempoBpm, tempoSource, ...}")}},
                   {"audio"});
    }
    if (name == "sequencer.get_state") {
        return obj({{"enabled", schema::boolean("The timeline plays")},
                    {"tracks", schema::array(any("{index, target, component, timeBase, mode, enabled, keys, bound, keyTimes?, keyDetails?}"),
                                             "Its tracks")}},
                   {"enabled", "tracks"});
    }
    if (name == "sequencer.move_key") {
        return obj({{"target", schema::string("The track's parameter path")},
                    {"component", schema::integer("The track's component (-1: all)")},
                    {"from", schema::number("The key's time before")},
                    {"to", schema::number("The key's time now")},
                    {"timeBase", schema::string("The track's time base: seconds or beats")},
                    {"keys", schema::integer("Keys on the track")}},
                   {"target", "from", "to", "keys"});
    }
    if (name == "sequencer.delete_key") {
        return obj({{"target", schema::string("The track's parameter path")},
                    {"component", schema::integer("The track's component (-1: all)")},
                    {"time", schema::number("The deleted key's time")},
                    {"keysRemaining", schema::integer("Keys left on the track")}},
                   {"target", "time", "keysRemaining"});
    }
    if (name == "sequencer.set_playhead") {
        return obj({{"seconds", schema::number("Where the playhead is")}, {"beats", schema::number("In beats")}},
                   {"seconds"});
    }
    if (name == "asset.list" || name == "asset.search") {
        return obj({{"assets", schema::array(obj({{"id", schema::string("asset://project/... or a path")},
                                                  {"name", schema::string("File stem")},
                                                  {"type", schema::string("model, environment, texture, audio, scene")},
                                                  {"source", schema::string("project, builtin or external")},
                                                  {"path", schema::string("Absolute path")},
                                                  {"tags", schema::array(schema::string("tag"), "Tags")}},
                                                 {"id", "name", "type", "source", "path"}),
                                             "Matches")},
                    {"totalVisible", schema::integer("asset.list: every asset visible")},
                    {"matches", schema::integer("Every asset the query (and source) matches")},
                    {"cut", schema::boolean("True when there are more files than a listing holds: some outside the "
                                            "project are not in it")},
                    {"offset", schema::integer("Where this page starts among the matches")},
                    {"nextOffset", any("Pass as `offset` for the next page; null when this is the last")}},
                   {"assets", "matches", "offset"});
    }
    if (name == "asset.list_importable") {
        return obj({{"files", schema::array(any("{file, kind, ...}"), "Reachable files")},
                    {"folders", schema::array(schema::string("path"), "With `folder` or `findFolder`")},
                    {"searched", schema::array(schema::string("folder"), "Where it looked")}},
                   {"files", "searched"});
    }
    if (name == "asset.import_audio") {
        return obj({{"file", schema::string("The copy in the project")},
                    {"source", schema::string("The file it came from")},
                    {"durationSeconds", schema::number("Length")},
                    {"sampleRate", schema::integer("Hz")},
                    {"channels", schema::integer("Channels")},
                    {"frames", schema::integer("Sample frames")},
                    {"analyzed", schema::boolean("The analysis track was built")},
                    {"duplicate", schema::boolean("These bytes were already in the project's audio folder; nothing was copied")},
                    {"beatCount", schema::integer("Beats detected")},
                    {"songNotInUse", any("{file, why}: set aside because a live input is on")}},
                   {"file", "source", "durationSeconds", "analyzed"});
    }
    if (name == "capability.list_tools") {
        return obj({{"count", schema::integer("Tools listed")},
                    {"tools", schema::array(any("{name, readOnly, title} or, with a domain, {name, readOnly, description, "
                                                "mutatesProject}"),
                                            "Tools")}},
                   {"count", "tools"});
    }
    if (name == "entity.list") {
        return obj({{"entities", schema::array(any("An entity"), "The scene's entities")}}, {"entities"});
    }
    if (name == "field.list") {
        return obj({{"fields", schema::array(any("A field"), "The scene's fields")},
                    {"resolution", schema::array(schema::string("line"), "What each resolved to")}},
                   {"fields", "resolution"});
    }
    if (name == "render.probe") {
        return obj({{"camera", any("{position, target, fovYDegrees, aspect}")},
                    {"evaluatedAt", any("The time evaluated (seconds), or null: the camera now")},
                    {"note", schema::string("Said when `time` is more than 10 minutes in and the frame was worked out from the last 60 seconds")},
                    {"node", any("With `node`: {node, onScreen, frame {left, right, top, bottom} (0..1 from the "
                                 "top-left), pixels?, rectangleFrom, heightFraction, distance, radius, ...}")},
                    {"visible", schema::array(any("As `node`"), "Without `node`: what is visible")}},
                   {"camera"});
    }
    if (name == "project.get_state") {
        return obj({{"projectFile", any("The project file's name, or null when never saved")},
                    {"sceneKind", schema::string("composition, gltf or orb")},
                    {"shaderLayers", schema::integer("Shader layers")},
                    {"parameterCount", schema::integer("Parameters")},
                    {"modulationRoutes", schema::integer("Routes")},
                    {"timelineTracks", schema::integer("Tracks")},
                    {"hasAudio", schema::boolean("A song is loaded and in use")},
                    {"songNotInUse", any("{file, why}: the project's song, set aside while a live input is on")},
                    {"revisions", any("{project, scene, savedAt, dirty}")},
                    {"fixes", any("The repairs on offer, as project.list_fixes lists them")},
                    {"timePolicy", schema::string("The world clock's policy")},
                    // ADR-2208: the asset root (api::assetRootReport)
                    {"projectFolder", any("The project folder (absolute), or null")},
                    {"assetRoot", any("<projectFolder>/assets (absolute), or null")},
                    {"assetRootState", schema::string("none, ok, missing or unwritable",
                                                      {"none", "ok", "missing", "unwritable"})},
                    {"degraded", schema::boolean("unresolvedCount > 0 or assetRootState is unwritable")},
                    {"unresolvedCount", schema::integer("Broken references, in all")},
                    {"unresolved", schema::array(any("{pointer, path, kind, reason: missing | undecodable | refused, "
                                                     "message}"),
                                                 "The first 50 broken references")},
                    {"externalCount", schema::integer("Working references outside the project folder (never degrading)")},
                    {"external", schema::array(any("{pointer, path (absolute), kind, bytes}"), "The first 50")},
                    {"unmanagedCount", schema::integer("Working references in the folder but outside assets/")},
                    {"unmanaged", schema::array(any("{pointer, path (relative to the folder), kind, bytes}"),
                                                "The first 50")}},
                   {"sceneKind", "parameterCount", "modulationRoutes", "hasAudio", "revisions"});
    }
    return nullptr;
}

void add(ToolRegistry& r, std::string name, std::string title, std::string description,
         json inputSchema, ToolAnnotations annotations, ToolFn fn) {
    Tool tool;
    tool.definition.outputSchema = outputSchemaFor(name);
    // ADR-2172: the tools whose contract changed at API level 3 (inputs, outputs or behaviour).
    for (const std::string_view changed : {"modulation.create", "modulation.list", "modulation.set_depth", "signal.list",
                                           "render.probe", "sequence.get_state", "scene.get_summary", "camera.get",
                                           "audio.get_analysis"}) {
        if (name == changed) {
            tool.definition.since = 3;
        }
    }
    if (name == "modulation.create_many") {
        tool.definition.since = api::kApiLevel;
    }
    // ADR-2590: the tools added at API level 4.
    for (const std::string_view added : {"camera.direct", "camera.direct_disable", "camera.direct_resume", "camera.direct_discard"}) {
        if (name == added) {
            tool.definition.since = 4;
        }
    }
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(inputSchema);
    tool.definition.annotations = annotations;
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

json noArgs() { return schema::object(json::object()); }

// The snapshot store is the session's (ADR-2153). A context nobody gave one has nowhere to keep a rollback
// point, and says so rather than keeping one for the whole process.
ToolResult noSnapshots() {
    return ToolResult::failure(ToolErrorCode::FailedPrecondition, "this call has no session to keep rollback points in",
                               "call it through a session");
}

// The folder a bare project name lives in (the first write root), or the refusal.
std::expected<std::filesystem::path, ToolError> projectsFolder(const ToolContext& ctx) {
    const std::filesystem::path root = ctx.paths().firstWriteRoot();
    if (root.empty()) {
        return std::unexpected(api::noRootsRefusal("write projects into"));
    }
    return root;
}

// A tool with a published result shape and the API level its contract dates from (ADR-2150).
void addContract(ToolRegistry& r, std::string name, std::string title, std::string description, json inputSchema,
                 ToolAnnotations annotations, json outputSchema, int since, ToolFn fn) {
    Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(inputSchema);
    tool.definition.outputSchema = std::move(outputSchema);
    tool.definition.annotations = annotations;
    tool.definition.since = since;
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

// An output field of any type (an object, or null), described.
json anything(std::string description) { return json{{"description", std::move(description)}}; }

// ADR-2156: the project a `project.*` call names. A bare name (no separator, no `.json`) is a project in the first write
// root; a `.json` path is the project file; any other path is the project in that folder (ADR-3411: a package, `Name.avgen`,
// or a plain folder). A new project is made as a package, as Studio's New Project does it: `<path>.avgen/<Name>.json`. It is
// a plain folder when the folder is there already, or was asked for (`Name/`, `Name/Name.json`). Everything that is
// not a bare name goes through the session's PathPolicy, so it resolves the way every other path does and
// is held to the same roots.
struct ProjectTarget {
    std::filesystem::path file;
    std::string name;
};

std::expected<ProjectTarget, ToolError> projectTarget(const ToolContext& ctx, std::string given, bool forWriting) {
    if (given.empty()) {
        return std::unexpected(ToolError{ToolErrorCode::InvalidArguments, "no project path given",
                                         "pass a project name, a .json path or a folder", json{{"field", "path"}}});
    }
    if (given.starts_with("asset://")) {
        return std::unexpected(ToolError{ToolErrorCode::InvalidArguments,
                                         fmt::format("'{}' is an asset id, not a project", given),
                                         "pass a project name, a .json path or a folder", json{{"field", "path"}}});
    }
    const bool plainFolder = given.back() == '/';
    while (given.size() > 1 && (given.back() == '/' || given.back() == '\\')) {
        given.pop_back();
    }
    const auto folderFor = [&](const std::filesystem::path& folder) {
        if (!forWriting || plainFolder || app::package::isPackage(folder)) {
            return folder;
        }
        std::error_code ec;
        const auto seen = ctx.paths().forRead(folder.string());
        return seen && std::filesystem::is_directory(*seen, ec) ? folder
                                                                : std::filesystem::path(folder.string() + std::string(app::package::kExtension));
    };
    const bool bare = given.find('/') == std::string::npos && !given.ends_with(".json");
    std::string candidate;
    // A folder that is there and that the session may see answers for itself.
    const auto inFolder = [&](const std::filesystem::path& folder) -> std::expected<std::string, ToolError> {
        namespace package = app::package;
        const std::string name = package::isPackage(folder) ? package::shownName(folder) : folder.filename().string();
        const std::string fresh = (folder / (name + ".json")).string();
        if (forWriting && !package::isPackage(folder)) {
            return fresh; // another project in a plain folder is never the one that is meant to be written
        }
        std::error_code ec;
        const auto seen = ctx.paths().forRead(folder.string());
        if (!seen || !std::filesystem::is_directory(*seen, ec)) {
            return fresh;
        }
        const auto found = package::projectFileIn(*seen);
        if (found) {
            return (folder / found->filename()).string();
        }
        if (forWriting || package::projectsIn(*seen).empty()) {
            return fresh; // not there: the caller says so in its own words
        }
        return std::unexpected(ToolError{ToolErrorCode::InvalidArguments, found.error().message,
                                         "pass the project's own .json file", json{{"field", "path"}, {"path", folder.string()}}});
    };
    if (bare) {
        if (!safeProjectName(given)) {
            return std::unexpected(ToolError{ToolErrorCode::InvalidArguments,
                                             fmt::format("'{}' is not a usable project name", given),
                                             "use a plain name with no slashes or leading dots, or a path",
                                             json{{"field", "path"}}});
        }
        const auto root = projectsFolder(ctx);
        if (!root) {
            return std::unexpected(root.error());
        }
        std::filesystem::path folder = *root / given;
        std::error_code ec;
        const std::filesystem::path packaged = *root / (given + std::string(app::package::kExtension));
        if (!std::filesystem::exists(folder, ec) && std::filesystem::exists(packaged, ec)) {
            folder = packaged; // a package is called by its name, without its ending
        }
        auto file = inFolder(folderFor(folder));
        if (!file) {
            return std::unexpected(file.error());
        }
        candidate = *file;
    } else if (given.ends_with(".json")) {
        candidate = given;
    } else {
        auto file = inFolder(folderFor(given));
        if (!file) {
            return std::unexpected(file.error());
        }
        candidate = *file;
    }
    const auto resolved = forWriting ? ctx.paths().forWrite(candidate) : ctx.paths().forRead(candidate);
    if (!resolved) {
        return std::unexpected(resolved.error());
    }
    if (resolved->stem().empty()) {
        return std::unexpected(ToolError{ToolErrorCode::InvalidArguments,
                                         fmt::format("'{}' names no project file", given),
                                         "pass a project name, a .json path or a folder", json{{"field", "path"}}});
    }
    if (!forWriting) {
        if (auto refused = api::refusedProjectFile(*resolved, ctx.paths())) {
            return std::unexpected(std::move(*refused));
        }
    }
    return ProjectTarget{*resolved, app::package::shownName(*resolved)};
}

// Loads `file` with a PRIVATE registry on a worker thread (the engine's registry belongs to the host thread
// and has no lock) and summarises it. The caller still waits for it: a tool body runs on the host thread, and
// the Session has no phase that runs a body anywhere else yet (S6 jobs).
Result<json> summariseModel(const std::filesystem::path& file, const std::filesystem::path& anchor) {
    auto pending = std::async(std::launch::async, [file, anchor]() -> Result<json> {
        assets::AssetRegistry privateRegistry(anchor);
        auto loaded = privateRegistry.loadScene(file);
        if (!loaded) {
            return std::unexpected(loaded.error());
        }
        return assets::importSummaryJson(**loaded);
    });
    return pending.get();
}

json importSummarySchema() {
    return json{{"description",
                 "The engine's load of the file: {meshes, entities, materials, textures, lights, cameras, rigs, joints, "
                 "clips, triangles, bounds {min, max}, warnings, entityNames, materialNames, rigDetail [{name, joints}], "
                 "clipDetail [{name, seconds, rig}]}; for a texture or environment, what the decoder read: {width, height, channels, bitDepth, hdr, container}"}};
}

// ---- project files (ADR-2156, shared by asset.import and audio.import_stem, ADR-2158) --------------------------

// ADR-3279: the places a call will write, each checked where it really is, before the first of them is written. A folder that
// may be written can hold a link further down.
std::optional<ToolError> refusedPlace(const ToolContext& ctx, const std::vector<std::filesystem::path>& places) {
    for (const std::filesystem::path& place : places) {
        if (const auto may = ctx.paths().forWrite(place.string()); !may) {
            return may.error();
        }
    }
    return std::nullopt;
}

// The asset manifest, rewritten whole (always version 2) through a temporary name. Its previous bytes go to the
// compensation log, so a rollback puts them back; a manifest that did not exist is logged as created.
std::optional<ToolResult> writeProjectManifest(ToolContext& ctx, const std::filesystem::path& projectDir,
                                               const assets::AssetManifest& m) {
    const std::filesystem::path manifestFile = assets::manifestPath(projectDir);
    std::error_code ec;
    std::string previous;
    const bool existed = std::filesystem::exists(manifestFile, ec);
    if (existed) {
        std::ifstream in(manifestFile, std::ios::binary);
        previous.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    // 113: an exclusive temp and a rename, never a fixed temp name a link could stand at
    if (auto r = api::writeFileAtomic(manifestFile, m.toJson().dump(2) + "\n"); !r) {
        return ToolResult::failure(ToolErrorCode::Unavailable, "cannot update project asset manifest: " + r.error().message);
    }
    if (existed) {
        ctx.noteReplacedFile(manifestFile, std::move(previous));
    } else {
        ctx.noteCreatedFile(manifestFile, ToolContext::FileRole::ProjectDocument);
    }
    return std::nullopt;
}

bool copyIntoProject(ToolContext& ctx, const std::filesystem::path& from, const std::filesystem::path& to,
                     std::error_code& ec);

// The folders directly in `folder` that this session may look in, by name. Never a link, never a hidden one.
std::vector<std::filesystem::path> foldersIn(const ToolContext& ctx, const std::filesystem::path& folder) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(folder, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        std::error_code entryEc;
        if (it->is_symlink(entryEc) || !it->is_directory(entryEc) || it->path().filename().string().starts_with(".")) {
            continue;
        }
        if (ctx.paths().hasReadableFolders() && !ctx.paths().forImport(it->path().string())) {
            continue; // a closed place
        }
        out.push_back(it->path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// A name as it is compared: letters and digits as they are spoken, whatever stands between them.
std::string folderKey(const std::string& name) {
    std::string key;
    for (const char c : name) {
        if (c != ' ' && c != '_' && c != '-') {
            key += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return key;
}

// Folders under `roots` whose name holds `name`, the exact ones first and then the nearest to a root.
ToolResult findFolders(const ToolContext& ctx, const std::vector<std::filesystem::path>& roots, const std::string& name,
                       std::size_t limit) {
    constexpr std::size_t kMaxVisited = 20'000;
    constexpr std::size_t kMaxDepth = 6;
    const std::string wanted = folderKey(std::filesystem::path(name).filename().string());
    if (wanted.empty()) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, "`findFolder` is a folder's name", "",
                                   json{{"field", "findFolder"}});
    }
    std::vector<std::filesystem::path> exact, partial, level = roots;
    std::set<std::filesystem::path> seen;
    std::size_t visited = 0;
    bool truncated = false;
    for (std::size_t depth = 0; depth < kMaxDepth && !level.empty() && !truncated; ++depth) {
        std::vector<std::filesystem::path> next;
        for (const std::filesystem::path& folder : level) {
            for (const std::filesystem::path& child : foldersIn(ctx, folder)) {
                if (++visited > kMaxVisited) {
                    truncated = true;
                    break;
                }
                if (!seen.insert(child).second) {
                    continue;
                }
                next.push_back(child);
                const std::string key = folderKey(child.filename().string());
                if (key == wanted) {
                    exact.push_back(child);
                } else if (key.find(wanted) != std::string::npos) {
                    partial.push_back(child);
                }
            }
            if (truncated) {
                break;
            }
        }
        level = std::move(next);
    }
    exact.insert(exact.end(), partial.begin(), partial.end());
    json folders = json::array();
    for (std::size_t i = 0; i < std::min(exact.size(), limit); ++i) {
        folders.push_back(exact[i].string());
    }
    truncated = truncated || exact.size() > limit;
    json searched = json::array();
    for (const auto& r : roots) {
        searched.push_back(r.string());
    }
    const std::size_t count = folders.size();
    return ToolResult::ok(json{{"files", json::array()}, {"folders", std::move(folders)}, {"searched", std::move(searched)},
                               {"truncated", truncated}},
                          fmt::format("{} folder(s)", count));
}

// The note beside a file of the project's, set to `text` (empty: taken away). Reported like any project file, so a
// rollback puts the earlier one back.
std::optional<ToolError> writeNotes(ToolContext& ctx, const std::filesystem::path& asset, const std::string& text) {
    const auto place = ctx.paths().forWrite(assets::notesFileOf(asset).string());
    if (!place) {
        return place.error();
    }
    std::error_code ec;
    const bool existed = std::filesystem::exists(*place, ec);
    std::string previous;
    if (existed) {
        std::ifstream in(*place, std::ios::binary);
        previous.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (text.empty()) {
        if (existed && !std::filesystem::remove(*place, ec)) {
            return ToolError{ToolErrorCode::Unavailable, "cannot remove the notes file: " + ec.message(), "", nullptr};
        }
    } else if (auto r = api::writeFileAtomic(*place, text); !r) {
        return ToolError{ToolErrorCode::Unavailable, "cannot write the notes file: " + r.error().message, "", nullptr};
    }
    if (existed) {
        ctx.noteReplacedFile(*place, std::move(previous), ToolContext::FileRole::ProjectAsset);
    } else if (!text.empty()) {
        ctx.noteCreatedFile(*place);
    }
    return std::nullopt;
}

// What a tool was given as notes: text, and no more than is ever read back.
std::expected<std::string, ToolError> givenNotes(const std::string& text) {
    const assets::Notes notes = assets::notesFrom(text);
    if (!notes.isText || notes.truncated) {
        return std::unexpected(ToolError{ToolErrorCode::InvalidArguments,
                                         fmt::format("`notes` is plain text of at most {} bytes", assets::kNotesMaxBytes),
                                         "shorten it to the open faults and the measured cost", json{{"field", "notes"}}});
    }
    return notes.text;
}

// Owner, 2026-12-14: a project never references a file outside itself. `file` is returned as it is when it is already
// under the project folder; otherwise it is copied into assets/<subdir>/ (the same bytes already there are reused, other
// bytes under the name go beside it as <stem>-<n><ext>, a .gltf takes its buffers and images along) and the copy is
// returned. The copy is reported to the compensation log.
std::expected<std::filesystem::path, ToolError> keepInProject(ToolContext& ctx, const std::filesystem::path& file,
                                                              const char* subdir) {
    const std::filesystem::path folder = ctx.paths().projectFolder();
    if (folder.empty() || api::classifyReference(folder, file).scope != api::ReferenceScope::External) {
        return file; // anything under the project folder is inside the project
    }
    const auto dirChecked = ctx.paths().forWrite((folder / "assets" / subdir).string());
    if (!dirChecked) {
        return std::unexpected(dirChecked.error());
    }
    // The files a model names come with it, and one that names a file it cannot bring is not copied (ADR-3192): its URI
    // would point out of the project from inside it.
    std::vector<api::GltfSidecar> sidecars;
    if (importTypeFor(file) == "models") {
        auto named = api::gltfSidecars(file, ctx.paths(), api::SidecarUse::Copy);
        if (!named) {
            return std::unexpected(named.error());
        }
        sidecars = std::move(*named);
    }
    // ADR-3278: in a place where each of them fits, so a model never finds another model's picture under its own name.
    std::vector<std::filesystem::path> beside;
    for (const api::GltfSidecar& sidecar : sidecars) {
        beside.push_back(sidecar.uri);
    }
    const std::filesystem::path target = api::placeForCopy(*dirChecked, file, std::move(beside));
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> copies{{file, target}};
    for (const api::GltfSidecar& sidecar : sidecars) {
        copies.emplace_back(sidecar.file, target.parent_path() / sidecar.uri);
    }
    std::vector<std::filesystem::path> places;
    for (const auto& copy : copies) {
        places.push_back(copy.second);
    }
    if (auto refused = refusedPlace(ctx, places)) {
        return std::unexpected(std::move(*refused));
    }
    for (const auto& [from, to] : copies) {
        std::error_code ec;
        if (std::filesystem::exists(to, ec)) {
            ctx.noteUsedFile(to); // the same bytes
            continue;
        }
        std::filesystem::create_directories(to.parent_path(), ec);
        if (!copyIntoProject(ctx, from, to, ec)) {
            return std::unexpected(ToolError{ToolErrorCode::Unavailable,
                                             fmt::format("cannot copy '{}' into the project: {}", from.string(), ec.message()), "",
                                             nullptr});
        }
    }
    return target;
}

// Every file written is reported to the session's compensation log, which deletes or restores it when the call
// fails or its transaction rolls back (ADR-2153). It is copied under a dot-name first and renamed into place, so a
// half-written copy never sits at the name an id resolves to. `ec` says why on false.
bool copyIntoProject(ToolContext& ctx, const std::filesystem::path& from, const std::filesystem::path& to,
                     std::error_code& ec) {
    const bool existed = std::filesystem::exists(to, ec);
    // 113 (A): an exclusive temp and a rename (api::copyFileAtomic) -- a link planted at the old fixed staging name
    // (`.<name>.importing -> ~/.zshrc`) turned an import into an overwrite of its target.
    if (auto r = api::copyFileAtomic(from, to); !r) {
        ec = std::make_error_code(std::errc::io_error);
        return false;
    }
    if (existed) {
        ctx.noteOverwrittenFile(to);
    } else {
        ctx.noteCreatedFile(to);
    }
    return true;
}

// ---- ADR-2171: replacing what the session holds, and writing over what is on disk -------------------------------

json ifDirtyInput() {
    return schema::string("What to do when the open project has unsaved changes: refuse (the default) answers "
                          "FAILED_PRECONDITION with the dirty revisions and changes nothing; discard drops them",
                          {"refuse", "discard"});
}

json ifExistsInput(std::string_view what) {
    return schema::string(fmt::format("What to do when {} already exists: refuse (the default) answers CONFLICT with "
                                      "details.path and writes nothing; overwrite replaces it",
                                      what),
                          {"refuse", "overwrite"});
}

bool overwrites(const json& args) { return args.value("ifExists", std::string("refuse")) == "overwrite"; }

// Unsaved work is never discarded unless the caller said so. The counters (ADR-2154) answer first; when they say dirty,
// the one serialise-and-compare (ADR-440) clears an edit that was set back to its saved value, so that is not refused.
// A scene edited as a document (ADR-2170) is unsaved work the counters and the comparison both see.
std::optional<ToolResult> dirtyRefusal(const json& args, ToolContext& ctx, std::string_view verb) {
    app::Engine& engine = ctx.engine();
    if (args.value("ifDirty", std::string("refuse")) == "discard") {
        if (engine.onDiscardUnsaved) {
            engine.onDiscardUnsaved();
        }
        return std::nullopt;
    }
    if (!engine.revisions().dirty() && !engine.sceneDocumentEdited()) {
        return std::nullopt;
    }
    static_cast<void>(engine.compareWithSaved(app::UnrecordedChange::Report));
    if (!engine.revisions().dirty() && !engine.sceneDocumentEdited()) {
        return std::nullopt;
    }
    const std::filesystem::path& file = engine.projectPath();
    return ToolResult::failure(
        ToolErrorCode::FailedPrecondition,
        fmt::format("the open project{} has unsaved changes, and {} would discard them",
                    file.empty() ? std::string{} : fmt::format(" '{}'", file.filename().string()), verb),
        "save them with project.save (or project.save_as), or pass ifDirty: \"discard\" to drop them",
        json{{"dirty", true},
             {"file", file.empty() ? json(nullptr) : json(file.string())},
             {"revisions", api::revisionsJson(engine.revisions())}});
}

ToolResult existsConflict(const std::filesystem::path& path, std::string_view what, std::string recovery) {
    return ToolResult::failure(ToolErrorCode::Conflict, fmt::format("{} already exists at '{}'", what, path.string()),
                               std::move(recovery), json{{"path", path.string()}, {"field", "ifExists"}});
}

ToolResult existsConflict(const app::Engine::SaveAsFailure& why, bool overwriting) {
    return ToolResult::failure(ToolErrorCode::Conflict, why.message,
                               overwriting ? "move it, or choose another place"
                                           : "choose another path, or pass ifExists: \"overwrite\" to replace a file that is there",
                               json{{"path", why.path.string()}, {"field", "ifExists"}});
}

bool sameFile(const std::filesystem::path& a, const std::filesystem::path& b) {
    if (a.empty() || b.empty()) {
        return false;
    }
    std::error_code ec;
    if (std::filesystem::equivalent(a, b, ec)) {
        return true;
    }
    return std::filesystem::absolute(a, ec).lexically_normal() == std::filesystem::absolute(b, ec).lexically_normal();
}

// ADR-2171, ADR-3091: the folders that belong to a project whole, whatever names the files in them -- assets/ (imports, the
// manifest, so every asset://project/ id still names its bytes), art/ (the art applications' sources, hand-offs and output)
// and references/ (the person's attachments) -- as (file, place in the project). What the project and its scene name
// elsewhere is Engine::saveProjectAs' own. ADR-2208: a link is never materialised in the new folder; it is left behind and
// named in `skipped`, for a warning.
std::vector<std::pair<std::filesystem::path, std::filesystem::path>> wholeFolders(const std::filesystem::path& from,
                                                                                const api::PathPolicy& paths,
                                                                                std::vector<std::string>& skipped) {
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> out;
    std::error_code ec;
    const auto fromDir = std::filesystem::weakly_canonical(from, ec);
    for (const char* folder : {"assets", "art", "references"}) {
        if (!std::filesystem::is_directory(std::filesystem::symlink_status(fromDir / folder, ec))) {
            continue; // a linked folder is not entered
        }
        for (const auto& entry : std::filesystem::recursive_directory_iterator(
                 fromDir / folder, std::filesystem::directory_options::skip_permission_denied, ec)) {
            const auto& p = entry.path();
            if (!entry.is_regular_file(ec) || p.filename().string().starts_with(".")) {
                continue;
            }
            if (entry.is_symlink(ec) || !paths.forRead(p.string())) {
                skipped.push_back(p.string());
                continue;
            }
            out.emplace_back(p, p.lexically_relative(fromDir));
        }
    }
    return out;
}

// `ext` with its dot, any case: what asset.list_importable calls audio and audio.import_stem takes.
bool isAudioExtension(std::string ext) {
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // ADR-2396: only what the engine decodes (WAV, FLAC, MP3, AIFF -- a generated AIFF loads in this build). Ogg and
    // M4A were listed and never decoded; they are not offered, with no stand-in decoder.
    return ext == ".wav" || ext == ".mp3" || ext == ".flac" || ext == ".aiff" || ext == ".aif";
}

// ---- signals (signal.list, and the stems' read-back) ----------------------------------------------------------

// ADR-2179: an event lasts one frame and the frame clears it as it ends, so a value read between frames (every read
// on a host that steps, avgen serve) is 0 even on a frame that fired. `frameEvents` (the engine's record of what the
// last frame fired) gives an event signal the value it carried in that frame.
json signalJson(const signals::SignalBus& bus, signals::SignalId id, const std::vector<float>* frameEvents = nullptr) {
    const signals::SignalInfo& info = bus.info(id);
    float value = bus.value(id);
    bool fired = bus.event(id);
    if (info.isEvent && frameEvents != nullptr && id < frameEvents->size() && (*frameEvents)[id] != 0.0f) {
        fired = true;
        value = (*frameEvents)[id] == 1e-3f ? 0.0f : (*frameEvents)[id];
    }
    json entry{{"name", info.name},
               {"value", value},
               {"min", info.minValue},
               {"max", info.maxValue},
               {"isEvent", info.isEvent}};
    if (info.isEvent) {
        entry["fired"] = fired; // in the last evaluated frame
    }
    if (!info.label.empty()) {
        entry["label"] = info.label;
    }
    return entry;
}

json signalEntrySchema() {
    return schema::object({{"name", schema::string("The signal's name, as modulation.create takes it")},
                           {"value", anything("Its value now, or \"held back: live input\" while the person's playing is kept apart")},
                           {"min", schema::number("Declared minimum")},
                           {"max", schema::number("Declared maximum")},
                           {"isEvent", schema::boolean("A momentary event rather than a level")},
                           {"fired", schema::boolean("An event: it fired in the last evaluated frame (then `value` "
                                                     "is the strength it carried in that frame)")},
                           {"label", schema::string("What it is")}},
                          {"name", "value", "min", "max", "isEvent"});
}

// Whether a signal answers what is being played: the MIDI and OSC channels, and in a live project everything the live
// input drives. ADR-3421: chord.* when it came from a keyboard, live input on or off.
bool fromLiveInput(std::string_view name, bool live, bool chordPlayed) {
    if (name.starts_with("control.") || (chordPlayed && name.starts_with("chord."))) {
        return true;
    }
    for (const std::string_view prefix : {"notes.", "response.", "sonic.", "timbre.", "audio.", "music."}) {
        if (live && name.starts_with(prefix)) {
            return true;
        }
    }
    return false;
}

// Every signal on the bus whose name starts with `prefix`, in declaration order: what signal.list reads.
json signalsWithPrefix(const signals::SignalBus& bus, std::string_view prefix) {
    json list = json::array();
    for (signals::SignalId id = 0; id < bus.size(); ++id) {
        if (bus.info(id).name.starts_with(prefix)) {
            list.push_back(signalJson(bus, id));
        }
    }
    return list;
}

// ---- analysis stems (ADR-2158) ---------------------------------------------------------------------------------

// The roles, enumerated at their source (audio/source_role.hpp), never copied.
std::vector<std::string> stemRoleNames() {
    std::vector<std::string> roles;
    for (const char* name : audio::kSourceRoleNames) {
        roles.emplace_back(name);
    }
    return roles;
}

std::string stemRoleList() {
    std::string out;
    for (const char* name : audio::kSourceRoleNames) {
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out;
}

const char* stemSeverityName(audio::StemSeverity s) {
    switch (s) {
    case audio::StemSeverity::Info: return "info";
    case audio::StemSeverity::Warning: return "warning";
    case audio::StemSeverity::Error: return "error";
    }
    return "info";
}

// What analysing one stem found: the decoder's facts, and every diagnostic (the file's, then against the mix).
json stemAnalysisJson(const app::Engine::StemState& stem) {
    json diagnostics = json::array();
    const auto addAll = [&diagnostics](const std::vector<audio::StemDiagnostic>& list) {
        for (const audio::StemDiagnostic& d : list) {
            diagnostics.push_back(json{{"severity", stemSeverityName(d.severity)}, {"message", d.message}});
        }
    };
    addAll(stem.report.diagnostics);
    addAll(stem.mix);
    return json{{"analysed", stem.track != nullptr},
                {"durationSeconds", stem.report.durationSeconds},
                {"sampleRate", stem.report.sampleRate},
                {"channels", stem.report.channels},
                {"frames", stem.report.frames},
                {"format", stem.report.format},
                {"peak", stem.report.peak},
                {"silent", stem.report.silent},
                {"diagnostics", std::move(diagnostics)}};
}

json stemAnalysisSchema() {
    return schema::object(
        {{"analysed", schema::boolean("The stem was decoded and analyzed; false publishes stem.<key>.active 0")},
         {"durationSeconds", schema::number("Length read back from the decoder")},
         {"sampleRate", schema::integer("Hz, the file's own (stems are analyzed at their own rate)")},
         {"channels", schema::integer("Channel count (analyzed as mono; width needs two)")},
         {"frames", schema::integer("Sample frames")},
         {"format", schema::string("The file's own sample format: s16, s24, f32, ...; empty when unknown")},
         {"peak", schema::number("Peak sample magnitude, 0..1 for a file that does not clip")},
         {"silent", schema::boolean("Every sample is exactly 0")},
         {"diagnostics", schema::array(schema::object({{"severity", schema::string("info, warning or error",
                                                                                   {"info", "warning", "error"})},
                                                       {"message", schema::string("What was found, naming the file")}},
                                                      {"severity", "message"}),
                                       "What checking the file found, then what comparing it with the mix found")}},
        {"analysed", "durationSeconds", "sampleRate", "channels", "frames", "format", "peak", "silent", "diagnostics"});
}

// One stem as the tools report it.
json stemJson(const app::Engine::StemState& stem, const ToolContext& ctx) {
    const std::string id = ctx.paths().assetIdFor(stem.source.file);
    return json{{"key", stem.source.key},
                {"label", stem.source.label},
                {"role", audio::sourceRoleName(stem.source.role)},
                {"offsetSeconds", stem.source.offsetSeconds},
                {"gainDb", stem.source.gainDb},
                {"id", id.empty() ? json(nullptr) : json(id)},
                {"path", stem.source.file.string()},
                {"analysis", stemAnalysisJson(stem)}};
}

json stemFieldsSchema() {
    return json{{"key", schema::string("The signal identity: stem.<key>.*")},
                {"label", schema::string("Free text shown to the artist")},
                {"role", schema::string("What the stem is; role.<role>.* follows the first of each role",
                                        stemRoleNames())},
                {"offsetSeconds", schema::number("Where the stem's first sample sits on the project timeline")},
                {"gainDb", schema::number("Trim before analysis, dB")},
                {"id", anything("asset://project/... when the file is in the project's assets, else null")},
                {"path", schema::string("The stem file, absolute")},
                {"analysis", stemAnalysisSchema()}};
}

// ================================================================================================
// capability.*
// ================================================================================================

void registerCapabilityTools(ToolRegistry& registry) {
    add(registry, "capability.list", "What AV Gen supports",
        "The capability registry: every engine domain, whether it is reachable from here, what "
        "this particular session actually contains, and -- importantly -- the domains that are NOT "
        "exposed and why, `features`: the scene keys, node kinds, effect kinds, render outputs "
        "and AOVs this build can parse, and `renderers`: raster, pathtrace and hybrid, which of them "
        "render jobs take, and whether this build can denoise a trace (render.renderers has their "
        "settings). Each domain names its operations, those that only read under `reads` and the rest under `edits`; pass `domain` for one domain with every "
        "operation described. The list holds what fits one reply: when `nextOffset` is a number, `moreDomains` names the "
        "domains not in it; pass it as `offset` for them, or one as `domain`. Call this before planning anything ambitious; it will save "
        "you from trying to do something this build cannot do.",
        schema::object({{"domain", schema::string("Only this domain, with each operation's description, e.g. 'asset'")},
                        {"offset", schema::integer("Skip this many domains (a previous page's nextOffset)", 0)}}),
        readOnly(),
        [&registry](const json& args, ToolContext& ctx) -> ToolResult {
            std::string domain = args.value("domain", std::string{});
            // Effects have no tools of their own, but they are asked for here: answered, not refused.
            if (domain == "effect" || domain == "effects") {
                return ToolResult::ok(
                    json{{"domain",
                          {{"id", "effects"},
                           {"supported", true},
                           {"description",
                            "Effects have no tools of their own. director.inspect_capabilities with part '/effects/types' "
                            "lists the kinds and their fields; document.patch {document: project} adds and removes them "
                            "under /effects; parameter.set changes one's settings, under fx/<id>/."}}}},
                    "effects: no tools of their own; see the description");
            }
            json doc = capabilityAnswer(registry, ctx.engine(), domain);
            if (doc.is_null()) {
                std::string known;
                const json all = capabilityAnswer(registry, ctx.engine(), {});
                for (const json& d : all.at("domains")) {
                    known += (known.empty() ? "" : ", ") + d.at("id").get<std::string>();
                }
                return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("there is no domain '{}'", domain),
                                           fmt::format("the domains are: {}", known), json{{"field", "domain"}});
            }
            if (!domain.empty()) {
                const std::size_t n = doc.at("domain").value("operations", json::array()).size();
                return ToolResult::ok(std::move(doc), fmt::format("domain {}: {} operation(s)", domain, n));
            }
            std::size_t unavailable = 0;
            for (const auto& d : doc.value("domains", json::array())) {
                if (!d.value("supported", true)) {
                    ++unavailable;
                }
            }
            // The summary is built *before* the document is moved. Reading `doc` inside the same
            // call that moves it is unsequenced, and it reported zeros for a document that was
            // perfectly correct -- the exact "the report disagrees with reality" failure this API
            // is written against, committed in the API itself.
            auto summary = fmt::format("{} domain(s), {} not supported by this build",
                                       doc.at("domains").size(), unavailable);
            json page = capabilityPage(std::move(doc), offsetOf(args));
            if (page.at("nextOffset").is_number()) {
                summary += fmt::format("; {} here, more from offset {}", page.at("domains").size(),
                                       page.at("nextOffset").get<std::size_t>());
            }
            return ToolResult::ok(std::move(page), summary);
        });

    add(registry, "capability.list_tools", "List tools",
        "List every operation this build of AV Gen exposes, by name and title (pass `domain` for that namespace's "
        "tools described in full). Call this when a tool name is rejected, or to discover what is "
        "available before planning.",
        schema::object({{"domain", schema::string("Only tools in this namespace, e.g. 'parameter'")}}),
        readOnly(),
        [&registry](const json& args, ToolContext&) -> ToolResult {
            const std::string domain = args.value("domain", std::string{});
            json tools = json::array();
            for (const Tool* tool : registry.all()) {
                if (!domain.empty() && tool->definition.domain() != domain) {
                    continue;
                }
                json t;
                t["name"] = tool->definition.name;
                t["readOnly"] = tool->definition.annotations.readOnly;
                if (domain.empty()) {
                    // Every description outgrew one reply, and so did every first sentence: the title, without a domain.
                    t["title"] = tool->definition.title;
                } else {
                    t["description"] = tool->definition.description;
                    t["mutatesProject"] = tool->definition.annotations.mutatesProject;
                }
                tools.push_back(std::move(t));
            }
            const auto summary = fmt::format("{} tool(s)", tools.size());
            json out;
            out["count"] = tools.size();
            out["tools"] = std::move(tools);
            return ToolResult::ok(std::move(out), summary);
        });
}

// ================================================================================================
// project.*
// ================================================================================================

void registerProjectTools(ToolRegistry& registry) {
    add(registry, "project.get_state", "Project state",
        "High-level state of the open project: file, scene, audio, transport, and how much of each "
        "kind of thing exists. Start here; it is cheap and it tells you what to ask about next.",
        noArgs(), readOnly(),
        [](const json&, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            json j;
            j["projectFile"] = engine.projectPath().empty()
                                   ? json(nullptr)
                                   : json(engine.projectPath().filename().generic_string());
            j["sceneKind"] = engine.composition() != nullptr ? "composition"
                             : engine.gltfScene() != nullptr ? "gltf"
                                                             : "orb";
            if (auto* comp = engine.composition()) {
                j["nodeCount"] = comp->nodes().size();
            }
            j["shaderLayers"] = engine.shaderLayers().size();
            j["parameterCount"] = engine.params().size();
            j["modulationRoutes"] = engine.modulator().routes().size();
            j["timelineTracks"] = engine.timeline().tracks().size();
            j["timelineCues"] = engine.timeline().cues().size();
            j["presets"] = engine.presets().presets().size();
            j["signals"] = engine.signals().size();
            j["hasAudio"] = engine.hasAudio();
            if (engine.hasAudio()) {
                j["audioFile"] = engine.audioPath().filename().generic_string();
                j["durationSeconds"] = engine.durationSeconds();
            }
            if (engine.songSetAside()) {
                j["songNotInUse"] = songNotInUse(engine);
            }
            // ADR-2154: "changed since the last save" from the revision counters (never a serialisation), and the
            // world clock's policy.
            j["revisions"] = api::revisionsJson(engine.revisions());
            j["timePolicy"] = app::timePolicyName(engine.timePolicy());
            j.update(api::assetRootReport(engine, ctx.paths())); // ADR-2208
            j["playing"] = engine.isPlaying();
            j["positionSeconds"] = engine.playheadSeconds();
            j["beats"] = engine.timelineClock().beats;
            j["lights"] = engine.scene().lights.size();
            j["entities"] = engine.scene().entities.size();
            if (!engine.projectWarnings().empty()) {
                // Surfaced deliberately: an unresolved binding is the engine already knowing that
                // something in this project does nothing.
                j["warnings"] = engine.projectWarnings();
            }
            // The repairs on offer (project.list_fixes), so one read tells Overview what to put a button on.
            json fixes = json::array();
            for (const auto& f : engine.projectFixes()) {
                fixes.push_back(json{{"id", f.id}, {"kind", f.kind}, {"label", f.label}, {"warning", f.warning},
                                     {"target", f.target}, {"detail", f.detail}});
            }
            j["fixes"] = std::move(fixes);
            // ADR-3203: the creative direction, every field with its status.
            {
                json direction = json::object();
                for (std::size_t i = 0; i < params::kDirectionFields; ++i) {
                    const auto field = static_cast<params::DirectionField>(i);
                    direction[std::string(params::directionKey(field))] = {
                        {"status", std::string(params::directionStatusName(engine.creativeDirection().status(field)))},
                        {"text", engine.creativeDirection().entry(field).text}};
                }
                j["creativeDirection"] = std::move(direction);
            }
            {
                json approved = engine.approved().toJson(); // ADR-3371
                j["approved"] = approved.is_null() ? json::array() : std::move(approved);
            }
            if (!engine.timeline().unboundTargets().empty()) {
                j["unboundTimelineTargets"] = engine.timeline().unboundTargets();
            }
            return ToolResult::ok(std::move(j), "project state");
        });

    add(registry, "project.create_snapshot", "Create rollback point",
        "Capture a restorable snapshot of the parameter domain (parameter values, modulation "
        "routes, presets and the timeline). Take one before substantial work. The AI task wrapper "
        "already takes one automatically; this is for a checkpoint inside a long task. It changes "
        "nothing, so it leaves no undo step.",
        schema::object({{"label", schema::string("Why this point is being kept")}}),
        [] {
            ToolAnnotations a = mutating();
            a.mutatesProject = false; // it records state, it does not change it
            a.readOnly = true;
            a.undoable = false; // there is nothing to undo
            return withLive(a, LiveShow::Never, kLiveWhyWholeDocument);
        }(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            if (ctx.snapshots() == nullptr) {
                return noSnapshots();
            }
            const auto& snapshot =
                ctx.snapshots()->capture(ctx.engine(), args.value("label", std::string("manual")));
            return ToolResult::ok(snapshot.describe(), "snapshot " + snapshot.id);
        });

    add(registry, "project.list_snapshots", "List rollback points",
        "The snapshots taken this session, oldest first.", noArgs(), readOnly(),
        [](const json&, ToolContext& ctx) -> ToolResult {
            if (ctx.snapshots() == nullptr) {
                return noSnapshots();
            }
            json list = json::array();
            for (const ProjectSnapshot& s : ctx.snapshots()->all()) {
                list.push_back(s.describe());
            }
            json out;
            out["snapshots"] = std::move(list);
            return ToolResult::ok(std::move(out), fmt::format("{} snapshot(s)", ctx.snapshots()->size()));
        });

    add(registry, "project.restore_snapshot", "Restore rollback point",
        "Put the parameter domain back to a snapshot. Everything changed since is discarded.",
        schema::object({{"id", schema::string("Snapshot id from project.create_snapshot")}}, {"id"}),
        [] {
            ToolAnnotations a = mutating();
            a.destructive = true;
            a.idempotent = false;
            a.executionClass = ExecutionClass::Structural; // the whole composition is reinstalled
            return withLive(a, LiveShow::Never, kLiveWhyStructural);
        }(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            if (ctx.snapshots() == nullptr) {
                return noSnapshots();
            }
            const std::string id = args.at("id").get<std::string>();
            const json before = SnapshotStore::captureDocument(ctx.engine());
            std::vector<std::string> keptDirection;
            if (auto r = ctx.snapshots()->restore(ctx.engine(), id, &keptDirection); !r) {
                return ToolResult::failure(ToolErrorCode::NotFound, r.error().message,
                                           "call project.list_snapshots for valid ids");
            }
            const json after = SnapshotStore::captureDocument(ctx.engine());
            const auto changed = SnapshotStore::changedParameters(before, after);
            json out;
            out["restored"] = id;
            out["parametersChanged"] = changed.size();
            if (changed.size() <= 20) {
                out["paths"] = changed;
            }
            if (!keptDirection.empty()) {
                // ADR-3203: the person's own text is never rolled back by an agent's restore.
                out["creativeDirectionKept"] = keptDirection;
            }
            ctx.changes().note(id, fmt::format("restored, {} parameter(s) changed", changed.size()));
            return ToolResult::ok(std::move(out), "restored " + id);
        });
}

// ================================================================================================
// parameter.*
// ================================================================================================

void registerParameterTools(ToolRegistry& registry) {
    // ---- the project's own life cycle ---------------------------------------------------------
    //
    // These exist because everything else in this file edits a project somebody else created. An
    // assistant asked to *start* a piece had no verb for it: `project.get_state` could describe the
    // session and the snapshot tools could roll one back, and nothing could make one or keep it.
    //
    // ADR-2156: each takes a `path` (projectTarget above). A bare name -- what Studio's assistant sends --
    // is `<first write root>/<name>/<name>.json`, as before; anything else is a path, resolved by the
    // session's PathPolicy and held to its roots, so a wrong answer is refused rather than written.
    addContract(registry, "project.list", "List projects",
        "Every project in the session's write roots and, read-only, in the folders the person lets Studio's agents "
        "read (Settings > Folders and files), by name: a folder holding <name>/<name>.json. `writable` says "
        "which may be written: a read-only project is one to look at and to take things from (Read its files, asset.import "
        "a model from it), not to open or save. Use this before opening one rather than guessing a name.",
        noArgs(), needs(readOnly(), {"read"}),
        schema::object({{"root", anything("The first write root, where a bare name is created; null when there is none")},
                        {"roots", schema::array(schema::string("folder"), "Every write root listed")},
                        {"readOnlyRoots", schema::array(schema::string("folder"),
                                                        "Every readable folder listed (Studio's agents only)")},
                        {"projects", schema::array(schema::string("name"), "Project names")},
                        {"files", schema::array(schema::string("path"), "Each project's file, parallel to projects")},
                        {"writable", schema::array(schema::boolean("in a write root"),
                                                   "Whether each may be written, parallel to projects")}},
                       {"projects", "files", "writable"}, true),
        1,
        [](const json&, ToolContext& ctx) -> ToolResult {
            const auto readable = ctx.session() != nullptr ? ctx.session()->readableFolders() : std::nullopt;
            if (!readable && ctx.paths().permissions().writeRoots.empty()) {
                return ToolResult::failure(api::noRootsRefusal("write projects into"));
            }
            json names = json::array();
            json files = json::array();
            json writable = json::array();
            std::vector<std::filesystem::path> seen;
            const auto listIn = [&](const std::filesystem::path& folder, bool canWrite) {
                std::error_code ec;
                std::vector<std::pair<std::string, std::filesystem::path>> found; // sorted per folder: a stable answer
                for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
                    if (!entry.is_directory(ec)) {
                        continue;
                    }
                    std::string name = entry.path().filename().string();
                    std::filesystem::path file = entry.path() / (name + ".json");
                    if (app::package::isPackage(entry.path())) {
                        name = app::package::shownName(entry.path());
                        file = app::package::projectFileIn(entry.path()).value_or(std::filesystem::path());
                    }
                    if (!std::filesystem::is_regular_file(file, ec)) {
                        continue;
                    }
                    found.emplace_back(name, file);
                }
                std::sort(found.begin(), found.end());
                for (const auto& [name, file] : found) {
                    const std::filesystem::path real = std::filesystem::weakly_canonical(file, ec);
                    if (std::find(seen.begin(), seen.end(), real) != seen.end()) {
                        continue; // a write root inside a readable folder lists each project once, writable
                    }
                    seen.push_back(real);
                    names.push_back(name);
                    files.push_back(file.string());
                    writable.push_back(canWrite);
                }
            };
            json roots = json::array();
            for (const std::filesystem::path& writeRoot : ctx.paths().permissions().writeRoots) {
                roots.push_back(writeRoot.string());
                listIn(writeRoot, true);
            }
            // Studio gives its agents no write roots (no projects folder, ADR-2660): the projects they may look at are
            // the ones in the folders the person made readable, which they Read with Claude Code's own Read.
            json readOnlyRoots = json::array();
            if (readable) {
                for (const std::filesystem::path& folder : *readable) {
                    readOnlyRoots.push_back(folder.string());
                    listIn(folder, false);
                }
            }
            const std::filesystem::path first = ctx.paths().firstWriteRoot();
            const auto count = names.size();
            const auto readOnlyCount = static_cast<std::size_t>(std::count(writable.begin(), writable.end(), false));
            return ToolResult::ok(json{{"root", first.empty() ? json(nullptr) : json(first.string())},
                                       {"roots", std::move(roots)},
                                       {"readOnlyRoots", std::move(readOnlyRoots)},
                                       {"projects", std::move(names)},
                                       {"files", std::move(files)},
                                       {"writable", std::move(writable)}},
                                  readOnlyCount == 0 ? fmt::format("{} project(s)", count)
                                                     : fmt::format("{} project(s), {} read-only", count, readOnlyCount));
        });

    addContract(registry, "project.create", "Create a project",
        "Start a new project at this path and save it, so it exists on disk before anything is built in it. "
        "`path` is a name or a path without an ending: the project is made as a package, <name>.avgen, which Finder shows "
        "as one item (its file is <name>.avgen/<name>.json). For a plain folder instead, end the path with a slash "
        "(<name>/) or give the project file (<name>/<name>.json); a folder that is already there stays one. A bare name "
        "goes into the first write root; a relative path resolves against the "
        "open project's folder, else the first write root, never the working directory. `scene: \"empty\"` "
        "also starts an empty composition and saves it as <stem>.scene.json beside the project, so nodes can "
        "be added at once and asset://project/ ids resolve against the project folder; `\"none\"` (the "
        "default) starts the built-in orb with no composition. The session's project is replaced: with unsaved "
        "changes it is refused unless `ifDirty: \"discard\"`; a project (or, with scene: empty, a scene) already at "
        "the path is refused unless `ifExists: \"overwrite\"`.",
        schema::object({{"path", schema::string("A name or path (made as <name>.avgen), <name>/ for a plain folder, or a project .json path")},
                        {"scene", schema::string("empty: start an empty composition saved beside the project; "
                                                 "none (default): no composition",
                                                 {"empty", "none"})},
                        {"ifDirty", ifDirtyInput()},
                        {"ifExists", ifExistsInput("the project file (or its scene file)")}},
                       {"path"}),
        needs(sessionWrite(true), {"write"}),
        schema::object({{"name", schema::string("The project's name (the file's stem)")},
                        {"file", schema::string("The project file, absolute")},
                        {"folder", schema::string("The project folder: asset://project/<p> is <folder>/assets/<p>")},
                        {"scene", anything("The scene file written beside the project (scene: empty), or null")},
                        {"exists", schema::boolean("The project file is on disk")},
                        {"replaced", schema::boolean("ifExists: overwrite replaced a file that was there")}},
                       {"name", "file", "folder", "scene", "exists", "replaced"}, true),
        3,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const auto target = projectTarget(ctx, args.value("path", std::string{}), true);
            if (!target) {
                return ToolResult::failure(target.error());
            }
            const std::string sceneMode = args.value("scene", std::string("none"));
            const std::filesystem::path file = target->file;
            const std::filesystem::path dir = file.parent_path();
            const std::filesystem::path sceneFile = dir / (file.stem().string() + ".scene.json");
            std::error_code ec;
            const bool overwrite = overwrites(args);
            bool replaced = false;
            if (std::filesystem::exists(file, ec)) {
                if (!overwrite) {
                    return existsConflict(file, "a project",
                                          "open it with project.open, choose another path, or pass ifExists: "
                                          "\"overwrite\" to replace it");
                }
                replaced = true;
            }
            if (sceneMode == "empty" && std::filesystem::exists(sceneFile, ec)) {
                if (!overwrite) {
                    return existsConflict(sceneFile, "a scene",
                                          "choose another path, create with scene: none and open that scene, or pass "
                                          "ifExists: \"overwrite\"");
                }
                replaced = true;
            }
            // Checked before anything changes: a refusal leaves the open project as it was.
            if (auto refused = dirtyRefusal(args, ctx, "project.create")) {
                return std::move(*refused);
            }
            std::vector<std::filesystem::path> places{file, assets::manifestPath(dir)};
            if (sceneMode == "empty") {
                places.push_back(sceneFile);
            }
            if (auto refused = refusedPlace(ctx, places)) {
                return ToolResult::failure(std::move(*refused));
            }
            std::filesystem::create_directories(dir, ec);
            if (ec) {
                return ToolResult::failure(ToolErrorCode::Unavailable,
                                           fmt::format("cannot create '{}': {}", dir.string(), ec.message()));
            }
            app::Engine& engine = ctx.engine();
            engine.newProject();
            json scene = nullptr;
            if (sceneMode == "empty") {
                // The scene lives in the project folder, so the engine's registry (anchored to the scene's
                // folder) and the session's ids (anchored to the project's) name the same files.
                engine.newComposition();
                if (auto r = engine.saveComposition(sceneFile); !r) {
                    return ToolResult::failure(ToolErrorCode::Unavailable, r.error().message);
                }
                scene = sceneFile.string();
            }
            if (auto r = engine.saveProject(file); !r) {
                return ToolResult::failure(ToolErrorCode::Unavailable, r.error().message);
            }
            // ADR-2208 (contract 4.1 §5): a new project starts with its asset store, `assets/manifest.json`, so its
            // asset root is "ok" from the first moment. An existing manifest (a replaced project's) is kept as it is.
            if (!std::filesystem::exists(assets::manifestPath(dir), ec)) {
                std::filesystem::create_directories(dir / "assets", ec);
                if (auto failed = writeProjectManifest(ctx, dir, assets::AssetManifest{})) {
                    return std::move(*failed);
                }
            }
            return ToolResult::ok(json{{"name", target->name},
                                       {"file", file.string()},
                                       {"folder", dir.string()},
                                       {"scene", scene},
                                       {"exists", std::filesystem::exists(file, ec)},
                                       {"replaced", replaced}},
                                  fmt::format("created '{}'", target->name));
        });

    // ADR-2170, ADR-3276: a save writes the scene document too when the scene has an edit the project cannot carry (the
    // background, a node's material, a crowd), so it is not lost.
    const auto savedSceneJson = [](const std::filesystem::path& sceneFile) {
        return sceneFile.empty() ? json(nullptr) : json(sceneFile.string());
    };
    addContract(registry, "project.save", "Save the project",
        "Write the open project back to its own file. Fails when the session has never been saved, "
        "which is when project.create or project.save_as is the tool you want. When the scene was edited since its "
        "file was read or written in a way the project file cannot hold (document.patch, a crowd, a wall, a field, a "
        "node's parent), the save also writes the scene document to "
        "<project stem>.scene.json beside the project and the project names that file (`scene` says which); a "
        "different file already there is refused with CONFLICT. Reports the path and confirms it exists "
        "afterwards, because a save that silently wrote nothing is the failure worth catching.",
        noArgs(), needs(sessionWrite(), {"write"}),
        schema::object({{"file", schema::string("The project file, absolute")},
                        {"exists", schema::boolean("The project file is on disk")},
                        {"bytes", schema::integer("Its size")},
                        {"scene", anything("The scene file this save wrote, or null when it wrote none")}},
                       {"file", "exists", "bytes"}, true),
        3,
        [savedSceneJson](const json&, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            if (engine.projectPath().empty()) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                           "this session has no project file yet",
                                           "use project.create to start one, or project.save_as to "
                                           "name this session");
            }
            if (auto refused = ctx.paths().projectWriteRefusal()) {
                return ToolResult::failure(std::move(*refused));
            }
            const std::filesystem::path file = engine.projectPath();
            const std::filesystem::path sceneFile = engine.sceneFileForSave(file, false);
            // 113 (B): the save goes through the same write gate as every other write (a link at the project or
            // scene file, or above it, is refused), and the files are published with an exclusive temp and a rename.
            for (const std::filesystem::path& f : {file, sceneFile}) {
                if (f.empty()) continue;
                if (auto ok = ctx.paths().forWrite(f.string()); !ok) {
                    return ToolResult::failure(ok.error());
                }
            }
            std::error_code ec;
            if (!sceneFile.empty() && !sameFile(sceneFile, engine.compositionPath()) &&
                std::filesystem::exists(sceneFile, ec)) {
                return existsConflict(sceneFile, "a different scene file",
                                      "the scene was edited and must be written beside the project; "
                                      "move that file, or project.save_as {path, ifExists: \"overwrite\"}");
            }
            bool pending = false;
            if (ctx.saveOffFrame()) {
                auto ticket = engine.beginSave(file);
                if (!ticket) {
                    return ToolResult::failure(ToolErrorCode::Unavailable, ticket.error().message);
                }
                pending = *ticket != nullptr;
            } else if (auto r = engine.saveProject(file); !r) {
                return ToolResult::failure(ToolErrorCode::Unavailable, r.error().message);
            }
            if (pending) {
                return ToolResult::ok(json{{"file", file.string()},
                                           {"exists", true},
                                           {"bytes", 0},
                                           {"scene", savedSceneJson(sceneFile)},
                                           {"pending", true}},
                                      fmt::format("saving {}", file.filename().string()));
            }
            return ToolResult::ok(
                json{{"file", file.string()},
                     {"exists", std::filesystem::exists(file, ec)},
                     {"bytes", static_cast<std::uint64_t>(std::filesystem::file_size(file, ec))},
                     {"scene", savedSceneJson(sceneFile)}},
                fmt::format("saved {}", file.filename().string()));
        });

    addContract(registry, "project.save_as", "Save the project under a path",
        "Write the open session to a new project at this path and carry on working in it: name a session that was "
        "never saved, or fork one. `path` takes the same forms as project.create's: a name or path without an ending "
        "makes a package (<name>.avgen), <name>/ or a .json path a plain folder. The new project is "
        "self-contained in its folder: its scene document is written as <stem>.scene.json beside it, and when the "
        "folder differs from the old project's, every file the project uses from its old folder (the assets/ tree "
        "with its manifest, the art/ folder with every application's sources, the references/ folder, imported "
        "audio, stems) is copied to the same place in the new one, so nothing points "
        "back at the old project. A file already at any of those paths (the project, its scene, a copy with "
        "different bytes) is refused with CONFLICT unless `ifExists: \"overwrite\"`; the open project's own file "
        "is not a conflict. The new scene is opened before anything is replaced: a refused call has changed no file and "
        "nothing in the session, and it names the file that is in the way or missing.",
        schema::object({{"path", schema::string("A name or path (made as <name>.avgen), <name>/ for a plain folder, or a project .json path")},
                        {"ifExists", ifExistsInput("a file the save would write")}},
                       {"path"}),
        needs(sessionWrite(), {"write"}),
        schema::object({{"name", schema::string("The project's name (the file's stem)")},
                        {"file", schema::string("The project file, absolute")},
                        {"exists", schema::boolean("The project file is on disk")},
                        {"scene", anything("The scene file written beside it, or null (no composition)")},
                        {"copied", schema::array(schema::string("path"),
                                                 "Files copied from the old project's folder, absolute")},
                        {"notCopied", schema::array(schema::string("path"),
                                                    "ADR-2208: links left behind -- a link out of the folders this "
                                                    "session may read is never copied as content")},
                        {"missing", schema::array(schema::string("path"),
                                                  "Files the project names that were already missing before the save, where "
                                                  "they were looked for; the new project names them still")},
                        {"previous", anything("The project file the session held before, or null")}},
                       {"name", "file", "exists", "copied"}, true),
        3,
        [savedSceneJson](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            // ADR-3414: a project whose folder was renamed or moved is saved from where it is now. A refusal goes back.
            struct GoBack {
                std::function<void()> go;
                ~GoBack() {
                    if (go) go();
                }
            } followed{engine.followMovedProject()};
            const auto target = projectTarget(ctx, args.value("path", std::string{}), true);
            if (!target) {
                return ToolResult::failure(target.error());
            }
            const std::filesystem::path file = target->file;
            const std::filesystem::path previous = engine.projectPath();
            const bool overwrite = overwrites(args);
            const std::filesystem::path sceneFile = engine.sceneFileForSave(file, true);
            std::error_code ec;
            std::vector<std::string> skippedLinks; // ADR-2208: links not materialised as content
            app::Engine::SaveAsOptions options;
            options.overwrite = overwrite;
            options.canRead = [&](const std::filesystem::path& f) { return ctx.paths().forRead(f.string()).has_value(); };
            options.refusesWrite = [&](const std::filesystem::path& f) {
                const auto may = ctx.paths().forWrite(f.string());
                return may ? std::string{} : may.error().message;
            };
            if (!previous.empty() && !sameFile(previous.parent_path(), file.parent_path())) {
                options.copies = wholeFolders(previous.parent_path(), ctx.paths(), skippedLinks);
            }
            const auto saved = engine.saveProjectAs(file, options);
            if (!saved) {
                const app::Engine::SaveAsFailure& why = saved.error();
                if (why.conflict) {
                    return existsConflict(why, overwrite);
                }
                return ToolResult::failure(why.denied ? ToolErrorCode::PermissionDenied : ToolErrorCode::Unavailable, why.message, "",
                                           why.path.empty() ? json(nullptr) : json{{"path", why.path.string()}});
            }
            followed.go = nullptr;
            json copied = json::array();
            for (const auto& made : saved->copied) {
                copied.push_back(made.string());
                if (std::find(saved->created.begin(), saved->created.end(), made) != saved->created.end()) {
                    ctx.noteCreatedFile(made);
                } else {
                    ctx.noteOverwrittenFile(made);
                }
            }
            for (const auto& left : saved->skipped) {
                if (std::find(skippedLinks.begin(), skippedLinks.end(), left.string()) == skippedLinks.end()) {
                    skippedLinks.push_back(left.string());
                }
            }
            json missing = json::array();
            for (const auto& gone : saved->missing) {
                missing.push_back(gone.string());
            }
            return ToolResult::ok(json{{"name", target->name},
                                       {"file", file.string()},
                                       {"exists", std::filesystem::exists(file, ec)},
                                       {"missing", std::move(missing)},
                                       {"scene", savedSceneJson(sceneFile)},
                                       {"copied", std::move(copied)},
                                       {"notCopied", skippedLinks},
                                       {"previous", previous.empty() ? json(nullptr) : json(previous.string())}},
                                  skippedLinks.empty()
                                      ? fmt::format("saved as '{}'", target->name)
                                      : fmt::format("saved as '{}'; {} link(s) not copied (they lead outside the "
                                                    "readable folders)",
                                                    target->name, skippedLinks.size()));
        });

    addContract(registry, "project.localize_assets", "Import the files kept outside the project",
        "Make the project self-contained: copy every file it uses from outside the project folder (the music, its clips, "
        "the stems; anything project.refresh_assets lists under external[]) into the project's audio/ "
        "folder and point every reference at the copy. The original is never moved or changed. A name the "
        "project already has with the same bytes is reused; with different bytes the copy is <stem>-<n><ext>. `files` "
        "limits it to those files (absolute, or relative to the project folder); omit it for all. One undoable edit "
        "(assets.audio, assets.stems); the project is unsaved afterwards, as after any edit. Environment maps and shader "
        "layers are not imported by this call.",
        schema::object({{"files", schema::array(schema::string("path"), "Only these files; omit for every one")}}),
        projectAudio(false, "it changes what the project points at"),
        schema::object({{"files", schema::array(anything("{kind, pointer, from, to, copied}"), "Each file handled")},
                        {"copied", schema::array(schema::string("path"), "The files written into the project")},
                        {"notImported", schema::array(schema::string("path"),
                                                      "Files left where they are: this session may not read them")}},
                       {"files", "copied", "notImported"}, true),
        4,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            if (engine.projectPath().empty()) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, "this session has no project to import into",
                                           "use project.create first");
            }
            if (auto refused = ctx.paths().projectWriteRefusal()) {
                return ToolResult::failure(std::move(*refused));
            }
            std::vector<std::filesystem::path> wanted;
            if (args.contains("files") && args.at("files").is_array()) {
                for (const json& f : args.at("files")) {
                    if (f.is_string()) {
                        wanted.emplace_back(f.get<std::string>());
                    }
                }
            }
            // The files this session may read: the rest are named, not copied (113's rule, as in project.save_as).
            std::vector<std::filesystem::path> only;
            for (const std::filesystem::path& w : wanted) {
                only.push_back(w);
            }
            std::optional<ToolError> refused;
            auto report = engine.localizeReferences(
                only, [&](const std::filesystem::path& f) { return ctx.paths().forRead(f.string()).has_value(); },
                [&](const std::filesystem::path& f) {
                    refused = refusedPlace(ctx, {f});
                    return !refused.has_value();
                });
            if (refused) {
                return ToolResult::failure(std::move(*refused));
            }
            if (!report) {
                return ToolResult::failure(ToolErrorCode::Unavailable, report.error().message);
            }
            json notImported = json::array();
            for (const auto& f : report->skipped) {
                notImported.push_back(f.string());
            }
            json files = json::array();
            json copied = json::array();
            for (const auto& f : report->files) {
                files.push_back(json{{"kind", f.kind}, {"pointer", f.pointer}, {"from", f.from.string()},
                                     {"to", f.to.string()}, {"copied", f.copied}});
            }
            for (const auto& made : report->created) {
                ctx.noteCreatedFile(made);
                copied.push_back(made.string());
            }
            for (const auto& f : report->files) {
                if (!f.copied) ctx.noteUsedFile(f.to);
            }
            return ToolResult::ok(json{{"files", std::move(files)}, {"copied", std::move(copied)}, {"notImported", notImported}},
                                  fmt::format("imported {} file(s) into the project", report->files.size()));
        });

    addContract(registry, "project.list_fixes", "List the repairs AV Gen can make",
        "The warnings about this project that AV Gen can repair deterministically, each with the one repair it makes: "
        "assets_folder (create the missing assets folder, when a file of the project should be in it), relink (a missing file that is in the project folder now: "
        "point the reference at it) and stem_offset (the stem-set check found one clear lag that lines a stem up with the "
        "mix: set its offset). A stem that matches nothing, or matches weakly, is not listed: AV Gen does not guess. "
        "Read-only.",
        noArgs(), readOnly(),
        schema::object({{"fixes", schema::array(anything("{id, kind, label, warning, target, detail}"),
                                                "Each repair on offer; warning is the report's line it answers (may be empty)")}},
                       {"fixes"}, true),
        4,
        [](const json&, ToolContext& ctx) -> ToolResult {
            json fixes = json::array();
            for (const auto& f : ctx.engine().projectFixes()) {
                fixes.push_back(json{{"id", f.id}, {"kind", f.kind}, {"label", f.label}, {"warning", f.warning},
                                     {"target", f.target}, {"detail", f.detail}});
            }
            const auto n = fixes.size();
            return ToolResult::ok(json{{"fixes", std::move(fixes)}}, fmt::format("{} repair(s) available", n));
        });

    addContract(registry, "project.apply_fix", "Make a repair",
        "Apply the repairs project.list_fixes offers, by id (omit `ids` for all). Each is one deterministic change and the "
        "call is one undoable edit; the project is unsaved afterwards. Nothing else is touched.",
        schema::object({{"ids", schema::array(schema::string("A fix id from project.list_fixes"),
                                              "The repairs to make; omit for every one")}}),
        projectAudio(false, "it changes the project"),
        schema::object({{"applied", schema::array(schema::string("id"), "The repairs made")}}, {"applied"}, true),
        4,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            if (engine.projectPath().empty()) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, "this session has no project");
            }
            if (auto refused = ctx.paths().projectWriteRefusal()) {
                return ToolResult::failure(std::move(*refused));
            }
            if (const auto assets = ctx.paths().forWrite((ctx.paths().projectFolder() / "assets").string()); !assets) {
                return ToolResult::failure(assets.error());
            }
            std::vector<std::string> ids;
            if (args.contains("ids") && args.at("ids").is_array()) {
                for (const json& id : args.at("ids")) {
                    if (id.is_string()) ids.push_back(id.get<std::string>());
                }
            }
            auto applied = engine.applyProjectFixes(ids);
            if (!applied) {
                return ToolResult::failure(ToolErrorCode::Unavailable, applied.error().message);
            }
            const auto n = applied->size();
            return ToolResult::ok(json{{"applied", *applied}}, fmt::format("{} repair(s) made", n));
        });

    addContract(registry, "project.open", "Open a project",
        "Load a project, replacing the session's. With unsaved changes it is refused (FAILED_PRECONDITION, with the "
        "dirty revisions) unless `ifDirty: \"discard\"`. `path` is a bare name (as reported by project.list), a "
        "project .json path, or a project folder. Reports what came back -- parameters, routes, tracks, whether "
        "audio and a scene resolved -- and any load warnings, because a project whose scene is missing still "
        "'opens' and the warnings are how you find out.",
        schema::object({{"path", schema::string("A project name from project.list, a project .json path, or a folder")},
                        {"ifDirty", ifDirtyInput()}},
                       {"path"}),
        needs(sessionWrite(true), {"read"}),
        schema::object({{"name", schema::string("The project's name")},
                        {"file", schema::string("The project file, absolute")},
                        {"parameters", schema::integer("Parameters registered")},
                        {"routes", schema::integer("Modulation routes")},
                        {"timelineTracks", schema::integer("Timeline tracks")},
                        {"hasAudio", schema::boolean("Audio resolved")},
                        {"hasComposition", schema::boolean("A composition scene resolved")},
                        {"warnings", schema::array(schema::string("warning"), "Assets that did not resolve, in words")},
                        {"unresolved", schema::array(json{{"description", "{kind, pointer, path, reason}"}},
                                                     "Each reference that did not resolve")}},
                       {"name", "file", "parameters", "routes", "hasAudio", "hasComposition"}, true),
        3,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const auto target = projectTarget(ctx, args.value("path", std::string{}), false);
            if (!target) {
                if (target.error().code == ToolErrorCode::NotFound) {
                    ToolError e = target.error();
                    e.message = fmt::format("no project at '{}'", args.value("path", std::string{}));
                    e.recovery = "project.list reports what is there";
                    return ToolResult::failure(std::move(e));
                }
                return ToolResult::failure(target.error());
            }
            if (auto refused = dirtyRefusal(args, ctx, "project.open")) {
                return std::move(*refused);
            }
            const std::filesystem::path file = target->file;
            app::Engine& engine = ctx.engine();
            const auto generation = engine.projectGeneration();
            if (auto r = engine.loadProject(file); !r) {
                // ADR-2164: a refusal found before the load changed anything leaves the open project as it was; one
                // found after it leaves an empty untitled project, never the old path on a half-loaded one.
                const bool previousLost = engine.projectGeneration() != generation;
                return ToolResult::failure(
                    ToolErrorCode::Unavailable, r.error().message,
                    previousLost ? "the session now has an empty untitled project; fix the file and open it again, or "
                                   "open another project"
                                 : "nothing changed: the project that was open is still open, unchanged",
                    json{{"path", file.string()}, {"previousLost", previousLost}});
            }
            json out;
            out["name"] = target->name;
            out["file"] = file.string();
            out["parameters"] = engine.params().size();
            out["routes"] = engine.modulator().routes().size();
            out["timelineTracks"] = engine.timeline().tracks().size();
            out["hasAudio"] = engine.hasAudio();
            out["hasComposition"] = engine.composition() != nullptr;
            if (!engine.projectWarnings().empty()) {
                out["warnings"] = engine.projectWarnings();
                out["warningNote"] = "the project opened, but these assets did not resolve";
            }
            // ADR-2164: each reference that did not resolve, structured; every save keeps them as written.
            if (const auto unresolved = engine.unresolvedReferences(); !unresolved.empty()) {
                json list = json::array();
                for (const auto& u : unresolved) {
                    list.push_back({{"kind", u.kind}, {"pointer", u.pointer}, {"path", u.path}, {"reason", u.reason}});
                }
                out["unresolved"] = std::move(list);
            }
            return ToolResult::ok(std::move(out), fmt::format("opened '{}'", target->name));
        });

    // ADR-2171: the one way to stop holding a project without opening another. It is File > New's engine call.
    addContract(registry, "project.close", "Close the project",
        "Stop holding the open project: the session gets a new, empty, untitled project (the built-in orb, no audio, "
        "no path), and the asset cache lets the old project's decoded files go. Nothing is saved. With unsaved "
        "changes it is refused (FAILED_PRECONDITION, with the dirty revisions) unless `ifDirty: \"discard\"`. "
        "Closing when no project file is open succeeds and changes nothing.",
        schema::object({{"ifDirty", ifDirtyInput()}}),
        needs(sessionWrite(true), {}),
        schema::object({{"closed", anything("The project file that was open, or null (nothing was)")},
                        {"discarded", schema::boolean("Unsaved changes were dropped (ifDirty: discard)")},
                        {"released", schema::integer("Decoded assets the cache let go")},
                        {"revisions", anything("The new document's revisions {project, scene, savedAt, dirty}")}},
                       {"discarded", "released", "revisions"}),
        3,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::filesystem::path closed = engine.projectPath();
            const bool dirty = engine.revisions().dirty() || engine.sceneDocumentEdited();
            if (closed.empty() && !dirty) {
                return ToolResult::ok(json{{"closed", nullptr},
                                           {"discarded", false},
                                           {"released", 0},
                                           {"revisions", api::revisionsJson(engine.revisions())}},
                                      "no project was open");
            }
            if (auto refused = dirtyRefusal(args, ctx, "project.close")) {
                return std::move(*refused);
            }
            const bool discarded = engine.revisions().dirty() || engine.sceneDocumentEdited();
            engine.assets().beginUse(); // ADR-1392: the cache keeps only what the new (empty) project loads
            engine.newProject();
            const std::size_t released = engine.assets().releaseUnused();
            return ToolResult::ok(json{{"closed", closed.empty() ? json(nullptr) : json(closed.string())},
                                       {"discarded", discarded},
                                       {"released", released},
                                       {"revisions", api::revisionsJson(engine.revisions())}},
                                  closed.empty() ? std::string("closed the untitled project")
                                                 : fmt::format("closed '{}'", closed.filename().string()));
        });

    // ---- generating a world ---------------------------------------------------------------------
    //
    // The composer is the one part of this engine that can fill a world without a human placing
    // anything, and until now the assistant had no way to ask it to. `world.generate` is a wrapper
    // over exactly what `--generate` and the Generate World button already do -- the same
    // `composeFromRecipeFile` and the same `installWorld` -- so a world an assistant makes is the
    // same object a person makes.
    //
    // Know the limit before promising anything with it: the composer places by *density* and a
    // world is capped at 64 scatter layers. It dresses a landscape. It does not lay out a street.
    add(registry, "world.list_recipes", "List world recipes",
        "The world recipes this session can reach, by name. A recipe is a seed, an extent, an asset "
        "library and a set of ecology weights; generating one fills a world with what the library "
        "allows. Read this before generating rather than guessing a name.",
        noArgs(), needs(readOnly(), {"read"}),
        [](const json&, ToolContext& ctx) -> ToolResult {
            json found = json::array();
            std::error_code ec;
            for (const std::filesystem::path& root : ctx.paths().walkRoots()) {
                if (!std::filesystem::is_directory(root, ec)) {
                    continue;
                }
                for (const auto& entry : std::filesystem::recursive_directory_iterator(
                         root, std::filesystem::directory_options::skip_permission_denied, ec)) {
                    if (!entry.is_regular_file(ec)) {
                        continue;
                    }
                    const std::string name = entry.path().filename().string();
                    if (name.size() < 13 || name.compare(name.size() - 12, 12, ".recipe.json") != 0) {
                        continue;
                    }
                    found.push_back(json{{"name", name.substr(0, name.size() - 12)},
                                         {"file", entry.path().string()}});
                }
            }
            const auto count = found.size();
            return ToolResult::ok(json{{"recipes", std::move(found)}},
                                  fmt::format("{} recipe(s)", count));
        });

    add(registry, "world.generate", "Generate a world",
        "Compose a world from a recipe and install it into the scene, replacing whatever ecology the "
        "terrain had. This is the same path as the Generate World button. Reports what was placed, "
        "which is the answer worth reading: a recipe whose library has nothing the weights ask for "
        "composes successfully and puts nothing in the world.",
        schema::object({{"recipe", schema::string("Recipe name, as reported by world.list_recipes")}}),
        needs(mutatingDestructive(), {"read"}),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string name = args.value("recipe", std::string{});
            if (name.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "no recipe named");
            }
            std::error_code ec;
            std::filesystem::path file;
            for (const std::filesystem::path& root : ctx.paths().walkRoots()) {
                if (!std::filesystem::is_directory(root, ec)) {
                    continue;
                }
                for (const auto& entry : std::filesystem::recursive_directory_iterator(
                         root, std::filesystem::directory_options::skip_permission_denied, ec)) {
                    if (entry.is_regular_file(ec) &&
                        entry.path().filename().string() == name + ".recipe.json") {
                        file = entry.path();
                        break;
                    }
                }
                if (!file.empty()) {
                    break;
                }
            }
            if (file.empty()) {
                return ToolResult::failure(ToolErrorCode::NotFound,
                                           fmt::format("no recipe called '{}'", name),
                                           "world.list_recipes reports what is reachable");
            }
            if (auto refused = api::refusedRecipeFiles(file, ctx.paths())) {
                return ToolResult::failure(std::move(*refused));
            }
            auto world = app::composeFromRecipeFile(file);
            if (!world) {
                return ToolResult::failure(ToolErrorCode::Unavailable, world.error().message);
            }
            app::Engine& engine = ctx.engine();
            if (engine.composition() == nullptr) {
                engine.newComposition();
            }
            if (auto installed = app::installWorld(engine, *world); !installed) {
                return ToolResult::failure(ToolErrorCode::Unavailable, installed.error().message);
            }
            json out;
            out["recipe"] = name;
            out["world"] = world->recipe.world;
            out["seed"] = world->recipe.seed;
            out["extent"] = world->recipe.extent;
            out["assetsConsidered"] = world->assetsConsidered;
            out["layers"] = world->composed.layers.size();
            out["focalRegions"] = world->composed.plan.focal.size();
            out["voidRegions"] = world->composed.plan.voids.size();
            out["composeSeconds"] = world->composeSeconds;
            // Layers, not instances. Composing produces the *rule* for each scatter -- which asset,
            // which category, which biomes and slopes it may sit on -- and the instances themselves
            // only exist once the terrain is built from it. Reporting an instance count here would
            // be inventing a number this stage has not computed.
            json layers = json::array();
            for (const auto& layer : world->composed.layers) {
                layers.push_back(json{{"name", layer.name},
                                      {"asset", layer.asset},
                                      {"category", layer.category},
                                      {"maxSlope", layer.maxSlope}});
            }
            out["layerDetail"] = std::move(layers);
            // ADR-2405: it replaces the ecology wholesale, so it names the whole scene ("*" attributes every target).
            ctx.changes().note("*", fmt::format("world generated from recipe '{}'", name));
            if (world->composed.layers.empty()) {
                out["warning"] =
                    "the recipe composed but produced no layers: the library has nothing in the "
                    "categories the ecology weights ask for";
            }
            return ToolResult::ok(std::move(out),
                                  fmt::format("{} layer(s) from {} asset(s)",
                                              world->composed.layers.size(),
                                              world->assetsConsidered));
        });

    // ---- bringing media in ------------------------------------------------------------------------
    //
    // Reading a file the user points at is a different question from writing one, and it gets a
    // different answer: `ToolContext::paths()` (the session's PathPolicy, ADR-2153) bounds it to the
    // directories the session was given, with `..` and symlinks resolved *before* the containment test. Without that an import tool is
    // an arbitrary-file-read primitive handed to a language model.
    // ADR-2156: the catalogue walks the read roots and, when the session may read it, the open project's
    // folder -- write roots are readable, and a project in one has assets an agent must be able to list.
    // ADR-3442: `ownOnly` stays in that folder. Another root may be one macOS asks about as soon as it is listed (the
    // person's own session reads the Desktop and Downloads).
    // ADR-3452: the walk itself needs no engine, so it is handed back as a function: what the host thread is asked for
    // (the roots, the project's folder, the access rules) is taken here, and it may be run on any thread.
    const auto catalogPlan = [](const ToolContext& ctx, bool ownOnly = false) {
        std::vector<std::filesystem::path> roots;
        if (!ownOnly) {
            roots = ctx.paths().permissions().readRoots;
        }
        const std::filesystem::path folder = ctx.paths().projectFolder();
        if (!folder.empty() && ctx.paths().forRead(folder.string())) {
            // ADR-3457: in a folder that holds far more than this project, its own folders and the files it names.
            for (const std::filesystem::path& place : api::projectPlaces(folder)) {
                roots.push_back(place);
            }
            if (api::sharedPlace(folder)) {
                for (const std::filesystem::path& file : ctx.engine().referencedFiles()) {
                    if (ai::pathWithin(file, folder)) {
                        roots.push_back(file);
                    }
                }
            }
        }
        static_cast<void>(ctx.paths().readableFolders()); // asked for on this thread, once
        return [roots = std::move(roots), folder, paths = ctx.paths()](bool* cut) {
            auto found = assets::catalogAssets(roots, folder, 2000, cut);
            if (found && paths.hasReadableFolders()) {
                std::erase_if(*found, [&](const assets::AssetRecord& a) {
                    return a.source != assets::AssetSource::Project && paths.closed(a.path);
                });
            }
            return found;
        };
    };
    const auto catalogFor = [catalogPlan](const ToolContext& ctx, bool* cut, bool ownOnly = false) {
        return catalogPlan(ctx, ownOnly)(cut);
    };
    const auto recordJson = [](const assets::AssetRecord& asset) {
        return json{{"id", asset.id}, {"name", asset.name}, {"type", asset.type},
                    {"source", assets::assetSourceName(asset.source)},
                    {"path", asset.path.string()}, {"tags", asset.tags}};
    };
    add(registry, "asset.list", "List available assets",
        "List the assets visible to this session. A project asset's id is asset://project/<type>/<file>.<ext> "
        "(the id asset.import returns); anything else is named by its absolute path. Every tool that takes an "
        "asset accepts either. `source` keeps only the open project's own files (project) or the files outside it "
        "in the folders this session may read (builtin), before the limit is applied. A page holds what fits one "
        "reply: when `nextOffset` is a number, pass it as `offset` for the next page.",
        schema::object({{"query", schema::string("Optional name, ID or type search")},
                        {"source", schema::string("Only assets from here: project, builtin or external",
                                                  {"project", "builtin", "external"})},
                        {"limit", schema::integer("Maximum results (default 40; at most 200, or 5000 with source project)", 1,
                                                  kMaxProjectAssets)},
                        {"offset", schema::integer("Skip this many matches (a previous page's nextOffset)", 0)}}),
        needs(readOnly(), {"read"}),
        [catalogPlan, recordJson](const json& args, ToolContext& ctx) -> ToolResult {
            const auto walk = catalogPlan(ctx, args.value("source", std::string{}) == "project");
            const auto rest = [walk, recordJson, args]() -> ToolResult {
                bool cut = false;
                auto catalog = walk(&cut);
                if (!catalog) return ToolResult::failure(ToolErrorCode::Unavailable, catalog.error().message);
                // ADR-2667: filter by source BEFORE the limit, so a project's own files are never cut off by the
                // thousands of other assets listed ahead of them.
                if (const std::string source = args.value("source", std::string{}); !source.empty()) {
                    std::erase_if(*catalog, [&](const assets::AssetRecord& a) {
                        return source != assets::assetSourceName(a.source);
                    });
                }
                const std::size_t limit = args.value("source", std::string{}) == "project"
                                              ? static_cast<std::size_t>(std::clamp(args.value("limit", 200.0), 1.0,
                                                                                    static_cast<double>(kMaxProjectAssets)))
                                              : limitOf(args);
                const auto found = assets::searchAssets(*catalog, args.value("query", std::string{}),
                                                        std::numeric_limits<std::size_t>::max());
                std::vector<json> records;
                records.reserve(found.size());
                for (const auto& asset : found) {
                    records.push_back(recordJson(asset));
                }
                const std::size_t offset = offsetOf(args);
                Page page = pageOf(records, offset, limit);
                const std::size_t sent = page.items.size();
                return ToolResult::ok(json{{"assets", std::move(page.items)},
                                           {"totalVisible", catalog->size()},
                                           {"matches", found.size()},
                                           {"offset", offset},
                                           {"cut", cut},
                                           {"nextOffset", page.next ? json(*page.next) : json(nullptr)}},
                                      (page.next ? fmt::format("{} of {} matching asset(s) from {}; more from offset {}", sent,
                                                               found.size(), offset, *page.next)
                                                 : fmt::format("{} asset(s) visible", sent)) +
                                          (cut ? "; the listing was cut: there are more files than it holds" : ""));
            };
            // On the caller's thread when it can be: a project's renders are thousands of files, and this thread draws.
            return ctx.finishElsewhere(rest) ? ToolResult::ok(json::object(), "") : rest();
        });

    add(registry, "asset.search", "Search available assets",
        "Search the assets visible to this session by id, name or type (ids as asset.list reports them). A page holds "
        "what fits one reply: when `nextOffset` is a number, pass it as `offset` for the next page.",
        schema::object({{"query", schema::string("Name, ID or type search")},
                        {"limit", schema::integer("Maximum results (default 40)", 1, kMaxLimit)},
                        {"offset", schema::integer("Skip this many matches (a previous page's nextOffset)", 0)}}),
        needs(readOnly(), {"read"}),
        [catalogFor, recordJson](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string query = args.value("query", std::string{});
            if (query.empty()) return ToolResult::failure(ToolErrorCode::InvalidArguments, "query must not be empty");
            bool cut = false;
            const auto catalog = catalogFor(ctx, &cut);
            if (!catalog) return ToolResult::failure(ToolErrorCode::Unavailable, catalog.error().message);
            const auto found = assets::searchAssets(*catalog, query, std::numeric_limits<std::size_t>::max());
            std::vector<json> records;
            records.reserve(found.size());
            for (const auto& asset : found) {
                records.push_back(recordJson(asset));
            }
            const std::size_t offset = offsetOf(args);
            Page page = pageOf(records, offset, limitOf(args));
            const std::size_t sent = page.items.size();
            return ToolResult::ok(json{{"assets", std::move(page.items)},
                                       {"matches", found.size()},
                                       {"offset", offset},
                                       {"cut", cut},
                                       {"nextOffset", page.next ? json(*page.next) : json(nullptr)}},
                                  (page.next ? fmt::format("{} of {} matching asset(s) from {}; more from offset {}", sent,
                                                           found.size(), offset, *page.next)
                                             : fmt::format("{} matching asset(s)", sent)) +
                                      (cut ? "; the listing was cut: there are more files than it holds" : ""));
        });

    addContract(registry, "asset.get", "Get asset metadata",
        "One asset, by its asset://project/ id or by a path (a relative path resolves against the open project's "
        "folder): its id, ownership, type, path and tags, and for a project asset its manifest entry -- size, "
        "sha256, where it came from and what the engine's import found.",
        schema::object({{"id", schema::string("An asset://project/ id, or a file path")}}, {"id"}),
        needs(readOnly(), {"read"}),
        schema::object({{"id", schema::string("asset://project/... for a project asset, else the absolute path")},
                        {"name", schema::string("File stem")},
                        {"type", schema::string("model, environment, texture, audio or scene")},
                        {"source", schema::string("project, builtin or external", {"project", "builtin", "external"})},
                        {"path", schema::string("Absolute path")},
                        {"tags", schema::array(schema::string("tag"), "Tags")},
                        {"manifest", anything("The project manifest's entry {size, sha256, source, import}, or null")},
                        {"drift", anything("A project asset against its manifest entry, by size only (it never hashes): none, "
                                           "size (the file changed), missing, or unlisted (no entry); null for any other asset")},
                        {"file", anything("{exists, size, modified (UTC, ISO 8601)} from one stat of the file")},
                        {"kind", schema::string("The type, as `type` says it (model, environment, texture, audio, scene)")},
                        {"decodable", anything("This build has a decoder for the file: false for a .webp or .m4a, and for an "
                                               "image or audio file whose header will not parse; null for a scene")},
                        {"header", anything("The cheap tier, read without decoding. texture/environment: {width, height, "
                                            "channels, bitDepth (8, 16, 32), hdr, container, exr?}; audio: {sampleRate, "
                                            "channels, nativeFormat, declaredFrames, declaredSeconds}; model: {container, "
                                            "generator, version, extensionsUsed, extensionsRequired}; null when there is "
                                            "none or it did not parse")},
                        {"headerError", schema::string("Why `header` is null, when the file would not parse")},
                        {"preview", anything("{cached, path} for a project asset whose thumbnail (asset.preview) is already "
                                             "cached by content hash; null when it is not (nothing is generated here)")}},
                       {"id", "name", "type", "source", "path", "tags"}, true), // `manifest` is null for a non-project asset, and the validator reads null as absent
        3,
        [recordJson](const json& args, ToolContext& ctx) -> ToolResult {
            // ADR-2173: the id or path is resolved and that one file classified; the catalogue is never walked. The
            // walk stopped at its record cap, so a real file in a busy read root (or a copied project) was NOT_FOUND.
            const std::string given = args.at("id").get<std::string>();
            const auto resolved = ctx.paths().forImport(given);
            if (!resolved) return ToolResult::failure(resolved.error());
            const std::filesystem::path folder = ctx.paths().projectFolder();
            std::optional<assets::AssetManifest> manifest;
            if (!folder.empty()) {
                if (auto read = assets::readManifest(folder)) manifest = std::move(*read);
            }
            auto record = assets::recordForFile(*resolved, folder, manifest ? &*manifest : nullptr);
            if (!record) {
                std::error_code ec;
                const bool exists = std::filesystem::is_regular_file(*resolved, ec);
                return ToolResult::failure(
                    exists ? ToolErrorCode::Unsupported : ToolErrorCode::NotFound,
                    exists ? fmt::format("'{}' is not a kind of asset this engine lists", given)
                           : fmt::format("there is no file at '{}'", given),
                    exists ? (assets::conversionAdvice(*resolved).empty()
                                  ? std::string("asset.list_importable lists what can be imported")
                                  : assets::conversionAdvice(*resolved))
                           : std::string("asset.list reports the assets visible here"),
                    json{{"path", given}, {"resolved", resolved->string()}});
            }
            // A file only the import tools may look at (ADR-3192) is somebody else's, not one that came with the app.
            if (record->source == assets::AssetSource::Builtin && !ctx.paths().forRead(resolved->string())) {
                record->source = assets::AssetSource::External;
            }
            json out = recordJson(*record);
            out["manifest"] = nullptr;
            if (record->source == assets::AssetSource::Project && manifest && record->id.starts_with("asset://project/")) {
                if (const auto* entry = manifest->findByPath("assets/" + record->id.substr(16))) {
                    out["manifest"] = json{{"size", entry->size}, {"sha256", entry->sha256},
                                           {"source", entry->source}, {"import", entry->import}};
                }
            }
            // ADR-2441: the cheap tier. One stat and one header read; nothing is decoded and nothing is hashed, so a
            // show may call this. (Everything that decodes is asset.inspect, a CPU job.)
            std::error_code statEc;
            const std::uint64_t size = std::filesystem::file_size(*resolved, statEc);
            json file{{"exists", !statEc}, {"size", statEc ? json(nullptr) : json(size)}, {"modified", nullptr}};
            if (!statEc) {
                const auto modified = std::filesystem::last_write_time(*resolved, statEc);
                if (!statEc) {
                    const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                        modified - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
                    const std::time_t t = std::chrono::system_clock::to_time_t(sys);
                    std::tm tm{};
                    gmtime_r(&t, &tm);
                    char buf[32];
                    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
                    file["modified"] = buf;
                }
            }
            out["file"] = std::move(file);
            out["kind"] = record->type;
            const assets::ProbeResult probe = assets::probeAsset(*resolved, record->type);
            out["decodable"] = record->type == "scene" ? json(nullptr) : json(probe.decodable);
            out["header"] = probe.header;
            if (!probe.headerError.empty()) out["headerError"] = probe.headerError;
            out["drift"] = nullptr;
            if (out["manifest"].is_object()) {
                const std::uint64_t listed = out["manifest"].at("size").get<std::uint64_t>();
                out["drift"] = statEc ? "missing" : (listed != size ? "size" : "none");
            } else if (record->source == assets::AssetSource::Project && record->id.starts_with("asset://project/")) {
                out["drift"] = "unlisted";
            }
            out["preview"] = nullptr;
            if (out["manifest"].is_object() && !folder.empty()) {
                const std::filesystem::path cached =
                    assets::findCachedPreview(folder / ".avgen" / "previews", out["manifest"].at("sha256").get<std::string>());
                if (!cached.empty()) out["preview"] = json{{"cached", true}, {"path", cached.string()}};
            }
            return ToolResult::ok(std::move(out), "asset metadata");
        });

    addContract(registry, "asset.import", "Import an asset into the project",
        "Copy a supported model, environment or texture into the open project's assets/<type>/ folder and "
        "record it in assets/manifest.json. `file` is any path this session may read (a relative path resolves "
        "against the open project's folder), which in Studio includes the person's readable folders and so their other "
        "projects: this is how to use a model from one. The original is never modified, moved or linked to. A .gltf goes into its own folder, "
        "assets/models/<stem>/, with its buffers and images at the relative paths its URIs name (a URI that leaves the "
        "glTF's folder is refused, and so is a file it names that this session may not read); a .glb that names files outside "
        "itself is laid out the same way. A texture or environment is decoded first and refused if it does not decode; "
        "`import` then reports {width, height, channels, bitDepth, hdr, container}. Returns the asset's id, "
        "asset://project/<type>/<file>.<ext>, which every asset-taking tool accepts; importing the same bytes "
        "again returns the existing file's id. Different bytes under a name the project already has are never "
        "written over it: refused with CONFLICT unless `ifExists: \"version\"`, which imports them beside it as "
        "<stem>-<n><ext> and reports `versionOf`. A model is loaded by the engine before the call succeeds, and "
        "`import` reports what it found (meshes, rigs, joints, clips, materials, triangles, bounds, warnings): "
        "a file that does not load is refused and nothing is left behind. `source` records where the file came "
        "from in the manifest.",
        schema::object({{"file", schema::string("Path to a reachable model, environment or texture")},
                        {"source", schema::object({{"file", schema::string("The file the client exported")},
                                                   {"tool", schema::string("The exporting tool, e.g. Blender")},
                                                   {"toolVersion", schema::string("Its version")},
                                                   {"exportProfile", schema::string("The export profile's name")},
                                                   {"exportSettingsSha256",
                                                    schema::string("SHA-256 of the export settings")}})},
                        {"notes", schema::string("Open faults and measured cost of this file, kept beside the copy (4 KB "
                                                 "of text). Without it, the notes beside the source file are copied")},
                        {"ifExists", schema::string("When the project already has a DIFFERENT file of this name: refuse "
                                                    "(the default) answers CONFLICT with both hashes and writes nothing; "
                                                    "version imports it as <stem>-<n><ext>, a new asset with its own id",
                                                    {"refuse", "version"})}},
                       {"file"}),
        withLive(needs(sessionWrite(), {"read", "write"}), LiveShow::Never, "an import changes the show's project"),
        schema::object({{"id", schema::string("asset://project/<type>/<file>.<ext>")},
                        {"source", schema::string("Always project", {"project"})},
                        {"type", schema::string("models, environments or textures")},
                        {"path", schema::string("The copy in the project, absolute")},
                        {"sha256", schema::string("SHA-256 of the file")},
                        {"size", schema::integer("Bytes")},
                        {"duplicate", schema::boolean("These bytes were already in the project; nothing was copied")},
                        {"copied", schema::array(schema::string("path"), "Files copied (the asset, then its glTF dependencies)")},
                        {"import", importSummarySchema()},
                        {"versionOf", anything("ifExists: version -- the id of the asset this one is a new version of; "
                                               "else null")},
                        {"notes", anything("What is recorded about the copy: {about, text}; absent when nothing is")}},
                       {"id", "source", "type", "path", "sha256", "size", "duplicate", "copied", "import"},
                       true),
        3,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string given = args.value("file", std::string{});
            if (given.empty()) return ToolResult::failure(ToolErrorCode::InvalidArguments, "no file named");
            const auto source = ctx.paths().forImport(given);
            if (!source) return ToolResult::failure(source.error());
            if (auto refused = ctx.paths().projectWriteRefusal()) return ToolResult::failure(std::move(*refused));
            std::error_code ec;
            if (!std::filesystem::is_regular_file(*source, ec)) {
                return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("'{}' is not a file", given));
            }
            const std::string type = importTypeFor(*source);
            if (type.empty()) {
                const std::string advice = assets::conversionAdvice(*source);
                return ToolResult::failure(ToolErrorCode::Unsupported,
                                           "supported asset types are glTF, GLB, HDR, EXR and common textures",
                                           advice.empty() ? std::string("import a .glb, .gltf, .hdr, .exr, .png, .jpg or .tga") : advice);
            }
            auto hash = sha256File(*source);
            if (!hash) return ToolResult::failure(ToolErrorCode::Unavailable, hash.error().message);
            const auto bytes = static_cast<std::uint64_t>(std::filesystem::file_size(*source, ec));
            const std::filesystem::path projectDir = ctx.paths().projectFolder();
            const auto assetRootChecked = ctx.paths().forWrite((projectDir / "assets" / type).string());
            if (!assetRootChecked) return ToolResult::failure(assetRootChecked.error());
            const std::filesystem::path assetRoot = *assetRootChecked;
            // What is to be recorded beside the copy, decided before anything is written.
            std::optional<std::string> notes;
            if (args.contains("notes")) {
                auto given_ = givenNotes(args.value("notes", std::string{}));
                if (!given_) return ToolResult::failure(std::move(given_.error()));
                notes = std::move(*given_);
            }
            std::optional<std::string> sourceNotes;
            if (const auto note = ctx.paths().forImport(assets::notesFileOf(*source).string())) {
                if (const auto read = assets::readNotes(*note); read && read->isText && !read->text.empty()) {
                    sourceNotes = read->text;
                }
            }
            const auto recorded = [&](const std::filesystem::path& copy, json& out) -> std::optional<ToolError> {
                std::error_code noteEc;
                const bool has = std::filesystem::exists(assets::notesFileOf(copy), noteEc);
                if (notes) {
                    if (auto failed = writeNotes(ctx, copy, *notes)) return failed;
                } else if (!has && sourceNotes) {
                    if (auto failed = writeNotes(ctx, copy, *sourceNotes)) return failed;
                }
                if (const auto now = assets::readNotes(assets::notesFileOf(copy))) {
                    out["notes"] = assets::notesAnswer(*now);
                }
                return std::nullopt;
            };
            // Read before anything is written: a manifest this build cannot read is refused, never overwritten.
            auto manifest = assets::readManifest(projectDir);
            if (!manifest) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, manifest.error().message,
                                           "repair or move assets/manifest.json, then import again");
            }
            const json clientSource = args.contains("source") ? args.at("source") : json(nullptr);
            const bool isModel = type == "models";
            std::filesystem::create_directories(assetRoot, ec);
            if (ec) return ToolResult::failure(ToolErrorCode::Unavailable, "cannot create project asset directory: " + ec.message());
            // ADR-2396: a .gltf imports into its own folder, models/<stem>/, and each buffer and image keeps the path
            // its URI names beneath it, so the loader finds them where the file says they are and two glTFs never
            // share (or overwrite) a sidecar. `dependencies` holds the source file, `dependencyRel` its URI path.
            std::vector<std::filesystem::path> dependencies;
            std::vector<std::filesystem::path> dependencyRel;
            if (isModel) {
                auto sidecars = api::gltfSidecars(*source, ctx.paths(), api::SidecarUse::Copy);
                if (!sidecars) return ToolResult::failure(sidecars.error());
                for (api::GltfSidecar& sidecar : *sidecars) {
                    dependencies.push_back(std::move(sidecar.file));
                    dependencyRel.push_back(std::move(sidecar.uri));
                }
            }
            // A GLB that names files outside itself is laid out as a .gltf is.
            const bool isGltf = source->extension() == ".gltf" || !dependencies.empty();
            // A texture or environment is decoded by the engine's own decoder before anything is written: a file
            // that does not decode is refused, never given an id.
            json mediaFacts = nullptr;
            if (type == "textures" || type == "environments") {
                const auto facts = assets::probeImage(*source);
                if (!facts) {
                    return ToolResult::failure(ToolErrorCode::Unsupported,
                                               fmt::format("'{}' does not decode: {}", source->filename().string(),
                                                           facts.error().message),
                                               "nothing was imported; export it as PNG, JPEG or TGA (textures), or "
                                               "HDR or EXR (environments)");
                }
                if (type == "environments" && !facts->hdr) {
                    return ToolResult::failure(ToolErrorCode::Unsupported,
                                               fmt::format("'{}' is not a float environment", source->filename().string()),
                                               "an environment is a Radiance HDR or an EXR");
                }
                mediaFacts = json{{"width", facts->width},   {"height", facts->height},
                                  {"channels", facts->channels}, {"bitDepth", facts->bitDepth},
                                  {"hdr", facts->hdr},       {"container", facts->container}};
            }
            // The manifest is rewritten whole (always version 2, a v1 file's ids corrected); its previous bytes
            // go to the compensation log so a rollback puts them back.
            const auto writeManifest = [&](const assets::AssetManifest& m) {
                return writeProjectManifest(ctx, projectDir, m);
            };
            const auto relativeToProject = [&](const std::filesystem::path& file) {
                return file.lexically_relative(projectDir).generic_string();
            };
            // The same bytes already in the project: its id, in the same form, and no copy.
            for (const auto& entry : std::filesystem::recursive_directory_iterator(projectDir / "assets",
                                                                                     std::filesystem::directory_options::skip_permission_denied, ec)) {
                if (!entry.is_regular_file(ec)) continue;
                // ADR-2208 (113's read, 4): never read through a link the session may not read
                if (entry.is_symlink(ec) && !ctx.paths().forRead(entry.path().string())) continue;
                const std::string filename = entry.path().filename().string();
                if (filename == "manifest.json" || filename.starts_with(".")) continue;
                auto existing = sha256File(entry.path());
                if (!existing || *existing != *hash) continue;
                // The same .gltf over different sidecars is a different asset.
                bool sidecarsMatch = true;
                for (std::size_t i = 0; isGltf && i < dependencies.size(); ++i) {
                    const std::filesystem::path beside = entry.path().parent_path() / dependencyRel[i];
                    if (!std::filesystem::is_regular_file(beside, ec) || !api::sameBytes(dependencies[i], beside)) {
                        sidecarsMatch = false;
                    }
                }
                if (!sidecarsMatch) continue;
                const std::string id = ctx.paths().assetIdFor(entry.path());
                if (id.empty()) continue;
                // The project now depends on a file another import made: a rollback of that import must
                // not delete it from under this one (api/compensation.hpp, rule 3).
                ctx.noteUsedFile(entry.path());
                const std::string rel = relativeToProject(entry.path());
                const assets::ManifestEntry* known = manifest->findByPath(rel);
                json summary = known != nullptr ? known->import : json(nullptr);
                if (!isModel && summary.is_null()) summary = mediaFacts;
                if (known == nullptr || manifest->corrected || (known->source.is_null() && !clientSource.is_null())) {
                    if (isModel && summary.is_null()) {
                        auto s = summariseModel(entry.path(), projectDir);
                        if (!s) return ToolResult::failure(ToolErrorCode::Unsupported, "the model does not load: " + s.error().message);
                        summary = std::move(*s);
                    }
                    assets::ManifestEntry e;
                    e.id = id;
                    e.type = std::filesystem::path(rel).parent_path().filename().string();
                    e.path = rel;
                    e.size = static_cast<std::uint64_t>(std::filesystem::file_size(entry.path(), ec));
                    e.sha256 = *hash;
                    e.source = known != nullptr && !known->source.is_null() ? known->source : clientSource;
                    e.import = summary;
                    if (known != nullptr && known->extra.is_object() && known->extra.contains("importedBy")) {
                        e.extra["importedBy"] = known->extra.at("importedBy"); // the first import's actor stands
                    } else if (!ctx.actor().is_null()) {
                        e.extra["importedBy"] = ctx.actor();
                    }
                    manifest->upsert(std::move(e));
                    if (auto failed = writeManifest(*manifest)) return std::move(*failed);
                }
                json already{{"id", id}, {"source", "project"}, {"type", type},
                             {"path", entry.path().string()}, {"sha256", *hash},
                             {"size", static_cast<std::uint64_t>(std::filesystem::file_size(entry.path(), ec))},
                             {"duplicate", true}, {"copied", json::array()}, {"import", summary},
                             {"versionOf", nullptr}};
                if (auto failed = recorded(entry.path(), already)) return ToolResult::failure(std::move(*failed));
                return ToolResult::ok(std::move(already), "asset already imported");
            }
            const auto copyInto = [&](const std::filesystem::path& from, const std::filesystem::path& to) {
                return copyIntoProject(ctx, from, to, ec);
            };
            // ADR-2173: a different file under a name the project already has is never written over it. The same bytes
            // were answered above as a duplicate, so a file at `target` now holds other bytes: refused by default, or
            // with `ifExists: "version"` imported beside it as <stem>-<n><ext>, a new asset with its own id. Nodes built
            // from the old id keep the old bytes until they are pointed at the new one.
            // A .gltf lives in models/<stem>/ (its sidecars beside it at their URI paths); anything else is one file
            // in its type's folder. A different file already under the name is refused, or with `ifExists:
            // "version"` imported beside it as <stem>-<n>.
            const std::filesystem::path stemFolder = isGltf ? assetRoot / source->stem() : assetRoot;
            std::filesystem::path target = stemFolder / source->filename();
            std::filesystem::path targetFolder = stemFolder; // the folder the glTF's sidecars hang from
            json versionOf = nullptr;
            if (auto refused = refusedPlace(ctx, {target})) {
                return ToolResult::failure(std::move(*refused));
            }
            const std::filesystem::path occupied = isGltf ? stemFolder : target;
            // A folder a failed import left empty (the log removes files, not folders) is not an earlier import.
            const auto holdsFiles = [](const std::filesystem::path& dir) {
                std::error_code e;
                for (const auto& f : std::filesystem::recursive_directory_iterator(dir, e)) {
                    if (f.is_regular_file(e)) return true;
                }
                return false;
            };
            if (isGltf ? holdsFiles(occupied) : std::filesystem::exists(occupied, ec)) {
                const std::string existingId = ctx.paths().assetIdFor(target);
                if (args.value("ifExists", std::string("refuse")) != "version") {
                    auto existingHash = std::filesystem::is_regular_file(target, ec) ? sha256File(target)
                                                                                      : Result<std::string>(std::string{});
                    return ToolResult::failure(
                        ToolErrorCode::Conflict,
                        fmt::format("the project already has a different '{}' ({})",
                                    isGltf ? source->stem().string() : source->filename().string(), existingId),
                        "pass ifExists: \"version\" to import it as a new asset beside the old one (its own id; nodes "
                        "keep the old bytes until a patch points them at the new id), or export it under another name",
                        json{{"field", "ifExists"},
                             {"id", existingId},
                             {"path", target.string()},
                             {"existingSha256", existingHash && !existingHash->empty() ? json(*existingHash) : json(nullptr)},
                             {"sha256", *hash}});
                }
                const std::string stem = source->stem().string();
                const std::string ext = source->extension().string();
                if (isGltf) {
                    std::filesystem::path folder = stemFolder;
                    for (int n = 2; holdsFiles(folder); ++n) {
                        folder = assetRoot / fmt::format("{}-{}", stem, n);
                    }
                    targetFolder = folder;
                    target = folder / source->filename();
                } else {
                    for (int n = 2; std::filesystem::exists(target, ec); ++n) {
                        target = assetRoot / fmt::format("{}-{}{}", stem, n, ext);
                    }
                }
                versionOf = existingId;
            }
            std::vector<std::filesystem::path> places{target, assets::manifestPath(projectDir)};
            for (const std::filesystem::path& rel : dependencyRel) {
                places.push_back(targetFolder / rel);
            }
            if (auto refused = refusedPlace(ctx, places)) {
                return ToolResult::failure(std::move(*refused));
            }
            if (isGltf) {
                std::filesystem::create_directories(targetFolder, ec);
                if (ec) return ToolResult::failure(ToolErrorCode::Unavailable, "cannot create " + targetFolder.string() + ": " + ec.message());
            }
            if (!copyInto(*source, target)) return ToolResult::failure(ToolErrorCode::Unavailable, "cannot copy asset: " + ec.message());
            std::vector<std::string> copied;
            copied.push_back(target.string());
            for (std::size_t i = 0; i < dependencies.size(); ++i) {
                const std::filesystem::path dependencyTarget = targetFolder / dependencyRel[i];
                std::filesystem::create_directories(dependencyTarget.parent_path(), ec);
                if (!copyInto(dependencies[i], dependencyTarget)) {
                    return ToolResult::failure(ToolErrorCode::Unavailable, "cannot copy glTF dependency: " + ec.message());
                }
                copied.push_back(dependencyTarget.string());
            }
            // The copy, loaded by the engine's own loader, is the import's proof: a model that does not load
            // from where the project will load it fails the call, and the log removes the copies.
            json summary = mediaFacts;
            if (isModel) {
                auto s = summariseModel(target, projectDir);
                if (!s) {
                    return ToolResult::failure(ToolErrorCode::Unsupported, "the model does not load: " + s.error().message,
                                               "check the file opens in a glTF viewer; nothing was kept");
                }
                summary = std::move(*s);
            }
            const std::string id = ctx.paths().assetIdFor(target);
            if (id.empty()) {
                return ToolResult::failure(ToolErrorCode::Internal,
                                           fmt::format("'{}' has no asset id under '{}'", target.string(), projectDir.string()));
            }
            assets::ManifestEntry e;
            e.id = id;
            e.type = type;
            e.path = relativeToProject(target);
            e.size = bytes;
            e.sha256 = *hash;
            e.source = clientSource;
            e.import = summary;
            // ADR-2405: who imported this version. The manifest keeps keys it does not read, so it survives a re-save.
            if (!ctx.actor().is_null()) {
                e.extra["importedBy"] = ctx.actor();
            }
            manifest->upsert(std::move(e));
            if (auto failed = writeManifest(*manifest)) return std::move(*failed);
            json imported{{"id", id}, {"source", "project"}, {"type", type},
                          {"path", target.string()}, {"sha256", *hash}, {"size", bytes},
                          {"duplicate", false}, {"copied", copied}, {"import", summary},
                          {"versionOf", versionOf}};
            if (auto failed = recorded(target, imported)) return ToolResult::failure(std::move(*failed));
            return ToolResult::ok(std::move(imported),
                                  versionOf.is_null() ? std::string("asset imported into project")
                                                      : fmt::format("imported as a new version of {}",
                                                                    versionOf.get<std::string>()));
        });

    addContract(registry, "asset.set_notes", "Record what is known about an asset",
        "Set the notes kept beside an asset file of the open project: its open faults and measured cost, so whoever "
        "uses it next does not take it for finished. asset.inspect returns them, asset.import and Save As carry them. "
        "Plain text, at most 4 KB; it replaces what was there, which is returned as `previous`; empty text takes the "
        "notes away. Only for files in this project: another project's model is imported first.",
        schema::object({{"id", schema::string("The asset://project/ id, or the path of a file in the open project")},
                        {"notes", schema::string("The whole note")}},
                       {"id", "notes"}),
        withLive(needs(sessionWrite(), {"read", "write"}), LiveShow::Never, "it writes into the show's project"),
        schema::object({{"id", schema::string("As given")},
                        {"path", schema::string("The notes file, absolute")},
                        {"previous", anything("The text that was there, or null")}},
                       {"id", "path", "previous"}, true),
        4,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string given = args.value("id", std::string{});
            const auto file = ctx.paths().forRead(given);
            if (!file) return ToolResult::failure(file.error());
            std::error_code ec;
            const std::filesystem::path folder = ctx.paths().projectFolder();
            if (folder.empty() || !api::pathInside(*file, folder) || !std::filesystem::is_regular_file(*file, ec) ||
                importTypeFor(*file).empty()) {
                return ToolResult::failure(
                    ToolErrorCode::PermissionDenied,
                    fmt::format("'{}' is not a model, texture or environment in the open project", given),
                    "asset.import it first: notes are written only inside the project", json{{"field", "id"}});
            }
            if (auto refused = ctx.paths().projectWriteRefusal()) return ToolResult::failure(std::move(*refused));
            auto text = givenNotes(args.value("notes", std::string{}));
            if (!text) return ToolResult::failure(std::move(text.error()));
            json previous = nullptr;
            if (const auto was = assets::readNotes(assets::notesFileOf(*file)); was && was->isText) {
                previous = was->text;
            }
            if (auto failed = writeNotes(ctx, *file, *text)) return ToolResult::failure(std::move(*failed));
            return ToolResult::ok(json{{"id", given}, {"path", assets::notesFileOf(*file).string()},
                                       {"previous", std::move(previous)}},
                                  text->empty() ? "notes removed" : "notes recorded");
        });

    add(registry, "asset.list_importable", "List importable media",
        "Audio, glTF scenes and HDR environments the session can reach, by path. Use this to find a "
        "file rather than guessing where it lives -- a path outside the folders this session was "
        "given is refused, and guessing produces that refusal rather than a file. Without `folder` it looks in the open "
        "project and the session's own read roots (`searched`). The person's readable folders can be large, so they are "
        "named in `readableFolders` and looked through only when you pass one, or a folder inside one, as `folder`: "
        "another project's folder, for example. With `folder` the answer also names the folders directly in it. "
        "`findFolder` finds folders by name in the project, the read roots and the readable folders (or under "
        "`folder`), treating spaces, underscores, hyphens and case as the same: use it before saying a folder the "
        "person named is not there, since a file pattern search never lists folders. `truncated` says there was more: "
        "name a folder further down.",
        schema::object({{"kind", schema::string("audio, scene or environment; omit for all")},
                        {"folder", schema::string("Only this folder and what is under it: one in the project, a read root "
                                                  "or a readable folder")},
                        {"findFolder", schema::string("A folder's name, or part of it: the answer is the matching "
                                                      "`folders`, and no files")},
                        {"limit", schema::integer("Maximum results (default 40)", 1, kMaxLimit)}}),
        needs(readOnly(), {"read"}),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string kind = args.value("kind", std::string{});
            const std::string named = args.value("folder", std::string{});
            const std::size_t limit = limitOf(args);
            const auto wanted = [&kind](const std::string& ext) {
                const bool audio = isAudioExtension(ext);
                const bool scene = ext == ".gltf" || ext == ".glb";
                const bool env = ext == ".hdr";
                if (kind.empty()) return audio || scene || env;
                if (kind == "audio") return audio;
                if (kind == "scene") return scene;
                if (kind == "environment") return env;
                return false;
            };
            json found = json::array();
            std::error_code ec;
            std::vector<std::filesystem::path> searched;
            if (named.empty()) {
                searched = ctx.paths().walkRoots();
            } else {
                const auto folder = ctx.paths().forImport(named);
                if (!folder) {
                    return ToolResult::failure(folder.error());
                }
                if (!std::filesystem::is_directory(*folder, ec)) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a folder", named),
                                               "pass a folder; asset.inspect describes one file", json{{"field", "folder"}});
                }
                searched.push_back(*folder);
            }
            if (const std::string wantedName = args.value("findFolder", std::string{}); !wantedName.empty()) {
                if (named.empty()) {
                    for (const auto& r : ctx.paths().readableFolders()) {
                        searched.push_back(r);
                    }
                }
                return findFolders(ctx, searched, wantedName, limit);
            }
            // A named folder may be a whole disk of projects: the walk stops after this many entries and says so.
            constexpr std::size_t kMaxVisited = 50'000;
            std::size_t visited = 0;
            bool truncated = false;
            for (const std::filesystem::path& root : searched) {
                if (truncated || !std::filesystem::is_directory(root, ec)) {
                    continue;
                }
                auto it = std::filesystem::recursive_directory_iterator(
                    root, std::filesystem::directory_options::skip_permission_denied, ec);
                for (const auto end = std::filesystem::recursive_directory_iterator(); !ec && it != end; it.increment(ec)) {
                    const auto& entry = *it;
                    if (!named.empty()) {
                        if (++visited > kMaxVisited) {
                            truncated = true;
                            break;
                        }
                        std::error_code dirEc;
                        if (entry.is_directory(dirEc) && entry.path().filename().string().starts_with(".")) {
                            it.disable_recursion_pending(); // caches and version control, never media
                            continue;
                        }
                    }
                    std::error_code fileEc;
                    if (!entry.is_regular_file(fileEc)) {
                        continue;
                    }
                    std::string ext = entry.path().extension().string();
                    std::transform(ext.begin(), ext.end(), ext.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (!wanted(ext)) {
                        continue;
                    }
                    // In Studio only what could be imported is named: never a link out, or a file in a closed place.
                    if (ctx.paths().hasReadableFolders() && !ctx.paths().forImport(entry.path().string())) {
                        continue;
                    }
                    if (found.size() >= limit) {
                        truncated = true;
                        break;
                    }
                    found.push_back(json{{"file", entry.path().string()},
                                         {"name", entry.path().filename().string()},
                                         {"kind", ext == ".hdr" ? "environment"
                                                                : (ext == ".gltf" || ext == ".glb" ? "scene"
                                                                                                   : "audio")}});
                }
            }
            const auto count = found.size();
            json roots = json::array();
            for (const auto& r : searched) {
                roots.push_back(r.string());
            }
            json out{{"files", std::move(found)}, {"searched", std::move(roots)}, {"truncated", truncated}};
            if (!named.empty()) {
                json inside = json::array();
                for (const std::filesystem::path& child : foldersIn(ctx, searched.front())) {
                    if (inside.size() >= kMaxLimit) {
                        break;
                    }
                    inside.push_back(child.string());
                }
                out["folders"] = std::move(inside);
            }
            if (ctx.paths().hasReadableFolders()) {
                json folders = json::array();
                for (const auto& f : ctx.paths().readableFolders()) {
                    folders.push_back(f.string());
                }
                out["readableFolders"] = std::move(folders);
            }
            return ToolResult::ok(std::move(out), truncated ? fmt::format("{} file(s), and more not listed", count)
                                                            : fmt::format("{} file(s)", count));
        });

    add(registry, "asset.import_audio", "Import audio",
        "Copy an audio file into the open project and make it the session's track, then analyze it. "
        "Copied rather than referenced on purpose: a project that points at a file on somebody's "
        "desktop stops working the day that file moves, and the project format stores a relative "
        "path and a hash precisely so it does not have to. Reports the duration, rate and channel "
        "count read back from the decoder, because an import that silently decoded nothing is the "
        "failure worth catching. One undoable edit (assets.audio): an undo or a rollback puts the previous track back, "
        "so a copy never overwrites a file -- the same bytes already in the project's audio folder are the track, and "
        "different bytes under the same name go beside it as <name>-2.<ext>." AVGEN_SOUND_IMPORT_TOOL_RULE,
        schema::object({{"file", schema::string("Path to the audio file, as reported by "
                                                "asset.list_importable")}}),
        projectAudio(false, "it replaces what the audience is hearing"),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string given = args.value("file", std::string{});
            if (given.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "no file named");
            }
            const auto resolved = ctx.paths().forImport(given);
            if (!resolved) {
                return ToolResult::failure(resolved.error());
            }
            std::error_code ec;
            if (!std::filesystem::is_regular_file(*resolved, ec)) {
                return ToolResult::failure(ToolErrorCode::NotFound,
                                           fmt::format("'{}' is not a file", resolved->string()));
            }
            app::Engine& engine = ctx.engine();
            if (engine.projectPath().empty()) {
                return ToolResult::failure(
                    ToolErrorCode::FailedPrecondition,
                    "this session has no project to import into",
                    "use project.create first: the copy goes beside the project file, and without "
                    "one there is nowhere for it to live");
            }
            if (auto refused = ctx.paths().projectWriteRefusal()) {
                return ToolResult::failure(std::move(*refused));
            }
            const auto audioDir = ctx.paths().forWrite((ctx.paths().projectFolder() / "audio").string());
            if (!audioDir) {
                return ToolResult::failure(audioDir.error());
            }
            std::filesystem::create_directories(*audioDir, ec);
            // ADR-2431: a copy is never written over another file, so an undo that puts the previous track back finds
            // it as it was. The same bytes already there are the track (nothing is copied); different bytes under
            // the name go beside it as <stem>-<n><ext>.
            const auto sourceHash = sha256File(*resolved);
            if (!sourceHash) {
                return ToolResult::failure(ToolErrorCode::Unavailable, sourceHash.error().message);
            }
            std::filesystem::path target = *audioDir / resolved->filename();
            bool reuse = false;
            for (int n = 2; std::filesystem::exists(target, ec); ++n) {
                const auto existing = sha256File(target);
                if (existing && *existing == *sourceHash) {
                    reuse = true;
                    break;
                }
                target = *audioDir / fmt::format("{}-{}{}", resolved->stem().string(), n, resolved->extension().string());
            }
            if (reuse) {
                ctx.noteUsedFile(target); // a rollback of the import that made it must not delete it
            } else {
                // 113's final read (1): an exclusive temp and a rename -- a link planted at <project>/audio/<name> is
                // replaced, never written through.
                if (auto copied = api::copyFileAtomic(*resolved, target); !copied) {
                    return ToolResult::failure(ToolErrorCode::Unavailable,
                                               fmt::format("cannot copy into the project: {}", copied.error().message));
                }
                // A failed decode below is a failed call, so the session's compensation log removes the copy.
                ctx.noteCreatedFile(target);
            }
            const auto duration = engine.loadAudio(target);
            if (!duration) {
                return ToolResult::failure(ToolErrorCode::Unsupported, duration.error().message,
                                           "the file was copied in and removed again; nothing in the "
                                           "project points at it");
            }
            json out;
            out["file"] = target.string();
            out["source"] = resolved->string();
            out["duplicate"] = reuse;
            out["durationSeconds"] = *duration;
            if (const auto file = engine.audioFile(); file != nullptr) {
                out["sampleRate"] = file->sampleRate();
                out["channels"] = file->channels();
                out["frames"] = file->frameCount();
            }
            out["analyzed"] = engine.track() != nullptr || engine.songSetAside();
            if (engine.songSetAside()) {
                out["songNotInUse"] = songNotInUse(engine);
            }
            if (engine.track() != nullptr) {
                out["beatCount"] = engine.track()->beats().beatTimes.size();
            }
            return ToolResult::ok(std::move(out),
                                  fmt::format("imported {} ({:.1f} s)",
                                              target.filename().string(), *duration));
        });

    // ---- authoring the piece ----------------------------------------------------------------------
    //
    // `sequence.get_state` reads the piece; these three write it. Each edits `Engine::sequence()`
    // and then re-installs, because a sequence is a *value* and installing is what turns it into
    // timeline tracks and overlay layers. Re-installing is safe to do on every edit: it is
    // idempotent by design -- every track and layer the previous install owned is replaced, never
    // stacked -- which is what makes a per-edit bake the right shape here rather than a separate
    // "commit" the assistant could forget.
    //
    // Each reports the install's `unresolved` list. A track whose target parameter does not exist
    // evaluates and writes nothing, which looks exactly like a scene that is not reacting, and it
    // is the one kind of problem that must never be left to the log alone.
    add(registry, "sequence.add_marker", "Add a marker",
        "Put a section or cue marker on the piece. Sections are the song's structure -- INTRO, "
        "VERSE, CHORUS -- and are what a shot is placed against; cues are a point an author wants "
        "to find again. Beat markers are not authored here: they come from the analysis.",
        schema::object({{"time", schema::number("Seconds from the start of the piece")},
                        {"name", schema::string("What this moment is, e.g. CHORUS")},
                        {"kind", schema::string("section (default) or cue")}}),
        as(mutating(), ExecutionClass::Rebind),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            if (!args.contains("time") || !args.at("time").is_number()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "a marker needs a time");
            }
            const std::string name = args.value("name", std::string{});
            if (name.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "a marker needs a name");
            }
            const std::string kindName = args.value("kind", std::string("section"));
            const auto kind = seq::markerKindFromName(kindName);
            if (!kind || *kind == seq::MarkerKind::Beat) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           fmt::format("'{}' is not a marker an author sets", kindName),
                                           "use section or cue; beat markers come from the analysis");
            }
            app::Engine& engine = ctx.engine();
            seq::Marker marker;
            marker.timeSeconds = std::max(args.at("time").get<double>(), 0.0);
            marker.name = name;
            marker.kind = *kind;
            engine.sequence().markers.push_back(marker);
            std::stable_sort(engine.sequence().markers.begin(), engine.sequence().markers.end(),
                             [](const seq::Marker& a, const seq::Marker& b) {
                                 return a.timeSeconds < b.timeSeconds;
                             });
            const auto report = engine.installSequence();
            if (!report) {
                return ToolResult::failure(ToolErrorCode::Unavailable, report.error().message);
            }
            ctx.changes().note("sequence/markers/" + marker.name, fmt::format("at {:.2f}s", marker.timeSeconds)); // ADR-2405
            return ToolResult::ok(json{{"name", marker.name},
                                       {"timeSeconds", marker.timeSeconds},
                                       {"kind", seq::markerKindName(marker.kind)},
                                       {"markers", engine.sequence().markers.size()}},
                                  fmt::format("marker '{}' at {:.2f}s", marker.name, marker.timeSeconds));
        });

    add(registry, "sequence.add_shot", "Add a shot",
        "Add a shot to the piece: a span of time with one visual setup. `scene` names a scene slot "
        "the sequence already has; leaving it empty inherits the previous shot's. The camera is "
        "left to inherit unless a preset is named, because a shot with no camera holds the last "
        "one, which is what a cut between two angles of the same setup means.",
        schema::object({{"name", schema::string("Shot name")},
                        {"start", schema::number("Seconds from the start of the piece")},
                        {"duration", schema::number("Seconds (default 8)")},
                        {"scene", schema::string("Scene slot id; empty inherits the previous shot's")}}),
        as(mutating(), ExecutionClass::Rebind),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string name = args.value("name", std::string{});
            if (name.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "a shot needs a name");
            }
            app::Engine& engine = ctx.engine();
            seq::Sequence& piece = engine.sequence();
            if (std::ranges::any_of(piece.shots, [&name](const seq::Shot& s) { return s.name == name; })) {
                return ToolResult::failure(ToolErrorCode::Conflict,
                                           fmt::format("a shot called '{}' already exists", name));
            }
            const std::string slot = args.value("scene", std::string{});
            if (!slot.empty() &&
                !std::ranges::any_of(piece.scenes,
                                     [&slot](const seq::SceneSlot& s) { return s.id == slot; })) {
                return ToolResult::failure(ToolErrorCode::NotFound,
                                           fmt::format("no scene slot called '{}'", slot),
                                           "sequence.get_state lists the slots this piece has");
            }
            seq::Shot shot;
            shot.name = name;
            shot.startSeconds = std::max(args.value("start", 0.0), 0.0);
            shot.durationSeconds = std::max(args.value("duration", 8.0), 0.05);
            shot.scene = slot;
            piece.shots.push_back(shot);
            std::stable_sort(piece.shots.begin(), piece.shots.end(),
                             [](const seq::Shot& a, const seq::Shot& b) {
                                 return a.startSeconds < b.startSeconds;
                             });
            const auto report = engine.installSequence();
            if (!report) {
                return ToolResult::failure(ToolErrorCode::Unavailable, report.error().message);
            }
            ctx.changes().note("sequence/shots/" + shot.name, fmt::format("at {:.2f}s", shot.startSeconds)); // ADR-2405
            json out{{"name", shot.name},
                     {"startSeconds", shot.startSeconds},
                     {"endSeconds", shot.endSeconds()},
                     {"scene", shot.scene},
                     {"shots", piece.shots.size()},
                     {"durationSeconds", piece.duration()}};
            if (!report->unresolved.empty()) {
                out["unresolved"] = report->unresolved;
                out["unresolvedNote"] = "these tracks name parameters this scene does not have; "
                                        "they animate nothing";
            }
            if (!report->warnings.empty()) {
                out["warnings"] = report->warnings;
            }
            return ToolResult::ok(std::move(out),
                                  fmt::format("shot '{}' at {:.2f}s", shot.name, shot.startSeconds));
        });

    add(registry, "sequence.add_overlay", "Add a text overlay",
        "Put timed text over the frame -- a title, a lyric line, a placeholder to fill in later. "
        "This is the 2D composition layer system (ADR-083) reached through the sequence, so the "
        "text is an overlay cue that becomes a real layer on install. document.patch {document: project} "
        "changes it afterwards, under /sequence/overlays (its words are `content`); overlay.text changes only words that are not in the sequence.",
        schema::object({{"text", schema::string("The line to show")},
                        {"start", schema::number("Seconds from the start of the piece")},
                        {"end", schema::number("Seconds; must be after start")},
                        {"id", schema::string("Stable id; derived from the text when omitted")},
                        {"style", schema::string("A named style the composition owns")}}),
        as(mutating(), ExecutionClass::Rebind),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string text = args.value("text", std::string{});
            if (text.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "an overlay needs text");
            }
            const double start = std::max(args.value("start", 0.0), 0.0);
            const double end = args.value("end", start + 3.0);
            if (!(end > start)) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           "an overlay must end after it starts");
            }
            app::Engine& engine = ctx.engine();
            seq::Sequence& piece = engine.sequence();
            seq::OverlayCue cue;
            cue.id = args.value("id", std::string{});
            if (cue.id.empty()) {
                cue.id = fmt::format("overlay-{}", piece.overlays.size() + 1);
            }
            if (std::ranges::any_of(piece.overlays,
                                    [&cue](const seq::OverlayCue& o) { return o.id == cue.id; })) {
                return ToolResult::failure(ToolErrorCode::Conflict,
                                           fmt::format("an overlay with id '{}' already exists", cue.id));
            }
            cue.kind = seq::OverlayKind::Text;
            cue.content = text;
            cue.style = args.value("style", std::string{});
            cue.startSeconds = start;
            cue.endSeconds = end;
            piece.overlays.push_back(cue);
            const auto report = engine.installSequence();
            if (!report) {
                return ToolResult::failure(ToolErrorCode::Unavailable, report.error().message);
            }
            ctx.changes().note("sequence/overlays/" + cue.id, fmt::format("{:.2f}-{:.2f}s", start, end)); // ADR-2405
            json out{{"id", cue.id},
                     {"text", cue.content},
                     {"startSeconds", cue.startSeconds},
                     {"endSeconds", cue.endSeconds},
                     {"overlays", piece.overlays.size()},
                     {"layersRealised", report->overlays.size()}};
            if (report->overlays.empty()) {
                out["warning"] = "the cue was added but became no layer: this session has no "
                                 "composition for it to live in";
            }
            return ToolResult::ok(std::move(out),
                                  fmt::format("overlay '{}' {:.2f}-{:.2f}s", cue.id, start, end));
        });

    // ---- entities and the fields that govern them -------------------------------------------------
    //
    // The engine has had all of this since ADR-088 and ADR-097 and none of it was reachable from a
    // prompt. §18 of the bootstrap brief asks for a "proximity influence prototype"; what exists is
    // the finished thing -- a field is a position, a radius, a falloff and a strength, and it scales
    // the depth of the reactions an entity already has, so a character walking past a lamp makes
    // the lamp answer the music more strongly without a second reactivity system.
    add(registry, "entity.list", "List entities",
        "The entities in the scene: what each one drives, the behaviors it runs, how many reactions "
        "it carries, and the profile it was built from. Reactions are what a music field scales, so "
        "an entity with none is one a field cannot affect.",
        noArgs(), requiring(readOnly(), {"composition"}),
        [](const json&, ToolContext& ctx) -> ToolResult {
            const scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                           "this session has no composition",
                                           "create a project with a scene (project.create {scene: \"empty\"}) or open one that has a scene");
            }
            json list = json::array();
            for (const entity::EntityDesc& e : comp->entities()) {
                json behaviours = json::array();
                for (const auto& b : e.behaviors) {
                    behaviours.push_back(b.kind);
                }
                list.push_back(json{{"name", e.name},
                                    {"node", e.driven()},
                                    {"profile", e.profile},
                                    {"behaviours", std::move(behaviours)},
                                    {"reactions", e.reactions.size()},
                                    {"sockets", e.sockets.size()}});
            }
            const auto count = list.size();
            return ToolResult::ok(json{{"entities", std::move(list)}},
                                  fmt::format("{} entit{}", count, count == 1 ? "y" : "ies"));
        });

    add(registry, "field.list", "List music influence fields",
        "The fields in the scene and what each resolved to: where it is, how far it reaches, which "
        "entities it governs, and -- the part worth reading -- whether it follows something baked or "
        "something live. A field on a baked actor is a pure function of time and survives a scrub "
        "exactly; one on a live entity does not (ADR-091).",
        noArgs(), requiring(readOnly(), {"composition"}),
        [](const json&, ToolContext& ctx) -> ToolResult {
            const scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                           "this session has no composition",
                                           "create a project with a scene (project.create {scene: \"empty\"}) or open one that has a scene");
            }
            json list = json::array();
            for (const entity::FieldDesc& f : comp->fields()) {
                list.push_back(json{{"name", f.name},
                                    {"source", f.source},
                                    {"strength", f.strength},
                                    {"floorGain", f.floorGain},
                                    {"reach", f.volume.reach()},
                                    {"scaleReactions", f.scaleReactions},
                                    {"enabled", f.enabled},
                                    {"tags", f.tags}});
            }
            json report = json::array();
            for (const std::string& line : comp->entityWorld().fieldReport()) {
                report.push_back(line);
            }
            const auto count = list.size();
            return ToolResult::ok(json{{"fields", std::move(list)}, {"resolution", std::move(report)}},
                                  fmt::format("{} field(s)", count));
        });

    add(registry, "field.create", "Create a music influence field",
        "Put a music influence field in the scene. It scales the depth of the reactions its governed "
        "entities already have, so the same `audio.bass -> emissiveGain` an author wrote becomes "
        "spatial: full strength at the center, nothing at the edge, smooth between. Give it a "
        "`source` to make it follow a node or entity -- a character carrying the music with them -- "
        "and `tags` to say which entities it governs.",
        schema::object({{"name", schema::string("Field name")},
                        {"radius", schema::number("Reach in meters (default 12)")},
                        {"source", schema::string("Node or entity whose position it follows; omit to "
                                                  "pin it at `center`")},
                        {"center", schema::array(schema::number("metres"), "World position when it follows nothing")},
                        {"strength", schema::number("Gain at full influence (default 1)")},
                        {"floorGain", schema::number("Gain outside the volume (default 0)")},
                        {"falloff", schema::string("constant, linear, smooth (default) or inverseSquare")},
                        {"tags", schema::array(schema::string("tag"),
                                               "Entity tags or profile names it governs; empty means all")}}),
        requiring(as(mutating(), ExecutionClass::Structural), {"composition"}),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                           "this session has no composition to put a field in",
                                           "create a project with a scene (project.create {scene: \"empty\"}) or open one that has a scene");
            }
            const std::string name = args.value("name", std::string{});
            if (name.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "a field needs a name");
            }
            std::vector<entity::FieldDesc> fields = comp->fields();
            if (std::ranges::any_of(fields, [&name](const entity::FieldDesc& f) { return f.name == name; })) {
                return ToolResult::failure(ToolErrorCode::Conflict,
                                           fmt::format("a field called '{}' already exists", name));
            }
            entity::FieldDesc desc;
            desc.name = name;
            desc.source = args.value("source", std::string{});
            desc.strength = static_cast<float>(args.value("strength", 1.0));
            desc.floorGain = static_cast<float>(args.value("floorGain", 0.0));
            desc.volume.shape = entity::VolumeShape::Sphere;
            desc.volume.radius = static_cast<float>(std::max(args.value("radius", 12.0), 0.01));
            if (args.contains("center") && args.at("center").is_array() && args.at("center").size() == 3) {
                desc.volume.center = glm::vec3(args.at("center")[0].get<float>(),
                                               args.at("center")[1].get<float>(),
                                               args.at("center")[2].get<float>());
            }
            if (args.contains("falloff")) {
                if (!entity::falloffFromName(args.at("falloff").get<std::string>(), desc.volume.falloff)) {
                    return ToolResult::failure(
                        ToolErrorCode::InvalidArguments,
                        fmt::format("'{}' is not a falloff", args.at("falloff").get<std::string>()),
                        "use constant, linear, smooth or inverseSquare");
                }
            }
            if (args.contains("tags") && args.at("tags").is_array()) {
                for (const auto& t : args.at("tags")) {
                    if (t.is_string()) {
                        desc.tags.push_back(t.get<std::string>());
                    }
                }
            }
            fields.push_back(desc);
            if (auto r = comp->setFields(std::move(fields)); !r) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, r.error().message);
            }
            ctx.changes().note("fields/" + desc.name, "created"); // ADR-2405
            json out{{"name", desc.name},
                     {"reach", desc.volume.reach()},
                     {"source", desc.source},
                     {"strength", desc.strength},
                     {"fields", comp->fields().size()}};
            json report = json::array();
            for (const std::string& line : comp->entityWorld().fieldReport()) {
                report.push_back(line);
            }
            out["resolution"] = std::move(report);
            if (desc.source.empty()) {
                out["note"] = "this field does not follow anything, so it stays where `center` put it";
            }
            return ToolResult::ok(std::move(out),
                                  fmt::format("field '{}', reach {:.1f} m", desc.name, desc.volume.reach()));
        });

    // ---- looking at the frame ----------------------------------------------------------------------
    //
    // The assistant has no eyes. Every provider in the registry declares `vision: false`, so an
    // image would be a file it cannot read; what it can use is the frame described as *numbers*.
    //
    // This answers the question a shot is actually judged on -- is the thing I framed in the frame,
    // and how big is it -- by projecting each node's bounds through the camera the scene has. Pure
    // arithmetic over `scene::Camera` and `Composition::nodeBounds`, so it needs no renderer and
    // works headless, which is also what makes it testable.
    add(registry, "render.probe", "Look at the frame",
        "What the camera can currently see, as numbers: which nodes fall inside the frustum, where "
        "each sits in the frame, and how much of the height it fills. Each rectangle is the screen extent of the "
        "node's own geometry (its meshes' vertices projected; `rectangleFrom: geometry`), or of its bounding box for "
        "a node with no meshes of its own (`bounds`); `radius` is the bounding sphere's. Use it to check a shot frames "
        "its subject before trusting that it does -- a camera pointed at nothing reports nothing "
        "rather than looking fine. Without `time` or `frame` it reads the camera the last frame used, "
        "the same as camera.get, so after moving the camera let a frame happen before asking what it "
        "sees. With `time` (or `frame` at `fps`) it evaluates the session's project as it is now -- "
        "unsaved edits included -- on a fresh offline engine at that time, exactly as a render's frame "
        "there is evaluated (history seek), so the rectangle is the one render.capture will draw: use it "
        "on a host that runs no frames (avgen serve). With `width` and `height` each rectangle is also "
        "given in pixels.",
        schema::object({{"node", schema::string("Ask about one node; omit for everything visible")},
                        {"aspect", schema::number("Frame aspect ratio (default 16:9, or width/height)")},
                        {"limit", schema::integer("Maximum nodes reported (default 40)", 1, kMaxLimit)},
                        {"time", schema::number("Evaluate the scene at this time (seconds) on a fresh engine", 0.0)},
                        {"frame", schema::integer("Evaluate at this frame (at `fps`) on a fresh engine", 0.0)},
                        {"fps", schema::number("The rate `frame` counts in (default: the project's render fps)", 0.001)},
                        {"width", schema::integer("The frame's width in pixels: adds a pixel rectangle", 1, 16384)},
                        {"height", schema::integer("The frame's height in pixels: adds a pixel rectangle", 1, 16384)}}),
        requiring(readOnly(), {"composition"}),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            std::optional<double> at;
            if (args.contains("frame")) {
                const double fps = args.value("fps", ctx.engine().renderSettings().fps);
                at = static_cast<double>(args.at("frame").get<std::int64_t>()) / std::max(fps, 0.001);
            } else if (args.contains("time")) {
                at = args.at("time").get<double>();
            }
            const auto pixelWidth = args.value("width", 0);
            const auto pixelHeight = args.value("height", 0);
            // ADR-3356: what is read off the evaluated engine. It runs on the host thread for the camera the last frame
            // used, and on the offline worker (the engine only read) for a look at a time.
            const auto probeFrame = [args, at, pixelWidth, pixelHeight](app::Engine& engine) -> ToolResult {
            scene::Composition* comp = engine.composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                           "this session has no composition to look at",
                                           "create a project with a scene (project.create {scene: \"empty\"}) or open one that has a scene");
            }
            const scene::Camera& camera = engine.scene().camera;
            const double defaultAspect = pixelWidth > 0 && pixelHeight > 0
                                             ? static_cast<double>(pixelWidth) / static_cast<double>(pixelHeight)
                                             : 16.0 / 9.0;
            const auto aspect = static_cast<float>(std::max(args.value("aspect", defaultAspect), 0.01));
            const glm::mat4 viewProjection = camera.projection(aspect) * camera.view();
            const std::string only = args.value("node", std::string{});
            const std::size_t limit = limitOf(args);

            // One node, projected. Returns nothing when its bounds are unknown, which is a different
            // answer from "off screen" and is reported as such.
            const auto look = [&](const std::string& name) -> std::optional<json> {
                const scene::WorldBounds bounds = comp->nodeBounds(name);
                if (!bounds.valid) {
                    return std::nullopt;
                }
                // ADR-2179: the node's own geometry projected, not a box around it. Every vertex its meshes draw
                // (bounded: a sample when there are very many); a node with no entity meshes (a procedural, a group)
                // falls back to its box's corners. A point behind the eye contributes no screen position.
                std::vector<glm::vec3> points = comp->nodeVertices(name);
                const char* basis = "geometry";
                if (points.empty()) {
                    basis = "bounds";
                    for (int corner = 0; corner < 8; ++corner) {
                        points.emplace_back((corner & 1) ? bounds.max.x : bounds.min.x,
                                            (corner & 2) ? bounds.max.y : bounds.min.y,
                                            (corner & 4) ? bounds.max.z : bounds.min.z);
                    }
                }
                float minX = 1e30f, maxX = -1e30f, minY = 1e30f, maxY = -1e30f;
                float nearestZ = 1e30f;
                std::size_t inFront = 0;
                for (const glm::vec3& p : points) {
                    const glm::vec4 clip = viewProjection * glm::vec4(p, 1.0f);
                    if (clip.w <= 1e-4f) {
                        continue; // behind the eye; contributes no screen position
                    }
                    ++inFront;
                    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
                    minX = std::min(minX, ndc.x); maxX = std::max(maxX, ndc.x);
                    minY = std::min(minY, ndc.y); maxY = std::max(maxY, ndc.y);
                    nearestZ = std::min(nearestZ, clip.w);
                }
                json j;
                j["node"] = name;
                j["distance"] = glm::length(bounds.centre() - camera.position);
                j["radius"] = bounds.radius();
                if (inFront == 0) {
                    j["onScreen"] = false;
                    j["why"] = "entirely behind the camera";
                    return j;
                }
                const bool overlaps = maxX >= -1.0f && minX <= 1.0f && maxY >= -1.0f && minY <= 1.0f;
                j["onScreen"] = overlaps;
                j["partlyBehind"] = inFront < points.size();
                j["rectangleFrom"] = basis;
                // Normalised screen rectangle, 0..1 from the top-left, which is how a person would
                // describe where something sits in a frame.
                j["frame"] = json{{"left", (minX + 1.0f) * 0.5f},
                                  {"right", (maxX + 1.0f) * 0.5f},
                                  {"top", 1.0f - (maxY + 1.0f) * 0.5f},
                                  {"bottom", 1.0f - (minY + 1.0f) * 0.5f}};
                // ADR-2159: the same rectangle in pixels of a width x height frame (unclamped: a node partly off
                // the frame reaches past its edges; clamp to [0, width] x [0, height] to intersect).
                if (pixelWidth > 0 && pixelHeight > 0) {
                    const auto w = static_cast<float>(pixelWidth);
                    const auto h = static_cast<float>(pixelHeight);
                    j["pixels"] = json{{"left", (minX + 1.0f) * 0.5f * w},
                                       {"right", (maxX + 1.0f) * 0.5f * w},
                                       {"top", (1.0f - (maxY + 1.0f) * 0.5f) * h},
                                       {"bottom", (1.0f - (minY + 1.0f) * 0.5f) * h},
                                       {"width", pixelWidth},
                                       {"height", pixelHeight}};
                }
                j["heightFraction"] = std::clamp((maxY - minY) * 0.5f, 0.0f, 4.0f);
                j["nearestDistance"] = nearestZ;
                if (!overlaps) {
                    j["why"] = "outside the frame";
                }
                return j;
            };

            json out;
            out["camera"] = json{{"position", {camera.position.x, camera.position.y, camera.position.z}},
                                 {"target", {camera.target.x, camera.target.y, camera.target.z}},
                                 {"fovYDegrees", camera.effectiveFovY() * 57.2957795f},
                                 {"aspect", aspect}};
            out["evaluatedAt"] = at ? json(*at) : json(nullptr);
            if (at && api::previewReplayWindow(*at, api::kExactStillSeconds) > 0.0) {
                out["note"] = api::kPreviewReplayNote;
            }
            if (!only.empty()) {
                if (comp->findNode(only) == nullptr) {
                    return ToolResult::failure(ToolErrorCode::NotFound,
                                               fmt::format("no node called '{}'", only),
                                               "scene.find_nodes reports what the scene has");
                }
                const auto seen = look(only);
                if (!seen) {
                    return ToolResult::failure(ToolErrorCode::Unavailable,
                                               fmt::format("'{}' has no bounds to project", only),
                                               "a node with no geometry cannot be framed");
                }
                out["node"] = *seen;
                const bool on = (*seen)["onScreen"].get<bool>();
                return ToolResult::ok(std::move(out),
                                      fmt::format("'{}' is {}", only, on ? "in frame" : "not in frame"));
            }
            json visible = json::array();
            std::size_t offScreen = 0;
            std::size_t unbounded = 0;
            for (const auto& node : comp->nodes()) {
                const auto seen = look(node->name);
                if (!seen) {
                    ++unbounded;
                    continue;
                }
                if (!(*seen)["onScreen"].get<bool>()) {
                    ++offScreen;
                    continue;
                }
                if (visible.size() < limit) {
                    visible.push_back(*seen);
                }
            }
            const auto shown = visible.size();
            out["visible"] = std::move(visible);
            out["offScreen"] = offScreen;
            out["withoutBounds"] = unbounded;
            if (shown == 0) {
                out["warning"] = "the camera is framing nothing: every node with bounds is outside "
                                 "the frustum";
            }
            return ToolResult::ok(std::move(out), fmt::format("{} node(s) in frame", shown));
            };
            if (!at) {
                ctx.engine().settle(); // ADR-2179: the camera now, on a host that runs no frames
                // ADR-3342: without a time, still never the frame somebody is playing.
                return probeFrame(ctx.engine().seenByAgent());
            }
            // ADR-2159: the frame a render at `time` would draw. A fresh Offline engine from a copy of the session's
            // in-memory project, sought and updated once as RenderJob positions its first frame; nothing renders.
            // ADR-3356: the copy is taken here, on the host thread, so an edit made before this call is in it and an
            // edit made after is not; the engine is built, replayed and read on the offline worker.
            static std::atomic<std::uint64_t> serial{0};
            std::error_code ec;
            const std::filesystem::path copy =
                std::filesystem::temp_directory_path(ec) /
                fmt::format("avgen-probe-{}-{}.json", static_cast<long long>(::getpid()), ++serial);
            auto snapshot = std::make_shared<app::Engine::AutosaveSnapshot>(ctx.engine().recoveryDocument(copy));
            app::OfflineSpec spec;
            spec.copy = copy;
            spec.seconds = *at;
            spec.fps = args.value("fps", ctx.engine().renderSettings().fps);
            spec.replayWindow = api::previewReplayWindow(*at, api::kExactStillSeconds); // ADR-3352
            spec.viewWidth = pixelWidth > 0 ? static_cast<std::uint32_t>(pixelWidth) : 0;
            spec.viewHeight = pixelHeight > 0 ? static_cast<std::uint32_t>(pixelHeight) : 0;
            return ctx.look([snapshot, spec, probeFrame](app::OfflineEnv& env) mutable -> ToolResult {
                spec.text = app::Engine::snapshotText(std::move(*snapshot));
                *snapshot = {};
                auto engine = env.views.acquire(spec, env.control);
                if (!engine) {
                    return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                               fmt::format("the project could not be evaluated: {}", engine.error().message));
                }
                return probeFrame(**engine);
            });
        });

    // ---- making and unmaking objects ---------------------------------------------------------------
    //
    // The verb the whole tool surface was missing. Everything else here edits something a person
    // already placed; these three put an object in the world, take one out, and say what belongs to
    // what.
    //
    // They are `mutating()` -- inside the snapshot domain -- which is only true because the
    // transaction now captures the composition as well as the parameters (see
    // `SnapshotStore::captureDocument`). Before that, a rollback would have restored a tool's
    // numbers and left the object it made standing in the scene.
    addContract(registry, "scene.create_node", "Create a node",
        "Put an object in the scene: a glTF asset, an empty Group to parent things to, or a scatter (one model "
        "copied to many placements). `asset` is an asset://project/ id (what asset.import returns) or a path; a "
        "relative path resolves against the open project's folder, never the working directory. It is resolved "
        "against the folders this session may read, so a model that is not reachable is refused here rather than "
        "becoming a node that renders nothing. A scatter takes `points`, a placements file "
        "({\"points\": [[px, py, pz, qx, qy, qz, qw, sx, sy, sz], ...]}, meters, Y up, at most 65536; what "
        "Houdini's avgen_export_points writes): the model is drawn once per placement as GPU instances, culled off "
        "screen, each of its materials over the same placements, and the placements are saved in the scene. "
        "Reports the node's world bounds, read back from the built node.",
        schema::object({{"name", schema::string("Node name; must not already exist")},
                        {"kind", schema::string("gltf (default), group or scatter")},
                        {"asset", schema::string("asset://project/ id or path of the .gltf/.glb, for kind gltf and scatter")},
                        {"points", schema::string("For kind scatter: the placements file, a path (relative: the project's "
                                                  "folder), such as art/out/<asset>.points.json")},
                        {"parent", schema::string("Parent node name; omit for the root")},
                        {"position", schema::array(schema::number("metres"), "World position", 3, 3)},
                        {"scale", schema::number("Uniform scale (default 1)")},
                        {"rotationDegrees", schema::array(schema::number("degrees"), "Euler XYZ", 3, 3)}}),
        requiring(needs(as(mutating(), ExecutionClass::Structural), {"read"}), {"composition"}),
        schema::object({{"name", schema::string("The node's name")},
                        {"kind", schema::string("gltf, group or scatter")},
                        {"instances", schema::integer("For a scatter: how many placements it draws")},
                        {"parts", schema::integer("For a scatter: the model's materials, each drawn over every placement")},
                        {"points", schema::string("For a scatter: the placements file it was made from")},
                        {"parent", schema::string("Parent node name, empty for the root")},
                        {"nodes", schema::integer("Nodes in the composition now")},
                        {"asset", anything("For a gltf node {id, path}: its asset://project/ id (empty when the file "
                                           "is not a project asset) and the file; null for a group")},
                        {"bounds", schema::object({{"valid", schema::boolean("The node has geometry")},
                                                   {"min", schema::array(schema::number("metres"), "World min", 3, 3)},
                                                   {"max", schema::array(schema::number("metres"), "World max", 3, 3)},
                                                   {"size", schema::array(schema::number("metres"), "max - min", 3, 3)}},
                                                  {"valid", "min", "max", "size"})},
                        {"warning", schema::string("Set when a gltf node came out with no geometry")}},
                       {"name", "kind", "parent", "nodes", "asset", "bounds"}, true),
        1,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            scene::Composition* comp = engine.composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                           "this session has no composition to put a node in",
                                           "create a project with a scene (project.create {scene: \"empty\"}), open one that has a scene, or generate a world first");
            }
            const std::string name = args.value("name", std::string{});
            if (name.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "a node needs a name");
            }
            if (comp->findNode(name) != nullptr) {
                return ToolResult::failure(ToolErrorCode::Conflict,
                                           fmt::format("a node called '{}' already exists", name),
                                           "names address nodes everywhere else in this API, so two "
                                           "of them would make one unreachable");
            }
            const std::string kindName = args.value("kind", std::string("gltf"));
            // ADR-3123: a scatter is a procedural node (the model as its mesh source, a Points distribution); it is
            // not a node kind of its own.
            const bool scatter = kindName == "scatter";
            auto kind = scatter ? Result<scene::NodeKind>(scene::NodeKind::Procedural) : scene::nodeKindFromName(kindName);
            if (!kind) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           fmt::format("'{}' is not a node kind", kindName),
                                           "use gltf for a model, group for an empty transform, or scatter for a "
                                           "model at many placements");
            }
            if (!scatter && *kind != scene::NodeKind::Gltf && *kind != scene::NodeKind::Group) {
                return ToolResult::failure(
                    ToolErrorCode::Unsupported,
                    fmt::format("this tool does not create a '{}' node", kindName),
                    "gltf, group and scatter are what an assistant can place meaningfully; terrain, "
                    "procedural and particle nodes carry settings blocks that belong in a scene file");
            }
            // The placements, read and checked before anything changes.
            json placements;
            std::string pointsArg;
            if (scatter) {
                pointsArg = args.value("points", std::string{});
                if (pointsArg.empty()) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments, "a scatter needs a placements file",
                                               "pass `points`, such as art/out/<asset>.points.json");
                }
                auto read = readPlacements(ctx, pointsArg);
                if (!read) {
                    return ToolResult::failure(std::move(read.error()));
                }
                placements = std::move(*read);
            }
            scene::CompositionNode node;
            node.name = name;
            node.kind = *kind;
            std::string assetId;
            std::filesystem::path assetFile;
            if (*kind == scene::NodeKind::Gltf || scatter) {
                const std::string asset = args.value("asset", std::string{});
                if (asset.empty()) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               fmt::format("a {} node needs an asset", kindName));
                }
                const auto readable = ctx.paths().forRead(asset);
                if (!readable) {
                    return ToolResult::failure(readable.error());
                }
                std::error_code ec;
                if (!std::filesystem::is_regular_file(*readable, ec)) {
                    return ToolResult::failure(ToolErrorCode::NotFound,
                                               fmt::format("'{}' is not a file", readable->string()));
                }
                // A model from outside the project is copied into assets/models/ and the node names the copy.
                auto resolved = keepInProject(ctx, *readable, "models");
                if (!resolved) {
                    return ToolResult::failure(resolved.error());
                }
                if (auto refused = api::refusedModelFiles(*resolved, ctx.paths())) {
                    return ToolResult::failure(std::move(*refused));
                }
                // ADR-2156: the node keeps the id when the engine's registry (anchored to the scene file's folder)
                // reads it back as this file -- true for every project project.create made, and what keeps the
                // saved scene portable -- and the absolute file otherwise (a scene that lives elsewhere), which
                // the scene save rebases. Either way it is this file, whatever the working directory.
                assetId = ctx.paths().assetIdFor(*resolved);
                std::error_code same;
                const bool idReadsBack = !assetId.empty() && !engine.assetRegistry().baseDirectory().empty() &&
                                         engine.assetRegistry().baseDirectory().is_absolute() &&
                                         std::filesystem::equivalent(engine.assetRegistry().resolve(assetId), *resolved, same);
                node.asset = idReadsBack ? std::filesystem::path(assetId) : *resolved;
                assetFile = *resolved;
                ctx.noteUsedFile(*resolved); // a node made from an import depends on it (compensation rule 3)
                if (scatter) {
                    // The engine's instancing path (ADR-1118 Points, ADR-044 mesh source): the placements inline, so
                    // the scene is self-contained; culled per instance, as a scatter layer is.
                    const json block{{"source", {{"kind", "mesh"}, {"asset", node.asset.generic_string()}}},
                                     {"distribution", {{"kind", "points"}, {"points", std::move(placements)}}},
                                     {"lod", {{"cull", true}}}};
                    auto pg = scene::ProceduralGeometry::fromJson(block);
                    if (!pg) {
                        return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                                   fmt::format("'{}': {}", pointsArg, pg.error().message));
                    }
                    node.procedural = std::move(*pg);
                    node.asset.clear(); // a procedural names its model in its source
                }
            }
            const std::string parent = args.value("parent", std::string{});
            if (!parent.empty()) {
                if (comp->findNode(parent) == nullptr) {
                    return ToolResult::failure(ToolErrorCode::NotFound,
                                               fmt::format("no parent node called '{}'", parent));
                }
                node.parent = parent;
            }
            if (args.contains("position") && args.at("position").is_array() &&
                args.at("position").size() == 3) {
                node.transform.position = glm::vec3(args.at("position")[0].get<float>(),
                                                    args.at("position")[1].get<float>(),
                                                    args.at("position")[2].get<float>());
            }
            if (args.contains("rotationDegrees") && args.at("rotationDegrees").is_array() &&
                args.at("rotationDegrees").size() == 3) {
                node.transform.rotation = glm::vec3(args.at("rotationDegrees")[0].get<float>(),
                                                    args.at("rotationDegrees")[1].get<float>(),
                                                    args.at("rotationDegrees")[2].get<float>());
            }
            const auto uniform = static_cast<float>(args.value("scale", 1.0));
            node.transform.scale = glm::vec3(uniform);

            const auto added = comp->addNode(std::move(node));
            if (!added) {
                return ToolResult::failure(ToolErrorCode::Unavailable, added.error().message);
            }
            // What it actually came out as, read back: a model whose bounds are empty loaded
            // nothing, and that is invisible in every other report.
            const scene::WorldBounds bounds = comp->nodeBounds(name);
            json out{{"name", name},
                     {"kind", scatter ? std::string("scatter") : std::string(scene::nodeKindName(*kind))},
                     {"parent", (*added)->parent},
                     {"nodes", comp->nodes().size()}};
            if (scatter) {
                const scene::CompositionNode* made = comp->findNode(name);
                const auto& points = (*added)->procedural.distribution.points;
                out["instances"] = points ? points->size() : 0;
                out["parts"] = made != nullptr ? 1 + made->proceduralSubRest.size() : 1;
                out["points"] = pointsArg;
            }
            out["asset"] = assetFile.empty() ? json(nullptr) : json{{"id", assetId}, {"path", assetFile.string()}};
            out["bounds"] = json{{"valid", bounds.valid},
                                 {"min", {bounds.min.x, bounds.min.y, bounds.min.z}},
                                 {"max", {bounds.max.x, bounds.max.y, bounds.max.z}},
                                 {"size", {bounds.size().x, bounds.size().y, bounds.size().z}}};
            if ((*kind == scene::NodeKind::Gltf || scatter) && !bounds.valid) {
                out["warning"] = "the node was created but has no geometry: the asset loaded nothing";
            }
            // ADR-2405: the call names what it made, so the transaction can attribute the node and its parameters.
            ctx.changes().note("nodes/" + name,
                               fmt::format("created {} node", scatter ? "scatter" : scene::nodeKindName(*kind)));
            std::string summary = scatter ? fmt::format("created '{}': {} placements", name,
                                                        out.at("instances").get<std::size_t>())
                                          : fmt::format("created '{}'", name);
            return ToolResult::ok(std::move(out), std::move(summary));
        });

    add(registry, "scene.delete_node", "Delete a node",
        "Remove a node from the scene. Its children go with it, so deleting a group deletes what it "
        "holds -- the count is reported rather than left to be discovered.",
        schema::object({{"name", schema::string("Node name")}}),
        requiring(as(mutating(), ExecutionClass::Structural), {"composition"}),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            scene::Composition* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, "this session has no composition",
                                           "create a project with a scene (project.create {scene: \"empty\"}) or "
                                           "open one that has a scene");
            }
            const std::string name = args.value("name", std::string{});
            if (comp->findNode(name) == nullptr) {
                return ToolResult::failure(ToolErrorCode::NotFound,
                                           fmt::format("no node called '{}'", name),
                                           "scene.find_nodes reports the canonical names");
            }
            const std::size_t before = comp->nodes().size();
            // The subtree, deepest first. `Composition::removeNode` takes one node and leaves its
            // children behind pointing at a parent that no longer exists -- an orphan whose world
            // transform is then whatever the root's is, which reads as an object that teleported.
            // Deleting a group has to mean deleting what it holds.
            std::vector<std::string> doomed{name};
            for (std::size_t i = 0; i < doomed.size(); ++i) {
                for (const auto& candidate : comp->nodes()) {
                    if (candidate->parent == doomed[i] &&
                        std::ranges::find(doomed, candidate->name) == doomed.end()) {
                        doomed.push_back(candidate->name);
                    }
                }
            }
            for (auto it = doomed.rbegin(); it != doomed.rend(); ++it) {
                comp->removeNode(*it);
                ctx.changes().note("nodes/" + *it, *it == name ? "deleted" : "deleted with " + name); // ADR-2405
            }
            // The removed nodes' parameters are gone, and the modulator's routes and the timeline's
            // tracks hold raw pointers to them until they are re-resolved. `Engine::removeNode` and
            // the editor's delete both re-bind; without it the next frame wrote through freed memory
            // (test_ai_tools.cpp, "Deleting or re-parenting a node through the assistant ...").
            ctx.engine().rebind();
            const std::size_t after = comp->nodes().size();
            return ToolResult::ok(json{{"name", name},
                                       {"removed", before - after},
                                       {"nodes", after}},
                                  fmt::format("removed {} node(s)", before - after));
        });

    add(registry, "scene.set_parent", "Re-parent a node",
        "Move a node under another, or to the root. The node keeps its own local transform, so it "
        "moves with its new parent rather than staying where it looked -- which is what parenting "
        "means and is worth knowing before using it to tidy a scene.",
        schema::object({{"name", schema::string("Node to move")},
                        {"parent", schema::string("New parent; empty moves it to the root")}}),
        requiring(as(mutating(), ExecutionClass::Structural), {"composition"}),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            scene::Composition* comp = engine.composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, "this session has no composition",
                                           "create a project with a scene (project.create {scene: \"empty\"}) or "
                                           "open one that has a scene");
            }
            const std::string name = args.value("name", std::string{});
            scene::CompositionNode* node = comp->findNode(name);
            if (node == nullptr) {
                return ToolResult::failure(ToolErrorCode::NotFound,
                                           fmt::format("no node called '{}'", name));
            }
            const std::string parent = args.value("parent", std::string{});
            if (!parent.empty()) {
                if (comp->findNode(parent) == nullptr) {
                    return ToolResult::failure(ToolErrorCode::NotFound,
                                               fmt::format("no node called '{}'", parent));
                }
                if (parent == name) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               "a node cannot be its own parent");
                }
                // Walking up from the proposed parent: if this node is on that path, the assignment
                // would make a cycle, and a cycle in the transform hierarchy is an infinite loop the
                // next frame rather than an error anybody sees.
                for (const scene::CompositionNode* up = comp->findNode(parent); up != nullptr;) {
                    if (up->name == name) {
                        return ToolResult::failure(
                            ToolErrorCode::Conflict,
                            fmt::format("'{}' is already inside '{}'", parent, name),
                            "that would make the hierarchy a loop");
                    }
                    up = up->parent.empty() ? nullptr : comp->findNode(up->parent);
                }
            }
            const std::string was = node->parent;
            // Detach and re-add rather than writing `parent` in place: `addNode` is what marks the
            // composition dirty and rebuilds the hierarchy, and a field written behind its back
            // would take effect at whatever unrelated moment something else caused a rebuild.
            std::unique_ptr<scene::CompositionNode> detached = comp->detachNode(name);
            if (detached == nullptr) {
                return ToolResult::failure(ToolErrorCode::Unavailable,
                                           fmt::format("'{}' could not be detached", name));
            }
            detached->parent = parent;
            const auto added = comp->addNode(std::move(*detached));
            // Detaching destroyed the node's parameters and adding made new ones: re-resolve every
            // route and track that pointed at the old ones (see scene.delete_node).
            engine.rebind();
            if (!added) {
                return ToolResult::failure(ToolErrorCode::Unavailable, added.error().message);
            }
            ctx.changes().note("nodes/" + name, fmt::format("parent '{}' -> '{}'", was, parent)); // ADR-2405
            return ToolResult::ok(json{{"name", name},
                                       {"parent", parent},
                                       {"previousParent", was}},
                                  parent.empty() ? fmt::format("'{}' moved to the root", name)
                                                 : fmt::format("'{}' is now under '{}'", name, parent));
        });

    add(registry, "parameter.list_groups", "Parameter groups",
        "The top-level parameter groups in this scene and how many parameters each holds. The "
        "cheapest way to orient yourself before searching: groups are things like 'camera', 'env', "
        "'scene', 'nodes', 'procedural', 'post', 'layers'.",
        noArgs(), readOnly(),
        [](const json&, ToolContext& ctx) -> ToolResult {
            std::vector<std::pair<std::string, int>> groups;
            for (const params::IParameter* p : ctx.engine().params().ordered()) {
                const std::string& g = p->group();
                auto it = std::find_if(groups.begin(), groups.end(),
                                       [&](const auto& e) { return e.first == g; });
                if (it == groups.end()) {
                    groups.emplace_back(g, 1);
                } else {
                    ++it->second;
                }
            }
            std::sort(groups.begin(), groups.end(),
                      [](const auto& a, const auto& b) { return a.second > b.second; });
            json out = json::object();
            json list = json::array();
            for (const auto& [name, count] : groups) {
                list.push_back(json{{"group", name}, {"parameters", count}});
            }
            const auto summary = fmt::format("{} group(s), {} parameter(s)", groups.size(),
                                             ctx.engine().params().size());
            out["groups"] = std::move(list);
            out["total"] = ctx.engine().params().size();
            return ToolResult::ok(std::move(out), summary);
        });

    add(registry, "parameter.search", "Search parameters",
        "Find parameters by a fragment of their path or label. This is the primary way to discover "
        "what a scene actually exposes -- node transforms, sky and sun, fog, wind, camera, post, "
        "material emission. Results carry canonical paths; never guess a path.",
        schema::object(
            {{"query", schema::string("Case-insensitive fragment, e.g. 'emissive', 'sky', 'fog'")},
             {"group", schema::string("Restrict to one group")},
             {"modulatableOnly", schema::boolean("Only parameters that can be a modulation target")},
             {"limit", schema::integer("Maximum results (default 40, max 200)", 1, kMaxLimit)},
             {"offset", schema::integer("Skip this many results", 0)},
             {"names", schema::boolean("Only each match's path and label, all matches at once: `limit` and `offset` do "
                                       "not apply, and internal parameters are left out")}}),
        readOnly(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string query = args.value("query", std::string{});
            const std::string group = args.value("group", std::string{});
            const bool modOnly = args.value("modulatableOnly", false);
            const bool names = args.value("names", false);
            const std::size_t limit = limitOf(args);
            const auto offset = static_cast<std::size_t>(args.value("offset", 0.0));

            std::vector<const params::IParameter*> matches;
            for (const params::IParameter* p : ctx.engine().params().ordered()) {
                if (!group.empty() && p->group() != group) {
                    continue;
                }
                if (modOnly && !p->flags().modulatable) {
                    continue;
                }
                if (!containsNoCase(p->path(), query) && !foundIn(p->label(), query)) {
                    continue;
                }
                if (names && !p->flags().exposed) {
                    continue;
                }
                matches.push_back(p);
            }
            json list = json::array();
            if (names) { // ADR-3443: the names of everything, which Inspect arranges as one tree
                for (const params::IParameter* p : matches) {
                    list.push_back(json{{"path", p->path()}, {"label", p->label()}});
                }
                json out;
                out["parameters"] = std::move(list);
                out["matched"] = matches.size();
                out["returned"] = matches.size();
                return ToolResult::ok(std::move(out), fmt::format("{} name(s)", matches.size()));
            }
            for (std::size_t i = offset; i < matches.size() && list.size() < limit; ++i) {
                list.push_back(paramJson(*matches[i], false, playedFor(ctx), seenParam(ctx, matches[i]->path())));
            }
            const std::size_t returned = list.size();
            json out;
            out["parameters"] = std::move(list);
            out["matched"] = matches.size();
            out["returned"] = returned;
            if (offset + returned < matches.size()) {
                out["nextOffset"] = offset + returned;
            }
            const auto summary = fmt::format("{} match(es) for '{}'", matches.size(), query);
            return ToolResult::ok(std::move(out), summary);
        });

    add(registry, "parameter.get", "Get parameters",
        "Full metadata for named parameters: current base value, the modulated value in effect "
        "this frame, default, hard and soft ranges, group and whether it can be modulated. Read "
        "before writing -- ranges here are what a set will be clamped to.",
        schema::object({{"paths", schema::array(schema::string("Parameter path"),
                                                "Canonical parameter paths", 1, 32)}},
                       {"paths"}),
        readOnly(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            json found = json::array();
            json missing = json::array();
            for (const auto& entry : args.at("paths")) {
                const std::string path = entry.get<std::string>();
                const params::IParameter* p = ctx.engine().params().find(path);
                if (p == nullptr) {
                    missing.push_back(path);
                    continue;
                }
                json j = paramJson(*p, true, playedFor(ctx), seenParam(ctx, p->path()));
                const auto notes = overridesFor(ctx.engine(), path, -1);
                if (!notes.empty()) {
                    j["overridden"] = notes;
                }
                if (ctx.engine().timeline().isAutomated(path)) {
                    j["automated"] = true;
                    if (keyAtPlayhead(ctx.engine(), path)) {
                        j["keyAtPlayhead"] = true;
                    }
                }
                found.push_back(std::move(j));
            }
            if (found.empty() && !missing.empty()) {
                return ToolResult::failure(
                    ToolErrorCode::NotFound,
                    fmt::format("none of the {} path(s) exist", missing.size()),
                    "call parameter.search to find canonical paths");
            }
            json out;
            out["parameters"] = std::move(found);
            if (!missing.empty()) {
                out["notFound"] = std::move(missing);
            }
            return ToolResult::ok(std::move(out), "parameters");
        });

    add(registry, "parameter.set", "Set a parameter",
        "Set a parameter's base value. Accepts a number for a scalar, or an array with one entry "
        "per component for a vector or color. Values outside the parameter's hard range are "
        "clamped and the result says so. If a timeline track or a modulation route is overwriting "
        "this value every frame, the result says that too -- a set that is silently overridden "
        "looks exactly like a set that worked. To set several parameters, make one environment.set "
        "call with {values: {path: value}} (it takes any parameter path) instead of many of these.",
        schema::object(
            {{"path", schema::string("Canonical parameter path")},
             {"value", json{{"description", "Number, boolean, or array of numbers"}}},
             {"component",
              schema::integer("Write only this component (0-based). Omit to write all.", 0, 3)}},
            {"path", "value"}),
        mutating(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string path = args.at("path").get<std::string>();
            params::IParameter* p = ctx.engine().params().find(path);
            if (p == nullptr) {
                return notFoundParameter(path);
            }
            const int component = args.contains("component")
                                      ? static_cast<int>(args.at("component").get<double>())
                                      : -1;
            if (component >= static_cast<int>(p->componentCount())) {
                return ToolResult::failure(
                    ToolErrorCode::OutOfRange,
                    fmt::format("'{}' has {} component(s); {} was requested", path,
                                p->componentCount(), component),
                    "omit 'component' to write the whole value");
            }
            auto values = readValueArg(args.at("value"), p->componentCount());
            if (!values) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, values.error().message,
                                           fmt::format("'{}' is a {} with {} component(s)", path,
                                                       paramKindName(p->kind()),
                                                       p->componentCount()));
            }
            const SetOutcome outcome = setParameter(ctx.engine(), *p, *values, component);
            ctx.changes().note(path,
                               fmt::format("{} -> {}", valueJson(outcome.before).dump(),
                                           valueJson(outcome.after).dump()),
                               outcome.clamped);
            json out = outcomeJson(*p, outcome);
            noteTintWithoutEffect(ctx.engine(), path, out);
            return ToolResult::ok(std::move(out), fmt::format("{} = {}", path, valueJson(outcome.after).dump()));
        });

    add(registry, "parameter.reset", "Reset a parameter",
        "Put a parameter back to the value the scene declared as its default.",
        schema::object({{"path", schema::string("Canonical parameter path")}}, {"path"}), mutating(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string path = args.at("path").get<std::string>();
            params::IParameter* p = ctx.engine().params().find(path);
            if (p == nullptr) {
                return notFoundParameter(path);
            }
            const std::vector<float> before = baseValues(*p);
            p->resetToDefault();
            json out;
            out["path"] = path;
            out["previous"] = valueJson(before);
            out["value"] = valueJson(baseValues(*p));
            ctx.changes().note(path, "reset to default");
            return ToolResult::ok(std::move(out), path + " reset");
        });
}

// ================================================================================================
// scene.*
// ================================================================================================

void registerSceneTools(ToolRegistry& registry) {
    add(registry, "scene.get_summary", "Scene summary",
        "What is in the scene: the node list with kinds, the light count, the camera, the bounds, "
        "and the counts of meshes, entities, particles and procedural objects. Deliberately a "
        "summary -- use scene.find_nodes and scene.get_node for detail rather than asking for "
        "everything.",
        noArgs(), readOnly(),
        [](const json&, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            engine.settle(); // ADR-2179: the camera and counts of the scene as it is now, on a host that runs no frames
            app::Engine& seen = engine.seenByAgent(); // ADR-3342: without the live playing
            const scene::Scene& scene = seen.scene();
            json j;
            json nodes = json::array();
            if (auto* comp = seen.composition()) {
                for (const auto& node : comp->nodes()) {
                    if (node) {
                        nodes.push_back(nodeSummary(*node, false));
                    }
                }
            }
            j["nodes"] = std::move(nodes);
            j["counts"] = json{{"meshes", scene.meshes.size()},
                               {"entities", scene.entities.size()},
                               {"lights", scene.lights.size()},
                               {"particleSystems", scene.particles.size()},
                               {"procedurals", scene.procedurals.size()},
                               {"sdfs", scene.sdfs.size()},
                               {"splines", scene.splines.splines.size()},
                               {"rigs", scene.rigs.size()}};
            const auto [lo, hi] = scene.bounds();
            j["bounds"] = json{{"min", {lo.x, lo.y, lo.z}}, {"max", {hi.x, hi.y, hi.z}}};
            j["camera"] = json{{"position", {scene.camera.position.x, scene.camera.position.y,
                                             scene.camera.position.z}},
                               {"target", {scene.camera.target.x, scene.camera.target.y,
                                           scene.camera.target.z}},
                               {"fovDegrees", glm::degrees(scene.camera.effectiveFovY())}};
            j["environmentMapLoaded"] = !engine.environmentPath().empty();
            const auto summary = fmt::format("{} node(s), {} light(s)", j.at("nodes").size(),
                                             scene.lights.size());
            return ToolResult::ok(std::move(j), summary);
        });

    add(registry, "scene.find_nodes", "Find nodes",
        "Find composition nodes by a fragment of their name or by kind. Returns canonical node "
        "names and each node's parameter prefix, which is what every other tool wants.",
        schema::object({{"query", schema::string("Case-insensitive name fragment")},
                        {"kind", schema::string("Restrict to one node kind",
                                                {"gltf", "orb", "grid", "particles", "scene",
                                                 "procedural", "field", "spline", "sdf", "terrain"})},
                        {"limit", schema::integer("Maximum results", 1, kMaxLimit)}}),
        requiring(readOnly(), {"composition"}),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            auto* comp = ctx.engine().composition();
            if (comp == nullptr) {
                return ToolResult::failure(
                    ToolErrorCode::Unavailable,
                    "the active scene is not a composition, so it has no named nodes",
                    "call scene.get_summary; parameter.search still finds everything this scene "
                    "exposes");
            }
            const std::string query = args.value("query", std::string{});
            const std::string kind = args.value("kind", std::string{});
            const std::size_t limit = limitOf(args);
            json list = json::array();
            std::size_t matched = 0;
            for (const auto& node : comp->nodes()) {
                if (!node) {
                    continue;
                }
                if (!kind.empty() && scene::nodeKindName(node->kind) != kind) {
                    continue;
                }
                if (!containsNoCase(node->name, query)) {
                    continue;
                }
                ++matched;
                if (list.size() < limit) {
                    list.push_back(nodeSummary(*node, false));
                }
            }
            json out;
            out["nodes"] = std::move(list);
            out["matched"] = matched;
            return ToolResult::ok(std::move(out), fmt::format("{} node(s)", matched));
        });

    add(registry, "scene.get_node", "Get a node",
        "Everything about one node: transform, visibility, emissive boost, roughness scale, asset, "
        "and the parameter paths that drive it.",
        schema::object({{"name", schema::string("Node name from scene.find_nodes")}}, {"name"}),
        readOnly(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string name = args.at("name").get<std::string>();
            const scene::CompositionNode* node = findNode(ctx.engine(), name);
            if (node == nullptr) {
                return ToolResult::failure(ToolErrorCode::NotFound,
                                           fmt::format("no node named '{}'", name),
                                           "call scene.find_nodes to list the canonical names");
            }
            json j = nodeSummary(*node, true);
            json paths = json::array();
            const std::string prefix = "nodes/" + node->name + "/";
            for (const params::IParameter* p : ctx.engine().params().ordered()) {
                if (p->path().rfind(prefix, 0) == 0) {
                    paths.push_back(p->path());
                }
            }
            j["parameters"] = std::move(paths);
            return ToolResult::ok(std::move(j), "node " + name);
        });

    add(registry, "scene.set_node_transform", "Move a node",
        "Set a node's position, rotation (Euler degrees) or scale. Any field may be omitted to "
        "leave it alone. This writes the node's transform parameters, so it keyframes, modulates "
        "and saves like every other value.",
        schema::object({{"name", schema::string("Node name")},
                        {"position", schema::array(schema::number("metres"), "World position", 3, 3)},
                        {"rotation", schema::array(schema::number("degrees"), "Euler XYZ", 3, 3)},
                        {"scale", schema::array(schema::number("factor"), "Per-axis scale", 3, 3)}},
                       {"name"}),
        mutating(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string name = args.at("name").get<std::string>();
            const scene::CompositionNode* node = findNode(ctx.engine(), name);
            if (node == nullptr) {
                return ToolResult::failure(ToolErrorCode::NotFound,
                                           fmt::format("no node named '{}'", name),
                                           "call scene.find_nodes to list the canonical names");
            }
            json out;
            out["name"] = name;
            bool wrote = false;
            const auto apply = [&](const char* key, params::IParameter* param) {
                if (param == nullptr || !args.contains(key)) {
                    return;
                }
                auto values = readValueArg(args.at(key), param->componentCount());
                if (!values) {
                    return;
                }
                const SetOutcome outcome = setParameter(ctx.engine(), *param, *values, -1);
                out[key] = outcomeJson(*param, outcome);
                ctx.changes().note(param->path(), valueJson(outcome.after).dump(), outcome.clamped);
                wrote = true;
            };
            apply("position", node->positionParam);
            apply("rotation", node->rotationParam);
            apply("scale", node->scaleParam);
            if (!wrote) {
                return ToolResult::failure(
                    ToolErrorCode::InvalidArguments,
                    fmt::format("nothing to write: node '{}' has no transform parameters, or no "
                                "position/rotation/scale was given",
                                name),
                    "pass at least one of position, rotation, scale");
            }
            return ToolResult::ok(std::move(out), "moved " + name);
        });

    add(registry, "scene.set_node_visible", "Show or hide a node",
        "Set a node's visibility. On a nested scene node this propagates through the whole subtree.",
        schema::object({{"name", schema::string("Node name")},
                        {"visible", schema::boolean("Whether the node is drawn")}},
                       {"name", "visible"}),
        mutating(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string name = args.at("name").get<std::string>();
            const scene::CompositionNode* node = findNode(ctx.engine(), name);
            if (node == nullptr || node->visibleParam == nullptr) {
                return ToolResult::failure(
                    ToolErrorCode::NotFound,
                    fmt::format("no node named '{}' with a visibility parameter", name),
                    "call scene.find_nodes to list the canonical names");
            }
            const bool value = args.at("visible").get<bool>();
            node->visibleParam->setBase(value);
            ctx.changes().note(node->visibleParam->path(), value ? "visible" : "hidden");
            json out;
            out["name"] = name;
            out["visible"] = node->visibleParam->base();
            return ToolResult::ok(std::move(out),
                                  fmt::format("{} {}", name, value ? "shown" : "hidden"));
        });
}

// ================================================================================================
// camera.*
// ================================================================================================

// G-9: the camera collection and the Auto-director, as `camera.get` reports them. What the Cameras and Auto-director
// panels showed, for a person and for Claude alike.
json camerasJson(app::Engine& engine) {
    json list = json::array();
    const scene::Composition* comp = engine.composition();
    if (comp == nullptr) {
        return list;
    }
    const scene::ActiveCameraState active = engine.activeCamera();
    for (const scene::CameraRig& rig : comp->cameraDirection().cameras) {
        json c;
        c["id"] = rig.id;
        c["name"] = rig.name;
        c["main"] = rig.id == scene::kMainCamera;
        const bool live = rig.id == active.camera;
        c["live"] = live;
        if (live) {
            c["reason"] = scene::activeCameraReasonName(active.reason);
            if (!active.eventName.empty()) {
                c["eventName"] = active.eventName;
            }
        }
        const auto read3 = [&](const char* leaf, const glm::vec3& fallback) {
            const params::IParameter* p =
                rig.id == scene::kMainCamera ? engine.params().find(std::string("camera/") + leaf)
                                             : engine.params().find(rig.channelPrefix() + leaf);
            if (p != nullptr && p->componentCount() == 3) {
                return json::array({p->baseComponent(0), p->baseComponent(1), p->baseComponent(2)});
            }
            return json::array({fallback.x, fallback.y, fallback.z});
        };
        c["position"] = read3("position", rig.position);
        c["target"] = read3("target", rig.target);
        float lens = rig.focalLength;
        if (rig.id != scene::kMainCamera) {
            if (const params::IParameter* p = engine.params().find(rig.channelPrefix() + "focalLength")) {
                lens = p->baseComponent(0);
            }
        }
        c["fovDegrees"] = rig.fovDegrees;
        c["lensMm"] = lens;
        c["autoDirector"] = rig.autoDirectorEligible;
        c["follows"] = scene::followsSomething(rig);
        c["eventScenario"] = rig.eventScenario;
        c["animated"] = rig.id != scene::kMainCamera && comp->cameraIsAnimated(rig.id, engine.timeline());
        list.push_back(std::move(c));
    }
    return list;
}

json directorJson(app::Engine& engine) {
    json d;
    const app::AutoDirectorSettings& settings = engine.autoDirector();
    const bool parked = engine.directorParked();
    const bool steering = !parked && engine.timeline().isAutomated("camera/position");
    d["mode"] = app::directorModeName(settings.mode);
    d["steering"] = steering;
    d["parked"] = parked;
    d["hasCut"] = steering || parked || !engine.shotSpans().empty();
    d["stale"] = app::cutSettingsStale(engine);
    d["summary"] = app::lastDirectionSummary();
    json sections = json::array();
    if (settings.mode == app::DirectorMode::Song) {
        if (auto plan = app::songPlanForEngine(engine)) {
            // The last cut's line per section, only while it describes these sections (a cut made before they were
            // edited does not).
            std::vector<std::string> cut = steering ? app::lastSongCutSummary() : std::vector<std::string>{};
            if (cut.size() != plan->sections.size()) {
                cut.clear();
            }
            for (std::size_t i = 0; i < plan->sections.size(); ++i) {
                json s;
                s["startSeconds"] = plan->sections[i].startSeconds;
                s["label"] = plan->sections[i].label;
                s["intent"] = plan->sections[i].intent.id;
                if (i < cut.size()) {
                    s["lastCut"] = cut[i];
                }
                sections.push_back(std::move(s));
            }
        }
    }
    d["sections"] = std::move(sections);
    return d;
}

// The camera collection with each authored rig's current parameter BASES written into its struct, so that installing
// it (`Engine::setCameraDirection`) puts every moved camera back where it is rather than where it was created. The
// same channel list `ui::capturedCameraDirection` reads; the ai layer cannot call the ui one.
scene::CameraDirection capturedDirection(app::Engine& engine) {
    scene::CameraDirection out = engine.composition()->cameraDirection();
    const auto read3 = [&](const std::string& path, glm::vec3& into) {
        const params::IParameter* p = engine.params().find(path);
        if (p != nullptr && p->componentCount() == 3) {
            into = glm::vec3(p->baseComponent(0), p->baseComponent(1), p->baseComponent(2));
        }
    };
    const auto read1 = [&](const std::string& path, float& into) {
        const params::IParameter* p = engine.params().find(path);
        if (p != nullptr && p->componentCount() == 1) {
            into = p->baseComponent(0);
        }
    };
    for (scene::CameraRig& rig : out.cameras) {
        if (rig.id == scene::kMainCamera || rig.slug.empty()) {
            continue;
        }
        const std::string p = rig.channelPrefix();
        read3(p + "position", rig.position);
        read3(p + "target", rig.target);
        read1(p + "fov", rig.fovDegrees);
        read1(p + "focalLength", rig.focalLength);
        read1(p + "splineT", rig.splineT);
        read1(p + "lookAhead", rig.lookAhead);
        read3(p + "splineOffset", rig.splineOffset);
        read3(p + "followOffset", rig.followOffset);
        read3(p + "aimOffset", rig.aimOffset);
    }
    return out;
}

const scene::CameraRig* findRig(const scene::CameraDirection& direction, const std::string& name) {
    if (const scene::CameraRig* rig = direction.findByName(name)) {
        return rig;
    }
    for (const scene::CameraRig& r : direction.cameras) {
        if (r.slug == name) {
            return &r;
        }
    }
    return nullptr;
}

std::string cameraNamesText(const scene::CameraDirection& direction) {
    std::string names;
    for (const scene::CameraRig& r : direction.cameras) {
        names += (names.empty() ? "'" : ", '") + r.name + "'";
    }
    return names;
}

ToolResult noCameraNamed(const scene::CameraDirection& direction, const std::string& name) {
    return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("no camera named '{}'", name),
                               "this scene's cameras are " + cameraNamesText(direction) + "; camera.get lists them");
}

std::optional<glm::vec3> vec3Arg(const json& args, const char* key) {
    if (!args.contains(key)) {
        return std::nullopt;
    }
    const json& v = args.at(key);
    if (!v.is_array() || v.size() != 3) {
        return std::nullopt;
    }
    return glm::vec3(v[0].get<float>(), v[1].get<float>(), v[2].get<float>());
}

constexpr float kMaxRigLensMm = 200.0f; // the Cameras panel's slider range, now the tool's

// Orbit is mode 0, free is 1, spline is 2 (scene/composition.cpp). Writing position and target in
// orbit mode changes nothing at all, which is guard (3).
constexpr float kCameraModeFree = 1.0f;

void registerCameraTools(ToolRegistry& registry) {
    add(registry, "camera.get", "Camera state",
        "The camera's pose, mode, field of view, and the lens, exposure and focus settings that "
        "are exposed as parameters. Read this before moving the camera: in orbit mode the position "
        "and target parameters are ignored, and the mode is part of the answer.",
        noArgs(), readOnly(),
        [](const json&, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            engine.settle(); // ADR-2179: `effective` is the camera now, also on a host that runs no frames
            app::Engine& seen = engine.seenByAgent(); // ADR-3342
            json j;
            const auto read = [&](const char* path) -> json {
                const params::IParameter* p = engine.params().find(path);
                return p == nullptr ? json(nullptr) : valueJson(baseValues(*p));
            };
            j["mode"] = read("camera/mode");
            j["modeNames"] = json{{"0", "orbit"}, {"1", "free"}, {"2", "spline"}};
            j["position"] = read("camera/position");
            j["target"] = read("camera/target");
            j["fovDegrees"] = read("camera/fov");
            j["orbitDistance"] = read("camera/distance");
            j["orbitHeight"] = read("camera/height");
            j["effective"] =
                json{{"position", {seen.scene().camera.position.x, seen.scene().camera.position.y,
                                   seen.scene().camera.position.z}},
                     {"target", {seen.scene().camera.target.x, seen.scene().camera.target.y,
                                 seen.scene().camera.target.z}},
                     {"fovDegrees", glm::degrees(seen.scene().camera.effectiveFovY())}};
            j["lens"] = json{{"focalLengthMm", seen.lens().focalLength},
                             {"sensorHeightMm", seen.lens().sensorHeight},
                             {"aperture", seen.lens().aperture},
                             {"focusDistance", seen.lens().focusDistance},
                             {"shutterAngle", seen.lens().shutterAngle},
                             {"useExplicitFov", seen.lens().useExplicitFov}};
            j["exposure"] = json{
                {"mode", seen.exposure().mode == scene::ExposureSettings::Mode::Automatic
                             ? "automatic"
                             : "manual"},
                {"aperture", seen.exposure().aperture},
                {"shutterSeconds", seen.exposure().shutterSeconds},
                {"iso", seen.exposure().iso},
                {"compensationEv", seen.exposure().compensation}};
            j["focusDistance"] = engine.trackedFocusDistance();
            j["cameras"] = camerasJson(engine);
            j["director"] = directorJson(engine);
            return ToolResult::ok(std::move(j), "camera");
        });

    add(registry, "camera.set", "Move the camera",
        "Place the camera. Position and target are world-space meters; fovDegrees is the vertical "
        "field of view. The camera must be in free mode for an explicit pose to have any effect, "
        "so this switches it there and tells you it did. Pass mode explicitly to override.",
        schema::object({{"position", schema::array(schema::number("metres"), "Eye position", 3, 3)},
                        {"target", schema::array(schema::number("metres"), "Look-at point", 3, 3)},
                        {"fovDegrees", schema::number("Vertical field of view", 5.0, 120.0)},
                        {"mode", schema::string("Camera mode", {"orbit", "free", "spline"})}}),
        mutating(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            params::IParameter* mode = engine.params().find("camera/mode");
            params::IParameter* position = engine.params().find("camera/position");
            params::IParameter* target = engine.params().find("camera/target");
            params::IParameter* fov = engine.params().find("camera/fov");
            if (mode == nullptr && position == nullptr) {
                return ToolResult::failure(
                    ToolErrorCode::Unavailable,
                    "this scene exposes no camera parameters",
                    "call parameter.search with 'camera' to see what it does expose");
            }
            json out;
            const bool wantsPose = args.contains("position") || args.contains("target");
            if (args.contains("mode") && mode != nullptr) {
                const std::string name = args.at("mode").get<std::string>();
                const float value = name == "free" ? 1.0f : (name == "spline" ? 2.0f : 0.0f);
                mode->setBaseComponent(0, value);
                out["mode"] = name;
            } else if (wantsPose && mode != nullptr && mode->baseComponent(0) != kCameraModeFree) {
                // Guard (3). Writing the pose without this is the definition of a change that does
                // nothing and says nothing.
                out["modeChangedTo"] = "free";
                out["modeChangedReason"] =
                    "camera/position and camera/target are ignored in orbit and spline modes";
                mode->setBaseComponent(0, kCameraModeFree);
                ctx.changes().note("camera/mode", "orbit -> free");
            }
            const auto apply = [&](const char* key, params::IParameter* param) {
                if (param == nullptr || !args.contains(key)) {
                    return;
                }
                auto values = readValueArg(args.at(key), param->componentCount());
                if (!values) {
                    return;
                }
                const SetOutcome outcome = setParameter(engine, *param, *values, -1);
                out[key] = outcomeJson(*param, outcome);
                ctx.changes().note(param->path(), valueJson(outcome.after).dump(), outcome.clamped);
            };
            apply("position", position);
            apply("target", target);
            apply("fovDegrees", fov);
            if (out.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           "nothing to set",
                                           "pass at least one of position, target, fovDegrees, mode");
            }
            return ToolResult::ok(std::move(out), "camera set");
        });

    add(registry, "camera.add", "Add a camera",
        "Add a camera to the scene's collection, at the position and target given or, by default, where the camera "
        "looks now. The film is unchanged until the camera is used: by the Auto-director (set autoDirector), by an "
        "event, or by looking through it. Undoable. The camera looks where it travels: there is no 'aim at a node' "
        "here, a camera that watches a subject is authored in the scene file.",
        schema::object({{"name", schema::string("Its name (default 'Camera N'); must not be taken")},
                        {"position", schema::array(schema::number("metres"), "Eye position", 3, 3)},
                        {"target", schema::array(schema::number("metres"), "Look-at point", 3, 3)},
                        {"lensMm", schema::number("Focal length in mm; 0 uses the field of view", 0.0, 200.0)},
                        {"autoDirector", schema::boolean("Let the Auto-director's Song mode cut to it")}}),
        as(mutating(), ExecutionClass::Rebind),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            scene::Composition* comp = engine.composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::Unavailable, "this scene has no composition, so it has one fixed camera",
                                           "open a project with a scene first");
            }
            scene::CameraDirection direction = capturedDirection(engine);
            scene::CameraRig rig;
            rig.name = args.contains("name") ? args.at("name").get<std::string>()
                                             : "Camera " + std::to_string(direction.nextId);
            if (rig.name.empty() || direction.findByName(rig.name) != nullptr) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           fmt::format("a camera named '{}' {}", rig.name,
                                                       rig.name.empty() ? "needs a name" : "already exists"),
                                           "pick another name; camera.get lists the cameras");
            }
            const scene::Camera& live = comp->scene().camera;
            rig.position = vec3Arg(args, "position").value_or(live.position);
            rig.target = vec3Arg(args, "target").value_or(live.target);
            rig.fovDegrees = glm::degrees(live.effectiveFovY());
            if (args.contains("lensMm")) {
                rig.focalLength = std::clamp(args.at("lensMm").get<float>(), 0.0f, kMaxRigLensMm);
            }
            rig.autoDirectorEligible = args.value("autoDirector", false);
            const scene::CameraId id = direction.addCamera(std::move(rig));
            if (auto ok = engine.setCameraDirection(std::move(direction)); !ok) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, ok.error().message,
                                           "camera.get shows the cameras the scene has");
            }
            const scene::CameraRig* added = comp->cameraDirection().find(id);
            ctx.changes().note("cameraDirection", "add camera " + added->name);
            json out;
            out["id"] = id;
            out["name"] = added->name;
            out["channels"] = added->channelPrefix();
            return ToolResult::ok(std::move(out), "camera added");
        });

    add(registry, "camera.remove", "Remove a camera",
        "Remove a camera from the scene's collection, with the camera-track shots that name it and its automation. The "
        "main camera cannot be removed. Undoable.",
        schema::object({{"name", schema::string("The camera's name from camera.get")}}, {"name"}),
        as(mutating(), ExecutionClass::Rebind),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            scene::Composition* comp = engine.composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::Unavailable, "this scene has no composition, so it has one fixed camera",
                                           "open a project with a scene first");
            }
            const std::string name = args.at("name").get<std::string>();
            scene::CameraDirection direction = capturedDirection(engine);
            const scene::CameraRig* rig = findRig(direction, name);
            if (rig == nullptr) {
                return noCameraNamed(direction, name);
            }
            if (rig->id == scene::kMainCamera) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "the main camera cannot be removed",
                                           "it is the film's own camera; move it with camera.set");
            }
            const scene::CameraId id = rig->id;
            const std::string removedName = rig->name;
            const std::size_t shotsBefore = direction.shots.size();
            direction.removeCamera(id);
            const std::size_t shotsRemoved = shotsBefore - direction.shots.size();
            if (auto ok = engine.setCameraDirection(std::move(direction)); !ok) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, ok.error().message,
                                           "camera.get shows the cameras the scene has");
            }
            ctx.changes().note("cameraDirection", "remove camera " + removedName);
            json out;
            out["removed"] = removedName;
            out["shotsRemoved"] = shotsRemoved;
            return ToolResult::ok(std::move(out), "camera removed");
        });

    add(registry, "camera.set_rig", "Edit a camera in the collection",
        "Change one camera of the scene's collection: where it stands and looks, its lens, whether the Auto-director "
        "may cut to it. Position and target are written to the camera's own base values, as Place at the viewpoint "
        "does. For the film's main camera use camera.set. Undoable.",
        schema::object({{"name", schema::string("The camera's name from camera.get")},
                        {"position", schema::array(schema::number("metres"), "Eye position", 3, 3)},
                        {"target", schema::array(schema::number("metres"), "Look-at point", 3, 3)},
                        {"lensMm", schema::number("Focal length in mm; 0 uses the field of view", 0.0, 200.0)},
                        {"autoDirector", schema::boolean("Let the Auto-director's Song mode cut to it")}},
                       {"name"}),
        as(mutating(), ExecutionClass::Rebind),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            scene::Composition* comp = engine.composition();
            if (comp == nullptr) {
                return ToolResult::failure(ToolErrorCode::Unavailable, "this scene has no composition, so it has one fixed camera",
                                           "open a project with a scene first");
            }
            const std::string name = args.at("name").get<std::string>();
            scene::CameraDirection direction = capturedDirection(engine);
            const scene::CameraRig* found = findRig(direction, name);
            if (found == nullptr) {
                return noCameraNamed(direction, name);
            }
            if (found->id == scene::kMainCamera) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           "the main camera is the film's own: camera.set moves it",
                                           "use camera.set for its pose and lens, or the Auto-director to cut it");
            }
            if (!args.contains("position") && !args.contains("target") && !args.contains("lensMm") &&
                !args.contains("autoDirector")) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "nothing to set",
                                           "pass at least one of position, target, lensMm, autoDirector");
            }
            const scene::CameraId id = found->id;
            const std::string prefix = found->channelPrefix();
            json out;
            out["name"] = found->name;
            // Base values first: the channels exist (the rig is registered), and a pose is a parameter, never the
            // struct, or it would be thrown away at the next registration (ADR-218).
            const auto setChannel = [&](const char* key, const char* leaf, const std::vector<float>& values) {
                params::IParameter* p = engine.params().find(prefix + leaf);
                if (p == nullptr) {
                    return;
                }
                const SetOutcome outcome = setParameter(engine, *p, values, -1);
                out[key] = outcomeJson(*p, outcome);
                ctx.changes().note(p->path(), valueJson(outcome.after).dump(), outcome.clamped);
            };
            if (const auto v = vec3Arg(args, "position")) {
                setChannel("position", "position", {v->x, v->y, v->z});
            } else if (args.contains("position")) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "position must be three numbers", "[x, y, z] in meters");
            }
            if (const auto v = vec3Arg(args, "target")) {
                setChannel("target", "target", {v->x, v->y, v->z});
            } else if (args.contains("target")) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "target must be three numbers", "[x, y, z] in meters");
            }
            if (args.contains("lensMm")) {
                setChannel("lensMm", "focalLength", {std::clamp(args.at("lensMm").get<float>(), 0.0f, kMaxRigLensMm)});
            }
            if (args.contains("autoDirector")) {
                scene::CameraDirection next = capturedDirection(engine);
                if (scene::CameraRig* rig = next.find(id)) {
                    rig->autoDirectorEligible = args.at("autoDirector").get<bool>();
                    out["autoDirector"] = rig->autoDirectorEligible;
                }
                if (auto ok = engine.setCameraDirection(std::move(next)); !ok) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments, ok.error().message,
                                               "camera.get shows the cameras the scene has");
                }
                ctx.changes().note("cameraDirection", "camera " + name + " availability");
            }
            return ToolResult::ok(std::move(out), "camera edited");
        });
}

// ---- the Auto-director's cut (G-9 D6, ADR-2590) -----------------------------------------------------------------------
//
// The Camera menu's Enable, Disable, Resume and Discard Director's Cut..., for Claude. Each calls the operation the menu
// calls (`directFromHeroes`, `releaseDirectedCamera`, `resumeDirectedCamera`, `discardDirectorsCut`), on the host's own
// director state, so there is one meaning of each. None takes a node to aim at: the camera looks where it travels.

// A cut's state after an action, as `camera.get` reports it, plus what the action did.
json directorResult(app::Engine& engine, json out) {
    json d = directorJson(engine);
    out["cut"] = {{"steering", d.at("steering")}, {"parked", d.at("parked")}, {"hasCut", d.at("hasCut")}, {"stale", d.at("stale")},
                  {"mode", d.at("mode")}, {"shots", engine.shotSpans().size()}, {"summary", d.at("summary")}};
    out["director"] = std::move(d);
    return out;
}

// Every camera target the cut writes, named in the call's changes so the transaction attributes them to the caller.
void noteDirectorChange(ToolContext& ctx, const std::string& detail) {
    ctx.changes().note("camera/director", detail);
    for (const std::string_view target : app::directedCameraTargets()) {
        ctx.changes().note(std::string(target), detail);
    }
}

// The seam and the scene a director tool needs, or the refusal. The host's state carries the project's settings, which
// the saved `autoDirector` block is the truth of (a patch of it may not have reached a Studio frame yet).
struct DirectorTarget {
    app::Engine* engine = nullptr;
    DirectorSeam* seam = nullptr;
};

std::expected<DirectorTarget, ToolResult> directorTarget(ToolContext& ctx) {
    DirectorSeam* seam = ctx.director();
    if (seam == nullptr || seam->state == nullptr) {
        return std::unexpected(ToolResult::failure(ToolErrorCode::Unavailable, "this session has no Auto-director",
                                                   "the host installed none; Studio and avgen serve have one"));
    }
    app::Engine& engine = ctx.engine();
    if (engine.composition() == nullptr) {
        return std::unexpected(ToolResult::failure(ToolErrorCode::Unavailable,
                                                   "this scene has no composition, so there is no camera to direct",
                                                   "open a project with a scene first"));
    }
    seam->state->settings = engine.autoDirector();
    return DirectorTarget{&engine, seam};
}

void registerDirectorCutTools(ToolRegistry& registry) {
    ToolAnnotations action = as(mutating(), ExecutionClass::Rebind);
    action.idempotent = false;
    // Never during a show: a cut changes what the audience watches, and the world effects that follow it.
    action = withLive(std::move(action), LiveShow::Never, "it changes the camera the audience is watching");

    add(registry, "camera.direct", "Enable the Auto-director",
        "Cut the camera to the track: the Camera menu's Enable Auto-director, and the same as Direction's Re-cut button. "
        "It makes the film's cut from the heroes (starred objects, or the scene's declared heroes) with the project's "
        "`autoDirector` settings, replacing any cut the director made before, and from then on re-cuts as heroes are "
        "starred and unstarred. A settings change (document.patch /autoDirector) never re-cuts by itself: camera.get "
        "reports `director.stale`, and this call is the re-cut. One undo step. Refused while a show runs. The result "
        "gives the camera tracks installed and the cut's state: steering, parked, hasCut, stale, mode and the number of "
        "shots. The camera looks where it travels: there is no aim-at here.",
        noArgs(), action,
        [](const json&, ToolContext& ctx) -> ToolResult {
            auto target = directorTarget(ctx);
            if (!target) {
                return target.error();
            }
            app::Engine& engine = *target->engine;
            DirectorSeam& seam = *target->seam;
            std::vector<world::HeroPoint> generated;
            if (seam.generatedHeroes) {
                generated = seam.generatedHeroes();
            }
            auto cut = app::directFromHeroes(engine, *seam.state, generated);
            if (!cut) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, cut.error().message,
                                           "the director needs heroes (star an object) and, outside Song mode, an analyzed track");
            }
            if (seam.cameraChanged) {
                seam.cameraChanged();
            }
            noteDirectorChange(ctx, fmt::format("director's cut made: {} shot(s)", engine.shotSpans().size()));
            json out;
            out["tracks"] = *cut;
            return ToolResult::ok(directorResult(engine, std::move(out)), "the Auto-director cut the camera");
        });

    add(registry, "camera.direct_disable", "Disable the Auto-director",
        "Hand the camera back: the Camera menu's Disable Auto-director. The director's cut is parked, not deleted: world "
        "effects still follow it, and camera.direct_resume puts it back exactly as it was. One undo step. Refused while "
        "a show runs, and when the director is not steering.",
        noArgs(), action,
        [](const json&, ToolContext& ctx) -> ToolResult {
            auto target = directorTarget(ctx);
            if (!target) {
                return target.error();
            }
            app::Engine& engine = *target->engine;
            if (!engine.timeline().isAutomated("camera/position")) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, "the Auto-director is not directing",
                                           engine.directorParked() ? "it is already disabled; camera.direct_resume puts the cut back"
                                                                   : "camera.direct makes a cut");
            }
            const std::size_t parked = app::releaseDirectedCamera(engine, *target->seam->state);
            if (target->seam->cameraChanged) {
                target->seam->cameraChanged();
            }
            noteDirectorChange(ctx, fmt::format("camera handed back, {} track(s) parked", parked));
            json out;
            out["parkedTracks"] = parked;
            return ToolResult::ok(directorResult(engine, std::move(out)), "the camera was handed back");
        });

    add(registry, "camera.direct_resume", "Resume the Auto-director",
        "Put a parked cut back exactly as it was parked, with no re-cut: the Camera menu's Resume Director. Refused "
        "when nothing is parked, when the camera has since been given keys of its own (delete those tracks first), and "
        "while a show runs. One undo step.",
        noArgs(), action,
        [](const json&, ToolContext& ctx) -> ToolResult {
            auto target = directorTarget(ctx);
            if (!target) {
                return target.error();
            }
            app::Engine& engine = *target->engine;
            if (!engine.directorParked()) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, "nothing to resume: the director has not been set aside",
                                           "camera.direct_disable parks a cut; camera.get shows `director.parked`");
            }
            auto resumed = app::resumeDirectedCamera(engine, *target->seam->state);
            if (!resumed) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, resumed.error().message,
                                           "camera.get shows the camera's state");
            }
            if (target->seam->cameraChanged) {
                target->seam->cameraChanged();
            }
            noteDirectorChange(ctx, fmt::format("director's cut resumed, {} track(s)", *resumed));
            json out;
            out["tracks"] = *resumed;
            return ToolResult::ok(directorResult(engine, std::move(out)), "the Auto-director has the camera again");
        });

    // Destructive: it is asked of the person before it runs, as the Camera menu asks before it does (the decision defaults
    // to No). Undo (Cmd+Z, or a rollback) does restore it; Resume does not.
    ToolAnnotations discard = action;
    discard.destructive = true;
    discard.confirmation = "It deletes the director's cut, and Resume cannot bring it back: Enable makes a new cut, but not the same one.";
    add(registry, "camera.direct_discard", "Discard the director's cut",
        "Delete the director's cut: the Camera menu's Discard Director's Cut. The camera moves, and so does the timing "
        "that world effects such as the hero pulse follow. Resume cannot bring it back: camera.direct makes a new cut, "
        "but not the same one. The cut that goes is the parked one if there is one, else the one steering. Asks the "
        "person first (the default is No); refused while a show runs, and when there is no cut. The result says how many "
        "items went.",
        noArgs(), discard,
        [](const json&, ToolContext& ctx) -> ToolResult {
            auto target = directorTarget(ctx);
            if (!target) {
                return target.error();
            }
            app::Engine& engine = *target->engine;
            const bool haveCut = engine.directorParked() || engine.timeline().isAutomated("camera/position") ||
                                 !engine.shotSpans().empty();
            if (!haveCut) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, "there is no director's cut to discard",
                                           "camera.get shows `director.hasCut`");
            }
            const std::size_t removed = app::discardDirectorsCut(engine, *target->seam->state);
            if (target->seam->cameraChanged) {
                target->seam->cameraChanged();
            }
            noteDirectorChange(ctx, fmt::format("director's cut discarded, {} item(s)", removed));
            json out;
            out["removed"] = removed;
            return ToolResult::ok(directorResult(engine, std::move(out)), "the director's cut was discarded");
        });
}

// ================================================================================================
// environment.*  /  lighting.*  /  material.*
// ================================================================================================

// The environment's parameter vocabulary, as registered by scene::Composition. Named here rather
// than guessed at call time: a tool that asks for "env/sky/sunIntensity" and gets nothing should
// say the scene has no sky, not silently do nothing.
constexpr const char* kEnvironmentPaths[] = {
    "env/intensity",        "env/rotation",         "env/sky/enabled",
    "env/sky/background",   "env/sky/zenithColor",  "env/sky/horizonColor",
    "env/sky/groundColor",  "env/sky/sunColor",     "env/sky/haze",
    "env/sky/sunIntensity", "env/sky/sunSize",      "env/sky/sunGlow",
    "env/sky/intensity",    "scene/brightness",     "scene/volumeDensity",
    "scene/fogHeight",      "scene/fogHeightFalloff", "scene/horizonDensity",
    "scene/volumeScattering", "scene/keyLight",     "scene/windSpeed",
    "scene/windDirection",  "scene/stylized",
};

void registerEnvironmentTools(ToolRegistry& registry) {
    add(registry, "environment.get", "Environment state",
        "Sky, sun, fog, volumetrics, wind and ambient brightness, as the parameters that drive "
        "them. Anything absent is absent from this scene, not zero.",
        noArgs(), readOnly(),
        [](const json&, ToolContext& ctx) -> ToolResult {
            json present = json::object();
            json absent = json::array();
            for (const char* path : kEnvironmentPaths) {
                if (const params::IParameter* p = ctx.engine().params().find(path)) {
                    present[path] = paramJson(*p, true, playedFor(ctx), seenParam(ctx, p->path()));
                } else {
                    absent.push_back(path);
                }
            }
            json out;
            out["parameters"] = std::move(present);
            if (!absent.empty()) {
                out["notInThisScene"] = std::move(absent);
            }
            out["environmentMap"] = ctx.engine().environmentPath().empty()
                                        ? json(nullptr)
                                        : json(ctx.engine().environmentPath().filename().generic_string());
            out["exposureCompensationEv"] = ctx.engine().exposure().compensation;
            return ToolResult::ok(std::move(out), "environment");
        });

    add(registry, "environment.set", "Set environment values",
        "Set several parameters in one call. This is how an atmosphere is changed (fog, sun and sky "
        "color move together or the result looks wrong), and it takes any parameter path, not only "
        "the environment's. Each entry is a path and its new value. Unknown paths are reported rather "
        "than ignored.",
        schema::object(
            {{"values", json{{"type", "object"}, {"description", "path -> value"}}}},
            {"values"}),
        mutating(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const json& values = args.at("values");
            if (!values.is_object() || values.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           "'values' must be a non-empty object of path -> value",
                                           "e.g. {\"scene/volumeDensity\": 0.008}");
            }
            json applied = json::object();
            json unknown = json::array();
            for (const auto& [path, value] : values.items()) {
                params::IParameter* p = ctx.engine().params().find(path);
                if (p == nullptr) {
                    unknown.push_back(path);
                    continue;
                }
                auto parsed = readValueArg(value, p->componentCount());
                if (!parsed) {
                    return ToolResult::failure(
                        ToolErrorCode::InvalidArguments,
                        fmt::format("{}: {}", path, parsed.error().message),
                        fmt::format("'{}' is a {} with {} component(s)", path,
                                    paramKindName(p->kind()), p->componentCount()));
                }
                const SetOutcome outcome = setParameter(ctx.engine(), *p, *parsed, -1);
                applied[path] = outcomeJson(*p, outcome);
                noteTintWithoutEffect(ctx.engine(), path, applied[path]);
                ctx.changes().note(path, valueJson(outcome.after).dump(), outcome.clamped);
            }
            if (applied.empty()) {
                return ToolResult::failure(
                    ToolErrorCode::NotFound, "none of the given paths exist in this scene",
                    "call environment.get for the paths this scene actually has");
            }
            const auto summary = fmt::format("{} environment value(s) set", applied.size());
            json out;
            out["applied"] = std::move(applied);
            if (!unknown.empty()) {
                out["notFound"] = std::move(unknown);
            }
            return ToolResult::ok(std::move(out), summary);
        });

    add(registry, "lighting.list", "List lights",
        "Every light in the flattened scene, with the parameter paths that control it. A light that "
        "came in with a glTF node is scaled and tinted by that node's lightIntensity and lightColor; "
        "rig lights are driven by lightrig/*; ecology lights are derived and are not editable.",
        noArgs(), readOnly(),
        [](const json&, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            json lights = json::array();
            app::Engine& seen = engine.seenByAgent(); // ADR-3342: the lights without the live playing
            for (const scene::PunctualLight& light : seen.scene().lights) {
                json j;
                j["name"] = light.name;
                j["type"] = static_cast<int>(light.type);
                j["intensity"] = light.intensity;
                j["color"] = {light.color.r, light.color.g, light.color.b};
                j["temperatureK"] = light.temperature;
                j["position"] = {light.position.x, light.position.y, light.position.z};
                j["direction"] = {light.direction.x, light.direction.y, light.direction.z};
                j["range"] = light.range;
                j["castsShadow"] = light.castsShadow;
                // The controlling parameters. Two conventions, because there are two kinds of light
                // here: the rig names its own, and a light an asset brought in is controlled through
                // the node that brought it -- "<node>/<light>" is the name, so the node is the part
                // before the slash.
                json controls = json::array();
                for (const params::IParameter* p : engine.params().ordered()) {
                    if (p->group() == "lightrig" && containsNoCase(p->path(), light.name)) {
                        controls.push_back(p->path());
                    }
                }
                // An authored light (ADR-278) registers `lights/<id>/*`; its id is its name until the file says otherwise
                // (ADR-2422: the Edit inspector finds a light's values from this, and treats a light with none as derived).
                if (const scene::Composition* comp = engine.composition(); comp != nullptr) {
                    for (const auto& authored : comp->authoredLights()) {
                        if (authored.light.name != light.name) {
                            continue;
                        }
                        const std::string id = scene::Composition::authoredLightId(authored);
                        const std::string base = "lights/" + id + "/";
                        j["id"] = id;
                        for (const params::IParameter* p : engine.params().ordered()) {
                            if (p->path().compare(0, base.size(), base) == 0) {
                                controls.push_back(p->path());
                            }
                        }
                    }
                }
                if (const auto slash = light.name.find('/'); slash != std::string::npos) {
                    const std::string owner = light.name.substr(0, slash);
                    for (const char* field : {"lightIntensity", "lightColor"}) {
                        const std::string path = "nodes/" + owner + "/" + field;
                        if (engine.params().find(path) != nullptr) {
                            controls.push_back(path);
                        }
                    }
                }
                if (!controls.empty()) {
                    j["parameters"] = std::move(controls);
                }
                lights.push_back(std::move(j));
            }
            json rigParams = json::array();
            for (const params::IParameter* p : engine.params().ordered()) {
                if (p->group() == "lightrig") {
                    rigParams.push_back(p->path());
                }
            }
            json out;
            out["lights"] = std::move(lights);
            if (!rigParams.empty()) {
                out["lightRigParameters"] = std::move(rigParams);
            }
            if (const params::IParameter* key = engine.params().find("scene/keyLight")) {
                out["keyLightScale"] = key->baseComponent(0);
            }
            out["note"] =
                "Lights are regenerated whenever the scene rebuilds, so they are changed through "
                "parameters rather than written directly: a light from a glTF node through that "
                "node's nodes/<node>/lightIntensity and nodes/<node>/lightColor (a scale and a tint "
                "on the asset's own values), a rig light through lightrig/*, and the whole scene "
                "through scene/keyLight or env/sky/sunIntensity. Ecology lights are aggregates "
                "derived from glowing vegetation and have no individual controls.";
            const auto summary = fmt::format("{} light(s)", seen.scene().lights.size());
            return ToolResult::ok(std::move(out), summary);
        });

    add(registry, "material.list", "List material controls",
        "The material parameters this scene exposes: per-node emissive boost and roughness scale, "
        "and for procedural nodes the per-part tint, emissive color, emissive gain, roughness and "
        "opacity; textureOverrides lists the maps material.set_textures gave a model's materials; for procedural nodes and SDF objects also material/thinFilm/* (oxide thickness in nm, "
        "0 = off: about 25 straw, 48 bronze, 55 purple, 65 blue at ior 2.4) and material/anisotropy/* "
        "(strength -1..1, 0 = off; rotation in radians) (ADR-1143). Emissive color is HDR -- values well "
        "above 1 are correct and are what makes something glow.",
        schema::object({{"node", schema::string("Restrict to one node")},
                        {"limit", schema::integer("Maximum results", 1, kMaxLimit)}}),
        readOnly(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string node = args.value("node", std::string{});
            const std::size_t limit = limitOf(args);
            json list = json::array();
            std::size_t matched = 0;
            for (const params::IParameter* p : ctx.engine().params().ordered()) {
                const std::string& path = p->path();
                const bool material =
                    containsNoCase(path, "emissive") || containsNoCase(path, "roughness") ||
                    containsNoCase(path, "tint") || containsNoCase(path, "opacity") ||
                    containsNoCase(path, "metallic") || containsNoCase(path, "baseColor") ||
                    containsNoCase(path, "thinFilm") || containsNoCase(path, "anisotropy"); // ADR-1143
                if (!material) {
                    continue;
                }
                if (!node.empty() && !containsNoCase(path, node)) {
                    continue;
                }
                ++matched;
                if (list.size() < limit) {
                    list.push_back(paramJson(*p, true, playedFor(ctx), seenParam(ctx, p->path())));
                }
            }
            json out;
            out["materials"] = std::move(list);
            out["matched"] = matched;
            // The maps material.set_textures gave a model's materials, by node.
            if (const scene::Composition* comp = ctx.engine().composition()) {
                json overrides = json::array();
                for (const auto& n : comp->nodes()) {
                    if (!n || n->materialTextures.empty() || (!node.empty() && !containsNoCase(n->name, node))) {
                        continue;
                    }
                    for (const auto& mt : n->materialTextures) {
                        json slots = json::array();
                        for (const auto& [slot, path] : {std::pair<const char*, const std::string*>{"baseColor", &mt.baseColor},
                                                         {"normal", &mt.normal}, {"orm", &mt.orm}, {"occlusion", &mt.occlusion},
                                                         {"roughness", &mt.roughness}, {"metallic", &mt.metallic},
                                                         {"emissive", &mt.emissive}, {"height", &mt.height}}) {
                            if (!path->empty()) {
                                slots.push_back(slot);
                            }
                        }
                        overrides.push_back(json{{"node", n->name}, {"material", mt.material}, {"textures", std::move(slots)}});
                    }
                }
                if (!overrides.empty()) {
                    out["textureOverrides"] = std::move(overrides);
                }
            }
            out["note"] = "Emissive values are HDR and are not clamped to 1.";
            return ToolResult::ok(std::move(out), fmt::format("{} material control(s)", matched));
        });
}

// ================================================================================================
// sequencer.*
// ================================================================================================

void registerSequencerTools(ToolRegistry& registry) {
    add(registry, "sequencer.get_state", "Timeline state",
        "The timeline: its tracks and what each one drives, its cues, the playhead in seconds and "
        "beats, the tempo, and -- important -- any track whose target parameter does not exist. An "
        "unbound track is animation that silently does nothing, so it is always reported. `keys: true` adds each "
        "track's exact key times (`keyTimes`, in the track's own time base, ascending): the names a key is edited "
        "by (sequencer.move_key, sequencer.delete_key) -- and `keyDetails`, the same keys as `[{time, value, interp}]` "
        "(value is the array of components, interp the interpolation name). `target` limits the tracks to one parameter path.",
        schema::object({{"keys", schema::boolean("Add keyTimes and keyDetails to each track (default false)")},
                        {"target", schema::string("Only the tracks that drive this parameter path")}}),
        readOnly(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const bool withKeys = args.value("keys", false);
            const std::string onlyTarget = args.value("target", std::string{});
            json tracks = json::array();
            for (std::size_t i = 0; i < engine.timeline().tracks().size(); ++i) {
                const params::Track& t = engine.timeline().tracks()[i];
                if (!onlyTarget.empty() && t.target != onlyTarget) {
                    continue;
                }
                json j;
                j["index"] = i;
                j["target"] = t.target;
                j["component"] = t.component;
                j["timeBase"] = params::timeBaseName(t.timeBase);
                j["mode"] = params::trackModeName(t.mode);
                j["enabled"] = t.enabled;
                j["keys"] = t.keys.size();
                j["bound"] = t.param != nullptr;
                if (!t.keys.empty()) {
                    j["firstKeyTime"] = t.firstKeyTime();
                    j["lastKeyTime"] = t.lastKeyTime();
                }
                if (withKeys) {
                    json times = json::array();
                    for (const params::Key& k : t.keys) {
                        times.push_back(k.time);
                    }
                    j["keyTimes"] = std::move(times);
                    j["keyDetails"] = params::trackKeyDetails(t);
                }
                if (t.loopLength > 0.0) {
                    j["loopLength"] = t.loopLength;
                }
                tracks.push_back(std::move(j));
            }
            json cues = json::array();
            for (const params::Cue& c : engine.timeline().cues()) {
                cues.push_back(json{{"time", c.time},
                                    {"name", c.name},
                                    {"preset", c.preset},
                                    {"morphSeconds", c.morphSeconds},
                                    {"timeBase", params::timeBaseName(c.timeBase)}});
            }
            json out;
            out["enabled"] = engine.timeline().enabled;
            out["tracks"] = std::move(tracks);
            out["cues"] = std::move(cues);
            out["durationSeconds"] = engine.timeline().durationSeconds();
            out["playhead"] = json{{"seconds", engine.timelineClock().seconds},
                                   {"beats", engine.timelineClock().beats}};
            out["playing"] = engine.isPlaying();
            out["tempoBpm"] = engine.latestFrame().tempoBpm;
            out["phraseBars"] = engine.phraseBars();
            out["sectionPhrases"] = engine.sectionPhrases();
            if (!engine.timeline().unboundTargets().empty()) {
                out["unboundTargets"] = engine.timeline().unboundTargets();
                out["unboundWarning"] =
                    "these tracks name parameters this scene does not have; they animate nothing";
            }
            if (!engine.sequenceTargets().empty()) {
                out["ownedBySequence"] = engine.sequenceTargets();
                out["sequenceNote"] =
                    "tracks on these targets belong to the installed cinematic sequence and are "
                    "replaced whenever it is re-installed";
            }
            const auto summary = fmt::format("{} track(s), {} cue(s)",
                                             engine.timeline().tracks().size(),
                                             engine.timeline().cues().size());
            return ToolResult::ok(std::move(out), summary);
        });

    add(registry, "sequencer.add_keyframe", "Add a keyframe",
        "Key a parameter at a time, creating the track if it does not exist. Times are seconds by "
        "default, or beats -- use beats when the move has to land on the music, and read the tempo "
        "from sequencer.get_state rather than converting by hand. The target parameter must "
        "already exist: a track naming an unknown parameter animates nothing, so this refuses it.",
        schema::object(
            {{"target", schema::string("Parameter path to animate")},
             {"time", schema::number("Key time, in the chosen time base")},
             {"value", json{{"description", "Number or array; omit to key the current value"}}},
             {"component", schema::integer("Key only this component (0-based)", 0, 3)},
             {"interp", schema::string("Interpolation leaving this key",
                                       {"step", "linear", "smooth", "easein", "easeout", "easeinout",
                                        "bezier"})},
             {"timeBase", schema::string("Clock for 'time'", {"seconds", "beats"})},
             {"mode", schema::string("How the track meets the base value",
                                     {"replace", "add", "multiply"})},
             {"loopLength", schema::number("Repeat the whole track after this long, in its time base; 0 plays it once. "
                                           "Omit to leave the track's loop as it is", 0.0)}},
            {"target", "time"}),
        as(mutating(), ExecutionClass::Rebind),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string target = args.at("target").get<std::string>();
            params::IParameter* param = engine.params().find(target);
            if (param == nullptr) {
                // Guard (1). params::Timeline::bind skips unknown targets and says nothing; that
                // has cost this project two features already. It is not going to cost a third.
                return ToolResult::failure(
                    ToolErrorCode::NotFound,
                    fmt::format("no parameter '{}' -- a track on it would animate nothing", target),
                    "call parameter.search to find the canonical path first");
            }
            const int component = args.contains("component")
                                      ? static_cast<int>(args.at("component").get<double>())
                                      : -1;
            if (component >= static_cast<int>(param->componentCount())) {
                return ToolResult::failure(
                    ToolErrorCode::OutOfRange,
                    fmt::format("'{}' has {} component(s)", target, param->componentCount()));
            }
            const auto interp =
                params::keyInterpFromName(args.value("interp", std::string("smooth")))
                    .value_or(params::KeyInterp::Smooth);
            const auto timeBase =
                params::timeBaseFromName(args.value("timeBase", std::string("seconds")))
                    .value_or(params::TimeBase::Seconds);
            const double time = args.at("time").get<double>();

            // The engine's own recorder: it creates the track, keys the parameter's *current base*
            // and keeps the key list sorted. Then the value is overwritten if one was given, so a
            // caller that omits `value` gets "key what is there now", which is what an author
            // actually does.
            params::Track* track = engine.timeline().recordKey(engine.params(), target, component,
                                                               time, interp, timeBase);
            if (track == nullptr) {
                return ToolResult::failure(ToolErrorCode::Internal,
                                           fmt::format("could not create a track for '{}'", target));
            }
            if (args.contains("mode")) {
                if (const auto mode = params::trackModeFromName(args.at("mode").get<std::string>())) {
                    track->mode = *mode;
                }
            }
            if (args.contains("loopLength")) {
                track->loopLength = args.at("loopLength").get<double>();
            }
            std::string valueNote = "current value";
            if (args.contains("value")) {
                const std::size_t count = component >= 0 ? 1 : param->componentCount();
                auto values = readValueArg(args.at("value"), count);
                if (!values) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               values.error().message);
                }
                for (params::Key& key : track->keys) {
                    if (std::abs(key.time - time) > 1e-6) {
                        continue;
                    }
                    for (std::size_t i = 0; i < count && i < key.value.size(); ++i) {
                        key.value[i] = (*values)[i];
                    }
                }
                valueNote = json(*values).dump();
            }
            // Bind immediately, and report whether it took. A track added without a bind holds a
            // null parameter pointer until something else happens to rebind.
            if (auto r = engine.timeline().bind(engine.params()); !r) {
                log::warn("ai: timeline bind after add_keyframe: {}", r.error().message);
            }
            const params::Track* bound = engine.timeline().findTrack(target, component);
            json out;
            out["target"] = target;
            out["time"] = time;
            out["timeBase"] = params::timeBaseName(timeBase);
            out["interp"] = params::keyInterpName(interp);
            out["mode"] = params::trackModeName(track->mode);
            out["keys"] = track->keys.size();
            if (track->loopLength > 0.0) {
                out["loopLength"] = track->loopLength;
            }
            out["bound"] = bound != nullptr && bound->param != nullptr;
            out["value"] = valueNote;
            if (!out["bound"].get<bool>()) {
                return ToolResult::failure(
                    ToolErrorCode::Conflict,
                    fmt::format("the track on '{}' did not bind and would animate nothing", target),
                    "check the parameter still exists");
            }
            ctx.changes().note(target, fmt::format("keyframe at {} {}", time,
                                                   params::timeBaseName(timeBase)));
            return ToolResult::ok(std::move(out),
                                  fmt::format("keyed {} at {}", target, time));
        });

    add(registry, "sequencer.remove_track", "Remove a track",
        "Delete a timeline track and every key on it.",
        schema::object({{"target", schema::string("Parameter path the track drives")},
                        {"component", schema::integer("Which component's track", -1, 3)}},
                       {"target"}),
        [] {
            ToolAnnotations a = mutating();
            a.destructive = true;
            a.executionClass = ExecutionClass::Rebind;
            return a;
        }(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string target = args.at("target").get<std::string>();
            const int component = args.contains("component")
                                      ? static_cast<int>(args.at("component").get<double>())
                                      : -1;
            auto& tracks = engine.timeline().tracks();
            const auto it = std::find_if(tracks.begin(), tracks.end(), [&](const params::Track& t) {
                return t.target == target && t.component == component;
            });
            if (it == tracks.end()) {
                return ToolResult::failure(
                    ToolErrorCode::NotFound,
                    fmt::format("no track on '{}' (component {})", target, component),
                    "call sequencer.get_state to list the tracks");
            }
            const std::size_t keys = it->keys.size();
            engine.timeline().removeTrack(static_cast<std::size_t>(it - tracks.begin()));
            if (auto r = engine.timeline().bind(engine.params()); !r) {
                log::warn("ai: timeline bind after remove_track: {}", r.error().message);
            }
            ctx.changes().note(target, fmt::format("track removed ({} key(s))", keys));
            json out;
            out["target"] = target;
            out["keysRemoved"] = keys;
            out["tracksRemaining"] = tracks.size();
            return ToolResult::ok(std::move(out), "removed track on " + target);
        });

    // ADR-2408: the two edits a timeline needs on ONE key. A key has no id of its own; its identity
    // is its track (target + component) and its time, which is unique within a track (addKey merges
    // keys within 1e-6 of each other), so the tools name a key by that time, in the track's own
    // time base.
    {
        // Finds the track and the key; on a bad id, fills `failure` and touches nothing.
        struct Found {
            params::Track* track = nullptr;
            std::size_t index = 0;
            std::optional<ToolResult> failure;
        };
        static const auto findKey = [](app::Engine& engine, const json& args) -> Found {
            constexpr double tolerance = 1e-6;
            Found f;
            const std::string target = args.at("target").get<std::string>();
            const int component = args.contains("component")
                                      ? static_cast<int>(args.at("component").get<double>())
                                      : -1;
            const double time = args.at("time").get<double>();
            f.track = engine.timeline().findTrack(target, component);
            if (f.track == nullptr) {
                f.failure = ToolResult::failure(
                    ToolErrorCode::NotFound,
                    fmt::format("no track on '{}' (component {})", target, component),
                    "call sequencer.get_state to list the tracks");
                return f;
            }
            for (std::size_t i = 0; i < f.track->keys.size(); ++i) {
                if (std::abs(f.track->keys[i].time - time) <= tolerance) {
                    f.index = i;
                    return f;
                }
            }
            f.failure = ToolResult::failure(
                ToolErrorCode::NotFound,
                fmt::format("no key at {} on '{}' (component {}); the track has {} key(s)", time, target,
                            component, f.track->keys.size()),
                "name the key by its exact time in the track's own time base");
            return f;
        };

        add(registry, "sequencer.move_key", "Move a keyframe",
            "Move one key of a track to a new time, keeping its value, interpolation and tangents. The "
            "key is named by its track (target and component) and its current time, in the track's "
            "own time base. Refused, with nothing changed, if there is no such track or key, or if "
            "another key is already at the new time (this never replaces a key). Keys stay sorted. "
            "Not allowed while a live show runs.",
            schema::object(
                {{"target", schema::string("Parameter path the track drives")},
                 {"component", schema::integer("Which component's track (-1 or omitted: all)", -1, 3)},
                 {"time", schema::number("The key's current time, in the track's time base")},
                 {"newTime", schema::number("Where the key moves to, in the track's time base", 0.0)}},
                {"target", "time", "newTime"}),
            withLive(as(mutating(), ExecutionClass::Rebind), LiveShow::Never, kLiveWhyKeyEdit),
            [](const json& args, ToolContext& ctx) -> ToolResult {
                app::Engine& engine = ctx.engine();
                const double newTime = args.at("newTime").get<double>();
                Found f = findKey(engine, args);
                if (f.failure) {
                    return std::move(*f.failure);
                }
                if (!std::isfinite(newTime) || newTime < 0.0) {
                    return ToolResult::failure(ToolErrorCode::OutOfRange,
                                               "'newTime' must be a finite time of 0 or more");
                }
                params::Track& track = *f.track;
                const double oldTime = track.keys[f.index].time;
                for (std::size_t i = 0; i < track.keys.size(); ++i) {
                    if (i != f.index && std::abs(track.keys[i].time - newTime) <= 1e-6) {
                        return ToolResult::failure(
                            ToolErrorCode::Conflict,
                            fmt::format("another key is already at {} on '{}'", newTime, track.target),
                            "move it to a free time, or delete the other key first");
                    }
                }
                track.keys[f.index].time = newTime;
                track.sortKeys();
                if (auto r = engine.timeline().bind(engine.params()); !r) {
                    log::warn("ai: timeline bind after move_key: {}", r.error().message);
                }
                ctx.changes().note(track.target, fmt::format("key moved {} -> {}", oldTime, newTime));
                json out;
                out["target"] = track.target;
                out["component"] = track.component;
                out["from"] = oldTime;
                out["to"] = newTime;
                out["timeBase"] = params::timeBaseName(track.timeBase);
                out["keys"] = track.keys.size();
                return ToolResult::ok(std::move(out), fmt::format("moved key {} -> {}", oldTime, newTime));
            });

        add(registry, "sequencer.delete_key", "Delete a keyframe",
            "Delete one key of a track. The key is named by its track (target and component) and its "
            "time, in the track's own time base. Refused, with nothing changed, if there is no such "
            "track or key, or if it is the track's only key (a track with no keys animates nothing: "
            "use sequencer.remove_track). Not allowed while a live show runs.",
            schema::object(
                {{"target", schema::string("Parameter path the track drives")},
                 {"component", schema::integer("Which component's track (-1 or omitted: all)", -1, 3)},
                 {"time", schema::number("The key's time, in the track's time base")}},
                {"target", "time"}),
            [] {
                ToolAnnotations a = mutating();
                a.destructive = true;
                a.executionClass = ExecutionClass::Rebind;
                return withLive(a, LiveShow::Never, kLiveWhyKeyEdit);
            }(),
            [](const json& args, ToolContext& ctx) -> ToolResult {
                app::Engine& engine = ctx.engine();
                Found f = findKey(engine, args);
                if (f.failure) {
                    return std::move(*f.failure);
                }
                params::Track& track = *f.track;
                if (track.keys.size() <= 1) {
                    return ToolResult::failure(
                        ToolErrorCode::Conflict,
                        fmt::format("the key at {} is the only key on '{}'", track.keys[f.index].time,
                                    track.target),
                        "call sequencer.remove_track to delete the whole track");
                }
                const double time = track.keys[f.index].time;
                track.keys.erase(track.keys.begin() + static_cast<std::ptrdiff_t>(f.index));
                if (auto r = engine.timeline().bind(engine.params()); !r) {
                    log::warn("ai: timeline bind after delete_key: {}", r.error().message);
                }
                ctx.changes().note(track.target, fmt::format("key at {} deleted", time));
                json out;
                out["target"] = track.target;
                out["component"] = track.component;
                out["time"] = time;
                out["keysRemaining"] = track.keys.size();
                return ToolResult::ok(std::move(out), fmt::format("deleted key at {}", time));
            });
    }

    add(registry, "sequencer.set_playhead", "Move the playhead",
        "Seek the transport to a time in seconds. Use this to look at a moment in the piece before "
        "or after changing it.",
        schema::object({{"seconds", schema::number("Position, in seconds", 0.0)}}, {"seconds"}),
        [] {
            ToolAnnotations a;
            a.requiresMainThread = true;
            a.idempotent = true;
            // Session state, not project state: seeking changes what you are looking at, not what
            // would be saved, so it is outside the transaction and says so.
            a.mutatesSession = true;
            return withLive(a, LiveShow::Never, "a seek moves the show's own clock");
        }(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const double seconds = args.at("seconds").get<double>();
            ctx.engine().seekSeconds(seconds);
            json out;
            out["seconds"] = ctx.engine().playheadSeconds();
            out["beats"] = ctx.engine().timelineClock().beats;
            return ToolResult::ok(std::move(out), fmt::format("playhead at {:.2f}s", seconds));
        });
}

// ================================================================================================
// audio.*  /  signal.*  /  modulation.*
// ================================================================================================

void registerAudioTools(ToolRegistry& registry) {
    // The piece, as opposed to the tracks it bakes into. `sequencer.get_state` above reports
    // `params::Timeline` -- the baked result -- which is the right thing to keyframe against and the
    // wrong thing to reason about: it cannot say what a shot is, when it cuts, or what the song does
    // underneath it. Until this existed the assistant could add a keyframe to a music video and not
    // be able to answer "what shots are in it".
    //
    // Read-only, and deliberately so for now: editing a sequence means re-baking it, and a bake
    // replaces every track it owns (`ownedBySequence` in `sequencer.get_state`), so a mutating
    // version needs the transaction story worked out first.
    add(registry, "sequence.get_state", "Cinematic sequence",
        "The music video itself: its shots and when each one cuts, the scenes they cut between, the "
        "actors and the animation clips they play, the text overlays, and the section markers of "
        "the song. Also the music's own shape -- tempo, how many beats were detected, and the beats "
        "themselves around a moment you name. This is what to read before placing or judging a "
        "shot; `sequencer.get_state` reports the baked tracks, not the piece.",
        schema::object(
            {{"beatsAround", schema::number("Return the individual beat times near this second. "
                                            "Omit for the summary alone, which is usually enough.")},
             {"beatWindow", schema::number("Half-width in seconds around `beatsAround` (default 4)")},
             {"limit", schema::integer("Maximum shots, actors and overlays each (default 40)", 1,
                                       kMaxLimit)}}),
        readOnly(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const seq::Sequence& piece = engine.sequence();
            const std::size_t limit = limitOf(args);
            json out;
            out["name"] = piece.name;
            out["durationSeconds"] = piece.duration();

            // The song. `audio.get_analysis` answers "what does it sound like at the playhead"; this
            // answers "what shape is it", which is the question a cut is made against.
            json audio;
            audio["hasAudio"] = engine.hasAudio();
            if (engine.hasAudio()) {
                audio["file"] = engine.audioPath().filename().generic_string();
                audio["durationSeconds"] = engine.durationSeconds();
            }
            if (engine.songSetAside()) {
                audio["songNotInUse"] = songNotInUse(engine);
            }
            if (const analysis::AnalysisTrack* track = engine.track(); track != nullptr) {
                const std::vector<double>& beats = engine.beatGrid().beats.beatTimes; // ADR-1581: the clock's grid
                audio["beatSource"] = avgen::audio::feedValue(engine.beatGrid().sourceKey);
                audio["beatCount"] = beats.size();
                if (!beats.empty()) {
                    audio["firstBeatSeconds"] = beats.front();
                    audio["lastBeatSeconds"] = beats.back();
                }
                if (args.contains("beatsAround") && !beats.empty()) {
                    const double centre = args.value("beatsAround", 0.0);
                    const double half = std::max(args.value("beatWindow", 4.0), 0.0);
                    json near = json::array();
                    for (const double beat : beats) {
                        if (beat >= centre - half && beat <= centre + half) {
                            near.push_back(beat);
                        }
                    }
                    audio["beatsNear"] = std::move(near);
                    audio["beatsNearWindow"] = json{{"centre", centre}, {"halfWidth", half}};
                }
            }
            // ADR-2179: the tempo in force (the beat clock's: an override, a MIDI clock, the file's tag or the
            // analysis), not the last published analysis frame's, which is 0 on a host that has run no frame.
            auto [tempoSource, tempoBpm] = engine.resolvedTempo();
            if (tempoSource == avgen::audio::TempoProvenance::None && engine.beatGrid().beats.tempoBpm > 0.0f) {
                // Nothing published yet: the analysed grid's own tempo, the one the beat clock will run on.
                tempoSource = avgen::audio::TempoProvenance::Detected;
                tempoBpm = static_cast<double>(engine.beatGrid().beats.tempoBpm);
            }
            audio["tempoBpm"] = tempoBpm;
            audio["tempoSource"] = std::string(avgen::audio::tempoProvenanceName(tempoSource));
            out["audio"] = std::move(audio);

            json scenes = json::array();
            for (const seq::SceneSlot& slot : piece.scenes) {
                scenes.push_back(json{{"id", slot.id}, {"node", slot.node}, {"file", slot.file}});
            }
            out["scenes"] = std::move(scenes);

            json shots = json::array();
            for (std::size_t i = 0; i < piece.shots.size() && i < limit; ++i) {
                const seq::Shot& shot = piece.shots[i];
                json j;
                j["index"] = i;
                j["name"] = shot.name;
                j["startSeconds"] = shot.startSeconds;
                j["durationSeconds"] = shot.durationSeconds;
                j["endSeconds"] = shot.endSeconds();
                j["scene"] = shot.scene;
                j["camera"] = json{{"kind", seq::cameraKindName(shot.camera.kind)},
                                   {"lookAtActor", shot.camera.lookAtActor},
                                   {"keys", shot.camera.keys.size()}};
                j["transitionIn"] = json{{"kind", seq::transitionKindName(shot.in.kind)},
                                         {"seconds", shot.in.seconds}};
                j["transitionOut"] = json{{"kind", seq::transitionKindName(shot.out.kind)},
                                          {"seconds", shot.out.seconds}};
                j["tracks"] = shot.tracks.size();
                shots.push_back(std::move(j));
            }
            out["shots"] = std::move(shots);
            out["shotCount"] = piece.shots.size();

            json actors = json::array();
            for (std::size_t i = 0; i < piece.actors.size() && i < limit; ++i) {
                const seq::Actor& actor = piece.actors[i];
                json clips = json::array();
                for (const seq::ClipCue& cue : actor.clips) {
                    clips.push_back(json{{"timeSeconds", cue.timeSeconds},
                                         {"clip", cue.clip},
                                         {"speed", cue.speed}});
                }
                actors.push_back(json{{"id", actor.id},
                                      {"node", actor.nodeName()},
                                      {"visible", actor.visible},
                                      {"positionKeys", actor.keys.size()},
                                      {"pathActive", actor.path.active},
                                      {"clips", std::move(clips)}});
            }
            out["actors"] = std::move(actors);
            out["actorCount"] = piece.actors.size();

            json overlays = json::array();
            for (std::size_t i = 0; i < piece.overlays.size() && i < limit; ++i) {
                const seq::OverlayCue& cue = piece.overlays[i];
                overlays.push_back(json{{"id", cue.id},
                                        {"content", cue.content},
                                        {"style", cue.style},
                                        {"startSeconds", cue.startSeconds},
                                        {"endSeconds", cue.endSeconds}});
            }
            out["overlays"] = std::move(overlays);
            out["overlayCount"] = piece.overlays.size();

            // Sections and cues in full -- there are a handful and they are the landmarks a shot is
            // placed against. Beat markers are counted rather than listed: a three-minute song has
            // hundreds, and `audio.beatsNear` is the bounded way to ask for the ones that matter.
            json sections = json::array();
            json cues = json::array();
            std::size_t beatMarkers = 0;
            for (const seq::Marker& marker : piece.markers) {
                switch (marker.kind) {
                case seq::MarkerKind::Section:
                    sections.push_back(json{{"timeSeconds", marker.timeSeconds}, {"name", marker.name}});
                    break;
                case seq::MarkerKind::Cue:
                    cues.push_back(json{{"timeSeconds", marker.timeSeconds}, {"name", marker.name}});
                    break;
                case seq::MarkerKind::Beat:
                    ++beatMarkers;
                    break;
                }
            }
            out["sections"] = std::move(sections);
            out["cues"] = std::move(cues);
            out["beatMarkers"] = beatMarkers;
            out["events"] = piece.events.size();

            const auto summary =
                fmt::format("{} shot(s), {} actor(s), {} overlay(s) over {:.1f} s",
                            piece.shots.size(), piece.actors.size(), piece.overlays.size(),
                            piece.duration());
            return ToolResult::ok(std::move(out), summary);
        });

    add(registry, "audio.get_analysis", "Audio analysis",
        "What the analyzer currently hears: loudness, the five frequency bands (auto-gained, and as "
        "long-term levels), spectral centroid, a loudness-independent energy, the onset rate, stereo "
        "width, the onset and its register, tempo and beat position in musical time (which "
        "beat of which bar), plus when each musical event (beat, downbeat, build, break, drop, "
        "impact) last fired. This is the state audio-reactive work is built on.",
        noArgs(), readOnly(),
        [](const json&, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            engine.settle(); // ADR-2179: a host that runs no frames publishes the frame at the playhead
            json out;
            out["hasAudio"] = engine.hasAudio();
            // ADR-2179: before any frame has published one (a host that runs no frames, a playhead before the first
            // analysis hop), the analysis track's own frame at the playhead: the frame the next step publishes.
            const analysis::AnalysisTrack* track = engine.track();
            const bool fromTrack = !engine.hasFrame() && track != nullptr && !track->empty();
            out["hasFrame"] = engine.hasFrame() || fromTrack;
            out["frameFrom"] = engine.hasFrame() ? "published" : fromTrack ? "track" : "none";
            if (!engine.hasFrame() && !fromTrack) {
                out["note"] = engine.hasAudio() ? "no analysis yet: the track is still being analyzed"
                                                : "no analysis frame: the project has no audio";
                return ToolResult::ok(std::move(out), "no analysis yet");
            }
            const analysis::AnalysisFrame& f = fromTrack ? track->at(engine.positionSeconds()) : engine.latestFrame();
            out["timeSeconds"] = f.timeSeconds;
            out["rms"] = f.rms;
            out["peak"] = f.peak;
            json bands = json::array();
            for (std::uint32_t i = 0; i < f.bandCount && i < analysis::kMaxBands; ++i) {
                bands.push_back(f.bands[i]);
            }
            out["bands"] = std::move(bands);
            out["bandNames"] = json::array({"bass", "lowMid", "mid", "highMid", "treble"});
            out["spectralCentroid"] = f.centroidNorm;
            out["spectralFlux"] = f.flux;
            out["onsetStrength"] = f.onsetStrength;
            out["tempoBpm"] = f.tempoBpm;
            out["tempoConfidence"] = f.tempoConfidence;
            out["beatCount"] = f.beatCount;
            out["beatPhase"] = f.beatPhase;
            // ADR-896: where the playhead is in musical time -- the meter every bar is counted by.
            const analysis::Meter meter = engine.meter();
            // `downbeatDetected` and `phraseDetected` say where those two came from: the analysis (true), or a pinned
            // value or the default (false), so a setting left on "detect" can show what the analysis decided.
            const app::Engine::MeterSource meterFrom = engine.meterSource();
            out["musical"] = json{{"beats", engine.musicalBeats()},
                                  {"barPhase", engine.barPhase()},
                                  {"beatsPerBar", meter.beatsPerBar},
                                  {"phraseBars", meter.phraseBars},
                                  {"downbeatBeat", meter.downbeat},
                                  {"downbeatDetected", meterFrom.downbeatDetected},
                                  {"phraseDetected", meterFrom.phraseDetected},
                                  {"beatsPerBarDetected", engine.beatGrid().beatsPerBar > 0},
                                  {"downbeatConfidence", meterFrom.downbeatDetected
                                                             ? music::toldBarLines(engine.beatGrid(), meterFrom.downbeatConfidence)
                                                             : 0.0}};
            // ADR-897: the level-free measures; ADR-1604: the latest onset's register.
            json levels = json::array();
            for (std::uint32_t i = 0; i < f.bandCount && i < analysis::kMaxBands; ++i) {
                levels.push_back(f.bandLevels[i]);
            }
            out["bandLevels"] = std::move(levels);
            out["energy"] = f.energy;
            out["onsetRate"] = f.onsetRate;
            if (f.stereo) {
                out["width"] = f.width;
            }
            out["onsetRegister"] = json{{"low", f.onsetRegister[0]}, {"mid", f.onsetRegister[1]},
                                        {"high", f.onsetRegister[2]}};
            json events = json::object();
            for (std::size_t i = 0; i < engine.music().eventCount(); ++i) {
                const auto event = static_cast<signals::MusicalEvent>(i);
                const double when = engine.music().lastEventTime(event);
                events[signals::musicalEventName(event)] =
                    when <= app::MusicRuntime::kNever ? json(nullptr) : json(when);
            }
            out["lastEventSeconds"] = std::move(events);
            return ToolResult::ok(std::move(out), "analysis");
        });

    add(registry, "signal.list", "List signals",
        "Every named control signal on the bus and its current value: audio bands, tempo, beat "
        "phase, musical events, time, MIDI/OSC control channels and any LFO or macro sources. One that cannot move in "
        "this project as it stands says why in `cannotRun`. "
        "These are the sources a modulation route can be built from -- use the exact names here. `sources` lists "
        "the signal sources in the project (lfo, noise, random, envelope, timeline, macro) with their kind, outputs, "
        "settings and parameter values; signal.create_source, signal.set_source and signal.remove_source change them. "
        "A long list comes as short rows, a page at a time (`nextOffset`, `sourcesNextOffset`); narrow it with "
        "`query`, or pass `detail`, for every field.",
        schema::object({{"query", schema::string("Case-insensitive fragment of a name or label, e.g. 'bass', 'kick'")},
                        {"eventsOnly", schema::boolean("Only momentary event signals")},
                        {"limit", schema::integer("Maximum results", 1, kMaxLimit)},
                        {"offset", schema::integer("Where to go on from: the last page's nextOffset", 0)},
                        {"sourcesOffset", schema::integer("The same for `sources`: the last page's sourcesNextOffset", 0)},
                        {"detail", schema::boolean("true: every field; false: short rows. Absent: every field when it is short enough")}}),
        readOnly(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string query = args.value("query", std::string{});
            const bool eventsOnly = args.value("eventsOnly", false);
            const std::size_t limit = limitOf(args);
            app::Engine& engine = ctx.engine();
            engine.setKeepFrameEvents(true); // ADR-2179: from now on, every frame's events are kept for this read
            engine.settle();                 // ADR-2179: a host that runs no frames evaluates the one it is on
            const signals::SignalBus& bus = engine.signals();
            const std::vector<float>& frameEvents = engine.frameEvents();
            std::vector<json> list; // the matches from `offset`, at most `limit`
            const std::size_t offset = offsetOf(args);
            std::size_t matched = 0;
            const scene::SceneLivenessFacts facts(engine.livenessInputs()); // ADR-3320
            for (signals::SignalId id = 0; id < bus.size(); ++id) {
                const signals::SignalInfo& info = bus.info(id);
                if (eventsOnly && !info.isEvent) {
                    continue;
                }
                // The query matches what a signal is called and what it is ("kick", "density").
                if (!containsNoCase(info.name, query) && !containsNoCase(info.label, query)) {
                    continue;
                }
                ++matched;
                if (matched > offset && list.size() < limit) {
                    json entry = signalJson(bus, id, &frameEvents);
                    if (app::Engine& seen = engine.seenByAgent(); &seen != &engine) {
                        // ADR-3342: a macro, an envelope, the state: what they are with nobody playing.
                        if (const auto other = seen.signals().find(info.name)) {
                            entry = signalJson(seen.signals(), *other);
                        }
                    }
                    if (engine.playingApart() && !engine.personReading() && fromLiveInput(info.name, engine.liveSonic(), engine.chordPlayed())) {
                        entry["value"] = kHeldBack; // ADR-3342
                        entry.erase("fired");
                    }
                    // ADR-3320: a signal that cannot run in the project as it stands says so.
                    const params::liveness::SignalFacts source = facts.signal(info.name);
                    if (const std::string& why = source.silentBecause.empty() ? source.liveOnlyBecause
                                                                              : source.silentBecause;
                        !why.empty()) {
                        entry["cannotRun"] = why;
                    }
                    list.push_back(std::move(entry));
                }
            }
            // ADR-3420: every field when that is short; else short rows, both lists a page at a time.
            const json found = eventsOnly ? json::array() : signalSourcesJson(engine, query);
            std::vector<json> sources(found.begin(), found.end());
            const bool detail = args.value("detail", api::jsonCharacters(json(list)) + api::jsonCharacters(found) <= kDetailedListChars);
            if (!detail) {
                for (json& entry : list) {
                    entry.erase("min");
                    entry.erase("max");
                }
                for (json& source : sources) {
                    source = json{{"kind", source.at("kind")}, {"name", source.at("name")}, {"outputs", source.at("outputs")}};
                }
            }
            Page signalPage = pageOf(list, 0, limit, detail ? 11'000 : 10'000);
            Page sourcePage = pageOf(sources, static_cast<std::size_t>(std::max(0.0, args.value("sourcesOffset", 0.0))), kMaxLimit, 7'000);
            const std::size_t end = offset + signalPage.items.size();
            json out;
            out["signals"] = std::move(signalPage.items);
            out["matched"] = matched;
            out["nextOffset"] = end < matched ? json(end) : json(nullptr);
            out["detail"] = detail;
            out["sources"] = std::move(sourcePage.items);
            out["sourcesMatched"] = sources.size();
            out["sourcesNextOffset"] = sourcePage.next ? json(*sourcePage.next) : json(nullptr);
            return ToolResult::ok(std::move(out), fmt::format("{} signal(s){}", matched, end < matched ? fmt::format("; the next from offset {}", end) : ""));
        });

    // ADR-2432: the feeds, the tempo override and the beat anchor, as a read of their own. They are blocks of the
    // project document (`feeds`, `transport`), and the only other read of them is `document.get {project}`, a
    // whole-document serialisation that is `never` during a show.
    addContract(registry, "audio.get_feeds", "Feeds, tempo override and beat anchor",
        "What the project says about its audio inputs, without the whole document: `feeds` (which stems or channels "
        "run the beat, the causal onsets and the response; `{}` means the mix feeds everything), `transport` (the loop "
        "and the artist's tempo, as the project file's `transport` block), and the tempo override and beat anchor "
        "pulled out of it. The tempo the analysis detected is `audio.get_analysis`; only a tempo the artist set is "
        "here. The shapes are the blocks document.patch {document: project} edits, so a read here names what a patch "
        "changes.",
        noArgs(), readOnly(),
        schema::object({{"feeds", schema::object(json::object(), {}, true)},
                        {"transport", schema::object(json::object(), {}, true)},
                        {"tempoOverride", anything("{bpm, source} the artist's tempo, or null when none is set")},
                        {"beatAnchor", anything("The marked beat, in seconds, or null")}},
                       {"feeds", "transport", "tempoOverride", "beatAnchor"}),
        3,
        [](const json&, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            json feeds = engine.projectBlock("feeds");
            json transport = engine.projectBlock("transport");
            json out;
            out["feeds"] = feeds.is_object() ? std::move(feeds) : json::object();
            out["transport"] = transport.is_object() ? std::move(transport) : json::object();
            const json& tempo = out["transport"].contains("tempo") ? out["transport"]["tempo"] : json();
            out["tempoOverride"] = tempo.is_object() ? json{{"bpm", tempo.value("bpm", 0.0)},
                                                           {"source", tempo.value("source", std::string{})}}
                                                     : json(nullptr);
            out["beatAnchor"] = tempo.is_object() && tempo.contains("anchor") ? tempo.at("anchor") : json(nullptr);
            const std::string summary = out["tempoOverride"].is_null() ? "no tempo override" : "tempo override set";
            return ToolResult::ok(std::move(out), summary);
        });

    // ---- analysis stems (ADR-2158) ------------------------------------------------------------------------
    //
    // A stem is analysis only (ADR-1520): never played, never mixed. Importing one is `Engine::setStems` with
    // one more entry, so the tools and Studio's sequence panel share one path. ADR-2431: the list is the project's
    // `assets.stems` block, which the snapshot and the edit capture hold (ADR-2397), so both tools are one undoable
    // edit (`projectAudio`); the copied file stays in the project's assets.
    json importStemOutput = stemFieldsSchema();
    importStemOutput["sha256"] = schema::string("SHA-256 of the file");
    importStemOutput["size"] = schema::integer("Bytes");
    importStemOutput["duplicate"] = schema::boolean("These bytes were already in the project; nothing was copied");
    importStemOutput["signals"] =
        schema::array(signalEntrySchema(), "Every stem.<key>.* signal now on the bus, read back from it");
    importStemOutput["roleSignals"] =
        schema::array(schema::string("name"), "role.<role>.*: the first active stem of the role publishes these");
    importStemOutput["analysisMs"] = schema::number("Host-thread time the analysis took, milliseconds");
    addContract(registry, "audio.import_stem", "Import an analysis stem",
        "Copy a stem (one part of the song: drums, bass, ...) into the open project's audio/ folder, record it "
        "in assets/manifest.json, and analyze it beside the mix. A stem is analysis only -- never played or mixed -- "
        "and publishes its own signals, stem.<key>.* (active, rms, peak, level, onset, onsetStrength, the five bands, "
        "centroid, width, onsetLow/Mid/High), which `signals` lists as they are on the bus now; route them with "
        "modulation.create. `key` is that identity: lower-case letters, digits and _, unique in the project, and "
        "never changed by a relabel. `role` (default other) is the artist's statement of what the stem is, never "
        "inferred; role.<role>.* follows the first stem of each role. Importing the same bytes again reuses the "
        "project's copy. One undoable edit (assets.stems): a rollback or an undo takes the stem out of the list, and "
        "the copied file stays in the project's assets unless a rolled-back transaction made it and nothing names it."
        AVGEN_SOUND_IMPORT_TOOL_RULE,
        schema::object({{"file", schema::string("Path to the stem's audio file (wav, aiff, flac, mp3)")},
                        {"key", schema::string("The signal identity, stem.<key>.*: [a-z0-9_]+, unique, e.g. drums")},
                        {"role", schema::string("What the stem is (default other)", stemRoleNames())},
                        {"label", schema::string("Free text shown to the artist (default: the key)")},
                        {"offset", schema::number("Seconds into the project the stem's first sample sits (default 0)")},
                        {"gainDb", schema::number("Trim before analysis, dB (default 0)",
                                                  static_cast<double>(analysis::kMinTrimDb),
                                                  static_cast<double>(analysis::kMaxTrimDb))},
                        {"source", schema::object({{"file", schema::string("The file the client exported")},
                                                   {"tool", schema::string("The exporting tool")},
                                                   {"toolVersion", schema::string("Its version")}})}},
                       {"file", "key"}),
        projectAudio(false, "it changes what the audience is hearing"),
        schema::object(importStemOutput,
                       {"key", "label", "role", "offsetSeconds", "gainDb", "path", "sha256", "size", "duplicate",
                        "analysis", "signals", "roleSignals", "analysisMs"},
                       true),
        2,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string given = args.value("file", std::string{});
            if (given.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "no file named", {}, json{{"field", "file"}});
            }
            const std::string key = args.value("key", std::string{});
            if (!audio::validStemKey(key) || key.size() > 64) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           fmt::format("'{}' is not a usable stem key", key),
                                           "use 1-64 lower-case letters, digits and _, e.g. drums: it becomes the "
                                           "signal names stem.<key>.*",
                                           json{{"field", "key"}});
            }
            audio::SourceRole role = audio::SourceRole::Other;
            if (args.contains("role")) {
                const auto parsed = args.at("role").is_string()
                                        ? audio::sourceRoleFromName(args.at("role").get<std::string>())
                                        : std::nullopt;
                if (!parsed) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               fmt::format("role {} is not a stem role", args.at("role").dump()),
                                               "choose one of: " + stemRoleList(),
                                               json{{"field", "role"}, {"valid", stemRoleNames()}});
                }
                role = *parsed;
            }
            const double offset = args.value("offset", 0.0);
            const double gainDb = args.value("gainDb", 0.0);
            if (!std::isfinite(offset)) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "offset must be a finite number of seconds",
                                           {}, json{{"field", "offset"}});
            }
            if (!(gainDb >= analysis::kMinTrimDb && gainDb <= analysis::kMaxTrimDb)) {
                return ToolResult::failure(ToolErrorCode::OutOfRange,
                                           fmt::format("gainDb {} is outside {}..{} dB", gainDb, analysis::kMinTrimDb,
                                                       analysis::kMaxTrimDb),
                                           {}, json{{"field", "gainDb"}});
            }
            if (engine.projectPath().empty()) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                           "this session has no project to import into",
                                           "use project.create or project.open first: the stem is copied into the "
                                           "project's assets folder");
            }
            for (const app::Engine::StemState& stem : engine.stems()) {
                if (stem.source.key == key) {
                    return ToolResult::failure(ToolErrorCode::Conflict,
                                               fmt::format("the project already has a stem keyed '{}'", key),
                                               "choose another key, or audio.remove_stem the existing one first "
                                               "(routes on stem.<key>.* follow the key)",
                                               json{{"field", "key"}});
                }
            }
            const auto source = ctx.paths().forImport(given);
            if (!source) return ToolResult::failure(source.error());
            std::error_code ec;
            if (!std::filesystem::is_regular_file(*source, ec)) {
                return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("'{}' is not a file", given));
            }
            if (!isAudioExtension(source->extension().string())) {
                return ToolResult::failure(ToolErrorCode::Unsupported,
                                           fmt::format("'{}' is not an audio file", source->filename().string()),
                                           "a stem is a wav, aiff, flac or mp3 file");
            }
            if (auto refused = ctx.paths().projectWriteRefusal()) return ToolResult::failure(std::move(*refused));
            auto hash = sha256File(*source);
            if (!hash) return ToolResult::failure(ToolErrorCode::Unavailable, hash.error().message);
            const auto bytes = static_cast<std::uint64_t>(std::filesystem::file_size(*source, ec));
            const std::filesystem::path projectDir = ctx.paths().projectFolder();
            const auto stemsDir = ctx.paths().forWrite((projectDir / "audio").string());
            if (!stemsDir) return ToolResult::failure(stemsDir.error());
            // Read before anything is written: a manifest this build cannot read is refused, never overwritten.
            auto manifest = assets::readManifest(projectDir);
            if (!manifest) {
                return ToolResult::failure(ToolErrorCode::FailedPrecondition, manifest.error().message,
                                           "repair or move assets/manifest.json, then import again");
            }

            // The same bytes already in the project's assets: that file, and no copy (ADR-2156's identity rule).
            std::filesystem::path target;
            for (const std::filesystem::path root : {projectDir / "assets", projectDir / "audio"}) {
                for (const auto& entry : std::filesystem::recursive_directory_iterator(
                         root, std::filesystem::directory_options::skip_permission_denied, ec)) {
                    if (!entry.is_regular_file(ec)) continue;
                    if (entry.is_symlink(ec) && !ctx.paths().forRead(entry.path().string())) continue; // ADR-2208
                    const std::string filename = entry.path().filename().string();
                    if (filename == "manifest.json" || filename.starts_with(".")) continue;
                    if (std::filesystem::file_size(entry.path(), ec) != bytes) continue;
                    auto existing = sha256File(entry.path());
                    const bool named = root.filename() == "audio" || !ctx.paths().assetIdFor(entry.path()).empty();
                    if (existing && *existing == *hash && named) {
                        target = entry.path();
                        break;
                    }
                }
                if (!target.empty()) break;
            }
            const bool duplicate = !target.empty();
            if (duplicate) {
                ctx.noteUsedFile(target); // a rollback of the import that made it must not delete it (rule 3)
            } else {
                std::filesystem::create_directories(*stemsDir, ec);
                if (ec) {
                    return ToolResult::failure(ToolErrorCode::Unavailable,
                                               "cannot create the project's stems folder: " + ec.message());
                }
                // Another stem's file with this name is never overwritten: its analysis would change under it.
                target = *stemsDir / source->filename();
                for (int n = 2; std::filesystem::exists(target, ec); ++n) {
                    target = *stemsDir / fmt::format("{}-{}{}", source->stem().string(), n,
                                                     source->extension().string());
                }
                if (auto refused = refusedPlace(ctx, {target})) {
                    return ToolResult::failure(std::move(*refused));
                }
                if (!copyIntoProject(ctx, *source, target, ec)) {
                    return ToolResult::failure(ToolErrorCode::Unavailable, "cannot copy the stem: " + ec.message());
                }
            }

            // The analysis, on the copy the project will load. setStems re-analyses only what changed.
            std::vector<audio::StemSource> previous;
            for (const app::Engine::StemState& stem : engine.stems()) {
                previous.push_back(stem.source);
            }
            audio::StemSource added;
            added.key = key;
            added.label = args.value("label", std::string{});
            if (added.label.empty()) added.label = key;
            added.file = target;
            added.offsetSeconds = offset;
            added.role = role;
            added.gainDb = static_cast<float>(gainDb);
            std::vector<audio::StemSource> next = previous;
            next.push_back(added);
            const auto started = std::chrono::steady_clock::now();
            engine.setStems(std::move(next));
            const double analysisMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            const auto& stems = engine.stems();
            const auto it = std::find_if(stems.begin(), stems.end(),
                                         [&](const app::Engine::StemState& s) { return s.source.key == key; });
            if (it == stems.end() || it->source.file != target) {
                engine.setStems(std::move(previous));
                return ToolResult::failure(ToolErrorCode::Internal, fmt::format("the stem '{}' was not installed", key));
            }
            if (!it->report.ok()) {
                std::string why;
                for (const audio::StemDiagnostic& d : it->report.diagnostics) {
                    if (d.severity == audio::StemSeverity::Error) why = d.message;
                }
                // The stem list goes back to what it was; the call's log removes the copy.
                engine.setStems(std::move(previous));
                return ToolResult::failure(ToolErrorCode::Unsupported,
                                           why.empty() ? std::string("the stem could not be analyzed") : why,
                                           "check the file decodes; nothing was kept");
            }
            const json stemOut = stemJson(*it, ctx);

            // The manifest names the file with what the analysis found.
            const std::string rel = target.lexically_relative(projectDir).generic_string();
            const json clientSource = args.contains("source") ? args.at("source") : json(nullptr);
            const assets::ManifestEntry* known = manifest->findByPath(rel);
            // The manifest lists what is under assets/; the audio/ folder is the project's own and has no asset id.
            if (!ctx.paths().assetIdFor(target).empty() &&
                (known == nullptr || manifest->corrected || (known->source.is_null() && !clientSource.is_null()))) {
                assets::ManifestEntry e;
                e.id = ctx.paths().assetIdFor(target);
                e.type = "stems";
                e.path = rel;
                e.size = bytes;
                e.sha256 = *hash;
                e.source = known != nullptr && !known->source.is_null() ? known->source : clientSource;
                e.import = json{{"durationSeconds", it->report.durationSeconds},
                                {"sampleRate", it->report.sampleRate},
                                {"channels", it->report.channels},
                                {"frames", it->report.frames},
                                {"format", it->report.format}};
                manifest->upsert(std::move(e));
                if (auto failed = writeProjectManifest(ctx, projectDir, *manifest)) {
                    engine.setStems(std::move(previous));
                    return std::move(*failed);
                }
            }

            json out = stemOut;
            out["sha256"] = *hash;
            out["size"] = bytes;
            out["duplicate"] = duplicate;
            out["signals"] = signalsWithPrefix(engine.signals(), "stem." + key + ".");
            json roleNames = json::array();
            for (const json& s : signalsWithPrefix(engine.signals(), fmt::format("role.{}.", audio::sourceRoleName(role)))) {
                roleNames.push_back(s.at("name"));
            }
            out["roleSignals"] = std::move(roleNames);
            out["analysisMs"] = analysisMs;
            const double seconds = it->report.durationSeconds;
            const std::size_t count = out["signals"].size();
            return ToolResult::ok(std::move(out), fmt::format("stem '{}' imported ({:.1f} s, {} signals)", key, seconds,
                                                              count));
        });

    json stemItem = stemFieldsSchema();
    stemItem["signalCount"] = schema::integer("stem.<key>.* signals on the bus");
    addContract(registry, "audio.list_stems", "List analysis stems",
        "The project's analysis stems, in order: key, label, role, offset, trim, file and what its analysis found. "
        "Each publishes stem.<key>.*; signal.list with query 'stem.<key>.' gives their values. `roles` is the role "
        "vocabulary audio.import_stem takes.",
        noArgs(), readOnly(),
        schema::object({{"stems", schema::array(schema::object(stemItem,
                                                               {"key", "label", "role", "offsetSeconds", "gainDb",
                                                                "path", "analysis", "signalCount"},
                                                               true),
                                                "Every stem, in the project's order")},
                        {"roles", schema::array(schema::string("role"), "The valid roles")}},
                       {"stems", "roles"}),
        2,
        [](const json&, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            json list = json::array();
            for (const app::Engine::StemState& stem : engine.stems()) {
                json item = stemJson(stem, ctx);
                item["signalCount"] = signalsWithPrefix(engine.signals(), "stem." + stem.source.key + ".").size();
                list.push_back(std::move(item));
            }
            const std::size_t count = list.size();
            return ToolResult::ok(json{{"stems", std::move(list)}, {"roles", stemRoleNames()}},
                                  fmt::format("{} stem(s)", count));
        });

    addContract(registry, "audio.remove_stem", "Remove an analysis stem",
        "Take a stem out of the project's analysis list. Its file stays in the project's assets (another stem or a "
        "later import may use it). The bus cannot undeclare a name, so its stem.<key>.* signals stay listed and read "
        "0 (inactive) from now on: a route on one does nothing, and `routes` counts them. One undoable edit "
        "(assets.stems): an undo or a rollback puts the stem back.",
        schema::object({{"key", schema::string("The stem's key, from audio.list_stems")}}, {"key"}),
        projectAudio(true, "it changes what the audience is hearing"),
        schema::object({{"key", schema::string("The stem removed")},
                        {"remaining", schema::integer("Stems left in the project")},
                        {"routes", schema::integer("Modulation routes whose source is one of its stem.<key>.* "
                                                   "signals; each now reads 0")}},
                       {"key", "remaining", "routes"}),
        2,
        [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string key = args.value("key", std::string{});
            std::vector<audio::StemSource> next;
            bool found = false;
            for (const app::Engine::StemState& stem : engine.stems()) {
                if (stem.source.key == key) {
                    found = true;
                } else {
                    next.push_back(stem.source);
                }
            }
            if (!found) {
                return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("no stem keyed '{}'", key),
                                           "audio.list_stems lists the keys", json{{"field", "key"}});
            }
            const std::size_t remaining = next.size();
            engine.setStems(std::move(next));
            std::size_t routes = 0;
            const std::string prefix = "stem." + key + ".";
            for (const params::ModRoute& route : engine.modulator().routes()) {
                if (route.source.starts_with(prefix)) ++routes;
            }
            return ToolResult::ok(json{{"key", key}, {"remaining", remaining}, {"routes", routes}},
                                  fmt::format("stem '{}' removed ({} route(s) on it now read 0)", key, routes));
        });
}

// ADR-2179: the route audit's verdict on one route, judged as the bind judges it (the scene's facts, a project with
// no audio yet not counted against it): {verdict: live | dead | hazard, findings [{rule, verdict, reason}]}.
json routeLiveness(const params::ModRoute& route, const params::liveness::Facts& facts) {
    const std::vector<params::liveness::Finding> findings =
        params::liveness::Registry::standard().checkRoute(route, facts);
    json list = json::array();
    for (const params::liveness::Finding& f : findings) {
        list.push_back(json{{"rule", f.rule}, {"verdict", params::liveness::verdictName(f.verdict)}, {"reason", f.reason}});
    }
    return json{{"verdict", params::liveness::verdictName(params::liveness::verdictOf(findings))},
                {"findings", std::move(list)}};
}

scene::LivenessInputs bindLivenessInputs(const app::Engine& engine) {
    scene::LivenessInputs inputs = engine.livenessInputs();
    inputs.judgeSilence = false; // "no audio yet" is the project's question (project.validate), as in the bind
    return inputs;
}

void registerModulationTools(ToolRegistry& registry) {
    const auto routeJson = [](const params::ModRoute& route, std::size_t index,
                              const params::liveness::Facts* facts = nullptr) {
        json j;
        j["index"] = index;
        j["source"] = route.source;
        j["target"] = route.target;
        j["component"] = route.component;
        j["amount"] = route.amount;
        j["op"] = std::string(params::modOpName(route.op));
        j["polarity"] = route.polarity == params::Polarity::Bipolar ? "bipolar" : "unipolar";
        j["enabled"] = route.enabled;
        j["bound"] = route.targetParam != nullptr && route.sourceId != signals::kInvalidSignal;
        j["lastOutput"] = route.lastOutput;
        if (route.fromGraph) {
            j["owner"] = "procedural graph";
        } else if (route.fromEntity) {
            j["owner"] = "entity reaction";
        }
        if (!route.depthSource.empty()) {
            j["depthSource"] = route.depthSource;
            j["depthMin"] = route.depthMin;
            j["depthMax"] = route.depthMax;
        }
        j["chain"] = params::chainToJson(route.chain); // ADR-2175: the project document's own chain
        if (facts != nullptr) {
            j["liveness"] = routeLiveness(route, *facts);
        }
        return j;
    };
    // ADR-2175: a route's processor chain, in the project document's vocabulary (params::chainFromJson's keys), so
    // one route can delay, offset, threshold, clamp and remap its signal -- what took three to five routes before.
    const auto chainSchema = [] {
        const auto names = [](std::vector<std::string_view> v) { return std::vector<std::string>(v.begin(), v.end()); };
        json props = json::object();
        for (const std::string_view key : params::chainFileKeys()) {
            const std::string k(key);
            if (k == "curve") {
                props[k] = schema::string("The shaping curve", names(params::curveTypeNames()));
            } else if (k == "threshold") {
                props[k] = schema::string("gate: below thresholdLevel reads 0; binary: 0 or 1; subtract: the excess "
                                          "over thresholdLevel, rescaled to 0..1",
                                          names(params::thresholdModeNames()));
            } else if (k == "envelope") {
                props[k] = schema::string("Turn an event into a falling envelope", names(params::envelopeModeNames()));
            } else if (k == "clampEnabled" || k == "remapEnabled" || k == "integrate") {
                props[k] = schema::boolean("Turn the stage on");
            } else if (k == "delayMs") {
                props[k] = schema::number("Read the signal as it was this long ago, milliseconds (the first stage)",
                                          0.0, params::ProcessorChain::kMaxDelayMs);
            } else if (k == "envelopeRefractoryMs") {
                props[k] = schema::number("The wait, milliseconds: once a hit has started the envelope, further hits are "
                                          "ignored for this long, so that it plays out whole. Needs an envelope. Use a gate or "
                                          "binary threshold before it and attackMs 0: with a slow attack it starts on the "
                                          "first, faint moment of the hit and stays that faint. springHz softens the rise after it");
            } else if (k == "envelopeRearm") {
                props[k] = schema::number("The level the signal must fall to before the envelope can start again: for a level "
                                          "that stays up, so that only a new rise starts it. Needs an envelope");
            } else if (k == "envelopeFallPerSecond") {
                props[k] = schema::number("How fast the envelope falls: 1 takes a second from full to dark");
            } else if (k == "springHz") {
                props[k] = schema::number("After the envelope: eases every change in and out. 1 is slow, 3 is quick; 0 is off");
            } else {
                props[k] = schema::number(k);
            }
        }
        return schema::object(std::move(props));
    };

    // ADR-3208: the depth follows a signal (ADR-900): the project file's three keys, in both tools.
    const auto withDepthSource = [](json props) {
        props["depthSource"] = schema::string("A signal the route's effect follows: it is scaled by depthMin + (depthMax - "
                                              "depthMin) x this signal, so a second part can open or close the first. "
                                              "Empty: always full depth");
        props["depthMin"] = schema::number("The effect's share when depthSource reads 0 (default 0)");
        props["depthMax"] = schema::number("The effect's share when depthSource reads 1 (default 1)");
        return props;
    };
    // Reads them into `route`; the failure to return, or nothing.
    const auto readDepthSource = [](const json& args, app::Engine& engine,
                                    params::ModRoute& route) -> std::optional<ToolResult> {
        if (args.contains("depthSource")) {
            route.depthSource = args.at("depthSource").get<std::string>();
            route.depthDefault.reset(); // it stood in for the old signal
            if (route.depthSource.empty()) {
                route.depthMin = 0.0f;
                route.depthMax = 1.0f;
            } else if (!engine.signals().find(route.depthSource)) {
                return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("no signal named '{}'", route.depthSource),
                                           "call signal.list to see the exact signal names on the bus",
                                           json{{"field", "depthSource"}});
            }
        }
        for (const auto& [key, share] : {std::pair{"depthMin", &route.depthMin}, std::pair{"depthMax", &route.depthMax}}) {
            if (!args.contains(key)) {
                continue;
            }
            if (route.depthSource.empty()) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           fmt::format("'{}' does nothing without a depthSource", key),
                                           "pass depthSource too, or use amount for a fixed depth", json{{"field", key}});
            }
            *share = args.at(key).get<float>();
        }
        return std::nullopt;
    };

    add(registry, "modulation.list", "List modulation routes",
        "Every modulation route: which signal drives which parameter, how hard, with what "
        "operation, and whether it is actually bound. An unbound route is a connection that does "
        "nothing, so check that field. A long list comes as short rows (which say so when a route is not live), a page at "
        "a time (`nextOffset`); narrow it, or pass `detail`, for each route's chain and liveness.",
        schema::object({{"target", schema::string("Only routes aimed at this parameter path")},
                        {"source", schema::string("Only routes from this signal")},
                        {"query", schema::string("Only routes with this fragment in the source or the target, case ignored")},
                        {"notLive", schema::boolean("Only routes that do nothing or are a hazard")},
                        {"limit", schema::integer("Maximum results", 1, kMaxLimit)},
                        {"offset", schema::integer("Where to go on from: the last page's nextOffset", 0)},
                        {"detail", schema::boolean("true: every field; false: short rows. Absent: every field when it is short enough")}}),
        readOnly(),
        [routeJson](const json& args, ToolContext& ctx) -> ToolResult {
            const std::string target = args.value("target", std::string{});
            const std::string source = args.value("source", std::string{});
            const std::string query = args.value("query", std::string{});
            const bool onlyNotLive = args.value("notLive", false);
            std::vector<json> list;
            std::size_t notLive = 0;
            std::size_t characters = 0;
            const auto& routes = ctx.engine().modulator().routes();
            const scene::SceneLivenessFacts facts(bindLivenessInputs(ctx.engine()));
            for (std::size_t i = 0; i < routes.size(); ++i) {
                if (!target.empty() && routes[i].target != target) {
                    continue;
                }
                if (!source.empty() && routes[i].source != source) {
                    continue;
                }
                if (!containsNoCase(routes[i].source, query) && !containsNoCase(routes[i].target, query)) {
                    continue;
                }
                json row = routeJson(routes[i], i, &facts);
                const bool live = row.at("liveness").value("verdict", std::string{}) == "live";
                if (onlyNotLive && live) {
                    continue;
                }
                notLive += live ? 0 : 1;
                characters += api::jsonCharacters(row) + 1;
                list.push_back(std::move(row));
            }
            // ADR-3420: every field when that is short; else short rows, a page at a time.
            const bool detail = args.value("detail", characters <= kDetailedListChars);
            if (!detail) {
                for (json& row : list) {
                    json brief{{"index", row["index"]}, {"source", row["source"]}, {"target", row["target"]},
                               {"amount", row["amount"]}, {"op", row["op"]}, {"bound", row["bound"]}};
                    if (row["component"] != json(-1)) {
                        brief["component"] = row["component"];
                    }
                    if (row["enabled"] == json(false)) {
                        brief["enabled"] = false;
                    }
                    if (row.contains("owner")) {
                        brief["owner"] = row["owner"];
                    }
                    if (const std::string verdict = row["liveness"].value("verdict", std::string{}); verdict != "live") {
                        brief["verdict"] = verdict;
                    }
                    row = std::move(brief);
                }
            }
            Page page = pageOf(list, offsetOf(args), args.contains("limit") ? limitOf(args) : kMaxLimit);
            const auto summary = fmt::format("{} route(s){}{}", list.size(), notLive > 0 ? fmt::format(", {} not live", notLive) : "",
                                             page.next ? fmt::format("; the next from offset {}", *page.next) : "");
            json out;
            out["routes"] = std::move(page.items);
            out["matched"] = list.size();
            out["notLive"] = notLive;
            out["nextOffset"] = page.next ? json(*page.next) : json(nullptr);
            out["detail"] = detail;
            out["total"] = routes.size();
            out["masterGain"] = ctx.engine().modulator().masterGain;
            return ToolResult::ok(std::move(out), summary);
        });

    // A route as `modulation.create` and `modulation.create_many` take one, checked before anything is added.
    const auto readRoute = [readDepthSource](app::Engine& engine, const json& args) -> std::expected<params::ModRoute, ToolResult> {
        const std::string source = args.at("source").get<std::string>();
        const std::string target = args.at("target").get<std::string>();
        if (!engine.signals().find(source)) {
            return std::unexpected(ToolResult::failure(
                ToolErrorCode::NotFound, fmt::format("no signal named '{}'", source),
                "call signal.list to see the exact signal names on the bus"));
        }
        params::IParameter* param = engine.params().find(target);
        if (param == nullptr) {
            return std::unexpected(notFoundParameter(target));
        }
        if (!param->flags().modulatable) {
            return std::unexpected(ToolResult::failure(
                ToolErrorCode::Unsupported,
                fmt::format("'{}' is not a modulation target", target),
                "call parameter.search with modulatableOnly to find one that is"));
        }
        params::ModRoute route;
        route.source = source;
        route.target = target;
        route.amount = static_cast<float>(args.value("amount", 1.0));
        route.op = params::modOpFromName(args.value("op", std::string("add")))
                       .value_or(params::ModOp::Add);
        route.polarity = args.value("polarity", std::string("unipolar")) == "bipolar"
                             ? params::Polarity::Bipolar
                             : params::Polarity::Unipolar;
        route.component = args.contains("component")
                              ? static_cast<int>(args.at("component").get<double>())
                              : -1;
        if (args.contains("chain")) {
            auto chain = params::chainFromJson(args.at("chain"));
            if (!chain) {
                return std::unexpected(ToolResult::failure(ToolErrorCode::InvalidArguments, chain.error().message,
                                           "the chain takes a project file's route chain keys",
                                           json{{"field", "chain"}}));
            }
            route.chain = *chain;
        }
        if (auto refused = readDepthSource(args, engine, route)) {
            return std::unexpected(std::move(*refused));
        }
        if (route.component >= 0 && static_cast<std::size_t>(route.component) >= param->componentCount()) {
            return std::unexpected(ToolResult::failure(
                ToolErrorCode::OutOfRange,
                fmt::format("component {} is out of range for '{}' ({} components)", route.component, target,
                            param->componentCount()),
                "omit component to drive all of them", json{{"field", "component"}}));
        }
        return route;
    };

    add(registry, "modulation.create", "Create a modulation route",
        "Connect a signal to a parameter so it moves with the music. 'amount' (-8..8) scales the chain's output "
        "and may be negative to invert; a larger depth is chain.gain. 'op' says how it meets the parameter's "
        "value: add adds amount x signal, multiply multiplies the value by it, replace overwrites it, min and max "
        "bound it. Every route on one parameter applies in op order -- replace, multiply, add, min, max -- and in "
        "creation order within one op. 'chain' processes the signal first, in a fixed order: delayMs, gain, "
        "offset, curve, clamp, threshold, attackMs/decayMs smoothing, envelope, remap -- the same keys a project "
        "file's route has under \"chain\" (docs/api/README.md, \"Stems, signals and modulation\"). The route is bound immediately and the "
        "result says whether it resolved. Subtract rescales by 1 - thresholdLevel, and from a level of 1 up it only "
        "switches, like binary: keep the thresholded signal within 0..1 and make it large with remap. 'depthSource' "
        "lets a second signal open and close the route.",
        schema::object(withDepthSource(
            {{"source", schema::string("Signal name from signal.list, e.g. 'audio.bass'")},
             {"target", schema::string("Parameter path from parameter.search")},
             {"amount", schema::number("Depth; negative inverts", -8.0, 8.0)},
             {"op", schema::string("How it combines", {"add", "multiply", "replace", "min", "max"})},
             {"polarity", schema::string("Bipolar maps 0..1 to -1..1 first",
                                         {"unipolar", "bipolar"})},
             {"component", schema::integer("Drive only this component (0-based)", 0, 3)},
             {"chain", chainSchema()}}),
            {"source", "target"}),
        as(mutating(), ExecutionClass::Rebind),
        [routeJson, readRoute](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const std::string source = args.at("source").get<std::string>();
            const std::string target = args.at("target").get<std::string>();
            auto read = readRoute(engine, args);
            if (!read) {
                return std::move(read.error());
            }
            params::ModRoute route = std::move(*read);
            // ADR-2429: bind first, keep it only if it bound. A route that did not resolve is taken out again, so a
            // refused create leaves the modulator as it was whatever host called it.
            engine.modulator().addRoute(std::move(route));
            engine.rebind();

            auto& routes = engine.modulator().routes();
            const std::size_t index = routes.size() - 1;
            const params::ModRoute& created = routes[index];
            if (created.targetParam == nullptr || created.sourceId == signals::kInvalidSignal) {
                routes.pop_back();
                engine.rebind();
                return ToolResult::failure(
                    ToolErrorCode::Conflict,
                    fmt::format("the route '{}' -> '{}' did not bind and would do nothing; no route was added", source,
                                target),
                    "check both names with signal.list and parameter.search");
            }
            const scene::SceneLivenessFacts facts(bindLivenessInputs(engine));
            json out = routeJson(created, index, &facts);
            // ADR-2179: a route that binds and does nothing is a successful call with a warning in the envelope, not
            // only a line in the log.
            for (const json& f : out["liveness"]["findings"]) {
                const std::string verdict = f.at("verdict").get<std::string>();
                if (verdict != "live") {
                    ctx.warn(verdict == "dead" ? "route.dead" : "route.hazard",
                             fmt::format("route {} ({} -> {}): {} [{}]", index, source, target,
                                         f.at("reason").get<std::string>(), f.at("rule").get<std::string>()),
                             fmt::format("/routes/{}", index));
                }
            }
            ctx.changes().note(target, fmt::format("modulated by {} ({} {:.2f})", source,
                                                   params::modOpName(created.op), created.amount));
            return ToolResult::ok(std::move(out), fmt::format("{} -> {}", source, target));
        });

    json item = schema::object(withDepthSource({{"source", schema::string("Signal name from signal.list")},
                                {"target", schema::string("Parameter path from parameter.search")},
                                {"amount", schema::number("Depth; negative inverts", -8.0, 8.0)},
                                {"op", schema::string("How it combines", {"add", "multiply", "replace", "min", "max"})},
                                {"polarity", schema::string("Bipolar maps 0..1 to -1..1 first", {"unipolar", "bipolar"})},
                                {"component", schema::integer("Drive only this component (0-based)", 0, 3)},
                                {"chain", chainSchema()}}),
                               {"source", "target"});
    add(registry, "modulation.create_many", "Create many modulation routes",
        "Create up to 512 routes in one call and one undo step, each written and checked as modulation.create does it. "
        "All or nothing: if one is refused, none is added and the answer names it. The answer is short: how many were "
        "added, the index of the first, and only the routes that are not live, with why.",
        schema::object({{"routes", schema::array(std::move(item), "The routes, in the order they apply")}}, {"routes"}),
        as(mutating(), ExecutionClass::Rebind),
        [readRoute](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            const json& list = args.at("routes");
            if (list.empty() || list.size() > kMaxRoutesAtOnce) {
                return ToolResult::failure(ToolErrorCode::OutOfRange,
                                           fmt::format("{} routes; one call takes 1 to {}", list.size(),
                                                       kMaxRoutesAtOnce),
                                           "split the list", json{{"field", "routes"}});
            }
            const auto named = [](ToolResult result, std::size_t i) {
                result.error->message = fmt::format("route {} of the list: {}. No route was added", i,
                                                    result.error->message);
                return result;
            };
            std::vector<params::ModRoute> wanted;
            wanted.reserve(list.size());
            for (std::size_t i = 0; i < list.size(); ++i) {
                auto read = readRoute(engine, list[i]);
                if (!read) {
                    return named(std::move(read.error()), i);
                }
                wanted.push_back(std::move(*read));
            }
            auto& routes = engine.modulator().routes();
            const std::size_t first = routes.size();
            for (params::ModRoute& route : wanted) {
                engine.modulator().addRoute(std::move(route));
            }
            engine.rebind();
            for (std::size_t i = first; i < routes.size(); ++i) {
                if (routes[i].targetParam == nullptr || routes[i].sourceId == signals::kInvalidSignal) {
                    const std::size_t at = i - first;
                    routes.erase(routes.begin() + static_cast<std::ptrdiff_t>(first), routes.end());
                    engine.rebind();
                    return named(ToolResult::failure(ToolErrorCode::Conflict, "the route did not bind and would do nothing",
                                                     "check both names with signal.list and parameter.search"),
                                 at);
                }
            }
            const scene::SceneLivenessFacts facts(bindLivenessInputs(engine));
            json notLive = json::array();
            for (std::size_t i = first; i < routes.size(); ++i) {
                const json liveness = routeLiveness(routes[i], facts);
                if (liveness.at("verdict") != "live") {
                    std::string why;
                    for (const json& f : liveness.at("findings")) {
                        if (f.at("verdict") != "live") {
                            why += (why.empty() ? "" : " ") + f.at("reason").get<std::string>();
                        }
                    }
                    notLive.push_back(json{{"index", i}, {"source", routes[i].source}, {"target", routes[i].target},
                                           {"verdict", liveness.at("verdict")}, {"reason", std::move(why)}});
                }
                ctx.changes().note(routes[i].target, "modulated by " + routes[i].source);
            }
            if (!notLive.empty()) {
                ctx.warn("route.dead", fmt::format("{} of the routes added are not live; see notLive", notLive.size()),
                         "/routes");
            }
            const std::size_t added = routes.size() - first;
            json out{{"added", added}, {"firstIndex", first}, {"total", routes.size()},
                     {"live", added - notLive.size()}, {"notLive", std::move(notLive)}};
            return ToolResult::ok(std::move(out), fmt::format("added {} route(s)", added));
        });

    add(registry, "modulation.set_depth", "Change a route's depth",
        "Change how hard an existing modulation route drives its target.",
        schema::object({{"index", schema::integer("Route index from modulation.list", 0)},
                        {"amount", schema::number("New depth", -8.0, 8.0)},
                        {"enabled", schema::boolean("Turn the route on or off")}},
                       {"index"}),
        mutating(),
        [routeJson](const json& args, ToolContext& ctx) -> ToolResult {
            auto& routes = ctx.engine().modulator().routes();
            const auto index = static_cast<std::size_t>(args.at("index").get<double>());
            if (index >= routes.size()) {
                return ToolResult::failure(
                    ToolErrorCode::NotFound,
                    fmt::format("route {} does not exist ({} route(s))", index, routes.size()),
                    "call modulation.list for current indices");
            }
            params::ModRoute& route = routes[index];
            if (args.contains("amount")) {
                route.amount = static_cast<float>(args.at("amount").get<double>());
            }
            if (args.contains("enabled")) {
                route.enabled = args.at("enabled").get<bool>();
            }
            ctx.changes().note(route.target,
                               fmt::format("route depth {:.2f}, {}", route.amount,
                                           route.enabled ? "enabled" : "disabled"));
            return ToolResult::ok(routeJson(route, index), "route updated");
        });

    add(registry, "modulation.set_route", "Edit a route's chain, operation, polarity, source or target",
        "Change an existing modulation route in place, as ONE edit: its processor `chain` (replaced whole, in a "
        "project file's route-chain keys, checked by the same reader the file load uses; `{}` is the default chain), "
        "its `op`, `polarity`, `component`, `source`, `target` or `depthSource` with its range (an empty depthSource "
        "removes it). Only the fields you pass change. Fixed depth and on/off are modulation.set_depth. The edit is "
        "bound before it is kept: a source or target that does not "
        "resolve, a component out of range, or a chain this target refuses is refused and the route is exactly as it "
        "was. A route owned by a procedural graph or an entity's reactions cannot be edited here.",
        schema::object(withDepthSource({{"index", schema::integer("Route index from modulation.list", 0)},
                        {"source", schema::string("Signal name from signal.list")},
                        {"target", schema::string("Parameter path from parameter.search")},
                        {"op", schema::string("How it combines", {"add", "multiply", "replace", "min", "max"})},
                        {"polarity", schema::string("Bipolar maps 0..1 to -1..1 first", {"unipolar", "bipolar"})},
                        {"component", schema::integer("Drive only this component (0-based); -1 drives all", -1, 3)},
                        {"chain", chainSchema()}}),
                       {"index"}),
        as(mutating(), ExecutionClass::Rebind),
        [routeJson, readDepthSource](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& engine = ctx.engine();
            auto& routes = engine.modulator().routes();
            const auto index = static_cast<std::size_t>(args.at("index").get<double>());
            if (index >= routes.size()) {
                return ToolResult::failure(
                    ToolErrorCode::NotFound,
                    fmt::format("route {} does not exist ({} route(s))", index, routes.size()),
                    "call modulation.list for current indices");
            }
            if (routes[index].fromGraph || routes[index].fromEntity || routes[index].fromMacro) {
                return ToolResult::failure(
                    ToolErrorCode::Conflict,
                    fmt::format("route {} is owned by a {} and would be recreated", index,
                                routes[index].fromGraph ? "procedural graph"
                                : routes[index].fromEntity ? "entity reaction" : "world macro"),
                    "change the graph, the entity's reactions or the macro instead");
            }
            bool any = false;
            for (const char* k : {"source", "target", "op", "polarity", "component", "chain", "depthSource", "depthMin",
                                  "depthMax"}) {
                any = any || args.contains(k);
            }
            if (!any) {
                return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                           "nothing to change: pass source, target, op, polarity, component, chain or "
                                           "depthSource",
                                           "modulation.set_depth changes depth and on/off");
            }
            params::ModRoute edited = routes[index];
            if (args.contains("source")) {
                edited.source = args.at("source").get<std::string>();
                if (!engine.signals().find(edited.source)) {
                    return ToolResult::failure(ToolErrorCode::NotFound,
                                               fmt::format("no signal named '{}'", edited.source),
                                               "call signal.list to see the exact signal names on the bus",
                                               json{{"field", "source"}});
                }
            }
            if (args.contains("target")) {
                edited.target = args.at("target").get<std::string>();
            }
            const params::IParameter* param = engine.params().find(edited.target);
            if (param == nullptr) {
                return notFoundParameter(edited.target);
            }
            if (!param->flags().modulatable) {
                return ToolResult::failure(ToolErrorCode::Unsupported,
                                           fmt::format("'{}' is not a modulation target", edited.target),
                                           "call parameter.search with modulatableOnly to find one that is");
            }
            if (args.contains("op")) {
                const auto op = args.at("op").is_string() ? params::modOpFromName(args.at("op").get<std::string>())
                                                          : std::nullopt;
                if (!op) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               fmt::format("op {} is not one of add, multiply, replace, min, max",
                                                           args.at("op").dump()),
                                               {}, json{{"field", "op"}});
                }
                edited.op = *op;
            }
            if (args.contains("polarity")) {
                const std::string polarity = args.at("polarity").is_string() ? args.at("polarity").get<std::string>() : "";
                if (polarity != "unipolar" && polarity != "bipolar") {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               fmt::format("polarity {} is not unipolar or bipolar",
                                                           args.at("polarity").dump()),
                                               {}, json{{"field", "polarity"}});
                }
                edited.polarity = polarity == "bipolar" ? params::Polarity::Bipolar : params::Polarity::Unipolar;
            }
            if (args.contains("component")) {
                edited.component = static_cast<int>(args.at("component").get<double>());
            }
            if (edited.component >= 0 && static_cast<std::size_t>(edited.component) >= param->componentCount()) {
                return ToolResult::failure(
                    ToolErrorCode::OutOfRange,
                    fmt::format("component {} is out of range for '{}' ({} components)", edited.component,
                                edited.target, param->componentCount()),
                    "pass component -1 to drive all of them", json{{"field", "component"}});
            }
            if (args.contains("chain")) {
                auto chain = params::chainFromJson(args.at("chain"));
                if (!chain) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments, chain.error().message,
                                               "the chain takes a project file's route chain keys",
                                               json{{"field", "chain"}});
                }
                edited.chain = *chain;
            }
            if (auto refused = readDepthSource(args, engine, edited)) {
                return *refused;
            }
            // The edited route starts its chain's memory afresh: a smoother or a delay line fed by the old chain
            // would otherwise answer for the new one.
            edited.state = params::ProcessorChain::State{};
            edited.lastOutput = 0.0f;

            // ADR-2429: bound before it is kept.
            const params::ModRoute previous = routes[index];
            routes[index] = std::move(edited);
            engine.rebind();
            const params::ModRoute& now = routes[index];
            if (now.targetParam == nullptr || now.sourceId == signals::kInvalidSignal) {
                const std::string source = now.source;
                const std::string target = now.target;
                routes[index] = previous;
                engine.rebind();
                return ToolResult::failure(
                    ToolErrorCode::Conflict,
                    fmt::format("the edited route '{}' -> '{}' did not bind; route {} is as it was", source, target,
                                index),
                    "the chain or component is one this target refuses; modulation.list shows the route unchanged");
            }
            const scene::SceneLivenessFacts facts(bindLivenessInputs(engine));
            json out = routeJson(now, index, &facts);
            for (const json& f : out["liveness"]["findings"]) {
                const std::string verdict = f.at("verdict").get<std::string>();
                if (verdict != "live") {
                    ctx.warn(verdict == "dead" ? "route.dead" : "route.hazard",
                             fmt::format("route {} ({} -> {}): {} [{}]", index, now.source, now.target,
                                         f.at("reason").get<std::string>(), f.at("rule").get<std::string>()),
                             fmt::format("/routes/{}", index));
                }
            }
            ctx.changes().note(now.target, fmt::format("route from {} edited ({} {:.2f})", now.source,
                                                       params::modOpName(now.op), now.amount));
            return ToolResult::ok(std::move(out), fmt::format("route {} edited", index));
        });

    add(registry, "modulation.remove", "Remove a modulation route",
        "Delete a modulation route by index. Indices shift afterwards, so re-read modulation.list "
        "before removing another.",
        schema::object({{"index", schema::integer("Route index from modulation.list", 0)}},
                       {"index"}),
        [] {
            ToolAnnotations a = mutating();
            a.destructive = true;
            a.idempotent = false;
            a.executionClass = ExecutionClass::Rebind;
            return a;
        }(),
        [](const json& args, ToolContext& ctx) -> ToolResult {
            auto& routes = ctx.engine().modulator().routes();
            const auto index = static_cast<std::size_t>(args.at("index").get<double>());
            if (index >= routes.size()) {
                return ToolResult::failure(
                    ToolErrorCode::NotFound,
                    fmt::format("route {} does not exist ({} route(s))", index, routes.size()),
                    "call modulation.list for current indices");
            }
            const std::string source = routes[index].source;
            const std::string target = routes[index].target;
            if (routes[index].fromGraph || routes[index].fromEntity) {
                return ToolResult::failure(
                    ToolErrorCode::Conflict,
                    fmt::format("route {} is owned by a {} and would be recreated", index,
                                routes[index].fromGraph ? "procedural graph" : "entity reaction"),
                    "change the graph or the entity's reactions instead");
            }
            // ADR-3357: the timeline's groups name a route by its key, which goes with it.
            app::Engine& engine = ctx.engine();
            const seq::TimelineGroups& groups = engine.timelineGroups();
            const app::TimelineItems items = groups.empty() ? app::TimelineItems{} : app::timelineItems(engine);
            routes.erase(routes.begin() + static_cast<std::ptrdiff_t>(index));
            if (const auto at = std::ranges::find(items.routeAt, index); at != items.routeAt.end()) {
                const seq::TimelineGroups kept =
                    seq::withoutRoute(groups, items.routeKeys, app::timelineItems(engine).routeKeys,
                                      static_cast<std::size_t>(at - items.routeAt.begin()));
                if (kept != groups) {
                    if (auto r = engine.applyProjectBlocks({{"timelineGroups", kept.toJson()}}); !r) {
                        return ToolResult::failure(ToolErrorCode::Internal, r.error().message,
                                                   "roll back the transaction this call ran in, and report this");
                    }
                    ctx.changes().note("project/timelineGroups", fmt::format("route from {} to {} left its group", source, target));
                }
            }
            engine.rebind();
            ctx.changes().note(target, fmt::format("route from {} removed", source));
            json out;
            out["removed"] = json{{"source", source}, {"target", target}};
            out["remaining"] = routes.size();
            return ToolResult::ok(std::move(out), fmt::format("removed {} -> {}", source, target));
        });
}

// ================================================================================================
// performance.*
// ================================================================================================

namespace {

// The profiler's answer as a summary, the whole record in the project's reports folder.
std::shared_ptr<DeferredResult> shortAnswer(ToolContext& ctx, std::shared_ptr<DeferredResult> handle,
                                            const char* kind) {
    std::filesystem::path dir;
    if (const std::filesystem::path folder = ctx.paths().projectFolder(); !folder.empty()) {
        if (const auto allowed = ctx.paths().forWrite((folder / "reports" / "performance").string())) {
            dir = *allowed;
        }
    }
    return shortProfileResult(std::move(handle), std::move(dir), kind);
}

} // namespace

void registerPerformanceTools(ToolRegistry& registry) {
    add(registry, "performance.get_stats", "Performance",
        "Frame cost and what it is spent on: frame time, GPU time where the device can measure it, "
        "draw calls, triangles, visible and culled instances, light count and per-pass GPU time. In a show, "
        "`pictures` says how evenly the pictures were on the display: `evenPercent`, and how many were held too long, too "
        "short or missed, over the last 10 seconds and in total. A low evenPercent is visible judder even when fps is "
        "on target. "
        "Read this before and after any change made under a frame-rate constraint. If no renderer "
        "is attached to this session the result says so rather than reporting zeros.",
        noArgs(), requiring(readOnly(), {"performance"}),
        [](const json&, ToolContext& ctx) -> ToolResult {
            const PerformanceSnapshot snapshot = ctx.performance();
            if (!snapshot.available) {
                return ToolResult::failure(
                    ToolErrorCode::Unavailable,
                    fmt::format("no performance data: {}", snapshot.unavailableReason),
                    "this is a session without a renderer; frame cost cannot be measured here");
            }
            json j;
            j["fps"] = snapshot.fps;
            j["cpuFrameMs"] = snapshot.cpuFrameMs;
            j["frameIntervalMs"] = snapshot.frameIntervalMs;
            if (snapshot.gpuFrameMs >= 0.0) {
                j["gpuFrameMs"] = snapshot.gpuFrameMs;
            } else {
                j["gpuFrameMs"] = nullptr;
                j["gpuTimingNote"] = "this device reports no timestamp queries";
            }
            if (snapshot.pictures.times() == app::PictureTimes::Measured) {
                j["pictures"] = json{{"window", snapshot.pictures.window},
                                     {"turnMs", snapshot.pictures.turnMs},
                                     {"last10Seconds", app::pictureCountsJson(snapshot.pictures.recent)},
                                     {"total", app::pictureCountsJson(snapshot.pictures.total)}};
            } else {
                j["pictures"] = nullptr;
                j["picturesNote"] = std::string("not measured: ") + snapshot.pictures.whyNot();
            }
            j["drawCalls"] = snapshot.drawCalls;
            j["triangles"] = snapshot.triangles;
            j["visibleInstances"] = snapshot.visibleInstances;
            j["culledInstances"] = snapshot.culledInstances;
            j["lights"] = snapshot.lights;
            j["entities"] = snapshot.entities;
            j["shadowDraws"] = snapshot.shadowDraws;
            j["particleSystems"] = snapshot.particleSystems;
            if (ctx.engine().playingHeard()) {
                // ADR-3342: these are the running viewport's numbers; there is no frame without the playing to count.
                j["includesLivePlaying"] = true;
                j["livePlayingNote"] = "these frame numbers are from the screen, which the person is playing live";
            }
            j["proceduralObjects"] = snapshot.proceduralObjects;
            j["resolution"] = json{{"width", snapshot.width}, {"height", snapshot.height}};
            if (!snapshot.gpuPasses.empty()) {
                json passes = json::array();
                for (const PassTime& pass : snapshot.gpuPasses) {
                    passes.push_back(json{{"label", pass.label}, {"ms", pass.milliseconds}});
                }
                j["gpuPasses"] = std::move(passes);
            }
            return ToolResult::ok(std::move(j),
                                  fmt::format("{:.1f} fps, {} draws", snapshot.fps,
                                              snapshot.drawCalls));
        });

    // ---- ADR-1106: the live profiler, and the project's live quality settings ----
    ToolAnnotations profiles;
    profiles.readOnly = true;   // a scratch copy is profiled; the project is not touched
    profiles.expensive = true;  // a child process renders seconds of the scene
    profiles.idempotent = false;
    profiles.executionClass = ExecutionClass::Job;
    profiles.permissions = {"subprocess"};
    profiles.requirements = {"profile"};
    profiles = withLive(profiles, LiveShow::Never, kLiveWhyJob);
    add(registry, "performance.profile_scene", "Profile the scene for live performance",
        "Run the live scene profiler (avgen --live-profile) on a scratch copy of the project, in a child process, and "
        "answer with a short summary: the status and verdict (GPU, CPU or sync), the average, median, p95 and worst "
        "frame time, the share of frames under budget and the slow frames, GPU time by category and by pass, CPU time by "
        "stage, and the first optimization candidates with ESTIMATED savings (and "
        "MEASURED ones when verifyCandidates > 0). The whole record (GPU and CPU time by stage, resources, every "
        "entity) is written to the file named in `record`, under the project's reports/performance folder. Headless by default (deterministic, no present); "
        "\"live\" opens windows and measures the real loop. Seconds to minutes. The editor keeps rendering meanwhile, so "
        "the GPU is shared and the numbers are contended: for numbers to quote, run the command with the editor closed.",
        schema::object({{"mode", schema::string("headless (default) or live", {"headless", "live"})},
                        {"targetFps", schema::number("the live target, 24..240 (default 60)", 24.0, 240.0)},
                        {"width", schema::integer("the output width in pixels (default 1920)", 16.0, 7680.0)},
                        {"height", schema::integer("the output height in pixels (default 1080)", 16.0, 4320.0)},
                        {"start", schema::number("seconds into the piece to measure from (default 0)", 0.0)},
                        {"quality", schema::string("auto, a level (ultra..emergency) or a profile (quality, balanced, "
                                                   "performance); default auto")},
                        {"deep", schema::boolean("the deep mode: 5 s warm-up cap and 20 s measured (default false)")},
                        {"verifyCandidates", schema::integer("measure the top N candidates' savings by A/B (0-8)", 0.0, 8.0)}}),
        profiles, [](const json& args, ToolContext& ctx) -> ToolResult {
            if (!ctx.profileHook()) {
                return ToolResult::failure(ToolErrorCode::Unavailable,
                                           "profiling is not available in this session (the host installed no profiler)");
            }
            ProfileRequest request;
            request.mode = args.value("mode", std::string("headless"));
            request.targetFps = args.value("targetFps", 60.0);
            request.width = static_cast<std::uint32_t>(args.value("width", 1920));
            request.height = static_cast<std::uint32_t>(args.value("height", 1080));
            request.start = args.value("start", 0.0);
            request.quality = args.value("quality", std::string("auto"));
            request.deep = args.value("deep", false);
            request.verifyCandidates = std::clamp(args.value("verifyCandidates", 0), 0, 8);
            if (request.mode != "headless" && request.mode != "live") {
                return ToolResult::failure(ToolErrorCode::InvalidArguments, "mode must be headless or live");
            }
            if (auto refused = refusedDuringShow(ctx, "the profiler")) {
                return std::move(*refused);
            }
            auto handle = ctx.profileHook()(ctx.engine(), request);
            if (!handle) {
                return ToolResult::failure(ToolErrorCode::Internal, "the profile did not start: " + handle.error().message);
            }
            ctx.deferResult(shortAnswer(ctx, std::move(*handle), "profile"));
            return ToolResult::ok(json{{"profiling", true}}, "profiling");
        });
    // ---- ADR-1113: Phase 5 for agents -- optimize, apply the low-risk set, benchmark before/after ----
    const auto startPhase5 = [](ToolContext& ctx, ProfileRequest request, const json& args) -> ToolResult {
        if (!ctx.profileHook()) {
            return ToolResult::failure(ToolErrorCode::Unavailable,
                                       "profiling is not available in this session (the host installed no profiler)");
        }
        request.mode = "headless";
        request.targetFps = args.value("targetFps", 60.0);
        request.width = static_cast<std::uint32_t>(args.value("width", 1920));
        request.height = static_cast<std::uint32_t>(args.value("height", 1080));
        request.start = args.value("start", 0.0);
        request.quality = args.value("quality", std::string("ultra"));
        request.heroPolicy = args.value("heroPolicy", std::string("protect"));
        request.maxRisk = args.value("maxRisk", request.maxRisk);
        request.critic = args.value("critic", false);
        if (request.heroPolicy != "protect" && request.heroPolicy != "strict") {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, "heroPolicy must be protect or strict");
        }
        if (request.maxRisk != "low" && request.maxRisk != "medium" && request.maxRisk != "high") {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, "maxRisk must be low, medium or high");
        }
        if (auto refused = refusedDuringShow(ctx, "the optimizer")) {
            return std::move(*refused);
        }
        auto handle = ctx.profileHook()(ctx.engine(), request);
        if (!handle) {
            return ToolResult::failure(ToolErrorCode::Internal, "the run did not start: " + handle.error().message);
        }
        ctx.deferResult(shortAnswer(ctx, std::move(*handle), request.optimize ? "optimize" : "compare"));
        return ToolResult::ok(json{{"running", true}}, "running");
    };
    const auto phase5Args = [](json extra) {
        json fields{
            {"targetFps", schema::number("the live target, 24..240 (default 60)", 24.0, 240.0)},
            {"width", schema::integer("the output width in pixels (default 1920)", 16.0, 7680.0)},
            {"height", schema::integer("the output height in pixels (default 1080)", 16.0, 4320.0)},
            {"start", schema::number("seconds into the piece to measure from (default 0)", 0.0)},
            {"quality", schema::string("the level or profile the search starts from (default ultra)")},
            {"heroPolicy", schema::string("protect (default): no lever that degrades a hero; strict: no image-wide "
                                          "lever either",
                                          {"protect", "strict"})},
            {"critic", schema::boolean("also ask the Creative Critic (optional; unavailable is reported, not an "
                                       "error)")}};
        for (auto& [k, v] : extra.items()) {
            fields[k] = v;
        }
        return schema::object(fields);
    };
    ToolAnnotations optimizes = withLive(sessionWrite(), LiveShow::Never, kLiveWhyJob);
    optimizes.executionClass = ExecutionClass::Job; // a child process (avgen --live-profile)
    optimizes.permissions = {"subprocess"};
    optimizes.requirements = {"profile"};
    optimizes.expensive = true;
    optimizes.idempotent = false;
    add(registry, "performance.optimize_scene", "Optimize the scene for a frame rate",
        "Search lever combinations (avgen --live-profile --optimize, headless, on a scratch copy) for the least "
        "MEASURED visual change that reaches the target (budget x 0.9). Every single lever is measured for time (A/B) "
        "and picture (ORIGINAL vs OPTIMIZED: pixel, SSIM, edge, luminance incl. matched, temporal, inside the hero "
        "boxes); combinations are ESTIMATED from the singles and then MEASURED. Heroes are never degraded by default. "
        "With apply=true the chosen levers are added to the project's live ceilings when the answer arrives (never the "
        "scene; performance.set_live_quality clearOverrides undoes it). Minutes. The editor shares the GPU meanwhile.",
        phase5Args(json{{"maxRisk", schema::string("the riskiest lever tried (default medium)", {"low", "medium", "high"})},
                    {"apply", schema::boolean("add the chosen levers to the project's ceilings (default false)")}}),
        optimizes, [startPhase5](const json& args, ToolContext& ctx) -> ToolResult {
            ProfileRequest request;
            request.optimize = true;
            request.apply = args.value("apply", false) ? ProfileRequest::Apply::Chosen : ProfileRequest::Apply::None;
            return startPhase5(ctx, request, args);
        });
    add(registry, "performance.apply_low_risk_optimizations", "Apply the low-risk optimizations",
        "Measure every low-risk, hero-safe lever on a scratch copy (time by A/B, picture by the Quality Lab) and add to "
        "the project's live ceilings only those with a saving outside the noise. Never edits the scene; heroes exempt. "
        "The answer lists what was applied with its measured saving and visual change. Minutes.",
        phase5Args(json::object()), optimizes, [startPhase5](const json& args, ToolContext& ctx) -> ToolResult {
            ProfileRequest request;
            request.optimize = true;
            request.maxRisk = "low";
            request.apply = ProfileRequest::Apply::LowRisk;
            return startPhase5(ctx, request, args);
        });
    add(registry, "performance.benchmark_before_after", "Benchmark before and after",
        "ORIGINAL vs OPTIMIZED on a scratch copy (avgen --live-profile --compare): \"project\" (default) compares the "
        "project without and with its live ceilings; or name levers (\"scale85,volumequarter\"). Both are MEASURED: "
        "frame cost by counterbalanced A/B and the picture by the Quality Lab, with the self-difference floor (ORIGINAL "
        "rendered twice). Read-only.",
        phase5Args(json{{"levers", schema::string("\"project\" (default) or comma-separated levers")}}), profiles,
        [startPhase5](const json& args, ToolContext& ctx) -> ToolResult {
            ProfileRequest request;
            request.compare = args.value("levers", std::string("project"));
            if (request.compare.empty()) {
                request.compare = "project";
            }
            return startPhase5(ctx, request, args);
        });
    add(registry, "performance.get_live_quality", "Read the live quality settings",
        "The project's live block (ADR-1084/1100): profile (QUALITY/BALANCED/PERFORMANCE), the strategy, the lowest "
        "level the controller may use, the degradation priority, and the ceilings the Optimize review applied. Unset "
        "fields are reported as null and mean the default. The frame-rate target is not the project's: it is the Live "
        "panel's, for every scene (ADR-1360).",
        noArgs(), readOnly(), [](const json&, ToolContext& ctx) -> ToolResult {
            const app::Engine& e = ctx.engine();
            const app::LiveProjectSettings& s = e.liveSettings();
            json j;
            j["profile"] = s.profile ? json(std::string(app::qualityProfileToken(*s.profile))) : json(nullptr);
            j["strategy"] = std::string(app::liveQualityStrategyToken(e.liveQualityStrategy()));
            j["strategyStated"] = e.liveQualityStrategyStated();
            j["minimumLevel"] =
                s.minimumLevel ? json(std::string(app::liveQualityLevelToken(*s.minimumLevel))) : json(nullptr);
            j["priority"] = s.priority;
            j["overrides"] = s.overrides ? json::parse(app::ceilingJsonText(*s.overrides)) : json(nullptr);
            return ToolResult::ok(std::move(j), "live quality settings");
        });
    ToolAnnotations liveWrite = withLive(sessionWrite(), LiveShow::Never, "it changes the show's quality ladder");
    add(registry, "performance.set_live_quality", "Change the live quality settings",
        "Change the project's live block. Only the fields given change; null clears one. \"applyLevers\" adds A/B "
        "levers (the candidates' \"lever\" names: volumequarter, posttaps, castercull, lodbias2, ...) to the project's "
        "ceilings -- what the Optimize review's Apply does. Never edits the scene; the quality only ever lowers what the "
        "scene asks for, and heroes are exempt. Save the project to keep it.",
        schema::object({{"profile", schema::string("quality, balanced, performance (or null)")},
                        {"strategy", schema::string("resolution_first, balanced, effects_first")},
                        {"minimumLevel", schema::string("ultra, high, medium, low, emergency (or null)")},
                        {"priority", schema::array(schema::string("a lever group"),
                                                   "particles, shadows, volumes, post, lod, resolution, in the order "
                                                   "to give them up; [] clears")},
                        {"applyLevers", schema::array(schema::string("an A/B lever"), "levers to add as ceilings")},
                        {"clearOverrides", schema::boolean("remove every ceiling Optimize applied")}}),
        liveWrite, [](const json& args, ToolContext& ctx) -> ToolResult {
            app::Engine& e = ctx.engine();
            app::LiveProjectSettings s = e.liveSettings();
            if (args.contains("profile")) {
                if (args["profile"].is_null()) {
                    s.profile.reset();
                } else if (const auto p = app::qualityProfileFromToken(args["profile"].get<std::string>())) {
                    s.profile = *p;
                } else {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               "profile must be quality, balanced or performance");
                }
            }
            if (args.contains("strategy")) {
                const auto st = app::liveQualityStrategyFromToken(args.value("strategy", std::string()));
                if (!st) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               "strategy must be resolution_first, balanced or effects_first");
                }
                e.setLiveQualityStrategy(*st);
            }
            if (args.contains("minimumLevel")) {
                if (args["minimumLevel"].is_null()) {
                    s.minimumLevel.reset();
                } else if (const auto l = app::liveQualityLevelFromToken(args["minimumLevel"].get<std::string>())) {
                    s.minimumLevel = *l;
                } else {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                               "minimumLevel must be ultra, high, medium, low or emergency");
                }
            }
            if (args.contains("priority")) {
                std::vector<std::string> groups = args["priority"].get<std::vector<std::string>>();
                std::string error;
                if (!groups.empty() && !app::ladderFromPriority(groups, error)) {
                    return ToolResult::failure(ToolErrorCode::InvalidArguments, "priority: " + error);
                }
                s.priority = std::move(groups);
            }
            if (args.value("clearOverrides", false)) {
                s.overrides.reset();
            }
            std::vector<std::string> applied;
            if (args.contains("applyLevers")) {
                app::LiveQualityRung c = s.overrides.value_or(app::LiveQualityRung{});
                for (const std::string& lever : args["applyLevers"].get<std::vector<std::string>>()) {
                    if (!app::applyLeverToCeiling(c, lever)) {
                        return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                                   "'" + lever + "' has no form the project can keep");
                    }
                    applied.push_back(lever);
                }
                s.overrides = c;
            }
            e.setLiveSettings(s);
            ctx.changes().note("live", "live quality settings changed");
            json out;
            out["overrides"] = s.overrides ? json::parse(app::ceilingJsonText(*s.overrides)) : json(nullptr);
            out["applied"] = applied;
            return ToolResult::ok(std::move(out), "live quality settings changed");
        });
}

} // namespace

// ================================================================================================

void registerEngineTools(ToolRegistry& registry) {
    // No store here (ADR-2153): the snapshot tools reach their session's own through
    // `ToolContext::snapshots()`, so one immutable registry serves every session and two sessions
    // never see each other's rollback points.
    registerCapabilityTools(registry);
    registerProjectTools(registry);
    registerParameterTools(registry);
    registerSceneTools(registry);
    registerCameraTools(registry);
    registerDirectorCutTools(registry);
    registerEnvironmentTools(registry);
    registerSequencerTools(registry);
    registerAudioTools(registry);
    registerModulationTools(registry);
    registerSignalSourceTools(registry);
    registerCreativeDirectionTools(registry); // ADR-3203
    registerApprovalTools(registry); // ADR-3371
    registerPerformanceTools(registry);
}

} // namespace avgen::ai
