// The Engine's project persistence: the project document it writes (`projectDocument`, save, copy, bundle), the
// load that reads one back (`loadProject`, `newProject`), the unsaved-changes sample, and the asset references and
// relinking both directions share. Split from engine.cpp (QA pass 2); the members are declared in engine.hpp.

#include "app/project_package.hpp"
#include "app/autosave.hpp"
#include "app/engine.hpp"

#include "api/project_places.hpp"
#include "app/project_prepare.hpp"
#include "analysis/analysis_cache.hpp"
#include "audio/feeds.hpp"
#include "audio/stem_source.hpp"
#include "audio/tempo_metadata.hpp"
#include "sonic/sonic_runtime.hpp"
#include "sonic/timbre.hpp"
#include "api/asset_root.hpp"
#include "api/open_for_write.hpp"
#include "api/version.hpp"
#include "core/json_file.hpp"
#include "audio/capture_coreaudio.hpp"
#include "app/project_paths.hpp"
#include "app/source_document.hpp"

#include "scene/authored_cut.hpp"

#include "organism/mushroom.hpp"
#include "scene/tree_generated.hpp"

#include "seq/layer_sink.hpp"
#include "seq/section_actions.hpp"
#include "stage/setpiece.hpp"

#include "core/phase_profiler.hpp"
#include "core/interaction_latency.hpp"
#include "core/phase2_probe.hpp" // TEMPORARY: ui-responsiveness phase 2
#include <atomic>
#include <bit>
#include <optional>

#include <cstdlib>
#include <string_view>
#include <functional>
#include <map>
#include <mutex>
#include <set>

#include "assets/asset_folder.hpp"
#include "assets/image.hpp"
#include "core/file_fence.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "core/vortex.hpp"
#include "core/wind.hpp"
#include "params/serialization.hpp"
#include "world/effects/distortion_frame.hpp"
#include "world/effects/effect_params.hpp"
#include "world/effects/effect_registry.hpp"
#include "world/effects/particle_emitter.hpp"
#include "world/effects/entity_fx.hpp"
#include "world/effects/history_bank.hpp"
#include "world/effects/ribbon_frame.hpp"
#include "world/effects/shell_frame.hpp"
#include "world/effects/star_field.hpp"
#include "world/effects/transform_frame.hpp"

#include <fmt/ranges.h>

#include <nlohmann/json.hpp>

#include <fstream>

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstring>
#include <chrono>
#include <thread>


namespace avgen::app {

namespace {

// Project-relative path policy: relative when on the same root (".." allowed so a project can sit
// beside its assets), absolute otherwise.
std::string relativeTo(const std::filesystem::path& file, const std::filesystem::path& baseDir) {
    std::error_code ec;
    auto abs = std::filesystem::weakly_canonical(file, ec);
    if (ec) {
        abs = std::filesystem::absolute(file).lexically_normal();
    }
    auto base = std::filesystem::weakly_canonical(baseDir, ec);
    if (ec) {
        base = std::filesystem::absolute(baseDir).lexically_normal();
    }
    if (abs.root_name() != base.root_name()) {
        return abs.generic_string();
    }
    const auto rel = abs.lexically_relative(base);
    return rel.empty() ? abs.generic_string() : rel.generic_string();
}

// Asset references in the project's "assets" block and shader entries: an object
// { "path", "size", "sha256" } (the old bare string form is still read). Size and hash identify
// the file by content so a moved asset can be relinked.
struct AssetRef {
    std::string path;
    std::uintmax_t size = 0;
    bool hasSize = false;
    std::string sha256;
};

std::optional<AssetRef> readAssetRef(const nlohmann::json& j) {
    AssetRef ref;
    if (j.is_string()) {
        ref.path = j.get<std::string>();
        return ref;
    }
    if (!j.is_object() || !j.contains("path") || !j["path"].is_string()) {
        return std::nullopt;
    }
    ref.path = j["path"].get<std::string>();
    if (j.contains("size") && j["size"].is_number_unsigned()) {
        ref.size = j["size"].get<std::uintmax_t>();
        ref.hasSize = true;
    }
    if (j.contains("sha256") && j["sha256"].is_string()) {
        ref.sha256 = j["sha256"].get<std::string>();
    }
    return ref;
}

// ADR-1981: an asset's hash, kept for as long as the file's size and modification time stay the same. The project
// document is built for every dirty-check sample (ADR-440), and when the transport is idle that is every few hundred
// milliseconds; hashing a 40 MB song each time was 230-260 ms of the UI thread every ~2.5 s, a dropped frame each.
std::optional<std::string> cachedSha256(const std::filesystem::path& file, std::uintmax_t size) {
    struct Entry {
        std::uintmax_t size = 0;
        std::filesystem::file_time_type written{};
        std::string sha256;
    };
    static std::mutex mutex;
    static std::map<std::string, Entry> cache;
    std::error_code ec;
    const auto written = std::filesystem::last_write_time(file, ec);
    if (ec) {
        auto hash = sha256File(file);
        return hash ? std::optional<std::string>(*hash) : std::nullopt;
    }
    const std::string key = file.lexically_normal().string();
    {
        const std::lock_guard lock(mutex);
        if (const auto it = cache.find(key); it != cache.end() && it->second.size == size && it->second.written == written) {
            return it->second.sha256;
        }
    }
    auto hash = sha256File(file);
    if (!hash) {
        return std::nullopt;
    }
    const std::lock_guard lock(mutex);
    cache[key] = Entry{size, written, *hash};
    return *hash;
}

// Writes { "path": relative, "size", "sha256" } for a file (size/hash omitted when unreadable).
nlohmann::json assetRefJson(const std::filesystem::path& file, const std::filesystem::path& baseDir) {
    nlohmann::json j = nlohmann::json::object();
    j["path"] = relativeTo(file, baseDir);
    std::error_code ec;
    const auto size = std::filesystem::file_size(file, ec);
    if (!ec) {
        j["size"] = size;
        if (auto hash = cachedSha256(file, size)) {
            j["sha256"] = *hash;
        }
    }
    return j;
}

std::string assetRefPath(const nlohmann::json& j) {
    const auto ref = readAssetRef(j);
    return ref ? ref->path : std::string();
}

void setAssetRefPath(nlohmann::json& j, const std::string& path) {
    if (j.is_object()) {
        j["path"] = path;
    } else {
        j = path;
    }
}

// Looks for a moved asset under `root` (depth <= 6): the same file name, preferring the same
// size; with a stored hash the content must match. Returns the first acceptable candidate.
constexpr int kRelinkMaxDepth = 6;

std::optional<std::filesystem::path> findRelinkCandidate(const AssetRef& ref, const std::filesystem::path& missing,
                                                         const std::filesystem::path& root) {
    std::error_code ec;
    const auto wanted = missing.filename();
    if (wanted.empty() || !std::filesystem::is_directory(root, ec)) {
        return std::nullopt;
    }
    std::vector<std::pair<bool, std::filesystem::path>> candidates; // (size matches, path)
    const auto consider = [&](const std::filesystem::path& file) {
        std::error_code e;
        const auto candidate = file.lexically_normal();
        if (candidate == missing || !std::filesystem::is_regular_file(candidate, e)) {
            return;
        }
        const auto size = std::filesystem::file_size(candidate, e);
        candidates.emplace_back(!e && (!ref.hasSize || size == ref.size), candidate);
    };
    const bool shared = api::sharedPlace(root); // ADR-3457: then only beside the project file and in its own folders
    if (shared) {
        consider(root / wanted);
    }
    for (const std::filesystem::path& place : api::projectPlaces(root)) {
        auto it = std::filesystem::recursive_directory_iterator(
            place, std::filesystem::directory_options::skip_permission_denied, ec);
        for (; !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (it.depth() >= kRelinkMaxDepth) {
                it.disable_recursion_pending();
            }
            if (it->path().filename() == wanted) {
                consider(it->path());
            }
        }
        ec.clear();
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const auto& a, const auto& b) { return a.first && !b.first; });
    for (const auto& [sizeMatches, candidate] : candidates) {
        if (!ref.sha256.empty()) {
            auto hash = sha256File(candidate);
            if (!hash || *hash != ref.sha256) {
                continue; // same name, different content
            }
            return candidate;
        }
        if (ref.hasSize && !sizeMatches) {
            continue;
        }
        return candidate;
    }
    return std::nullopt;
}

// Walks a scene file's node assets (recursively through nested scene files) and its environment
// map, calling `visit(absolutePath, isSceneFile)` for each.
void visitSceneFileAssets(const std::filesystem::path& sceneFile,
                          const std::function<void(const std::filesystem::path&, bool)>& visit, int depth = 0) {
    if (depth > scene::Composition::kMaxNestingDepth) {
        return;
    }
    std::ifstream in(sceneFile);
    nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    if (!doc.is_object()) {
        return;
    }
    const auto dir = sceneFile.parent_path();
    if (doc.contains("environment") && doc["environment"].is_object() && doc["environment"].contains("map") &&
        doc["environment"]["map"].is_string()) {
        visit(resolveFrom(doc["environment"]["map"].get<std::string>(), dir), false);
    }
    if (doc.contains("materialPrograms") && doc["materialPrograms"].is_array()) {
        for (const auto& entry : doc["materialPrograms"]) {
            if (entry.is_string()) { // a library material referenced by path rather than inlined
                visit(resolveFrom(entry.get<std::string>(), dir), false);
            }
        }
    }
    if (doc.contains("nodes") && doc["nodes"].is_array()) {
        for (const auto& node : doc["nodes"]) {
            if (!node.is_object() || !node.contains("asset") || !node["asset"].is_string()) {
                continue;
            }
            const auto asset = resolveFrom(node["asset"].get<std::string>(), dir);
            const bool nested = node.value("kind", std::string()) == "scene";
            visit(asset, nested);
            if (nested && asset != sceneFile) {
                visitSceneFileAssets(asset, visit, depth + 1);
            }
        }
    }
}

// ADR-158's aim-follow entry, in the one spelling both `cameraAimFollow` and ADR-582's parked copy
// use. One writer and one reader for both keys, so a field added to one cannot be dropped by the
// other (docs/testing.md #38: a fact that lives in a copied region lives in N copies).
nlohmann::json aimFollowToJson(std::span<const scene::AimFollow> follow) {
    nlohmann::json shots = nlohmann::json::array();
    for (const scene::AimFollow& shot : follow) {
        nlohmann::json entry{{"start", shot.startSeconds},
                             {"end", shot.endSeconds},
                             {"hero", shot.hero},
                             {"heroAtCut", {shot.heroAtCut.x, shot.heroAtCut.y, shot.heroAtCut.z}}};
        // ADR-891: written only for a continuous take, so an edited cut's document is unchanged.
        if (shot.joinInSeconds > 0.0) {
            entry["joinIn"] = shot.joinInSeconds;
        }
        if (shot.joinOutSeconds > 0.0) {
            entry["joinOut"] = shot.joinOutSeconds;
        }
        shots.push_back(std::move(entry));
    }
    return shots;
}

std::vector<scene::AimFollow> aimFollowFromJson(const nlohmann::json& array, const char* key,
                                                const std::function<void(std::string)>& warn) {
    std::vector<scene::AimFollow> shots;
    if (!array.is_array()) {
        return shots;
    }
    for (const auto& entry : array) {
        if (!entry.is_object() || !entry.contains("heroAtCut") || !entry["heroAtCut"].is_array() ||
            entry["heroAtCut"].size() != 3) {
            warn(fmt::format("{}: a shot without a 'heroAtCut' position was skipped", key));
            continue;
        }
        scene::AimFollow shot;
        shot.startSeconds = entry.value("start", 0.0);
        shot.endSeconds = entry.value("end", 0.0);
        shot.hero = entry.value("hero", std::string{});
        const auto& at = entry["heroAtCut"];
        shot.heroAtCut = glm::vec3(at[0].get<float>(), at[1].get<float>(), at[2].get<float>());
        shot.joinInSeconds = std::max(entry.value("joinIn", 0.0), 0.0);
        shot.joinOutSeconds = std::max(entry.value("joinOut", 0.0), 0.0);
        if (shot.hero.empty() || !(shot.endSeconds > shot.startSeconds)) {
            warn(fmt::format("{}: a shot with no hero or no duration was skipped", key));
            continue;
        }
        shots.push_back(std::move(shot));
    }
    return shots;
}

// ADR-582's `parkedDirector` block. The tracks go through the timeline's own writer and reader and
// the shots through `CameraShot`'s, so a parked track or shot is literally the same document a live
// one is and cannot drift from it in what it supports.
nlohmann::json parkedCutToJson(const ParkedDirectorsCut& cut) {
    nlohmann::json out = nlohmann::json::object();
    params::Timeline scratch;
    scratch.tracks() = cut.tracks;
    out["tracks"] = scratch.toJson()["tracks"];
    out["aimFollow"] = aimFollowToJson(cut.aimFollow);
    nlohmann::json shots = nlohmann::json::array();
    for (const scene::CameraShot& shot : cut.cameraShots) {
        shots.push_back(shot.toJson());
    }
    out["cameraShots"] = std::move(shots);
    if (cut.continuousTake) {
        out["continuousTake"] = true; // ADR-892; absent is every other cut, and every older file
    }
    return out;
}

Result<ParkedDirectorsCut> parkedCutFromJson(const nlohmann::json& doc,
                                             const std::function<void(std::string)>& warn) {
    if (!doc.is_object()) {
        return fail("'parkedDirector' must be a JSON object");
    }
    ParkedDirectorsCut cut;
    if (const auto tracks = doc.find("tracks"); tracks != doc.end()) {
        params::Timeline scratch;
        if (auto ok = scratch.fromJson(nlohmann::json{{"tracks", *tracks}}); !ok) {
            return fail("parkedDirector: {}", ok.error().message);
        }
        cut.tracks = std::move(scratch.tracks());
    }
    if (const auto follow = doc.find("aimFollow"); follow != doc.end()) {
        cut.aimFollow = aimFollowFromJson(*follow, "parkedDirector.aimFollow", warn);
    }
    cut.continuousTake = doc.value("continuousTake", false); // ADR-892
    if (const auto shots = doc.find("cameraShots"); shots != doc.end()) {
        if (!shots->is_array()) {
            return fail("parkedDirector.cameraShots must be an array");
        }
        for (const auto& entry : *shots) {
            auto shot = scene::CameraShot::fromJson(entry);
            if (!shot) {
                return fail("parkedDirector.cameraShots: {}", shot.error().message);
            }
            cut.cameraShots.push_back(std::move(*shot));
        }
    }
    return cut;
}

// ---- ADR-2164: the readers a project load runs twice -- once to check, once to install ----------------------------
//
// Each reads only the document, so `preflightProject` can run it before the engine changes, and a value of the wrong
// type (`"gain": "loud"`) is refused while the open project is still whole.

const std::function<void(std::string)> kQuiet = [](std::string) {};

// An `assets.audioClips` entry, every field but the file.
audio::AudioClip clipFromJson(const nlohmann::json& item) {
    audio::AudioClip clip;
    clip.startSeconds = item.value("start", 0.0);
    clip.inSeconds = item.value("in", 0.0);
    clip.durationSeconds = item.value("duration", 0.0);
    clip.gain = item.value("gain", 1.0f);
    clip.fadeInSeconds = item.value("fadeIn", 0.0);
    clip.fadeOutSeconds = item.value("fadeOut", 0.0);
    clip.enabled = item.value("enabled", true);
    clip.name = item.value("name", std::string{});
    return clip;
}

// An `assets.stems` entry, every field but the file.
audio::StemSource stemFromJson(const nlohmann::json& item, const std::function<void(std::string)>& warn) {
    audio::StemSource stem;
    stem.key = item.value("key", std::string{});
    stem.label = item.value("label", std::string{});
    stem.offsetSeconds = item.value("offset", 0.0);
    // ADR-1630: what the stem is, explicit only (no role is `other`; nothing is inferred from the
    // key or the audio). `hits` is gone: a response feed decides which stems run the causal onsets.
    if (const auto role = item.find("role"); role != item.end()) {
        const auto parsed = role->is_string() ? audio::sourceRoleFromName(role->get<std::string>()) : std::nullopt;
        if (parsed) {
            stem.role = *parsed;
        } else {
            warn(fmt::format("assets.stems: stem '{}': role {} is not drums, bass, synth, vocal or other; it is other",
                             stem.key, role->dump()));
        }
    }
    if (item.contains("hits")) {
        warn(fmt::format("assets.stems: stem '{}': \"hits\" is gone; a response feed "
                         "(\"feeds\") decides which stems run the causal onsets",
                         stem.key));
    }
    stem.gainDb = std::clamp(item.value("gainDb", 0.0f), analysis::kMinTrimDb, analysis::kMaxTrimDb);
    return stem;
}

// ADR-207's `cameraShotSpans`.
std::vector<world::ShotSpan> shotSpansFromJson(const nlohmann::json& array, const std::function<void(std::string)>& warn) {
    std::vector<world::ShotSpan> spans;
    if (!array.is_array()) {
        return spans;
    }
    for (const auto& entry : array) {
        if (!entry.is_object()) {
            continue;
        }
        world::ShotSpan span;
        span.start = entry.value("start", 0.0);
        span.end = entry.value("end", 0.0);
        span.travel = entry.value("travel", false);
        span.spotlight = entry.value("spotlight", false);
        // ADR-922: a span's `emphasis` is no longer a field. Files written before carry the
        // key and it is not read -- it never was, by anything but this loader.
        span.subject = entry.value("subject", std::string{});
        const auto readVec = [&entry](const char* key, glm::vec3& out) {
            if (entry.contains(key) && entry[key].is_array() && entry[key].size() == 3) {
                out = glm::vec3(entry[key][0].get<float>(), entry[key][1].get<float>(), entry[key][2].get<float>());
            }
        };
        readVec("subjectPosition", span.subjectPosition);
        span.subjectRadius = entry.value("subjectRadius", 1.0f);
        span.handoff = entry.value("handoff", std::string{});
        readVec("handoffPosition", span.handoffPosition);
        if (!(span.end > span.start)) {
            warn("cameraShotSpans: a span with no duration was skipped");
            continue;
        }
        spans.push_back(std::move(span));
    }
    return spans;
}

// The transport's persistent half (ADR-102, ADR-394, ADR-1783), as the document has it.
struct TransportBlock {
    std::optional<TransportLoop> loop;
    bool hasTempo = false;
    double bpm = 0.0;
    std::string source = "user";
    std::optional<double> anchor;
};

TransportBlock readTransport(const nlohmann::json& block) {
    TransportBlock out;
    if (block.contains("loop") && block["loop"].is_object()) {
        const auto& loop = block["loop"];
        TransportLoop parsed;
        parsed.enabled = loop.value("enabled", false);
        parsed.startSeconds = loop.value("start", 0.0);
        parsed.endSeconds = loop.value("end", 0.0);
        out.loop = parsed;
    }
    if (block.contains("tempo") && block["tempo"].is_object()) {
        const auto& tempo = block["tempo"];
        out.hasTempo = true;
        out.bpm = tempo.value("bpm", 0.0);
        out.source = tempo.value("source", std::string("user"));
        if (const auto a = tempo.find("anchor"); a != tempo.end() && a->is_number()) {
            out.anchor = a->get<double>();
        }
    }
    return out;
}

// ADR-1084, ADR-1100: the project's `live` block, as the load reads it. Every problem goes to `warn` and the field is
// left unset; `loadProject` forgives them (a project opens), `document.patch` refuses them (ADR-2397).
struct LiveBlock {
    LiveProjectSettings settings;
    std::optional<LiveQualityStrategy> strategy;
};

LiveBlock readLiveBlock(const nlohmann::json* live, const std::function<void(std::string)>& warn) {
    LiveBlock out;
    if (live == nullptr) {
        return out;
    }
    if (!live->is_object()) {
        warn("live: must be an object");
        return out;
    }
    LiveProjectSettings& ls = out.settings;
    if (live->contains("targetFps")) {
        // ADR-1360: named rather than silently ignored, so a project written before it says why its number
        // no longer applies.
        warn("live.targetFps is no longer read: the Live panel's Target is the one live frame-rate target "
             "for every scene");
    }
    if (const auto v = live->find("profile"); v != live->end()) {
        const auto p = v->is_string() ? qualityProfileFromToken(v->get<std::string>()) : std::nullopt;
        if (p) {
            ls.profile = *p;
        } else {
            warn("live.profile must be quality, balanced or performance");
        }
    }
    if (const auto v = live->find("minimumLevel"); v != live->end()) {
        const auto l = v->is_string() ? liveQualityLevelFromToken(v->get<std::string>()) : std::nullopt;
        if (l) {
            ls.minimumLevel = *l;
        } else {
            warn("live.minimumLevel must be ultra, high, medium, low or emergency");
        }
    }
    if (const auto v = live->find("priority"); v != live->end()) {
        std::vector<std::string> groups;
        if (v->is_array()) {
            for (const auto& g : *v) {
                groups.push_back(g.is_string() ? g.get<std::string>() : std::string("?"));
            }
        }
        std::string error;
        if (v->is_array() && ladderFromPriority(groups, error)) {
            ls.priority = std::move(groups);
        } else {
            warn("live.priority: " + (error.empty() ? std::string("must be an array of group names") : error));
        }
    }
    if (const auto v = live->find("overrides"); v != live->end()) {
        std::string error;
        if (auto c = ceilingFromJsonText(v->dump(), error)) {
            ls.overrides = *c;
        } else {
            warn("live.overrides: " + error);
        }
    }
    if (const auto hint = live->find("qualityStrategy"); hint != live->end()) {
        const std::string token = hint->is_string() ? hint->get<std::string>() : std::string{};
        if (const auto strategy = liveQualityStrategyFromToken(token)) {
            out.strategy = *strategy;
        } else {
            warn(fmt::format("live.qualityStrategy '{}' is not one of resolution_first, balanced, effects_first; "
                             "using balanced",
                             token));
        }
    }
    return out;
}

// The top-level keys that only mean something against the project's own scene: written by `projectDocument` only
// while that scene is loaded, so a scene that did not resolve keeps them as the document had them.
constexpr std::string_view kSceneOwnedKeys[] = {"sceneNodes", "heroes", "effects", "lights", "cameraDirection",
                                                "staging", "cameraAimFollow", "cameraContinuousTake"};

// A reference as read (a path string, or an object with `path`) re-expressed for a document written in `to` rather
// than `from`. Byte-for-byte the same when the folder is the same; an absolute path is never changed.
nlohmann::json rebaseRef(nlohmann::json ref, const std::filesystem::path& from, const std::filesystem::path& to) {
    const std::string given = assetRefPath(ref);
    if (given.empty() || std::filesystem::path(given).is_absolute()) {
        return ref;
    }
    std::error_code ec;
    const auto a = std::filesystem::weakly_canonical(from, ec);
    const auto b = std::filesystem::weakly_canonical(to, ec);
    if (a == b) {
        return ref;
    }
    setAssetRefPath(ref, relativeTo((from / given).lexically_normal(), to));
    return ref;
}

std::string normalKey(const std::filesystem::path& p) { return p.lexically_normal().string(); }

// ADR-2164: every refusal of the project loader that reads only the document, run before the loader changes
// anything. A document that fails here leaves the open project exactly as it was. What this cannot see -- a
// parameter value of the wrong type for a parameter the scene registers, an exception in a reader that needs the
// engine -- is found after the reset, and `loadProject` falls back to an empty untitled project for it.
Result<void> preflightProject(const nlohmann::json& doc) try {
    if (const auto assets = doc.find("assets"); assets != doc.end() && assets->is_object()) {
        if (const auto clips = assets->find("audioClips"); clips != assets->end() && clips->is_array()) {
            for (const auto& item : *clips) {
                if (item.is_object() && item.contains("file")) {
                    static_cast<void>(clipFromJson(item));
                }
            }
        }
        if (const auto stems = assets->find("stems"); stems != assets->end() && stems->is_array()) {
            for (const auto& item : *stems) {
                if (item.is_object() && item.contains("file")) {
                    static_cast<void>(stemFromJson(item, kQuiet));
                }
            }
        }
        if (const auto scene = assets->find("scene"); scene != assets->end() && scene->is_object()) {
            static_cast<void>(scene->value("kind", std::string("orb")));
        }
    }
    if (const auto entry = doc.find("cameraAimFollow"); entry != doc.end()) {
        static_cast<void>(aimFollowFromJson(*entry, "cameraAimFollow", kQuiet));
    }
    if (const auto composition = doc.find("composition"); composition != doc.end()) {
        comp::LayerStack scratch;
        if (auto r = scratch.fromJson(*composition); !r) {
            return r;
        }
    }
    if (doc.contains("palette")) {
        if (auto palette = params::Palette::fromJson(doc["palette"]); !palette) {
            return std::unexpected(palette.error());
        }
    }
    if (doc.contains("performControls")) {
        if (auto controls = params::performControlsFromJson(doc["performControls"]); !controls) {
            return std::unexpected(controls.error());
        }
    }
    if (auto r = params::validateProjectDocument(doc); !r) {
        return r;
    }
    if (doc.contains("control")) {
        if (auto map = control::ControlMap::fromJson(doc["control"]); !map) {
            return std::unexpected(map.error());
        }
        const std::string tempo = doc["control"].value("tempoSource", std::string("analysis"));
        if (!tempoSourceFromName(tempo)) {
            return fail("control.tempoSource '{}' unknown (analysis|midi)", tempo);
        }
    }
    if (doc.contains("shaders")) {
        const auto& shaders = doc["shaders"];
        if (!shaders.is_array()) {
            return fail("'shaders' must be an array");
        }
        for (const auto& entry : shaders) {
            if (!entry.is_object() || !entry.contains("path")) {
                return fail("shader entry must be an object with a 'path'");
            }
            static_cast<void>(entry["path"].get<std::string>());
            if (auto stage = shaders::layerStageFromName(entry.value("stage", std::string("background"))); !stage) {
                return std::unexpected(stage.error());
            }
            static_cast<void>(entry.value("enabled", true));
        }
    }
    if (doc.contains("timeline")) {
        params::Timeline scratch;
        if (auto r = scratch.fromJson(doc["timeline"]); !r) {
            return r;
        }
    }
    if (const auto director = doc.find("autoDirector"); director != doc.end()) {
        if (auto parsed = AutoDirectorSettings::fromJson(*director); !parsed) {
            return std::unexpected(parsed.error());
        }
    }
    if (const auto plan = doc.find("songPlan"); plan != doc.end()) {
        if (auto parsed = songPlanFromJson(*plan); !parsed) {
            return std::unexpected(parsed.error());
        }
    }
    if (const auto spans = doc.find("cameraShotSpans"); spans != doc.end()) {
        static_cast<void>(shotSpansFromJson(*spans, kQuiet));
    }
    if (const auto parked = doc.find("parkedDirector"); parked != doc.end()) {
        if (auto cut = parkedCutFromJson(*parked, kQuiet); !cut) {
            return std::unexpected(cut.error());
        }
    }
    if (doc.contains("states")) {
        StateMachine scratch;
        if (auto r = scratch.fromJson(doc["states"]); !r) {
            return r;
        }
    }
    if (doc.contains("worldMacros")) {
        if (!doc["worldMacros"].is_array()) {
            return fail("'worldMacros' must be an array");
        }
        for (const auto& mj : doc["worldMacros"]) {
            if (auto m = WorldMacro::fromJson(mj); !m) {
                return std::unexpected(m.error());
            }
        }
    }
    if (doc.contains("director")) {
        if (auto director = WorldDirector::fromJson(doc["director"]); !director) {
            return std::unexpected(director.error());
        }
    }
    if (doc.contains("render")) {
        if (auto r = RenderSettings::fromJson(doc["render"]); !r) {
            return std::unexpected(r.error());
        }
    }
    if (doc.contains("pathtrace")) {
        if (auto r = PathTraceSettings::fromJson(doc["pathtrace"]); !r) {
            return std::unexpected(r.error());
        }
    }
    if (doc.contains("transport") && doc["transport"].is_object()) {
        static_cast<void>(readTransport(doc["transport"]));
    }
    if (doc.contains("sequence")) {
        if (auto parsed = seq::Sequence::fromJson(doc["sequence"]); !parsed) {
            return fail("project sequence: {}", parsed.error().message);
        }
    }
    return {};
} catch (const nlohmann::json::exception& e) {
    return fail("{}", e.what());
}

} // namespace

// ---- the project document -- what a save writes, and what it compares against -----------------
//
// `projectDocument` is the serialiser; `saveProject` below writes what it returns, and the
// unsaved-changes check at ADR-440 compares against it. One function, so a save and a dirty
// check cannot disagree about what the project is.

// The `live` block, each field only when the project stated it (an unstated hint stays unstated, so the default can
// move without rewriting every project that never chose); null when it states nothing.
nlohmann::json Engine::liveBlockJson() const {
    nlohmann::json live = nlohmann::json::object();
    if (liveQualityStrategy_) {
        live["qualityStrategy"] = std::string(liveQualityStrategyToken(*liveQualityStrategy_));
    }
    if (liveSettings_.profile) {
        live["profile"] = std::string(qualityProfileToken(*liveSettings_.profile));
    }
    if (liveSettings_.minimumLevel) {
        live["minimumLevel"] = std::string(liveQualityLevelToken(*liveSettings_.minimumLevel));
    }
    if (!liveSettings_.priority.empty()) {
        live["priority"] = liveSettings_.priority;
    }
    if (liveSettings_.overrides) {
        live["overrides"] = nlohmann::json::parse(ceilingJsonText(*liveSettings_.overrides));
    }
    return live.empty() ? nlohmann::json() : live;
}

// The transport's persistent half: the loop only when one was set, and the artist's tempo (only the artist's -- a
// detected or embedded tempo is recomputed, and persisting it would make a measurement look like a decision). The
// playing state, the position and the rate are how you are working, not what the piece is. Null when empty.
nlohmann::json Engine::transportBlockJson() const {
    nlohmann::json block = nlohmann::json::object();
    if (const TransportLoop& loop = transport_.loop(); loop.enabled || loop.endSeconds > loop.startSeconds) {
        block["loop"] = {{"enabled", loop.enabled}, {"start", loop.startSeconds}, {"end", loop.endSeconds}};
    }
    if (tempoOverride_.available) {
        block["tempo"] = {{"bpm", tempoOverride_.bpm}, {"source", audio::tempoProvenanceToken(tempoOverride_.source)}};
        if (beatAnchor_) {
            block["tempo"]["anchor"] = *beatAnchor_; // ADR-1783: the marked beat
        }
    }
    return block.empty() ? nlohmann::json() : block;
}

// `assets.audio` (one plain clip) or `assets.audioClips` (anything richer), never both; empty when no audio is loaded.
// One plain clip is written as it always was -- a single reference -- so every project made before arrangements existed
// round-trips byte for byte; two places naming the audio is two places to disagree about it.
nlohmann::json Engine::audioAssetsJson(const std::filesystem::path& dir) const {
    nlohmann::json assets = nlohmann::json::object();
    const bool plainSingle =
        audioClips_.size() == 1 && audioClips_.front() == audio::AudioClip{audioClips_.front().file};
    if (plainSingle && !audioPath_.empty()) {
        assets["audio"] = assetRefJson(audioPath_, dir);
    } else if (!audioClips_.empty()) {
        nlohmann::json list = nlohmann::json::array();
        for (const audio::AudioClip& clip : audioClips_) {
            nlohmann::json item = nlohmann::json::object();
            item["file"] = keptFileRef(clip.file, dir); // ADR-2164: a missing clip as it was written
            // Only what differs from the default, so a clip that was merely dropped on the timeline
            // reads as one line rather than as eight fields of zero.
            if (clip.startSeconds != 0.0) item["start"] = clip.startSeconds;
            if (clip.inSeconds != 0.0) item["in"] = clip.inSeconds;
            if (clip.durationSeconds != 0.0) item["duration"] = clip.durationSeconds;
            if (clip.gain != 1.0f) item["gain"] = clip.gain;
            if (clip.fadeInSeconds != 0.0) item["fadeIn"] = clip.fadeInSeconds;
            if (clip.fadeOutSeconds != 0.0) item["fadeOut"] = clip.fadeOutSeconds;
            if (!clip.enabled) item["enabled"] = false;
            if (!clip.name.empty()) item["name"] = clip.name;
            list.push_back(std::move(item));
        }
        assets["audioClips"] = std::move(list);
    }
    return assets;
}

// `assets.stems` (ADR-1520): analysis-only files, never part of the arrangement; null when there are none.
nlohmann::json Engine::stemsJson(const std::filesystem::path& dir) const {
    if (stems_.empty()) {
        return nlohmann::json();
    }
        nlohmann::json list = nlohmann::json::array();
        for (const StemState& stem : stems_) {
            nlohmann::json item = nlohmann::json::object();
            item["key"] = stem.source.key;
            item["label"] = stem.source.label;
            item["file"] = keptFileRef(stem.source.file, dir); // ADR-2164
            if (stem.source.offsetSeconds != 0.0) item["offset"] = stem.source.offsetSeconds;
            if (stem.source.role != audio::SourceRole::Other) item["role"] = audio::sourceRoleName(stem.source.role); // ADR-1630
            if (stem.source.gainDb != 0.0f) item["gainDb"] = stem.source.gainDb; // ADR-1582
            list.push_back(std::move(item));
        }
        return list;
}

// The director's cut as `cameraShotSpans` (ADR-207); null when there is none.
nlohmann::json Engine::shotSpansJson() const {
    if (shotSpans_.empty()) {
        return nlohmann::json();
    }
    nlohmann::json spans = nlohmann::json::array();
    for (const world::ShotSpan& span : shotSpans_) {
        nlohmann::json entry{{"start", span.start},
                             {"end", span.end},
                             {"travel", span.travel},
                             {"spotlight", span.spotlight},
                             {"subject", span.subject},
                             {"subjectPosition", {span.subjectPosition.x, span.subjectPosition.y, span.subjectPosition.z}},
                             {"subjectRadius", span.subjectRadius}};
        if (!span.handoff.empty()) {
            entry["handoff"] = span.handoff;
            entry["handoffPosition"] = {span.handoffPosition.x, span.handoffPosition.y, span.handoffPosition.z};
        }
        spans.push_back(std::move(entry));
    }
    return spans;
}

// The shots a person made. `Directed` ones are regenerated at load, so writing them would photograph the run.
namespace {
nlohmann::json authoredCameras(scene::CameraDirection direction) {
    std::erase_if(direction.shots, [](const scene::CameraShot& shot) {
        return shot.origin == scene::CameraShot::Origin::Directed;
    });
    return direction.toJson();
}
} // namespace

// What the session holds that the scene file does not, written into the project. No engine: an autosave runs it on its
// own thread.
void Engine::addSceneOverlays(nlohmann::json& doc, const SceneLive& live, const nlohmann::json& sceneDoc) {
    if (!live.present) {
        return;
    }
    // The file's own list, put through the parse the engine puts it through. An entry the parser
    // refuses yields a null, which compares unequal to any array and so records the session's
    // list -- the safe direction: a scene file this build cannot read is not evidence that the
    // render already has what the window has.
    const auto onDisk = [&](const char* key, auto parse) {
        nlohmann::json out = nlohmann::json::array();
        if (!sceneDoc.is_object() || !sceneDoc.contains(key) || !sceneDoc[key].is_array()) {
            return out;
        }
        for (const auto& entry : sceneDoc[key]) {
            auto one = parse(entry);
            if (!one) {
                return nlohmann::json{};
            }
            out.push_back(one->toJson());
        }
        return out;
    };
    if (live.effects != onDisk("effects", [](const nlohmann::json& j) {
            return world::EffectInstance::fromJson(j);
        })) {
        doc["effects"] = live.effects;
    }
    // ADR-276, and it is the same defect a third time. Starring an object in the world editor
    // calls `Composition::setHeroes`; the composition is saved **by reference**; so the star
    // lived in the window and in no document any render reads. Measured on the owner's own
    // session: one hero starred, one hero in the composition, **zero** after a save and a
    // reload -- and an offline render builds its own `Engine` and loads the project, so a
    // starred hero never reached a deliverable at all.
    //
    // It is written here rather than into the scene file for the reason ADR-271 gives and
    // ADR-207/230 gave before it: nothing but a "Save Scene As..." dialog writes a scene file,
    // so a re-authored hero would be discarded by the next Cmd-S; and a scene is shared between
    // projects -- `glowmere-stylized.scene.json` backs two -- so an editor that wrote scenes
    // would change a project the user did not open and re-fingerprint it on every star.
    //
    // The same rule as its two siblings above: written only when the session's list is not the
    // one the scene file holds, compared after a round trip through the same `fromJson`/
    // `toJson` so a hand-typed number and the float the engine ran it as are one authored value
    // rather than an edit; and an *emptied* list is a difference like any other, written as an
    // empty array, because an unstar that only survives while the process does is the identical
    // defect pointing the other way.
    //
    // `cameraAimFollow` above names heroes by name, and this is what makes that table mean
    // something after a reload: a cut whose heroes did not survive the save is a cut aimed at
    // nothing (`Composition::applyDirectedAim` skips an entry whose hero is not in `heroes()`).
    // `authoredHeroes()`, not `heroes()`. The live list follows each hero's node *final*, so a
    // hero on a moving body walks with it; writing that is what made every save record the
    // walk. The note further down recording `heroes (the key appears once the herd has
    // walked)` as expected churn was this defect being logged as noise rather than diagnosed.
    if (live.heroes != onDisk("heroes", [](const nlohmann::json& j) {
            return world::HeroPoint::fromJson(j);
        })) {
        doc["heroes"] = live.heroes;
    }
    // ADR-330, and it is the same defect a fourth time -- the one the owner reported first and
    // the one that survived ADR-276. Deleting an object in the world editor calls
    // `Composition::detachNode`; the composition is saved by reference; so the deletion lived in
    // the window and in no document any render reads. Measured on the owner's own project
    // (`glowmere-valley-2-multicam.json`): **80 nodes, 79 after the delete, 80 again after a
    // save and a reload**. The object came back, so it was in every frame of every export.
    //
    // Not the three keys above's shape, and the difference is the whole of why this one is
    // harder. `effects` and `heroes` are small lists the project can
    // simply hold a copy of. The nodes are the scene: a copy would be 80 objects, would make the
    // shared scene file dead for this project the moment anybody corrected it, and would be a
    // second answer to every question the `parameters` block already answers about where a node
    // is. So what is written is the **difference, by name** -- and `removed` is a negative fact
    // with nothing left to carry it, which is why it needed a record at all.
    //
    // `scene::nodeEditsAgainst` is the whole of the decision and is pure, so a test can assert
    // what a given pair of documents produces without an engine (ADR-278's argument for
    // `unknownKeys`, applied again). It returns null when the session's node set is the file's,
    // which is what keeps a save of an untouched project byte-stable -- the control that makes
    // the positive arms mean anything.
    //
    // `comp->toJson()` rather than a bespoke walk of `nodes()`: an added node then reaches the
    // project in exactly the serialisation a scene file would have given it, and graph-installed
    // nodes are left out by the one piece of code that already knows which those are.
    if (nlohmann::json edits = scene::nodeEditsAgainst(live.nodes, sceneDoc);
        !edits.is_null()) {
        doc["sceneNodes"] = std::move(edits);
    }
    // The authored lights, and this is the same defect a **fifth** time -- ADR-207's world
    // effects, ADR-230's atmospherics, ADR-276's heroes and ADR-330's nodes were the first
    // four. Adding a light in the Lights panel calls `Composition::setAuthoredLights`; the
    // composition is saved **by reference** (`assets.scene.path` plus a hash of the bytes
    // already on disk); so without this the light lived in the window and in no document any
    // render reads -- and an offline render builds its own `Engine` and loads the project, so
    // it would never have reached a deliverable at all. `check_project_integrity.py` passes on
    // that result, because the file is still perfectly valid; it is just missing a light.
    //
    // The whole list rather than ADR-330's difference-by-name, and the reason is the shape of
    // the data rather than a preference: a node's numbers are already in `parameters`, so the
    // project only owes the *set*. Most of a light's twenty-five fields -- `type`, `role`,
    // `node`, `up`, the area extents -- are not parameters and never will be, so a by-name
    // difference would record which lights exist and lose what they are. That puts lights in
    // `effects`/`heroes`' family, which is small lists the project can simply hold.
    //
    // `authoredLightsAgainst` canonicalises the file's own list out and back through the same
    // parser before comparing, so a scene that spells out `"intensity": 1.0` does not read as
    // an edit and an untouched project stays byte-stable.
    // `authoredLightsRestJson()` rather than `toJson()["lights"]`: the latter carries the
    // per-frame parameter writeback, so a project that merely dims a light would record its
    // whole lighting rig -- a second answer to a question `parameters` already answers.
    if (nlohmann::json lights = scene::authoredLightsAgainst(live.lights, sceneDoc);
        !lights.is_null()) {
        doc["lights"] = std::move(lights);
    }
    // The camera collection and the camera track, and this is the same defect a **sixth** time
    // (ADR-751). `Engine::setCameraDirection` -- the Cameras panel's "+ Camera", "Delete" and
    // "Cut to this camera", and every camera the Director compiles -- writes the composition;
    // the composition is saved by reference; so a camera or a cut lived in the window and in no
    // document a render reads. Measured before this: 2 cameras and 1 shot in the session, 1 and
    // 0 after a save and a reload (`test_director_persistence.cpp`).
    //
    // The whole collection, in `lights`' family rather than ADR-330's difference-by-name: a
    // rig's placement, aim node and lens are not parameters, so the project owes what the rigs
    // *are*, not only which exist. **Authored shots only.** `Directed` shots are Song Mode's
    // (ADR-249) and are regenerated at load from `autoDirector` and `songPlan`, which the
    // project already saves; writing them would photograph the run and make every directed
    // project look edited. Compared after a round trip through the same parser, so an untouched
    // project writes nothing and stays byte-stable.
    nlohmann::json fileCameras;
    if (!sceneDoc.is_object() || !sceneDoc.contains("cameraDirection")) {
        scene::CameraDirection none;
        none.ensureMainCamera();
        fileCameras = authoredCameras(std::move(none));
    } else if (auto parsed = scene::CameraDirection::fromJson(sceneDoc["cameraDirection"]); parsed) {
        parsed->ensureMainCamera();
        fileCameras = authoredCameras(std::move(*parsed));
    }
    if (live.cameras != fileCameras) {
        doc["cameraDirection"] = live.cameras;
    }
    // The staging description, and this is the same defect a **seventh** time (ADR-929). A plan's
    // set pieces compile into `Composition::setStaging`; the composition is saved by reference;
    // so without this every UFO event a plan placed lived in the window and in no document a
    // render reads -- and GV3's generator compiles its plan headless and renders the saved file.
    //
    // The whole description, in `lights`' and `cameraDirection`'s family: a scenario's beats are
    // not parameters. Its parameter VALUES are, and they stay where they always were -- the
    // `parameters` block -- so this compares the description as installed (`staging()`), not the
    // one with the bases folded in (`capturedStaging()`): a project that merely tuned the
    // abduction's hover height keeps the file it had. Compared after a round trip through the
    // same parser, so an untouched project writes nothing and stays byte-stable.
    nlohmann::json fileStaging;
    if (!sceneDoc.is_object() || !sceneDoc.contains("staging")) {
        fileStaging = stage::stagingToJson(stage::StagingDesc{});
    } else if (auto parsed = stage::stagingFromJson(sceneDoc["staging"]); parsed) {
        fileStaging = stage::stagingToJson(*parsed);
    }
    if (live.staging != fileStaging) {
        doc["staging"] = live.staging;
    }
}

nlohmann::json Engine::projectDocument(const std::filesystem::path& path) { return projectDocumentImpl(path, false); }

nlohmann::json Engine::projectDocumentImpl(const std::filesystem::path& path, bool forCopy, SceneLive* deferred,
                                           bool sceneInline) {
    // ADR-3276: what the author set, wherever the playhead is.
    std::optional<scene::Composition::AuthoredValues> authored;
    if (const scene::Composition* comp = composition(); comp != nullptr) {
        authored.emplace(*comp);
    }
    const params::RunWrites::Authored run(runWrites_, params_);
    // ADR-2132: the overrides, not every registered value (params::ParameterBasis has the rule and the measurement).
    nlohmann::json doc = params::saveProject(params_, modulator_, &sources_, &presets_, &parameterBasis_);
    const auto dir = std::filesystem::absolute(path).parent_path();
    // ADR-2170: a copy (a render's snapshot, a validation) of a session whose scene was edited as a document carries
    // the live document inline: the scene file on disk is stale, and the project's overlays do not cover every key.
    const bool inlineScene =
        composition() != nullptr && (sceneInline || compositionPath_.empty() || (forCopy && sceneDocumentEdited()));
    doc["app"] = {{"name", "avgen"}, {"version", api::version().engine}}; // ADR-2150: the one version
    // Shader layer paths relative to the project, with size and content hash for relinking.
    nlohmann::json shaders = shaderLayers_.toJson();
    for (auto& entry : shaders) {
        if (entry.is_object() && entry.contains("path") && entry["path"].is_string()) {
            const nlohmann::json ref = assetRefJson(entry["path"].get<std::string>(), dir);
            for (const auto& [key, value] : ref.items()) {
                entry[key] = value;
            }
        }
    }
    // ADR-2164: a layer that did not load is kept where it was in the list, as written -- unless the session has
    // since added that file itself.
    for (std::size_t k = 0; k < kept_.shaders.size(); ++k) {
        const auto& [index, raw] = kept_.shaders[k];
        const bool readded = std::any_of(shaderLayers_.layers().begin(), shaderLayers_.layers().end(), [&](const auto& l) {
            return normalKey(l->path) == kept_.shaderFiles[k];
        });
        if (readded) {
            continue;
        }
        nlohmann::json entry = raw;
        if (entry.contains("path")) {
            entry["path"] = rebaseRef(entry["path"], kept_.dir, dir);
        }
        shaders.insert(shaders.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(index, shaders.size())),
                       std::move(entry));
    }
    doc["shaders"] = std::move(shaders);
    if (!timeline_.empty()) {
        nlohmann::json timeline = timeline_.toJson();
        // Tracks the sequence baked are derived from it, exactly as its layers are, and the
        // sequence is saved below. Saving both means the next load reads them *and* re-bakes them,
        // and two tracks writing camera/position is not a blend -- it is whichever one the timeline
        // happens to apply second. So the file holds what the author wrote by hand; the bake is
        // recreated from the shots it came from.
        if (!sequenceTargets_.empty() && timeline.contains("tracks") && timeline["tracks"].is_array()) {
            nlohmann::json authored = nlohmann::json::array();
            for (const auto& track : timeline["tracks"]) {
                const std::string target = track.value("target", std::string{});
                if (std::find(sequenceTargets_.begin(), sequenceTargets_.end(), target) ==
                    sequenceTargets_.end()) {
                    authored.push_back(track);
                }
            }
            timeline["tracks"] = std::move(authored);
        }
        if (!timeline.value("tracks", nlohmann::json::array()).empty() ||
            !timeline.value("cues", nlohmann::json::array()).empty()) {
            doc["timeline"] = std::move(timeline);
        }
    }
    // ADR-225: the Auto-director's controls, beside the cut they produced.
    //
    // Written only when the author has moved something, so a project nobody directed keeps the file
    // it had -- the same rule `cameraAimFollow` and `cameraShotSpans` below follow, and the reason a
    // round trip on an untouched project is byte-stable.
    if (!(autoDirector_ == AutoDirectorSettings{})) {
        // `autoDirector`, not `director`: `director` is already the World Director's knob mappings
        // (ADR-088), written a few lines below. Two blocks under one key is one block, and the
        // second one written wins -- which is how this was caught: the load refused a document
        // whose `director` block was the other subsystem's.
        doc["autoDirector"] = autoDirector_.toJson();
    }
    // ADR-249: the song plan Song Mode directs to, beside the settings that say how freely.
    //
    // Its own key rather than a field of `autoDirector`, because the two are different kinds of
    // thing: the settings are a person's preferences and the plan is the piece's content. Written
    // only when there is one, so nothing changes for a project that has never used Song Mode.
    if (!songPlan_.empty()) {
        doc["songPlan"] = songPlan_.toJson();
    }
    // ADR-755: the Director Plans this project's content came from, as its provenance. Written only
    // when there is one, so a project that never used the Director is byte-for-byte what it was.
    if (!directingPlans_.empty() || !unreadableDirectingPlans_.empty()) {
        nlohmann::json plans = nlohmann::json::array();
        for (const directing::Plan& plan : directingPlans_) {
            plans.push_back(plan.toJson());
        }
        for (const nlohmann::json& raw : unreadableDirectingPlans_) {
            plans.push_back(raw);
        }
        doc["directingPlans"] = std::move(plans);
    }
    // ADR-931: what the evaluator said about those plans, beside them. Written only when there is
    // one, for the same byte-stability reason.
    if (!directingEvaluations_.empty()) {
        nlohmann::json evaluations = nlohmann::json::array();
        for (const directing::EvaluationReport& e : directingEvaluations_) {
            evaluations.push_back(e.toJson());
        }
        doc["directingEvaluations"] = std::move(evaluations);
    }
    // ADR-158: which hero each directed shot was cut for, beside the tracks it accompanies.
    //
    // A sibling of `timeline` rather than part of the scene, because that is what it belongs to: the
    // shots are camera automation, and a scene shared between two projects must not carry one
    // project's cut. Written only when there is a cut, so a project that was never directed keeps
    // the file it had.
    if (const auto* comp = composition(); comp != nullptr && !comp->aimFollow().empty()) {
        doc["cameraAimFollow"] = aimFollowToJson(comp->aimFollow());
    }
    // ADR-892: the cut in force is a continuous take, which owns the frame. Beside the follow table
    // for the same reason: an offline render loads the project, and a render whose authored camera
    // track cut where the window did not would be a different film. Written only when true, so every
    // other project keeps the document it had.
    if (const auto* comp = composition(); comp != nullptr && comp->continuousTake()) {
        doc["cameraContinuousTake"] = true;
    }
    // ADR-207: the other half of the same bake -- when the camera travels and when it holds, which
    // is what a world effect time-gates on. A sibling of `cameraAimFollow` for the identical reason,
    // and saved for a reason the aim-follow table taught the hard way: an offline render loads a
    // *project document*, so anything the director left only in memory is a cut the render does not
    // have. Without this the beam and the pulse were correct in the window and absent from every
    // frame anybody exported.
    if (nlohmann::json spans = shotSpansJson(); !spans.is_null()) {
        doc["cameraShotSpans"] = std::move(spans);
    }
    // ADR-582: a cut whose owner took the camera back is parked, not gone. The spans above are
    // written whether the director is steering or parked -- they are the film's focus schedule and
    // effects follow them either way -- and this block holds the half that steers the camera, so
    // "Resume director" in the next session puts back exactly what was there.
    //
    // Written only when something is parked, so a project that was never directed, or one whose
    // director is steering, keeps the file it had; its presence is the parked marker.
    if (!parkedCut_.empty()) {
        doc["parkedDirector"] = parkedCutToJson(parkedCut_);
    }
    // ADR-207 and ADR-230, on the argument `cameraShotSpans` above makes, for the two families it
    // did not cover -- and this time it is not a derived cut but the effects themselves.
    //
    // The effects belong to the `Composition`, and a project whose scene came from a file saves that
    // scene **by reference**: `assets.scene.path` plus a hash of the bytes already on disk. Nothing
    // writes the scene file. So an aurora added through the (since removed) World Effects panel lived in the composition the window was drawing and in no document any render
    // reads -- and a render builds its own `Engine` and loads the project (the old in-app Render button saves
    // the project for you and then renders *that file*). That is the whole of "the sky effects are in
    // the app and not in the video".
    //
    // Measured, on the owner's own project: `glowmere-valley-2-multicam.json` carries **94**
    // `atmos/Aurora/...` and `atmos/Bioluminescent Comet/...` parameter values, 47 each, and its
    // scene file authors **no** `atmosphericEffects` at all. Loading it warns 94 times about a
    // parameter nobody owns. The save kept every number of the aurora and lost the aurora.
    //
    // Written only when the session's list is not the one the scene file holds, so a project that
    // opened a scene and rendered it keeps the file it had -- the rule `autoDirector` and
    // `cameraShotSpans` are written under. An *emptied* list is a difference like any other and is
    // written as an empty array: a deletion that only survives while the process does is the same
    // defect pointing the other way. Both sides are compared after a round trip through the same
    // `fromJson`/`toJson`, because a hand-typed `0.0055` and the float the engine ran it as are one
    // authored value and must not read as an edit.
    //
    // Nothing is written for an inlined composition: `assets.scene.inline` is `Composition::toJson`,
    // which already carries the `effects` array. A second copy beside it would be a second answer.
    if (const scene::Composition* comp = composition(); comp != nullptr && !inlineScene) {
        SceneLive live;
        live.present = true;
        // ADR-702: one list, every owner's, under one key.
        live.effects = nlohmann::json::array();
        for (const world::EffectInstance& effect : comp->effects()) {
            live.effects.push_back(effect.toJson());
        }
        // ADR-276: `authoredHeroes()`, not `heroes()`. The live list follows each hero's node, so writing that would make
        // every save record the walk.
        live.heroes = nlohmann::json::array();
        for (const world::HeroPoint& hero : comp->authoredHeroes()) {
            live.heroes.push_back(hero.toJson());
        }
        // `comp->toJson()` rather than a walk of `nodes()`: an added node reaches the project as a scene file would hold it.
        nlohmann::json whole = comp->toJson();
        if (const auto nodes = whole.find("nodes"); nodes != whole.end()) {
            live.nodes = std::move(*nodes);
        }
        // `authoredLightsRestJson()`, not the per-frame values: merely dimming a light is not an edit of the rig.
        live.lights = comp->authoredLightsRestJson();
        live.cameras = authoredCameras(comp->cameraDirection());
        live.staging = stage::stagingToJson(comp->staging());
        if (deferred != nullptr) {
            *deferred = std::move(live);
        } else {
            nlohmann::json sceneDoc;
            if (std::ifstream sceneIn(compositionPath_); sceneIn) {
                sceneDoc = nlohmann::json::parse(sceneIn, nullptr, false);
            }
            addSceneOverlays(doc, live, sceneDoc);
        }
    }
    if (!states_.empty()) {
        doc["states"] = states_.toJson();
    }
    if (!palette_.empty()) {
        doc["palette"] = palette_.toJson(); // ADR-1043
    }
    if (!performControls_.empty()) {
        doc["performControls"] = params::performControlsToJson(performControls_); // ADR-3421
    }
    if (!director_.mappings.empty()) {
        doc["director"] = director_.toJson();
    }
    if (!worldMacros_.empty()) {
        nlohmann::json macros = nlohmann::json::array();
        for (const WorldMacro& m : worldMacros_) {
            macros.push_back(m.toJson());
        }
        doc["worldMacros"] = std::move(macros);
    }
    // The 2D composition (ADR-083). Pulled back from the parameters first: the inspector and the
    // timeline write through the parameter set, and a project saved from the authored fields alone
    // would lose every edit made with a slider.
    layers_.pullAuthored();
    if (!layers_.empty()) {
        nlohmann::json composition = layers_.toJson();
        // Layers the sequence made are derived from its overlay cues, and the cues are saved just
        // below. Writing both would save the same lyric twice and, worse, restore it with a layer
        // id the next install will not reuse -- so the saved parameter values would attach to a
        // layer that no longer exists. The sequence owns them; "composition" holds what the author
        // made by hand.
        if (composition.contains("layers") && composition["layers"].is_array()) {
            nlohmann::json authored = nlohmann::json::array();
            for (const auto& layer : composition["layers"]) {
                const std::string name = layer.value("name", std::string{});
                if (!seq::CompositionLayerSink::ownedName(name)) {
                    authored.push_back(layer);
                    if (layer.contains("file") && layer["file"].is_string() && !layer["file"].get<std::string>().empty()) { // ADR-3410
                        authored.back()["file"] = keptFileRef(layer["file"].get<std::string>(), dir);
                    }
                }
            }
            composition["layers"] = std::move(authored);
        }
        if (!composition.value("layers", nlohmann::json::array()).empty()) {
            doc["composition"] = std::move(composition);
        }
        // Their parameters are derived too. Left in, a reload would try to apply "layers/7/anchor"
        // before the install has made layer 7, and warn about a parameter the author never wrote.
        if (doc.contains("parameters") && doc["parameters"].is_object()) {
            std::vector<std::string> doomed;
            for (const auto& layer : layers_.layers()) {
                if (!seq::CompositionLayerSink::ownedName(layer->name)) {
                    continue;
                }
                for (const std::string& path : layer->parameterPaths()) {
                    doomed.push_back(path);
                }
            }
            for (const std::string& path : doomed) {
                doc["parameters"].erase(path);
            }
        }
    }
    // The bodies a staging scenario moves need no such care: what it hides and shows was put back to the authored value at
    // the top of this function, so what is here is the scene's, or the author's own move of one (ADR-264, ADR-3276).
    if (hasSequence()) {
        doc["sequence"] = sequence_.toJson();
    }
    doc["render"] = render_.toJson();
    // ADR-2203: the editor's Draft view for this project, only when it says something (the defaults need no block).
    if (!editorDraft_.empty()) {
        nlohmann::json features = nlohmann::json::object();
        for (const auto& [id, t] : editorDraft_.features) {
            features[id] = rendering::draftTreatmentName(t);
        }
        nlohmann::json draft{{"features", std::move(features)}};
        if (editorDraft_.frozenClock) {
            draft["clock"] = *editorDraft_.frozenClock ? "frozen" : "ambient";
        }
        doc["editor"] = {{"draft", std::move(draft)}};
    }
    // ADR-2900: the collapsed timeline groups, beside the Draft view in the editor's block (view state; absent when none).
    if (!timelineCollapsed_.empty()) {
        doc["editor"]["timeline"]["collapsed"] = timelineCollapsed_;
    }
    // ADR-3010/3012: the timeline's layout, each key only when it is not the default.
    if (!timelineView_.density.empty()) {
        doc["editor"]["timeline"]["density"] = timelineView_.density;
    }
    if (!timelineView_.trackDensity.empty()) {
        doc["editor"]["timeline"]["trackDensity"] = timelineView_.trackDensity;
    }
    if (timelineView_.flat) {
        doc["editor"]["timeline"]["flat"] = true;
    }
    if (!timelineView_.open.empty()) {
        doc["editor"]["timeline"]["open"] = timelineView_.open; // ADR-3050
    }
    // ADR-2900: the timeline's groups. Only when there are any, so a project nobody grouped keeps the file it had; a block
    // this build could not read goes back unchanged.
    if (!timelineGroups_.empty()) {
        doc["timelineGroups"] = timelineGroups_.toJson();
    } else if (!timelineGroupsUnread_.is_null()) {
        doc["timelineGroups"] = timelineGroupsUnread_;
    }
    // ADR-3203: the creative direction, only when some field has text, so a project without one saves the file it did.
    if (nlohmann::json direction = creativeDirection_.toJson(); !direction.is_null()) {
        doc["creativeDirection"] = std::move(direction);
    }
    // ADR-3371: what the person has approved, only when there is something.
    if (nlohmann::json approved = approved_.toJson(); !approved.is_null()) {
        doc["approved"] = std::move(approved);
    }
    // ADR-3204: the answers kept about the song, only when there are some, so a project without them saves as it did.
    if (songAnalysis_) {
        doc["songAnalysis"] = songAnalysis_->toJson();
    }
    // ADR-366. Written unconditionally, beside "render" and for the same reason: a block
    // that is only emitted when it differs from the default is a writer gated on its own
    // subject, which is the half of ADR-350's defect that survived the first fix of it.
    doc["pathtrace"] = pathTrace_.toJson();
    // The transport's persistent half (ADR-102) and the artist's tempo (ADR-394, ADR-1783), only when there is
    // something to say (`transportBlockJson`).
    if (nlohmann::json transport = transportBlockJson(); !transport.is_null()) {
        doc["transport"] = std::move(transport);
    }
    // ADR-1580/1581: the feeds, only when one is set.
    if (nlohmann::json feeds = feeds_.toJson(); !feeds.empty()) {
        doc["feeds"] = std::move(feeds);
    }
    // ADR-1020: the `sonic` block (`sonicBlockJson`).
    if (nlohmann::json block = sonicBlockJson(dir); !block.is_null()) {
        doc["sonic"] = std::move(block);
    }
    // ADR-1084, ADR-1100: the live block, each field only when stated (`liveBlockJson`).
    if (nlohmann::json live = liveBlockJson(); !live.is_null()) {
        doc["live"] = std::move(live);
    }
    // ADR-2133: only what differs from the defaults, so a project that never touched live control carries no listener
    // settings at all -- and never the interface OSC listens on, which is this machine's choice, not the file's.
    {
        nlohmann::json control = controlHub_.map().toJson();
        if (tempoSource_ != TempoSource::Analysis) {
            control["tempoSource"] = tempoSourceName(tempoSource_);
        }
        if (!forCopy && !sendingHeld_.empty() && !controlHub_.map().feedbackEnabled) {
            control["osc"]["feedback"] = true; // ADR-3500: kept as it came, and held again at the next open
        }
        if (!control.empty()) {
            doc["control"] = std::move(control);
        }
    }
    if (outputs_.is_array() && !outputs_.empty()) {
        doc["outputs"] = outputs_;
    }
    // ADR-896: the meter's settings (bar 1's beat, bars per phrase, phrases per section) are
    // parameters now and are saved in `parameters` with the rest; their "detect" values are saved as
    // such, so a measurement is never written down as a decision.
    nlohmann::json assets = nlohmann::json::object();
    // One plain clip is written as it always was -- `assets.audio`, a single reference -- so every
    // project made before arrangements existed round-trips byte for byte. Anything richer is a clip
    // list instead, and the two are never both present: two places naming the audio is two places to
    // disagree about it.
    for (auto& [key, value] : audioAssetsJson(dir).items()) {
        assets[key] = std::move(value);
    }
    if (nlohmann::json stems = stemsJson(dir); !stems.is_null()) {
        assets["stems"] = std::move(stems);
    }
    if (keptEnvironmentInForce()) {
        assets["environment"] = rebaseRef(*kept_.environment, kept_.dir, dir); // ADR-2164: as written
    } else if (!environmentPath_.empty()) {
        assets["environment"] = assetRefJson(environmentPath_, dir);
    }
    // ADR-2164: the audio this project names did not load, and nothing has been put in its place.
    if (keptAudioInForce() && !assets.contains("audio") && !assets.contains("audioClips")) {
        if (kept_.audioKey == "audioClips" && kept_.audio->is_array()) {
            nlohmann::json list = *kept_.audio;
            for (auto& item : list) {
                if (item.is_object() && item.contains("file")) {
                    item["file"] = rebaseRef(item["file"], kept_.dir, dir);
                }
            }
            assets["audioClips"] = std::move(list);
        } else {
            assets[kept_.audioKey] = rebaseRef(*kept_.audio, kept_.dir, dir);
        }
    }
    nlohmann::json sceneRef = nlohmann::json::object();
    if (auto* comp = composition()) {
        if (inlineScene) {
            // An unsaved composition: keep it inline so the project stays self-contained.
            sceneRef["kind"] = "composition";
            sceneRef["inline"] = comp->toJson();
            // ADR-2170: a copy is read from another folder (a scratch directory), so it says where the scene's
            // relative paths and asset://project/ ids resolve: where the live session resolves them.
            if (forCopy) {
                sceneRef["base"] = registry_.resolve(".").string();
            }
        } else {
            sceneRef["kind"] = "composition";
            sceneRef["path"] = assetRefJson(compositionPath_, dir);
        }
    } else if (auto* gltf = gltfScene()) {
        sceneRef["kind"] = "gltf";
        sceneRef["path"] = assetRefJson(gltf->path(), dir);
    } else if (keptSceneInForce()) {
        // ADR-2164: the scene this project names did not load and the orb is only standing in for it.
        sceneRef = *kept_.scene;
        if (sceneRef.contains("path")) {
            sceneRef["path"] = rebaseRef(sceneRef["path"], kept_.dir, dir);
        }
        for (const auto& [key, value] : kept_.sceneKeys.items()) {
            if (!doc.contains(key)) {
                doc[key] = value;
            }
        }
    } else {
        sceneRef["kind"] = "orb";
    }
    assets["scene"] = std::move(sceneRef);
    doc["assets"] = std::move(assets);
    if (arrival_) {
        if (forCopy) { // the layers that are installed are allowed: one the person added must come back from the copy
            std::set<std::string> installed;
            for (const auto& layer : shaderLayers_.layers()) {
                std::error_code ec;
                if (const auto size = std::filesystem::file_size(layer->path, ec); !ec && !layer->untried) {
                    if (auto hash = cachedSha256(layer->path, size)) {
                        installed.insert(*hash);
                    }
                }
            }
            arrival_ = arrival::withShaders(arrival_, installed);
        }
        doc[arrival::kKey] = arrival::mark(*arrival_, forCopy);
    }
    // ADR-2132: what the loaded document said that this build does not read, back where it was.
    for (const auto& [key, value] : projectExtras_.items()) {
        if (!doc.contains(key)) {
            doc[key] = value;
        }
    }
    return doc;
}

// ---- ADR-2132: the basis a save compares against --------------------------------------------------

namespace {

// Every top-level key this build reads or writes in a project document. A key outside it is somebody else's -- a tool's
// (`sonicScene`, `audioLab`), a person's (`_note`), a later build's -- and is kept verbatim (`projectExtras_`). A key in
// it is this build's to write or to leave out: an emptied timeline must not come back from the loaded copy. The two
// pre-ADR-702 effect keys are here because the load names and refuses them (ADR-441), so they are not carried forward.
// `tests/integration/test_project_overrides.cpp` checks that everything `projectDocument` writes is listed.
constexpr std::string_view kProjectKeys[] = {
    "format",        "version",         "app",           "parameters",    "routes",         "sources",
    "presets",       "shaders",         "timeline",      "assets",        "autoDirector",   "songPlan",
    "directingPlans", "directingEvaluations", "cameraAimFollow", "cameraContinuousTake", "cameraShotSpans",
    "parkedDirector", "effects",        "heroes",        "sceneNodes",    "lights",         "cameraDirection",
    "staging",       "states",          "palette",       "director",      "worldMacros",    "composition",
    "sequence",      "render",          "pathtrace",     "transport",     "feeds",          "sonic",
    "live",          "control",         "outputs",       "worldEffects",  "atmosphericEffects", "editor",
    "timelineGroups", "creativeDirection", "songAnalysis", "approved",      "performControls", "arrived",
};

} // namespace

std::span<const std::string_view> Engine::projectFileKeys() { return kProjectKeys; }

bool Engine::isProjectKey(std::string_view key) {
    return std::find(std::begin(kProjectKeys), std::end(kProjectKeys), key) != std::end(kProjectKeys);
}

namespace {

// A shader layer and the meter belong to the project, not the scene: they stay, with their values, when the scene is
// replaced. So their value at that moment is not "the scene's own", which a save leaves out; their default is.
bool staysAcrossScenes(std::string_view path) {
    return path.starts_with("shader/") || path.starts_with("music/meter/");
}

} // namespace

void Engine::captureSceneOwnedOrigins() {
    params::ParameterSet owned;
    const scene::PostParameters post = scene::registerPostParameters(owned, scene::PostSettings{});
    (void)scene::registerTemporalParameters(owned, scene::TemporalSettings{});
    (void)scene::registerCameraParameters(owned, scene::LensSettings{}, scene::ExposureSettings{},
                                          scene::FocusSettings{});
    if (const scene::Composition* comp = composition()) {
        if (auto r = scene::applyPostJson(comp->postJson(), post); !r) {
            log::warn("scene post block: {}", r.error().message); // the install said so already
        }
    }
    for (const params::IParameter* param : owned.ordered()) {
        if (param->flags().serialized) {
            parameterBasis_.origins[param->path()] = params::parameterToJson(*param);
        }
    }
}

void Engine::captureParameterOrigins() {
    nlohmann::json origins = nlohmann::json::object();
    for (const params::IParameter* param : params_.ordered()) {
        if (param != nullptr && param->flags().serialized && !staysAcrossScenes(param->path())) {
            origins[param->path()] = params::parameterToJson(*param);
        }
    }
    parameterBasis_.origins = std::move(origins);
    captureSceneOwnedOrigins();
    originsPinnedAt_ = params_.registrations();
}

void Engine::pinParameterOrigins() {
    // Origins are only ever added between two readings of a document, so what had one still has; a new parameter is
    // among the last of the set.
    const std::vector<params::IParameter*>& all = params_.ordered();
    const std::size_t fresh = std::min<std::size_t>(all.size(), params_.registrations() - originsPinnedAt_);
    for (std::size_t i = all.size() - fresh; i < all.size(); ++i) {
        const params::IParameter* param = all[i];
        if (param != nullptr && param->flags().serialized && !parameterBasis_.origins.contains(param->path())) {
            parameterBasis_.origins[param->path()] = params::originOf(*param, parameterBasis_);
        }
    }
    originsPinnedAt_ = params_.registrations();
}

void Engine::resetProjectBasis() {
    parameterBasis_ = params::ParameterBasis{};
    projectExtras_ = nlohmann::json::object();
    runWrites_.clear();
    captureParameterOrigins();
    // ADR-2154: the project now holds another world (a scene, a glTF or the orb opened on its own, a new
    // composition) -- an authored change to it, as the ADR-440 comparison always counted it. A project load
    // and File > New reset the revisions after this, so for them it is replaced.
    bumpProjectRevision(RevisionScope::Scene);
}

Engine::PinnedOverrides Engine::pinnedOverrides() const {
    PinnedOverrides out;
    for (const auto& [path, raw] : parameterBasis_.loaded.items()) {
        const params::IParameter* param = params_.find(path);
        if (param == nullptr || !param->flags().serialized) {
            continue;
        }
        if (params::parameterToJson(*param) == params::originOf(*param, parameterBasis_)) {
            out.paths.push_back(path);
        }
    }
    return out;
}

std::size_t Engine::dropPinnedOverrides() {
    const PinnedOverrides pinned = pinnedOverrides();
    for (const std::string& path : pinned.paths) {
        parameterBasis_.loaded.erase(path);
    }
    return pinned.paths.size();
}

Result<void> Engine::reloadCurrentProject(const std::filesystem::path& scratch) {
    if (auto r = writeProjectCopy(scratch); !r) {
        return std::unexpected(r.error());
    }
    return returnTo(projectPlace(), scratch);
}

Engine::ProjectPlace Engine::projectPlace() const {
    return {projectPath_,     compositionPath_,     sceneEdit_,       sceneEdit_.projectGeneration == projectGeneration_,
            projectBaseline_, projectBaselineValid_, parameterBasis_, revisions_};
}

Result<void> Engine::returnTo(const ProjectPlace& place, const std::filesystem::path& copy) {
    FolderWatch home = std::move(projectHome_); // the project's folder may have moved meanwhile (ADR-3414)
    if (auto r = loadProject(copy); !r) {
        projectHome_ = std::move(home);
        return std::unexpected(r.error());
    }
    projectPath_ = place.project;
    projectHome_ = std::move(home);
    compositionPath_ = place.composition;
    sceneEdit_ = place.sceneEdit;
    if (place.editedThisDocument) {
        sceneEdit_.projectGeneration = projectGeneration_;
    }
    projectBaseline_ = place.baseline;
    projectBaselineValid_ = place.baselineValid;
    parameterBasis_ = place.basis;
    revisions_ = place.revisions;
    return {};
}

Result<void> Engine::writeProjectCopy(const std::filesystem::path& path) {
    // While a save is being written the engine already counts its edits as saved and the scene file is still the old
    // one: the copy carries the live scene whole.
    const nlohmann::json doc = projectDocumentImpl(path, true, nullptr, savePending());
    // 113 (B): an exclusive temp and a rename -- a link at `path` is replaced, never written through
    if (auto r = api::writeFileAtomic(path, doc.dump(2) + "\n"); !r) {
        return std::unexpected(r.error());
    }
    return {};
}

// ---- ADR-2170: a scene edited as a document is saved as a document ---------------------------------------------

namespace {

std::filesystem::path normalAbsolute(const std::filesystem::path& p) {
    std::error_code ec;
    const auto abs = std::filesystem::absolute(p, ec);
    return (ec ? p : abs).lexically_normal();
}

std::map<std::string, const nlohmann::json*> nodesByName(const nlohmann::json& scene) {
    std::map<std::string, const nlohmann::json*> out;
    if (const auto nodes = scene.find("nodes"); nodes != scene.end() && nodes->is_array()) {
        for (const nlohmann::json& node : *nodes) {
            out.emplace(node.value("name", std::string{}), &node);
        }
    }
    return out;
}

// Whether the scenes differ outside the lists `projectDocumentImpl` compares with the scene file and records (kSceneOwnedKeys).
bool differWhereTheProjectCarriesNothing(const nlohmann::json& a, const nlohmann::json& b) {
    const auto differs = [](const nlohmann::json& from, const nlohmann::json& in) {
        for (const auto& [key, value] : from.items()) {
            if (key == "nodes" || key == "lights" || key == "heroes" || key == "effects" || key == "cameraDirection" || key == "staging") {
                continue;
            }
            if (const auto it = in.find(key); it == in.end() || *it != value) {
                return true;
            }
        }
        return false;
    };
    return differs(a, b) || differs(b, a);
}

} // namespace

void Engine::noteSceneDocumentEdited(const nlohmann::json& before) {
    if (sceneEdit_.active && sceneEdit_.projectGeneration == projectGeneration_) {
        return; // the first edit since the file was read or written keeps the document as it was then
    }
    sceneEdit_.active = true;
    sceneEdit_.projectGeneration = projectGeneration_;
    sceneEdit_.before = before;
}

bool Engine::sceneDocumentEdited() const {
    const scene::Composition* comp = composition();
    if (comp != nullptr && sceneFileAhead_) {
        return true;
    }
    if (comp == nullptr || (!sceneEdit_.active && sceneEdit_.removed.empty())) {
        return false;
    }
    const nlohmann::json now = comp->toJson();
    // A patch a rollback undid leaves the document as it was: not an edit.
    if (sceneEdit_.active && sceneEdit_.projectGeneration == projectGeneration_ && now != sceneEdit_.before) {
        return true;
    }
    // ADR-3276: a removed node that came back is not an edit; another one under its name is.
    const auto live = nodesByName(now);
    return std::any_of(sceneEdit_.removed.begin(), sceneEdit_.removed.end(), [&](const auto& entry) {
        const auto it = live.find(entry.first);
        return it != live.end() && *it->second != entry.second;
    });
}

// ---- ADR-3276: an edit the project cannot carry, found by comparison --------------------------------------------

Engine::SceneMark Engine::markScene(std::shared_ptr<const nlohmann::json> scene) const {
    SceneMark mark;
    const scene::Composition* comp = composition();
    if (comp == nullptr || compositionPath_.empty() ||
        (sceneEdit_.active && sceneEdit_.projectGeneration == projectGeneration_)) {
        return mark;
    }
    mark.taken = true;
    mark.projectGeneration = projectGeneration_;
    mark.scene = scene != nullptr ? std::move(scene) : std::make_shared<const nlohmann::json>(comp->toJson());
    mark.bases = params::BaseRecord(params_);
    return mark;
}

void Engine::noteNodesRemoved(std::span<const std::string> names) {
    const scene::Composition* comp = composition();
    if (comp == nullptr || compositionPath_.empty() ||
        (sceneEdit_.active && sceneEdit_.projectGeneration == projectGeneration_)) {
        return;
    }
    for (const std::string& name : names) {
        if (!sceneEdit_.removed.contains(name)) {
            sceneEdit_.removed.emplace(name, comp->nodeToJson(name));
        }
    }
}

void Engine::noteSceneChanges(const SceneMark& before) {
    const scene::Composition* comp = composition();
    if (!before.taken || comp == nullptr || compositionPath_.empty() ||
        before.projectGeneration != projectGeneration_ ||
        (sceneEdit_.active && sceneEdit_.projectGeneration == projectGeneration_)) {
        return;
    }
    // The scene as it would be had no parameter moved: the document is written from the parameters' own bases, so
    // putting the old ones in for the length of the write is exact, whatever key a parameter lands in.
    const nlohmann::json after = [&] {
        const params::RecordedBases then(params_, before.bases);
        return comp->toJson();
    }();

    if (after == *before.scene) {
        return;
    }
    const auto was = nodesByName(*before.scene);
    const auto is = nodesByName(after);
    bool edited = false;
    for (const auto& [name, node] : was) {
        const auto it = is.find(name);
        if (it == is.end()) {
            sceneEdit_.removed.emplace(name, *node); // the first removal is the file's node
        } else if (*it->second != *node) {
            edited = true;
        }
    }
    if (edited || differWhereTheProjectCarriesNothing(after, *before.scene)) {
        noteSceneDocumentEdited(*before.scene);
    }
}

std::filesystem::path Engine::sceneFileForSave(const std::filesystem::path& projectFile, bool writeScene) const {
    if (composition() == nullptr) {
        return {};
    }
    if (!writeScene && (compositionPath_.empty() || !sceneDocumentEdited())) {
        return {};
    }
    const auto file = normalAbsolute(projectFile);
    return file.parent_path() / (file.stem().string() + ".scene.json");
}

std::string Engine::sceneFileProblem() const {
    if (composition() == nullptr || compositionPath_.empty()) {
        return {}; // carried in the project itself
    }
    const std::string name = compositionPath_.filename().string();
    std::ifstream in(compositionPath_);
    if (!in) {
        return fmt::format("its scene file '{}' is missing from '{}'", name, normalAbsolute(compositionPath_).parent_path().string());
    }
    const auto scene = nlohmann::json::parse(in, nullptr, false);
    return scene.is_object() ? std::string{} : fmt::format("its scene file '{}' cannot be read as a scene", name);
}

Result<Engine::AutosaveSnapshot> Engine::autosaveDocuments() {
    if (projectPath_.empty()) {
        return fail("the project has no file");
    }
    AutosaveSnapshot out;
    // Read, and checked, by the caller off the frame.
    out.sceneFile = composition() != nullptr ? compositionPath_ : std::filesystem::path();
    const auto sceneFile = sceneFileForSave(projectPath_, false);
    if (sceneFile.empty()) {
        out.documents.push_back({projectPath_, projectDocumentImpl(projectPath_, false, &out.live)});
        return out;
    }
    std::error_code ec;
    if (compositionPath_.empty() || (normalAbsolute(compositionPath_) != sceneFile &&
                                     !std::filesystem::equivalent(compositionPath_, sceneFile, ec))) {
        return fail("saving would write the scene to a new file");
    }
    // The scene as saveComposition would write it, with the session left as it is.
    nlohmann::json scene;
    {
        auto* comp = composition();
        const params::RunWrites::Authored run(runWrites_, params_);
        const scene::Composition::AuthoredValues authored(*comp);
        std::vector<std::filesystem::path> assets;
        for (auto& node : comp->nodes()) {
            assets.push_back(node->asset);
            if (!node->asset.empty()) {
                const auto resolved = registry_.resolve(node->asset);
                const std::string id = registry_.assetId(resolved);
                node->asset = id.empty() ? registry_.relativise(resolved) : std::filesystem::path(id);
            }
        }
        const auto rigPath = comp->lightRigPath();
        comp->setEnvironmentMap(environmentPath_.empty() ? std::filesystem::path()
                                                         : registry_.relativise(registry_.resolve(environmentPath_)));
        if (!rigPath.empty()) {
            comp->rebaseLightRigPath(registry_.relativise(registry_.resolve(rigPath)));
        }
        scene = comp->toJson();
        for (std::size_t i = 0; i < assets.size(); ++i) {
            comp->nodes()[i]->asset = assets[i];
        }
        comp->setEnvironmentMap(environmentPath_);
        if (!rigPath.empty()) {
            comp->rebaseLightRigPath(rigPath);
        }
    }
    // The project's lists are what differs from the scene file: compared with the one being written, not the old one.
    SceneDocumentEdit edit = std::exchange(sceneEdit_, SceneDocumentEdit{});
    const bool ahead = std::exchange(sceneFileAhead_, false);
    nlohmann::json project = projectDocumentImpl(projectPath_, false, &out.live);
    sceneEdit_ = std::move(edit);
    sceneFileAhead_ = ahead;
    out.documents.push_back({sceneFile, std::move(scene)});
    out.documents.push_back({projectPath_, std::move(project)});
    sceneFileAhead_ = true;
    return out;
}

std::string Engine::snapshotText(AutosaveSnapshot snapshot) {
    nlohmann::json& document = snapshot.documents.front().document;
    if (snapshot.live.present) {
        // An unreadable or missing scene records every list the session holds: the safe direction for a copy.
        std::ifstream in(snapshot.sceneFile);
        addSceneOverlays(document, snapshot.live, in ? nlohmann::json::parse(in, nullptr, false) : nlohmann::json());
    }
    return document.dump(2) + "\n";
}

Engine::AutosaveSnapshot Engine::recoveryDocument(const std::filesystem::path& at) {
    AutosaveSnapshot out;
    out.documents.push_back({at, projectDocumentImpl(at, true, &out.live, savePending())});
    if (out.live.present) {
        out.sceneFile = compositionPath_;
    }
    return out;
}

void Engine::adoptRecovered(const std::filesystem::path& project) {
    setProjectPath(project);
    // A copy of a scene that had been edited carries it inline; the project's own scene file takes it at the next save.
    const auto sceneFile = project.parent_path() / (project.stem().string() + ".scene.json");
    std::error_code ec;
    if (composition() != nullptr && compositionPath_.empty() && std::filesystem::exists(sceneFile, ec)) {
        compositionPath_ = sceneFile;
        sceneFileAhead_ = true;
    }
    ++revisions_.project;
    projectBaselineValid_ = false;
}

// What the writing thread owns: it reads nothing of the engine's.
struct Engine::PendingSave {
    std::shared_ptr<SaveTicket> ticket = std::make_shared<SaveTicket>();
    std::thread thread;
    std::atomic<bool> done{false};
    std::shared_ptr<FileGuard> guard;
    std::function<std::string()> hold;
    std::filesystem::path project;
    std::filesystem::path scene; // the scene file this save writes; empty: none
    nlohmann::json sceneDocument, projectDocument;
    SceneLive live;
    std::filesystem::path compareWith; // the scene file the project's lists are compared with when none is written
    std::filesystem::file_time_type projectAt{}, sceneAt{};
    std::uint64_t revision = 0;
    std::uint64_t generation = 0;
    std::string error;
    // To put back when the write fails.
    std::filesystem::path compositionPath;
    SceneDocumentEdit sceneEdit;
    bool sceneFileAhead = false;
    nlohmann::json origins; // what each parameter opened with, before the scene took their values

    static std::filesystem::file_time_type writtenAt(const std::filesystem::path& file) {
        std::error_code ec;
        const auto at = std::filesystem::last_write_time(file, ec);
        return ec ? std::filesystem::file_time_type::min() : at;
    }
    void write() {
        nlohmann::json onDisk;
        if (scene.empty() && !compareWith.empty()) {
            const std::string name = compareWith.filename().string();
            std::ifstream in(compareWith);
            const bool there = static_cast<bool>(in);
            if (there) {
                onDisk = nlohmann::json::parse(in, nullptr, false);
            }
            if (!onDisk.is_object()) {
                // sceneFileProblem's words, and saveProject's.
                const std::string why =
                    there ? fmt::format("its scene file '{}' cannot be read as a scene", name)
                          : fmt::format("its scene file '{}' is missing from '{}'", name,
                                        normalAbsolute(compareWith).parent_path().string());
                error = fmt::format("The project was not saved, and nothing was changed: {}. Save As writes the scene "
                                    "that is open to a new project.",
                                    why);
                return;
            }
        }
        if (live.present) {
            addSceneOverlays(projectDocument, live, scene.empty() ? onDisk : sceneDocument);
        }
        std::string sceneText;
        if (!scene.empty()) {
            sceneText = sceneDocument.dump(2) + "\n";
            // The project records the scene file's size and hash: those of the one written with it.
            const nlohmann::json::json_pointer at("/assets/scene/path");
            if (projectDocument.contains(at) && projectDocument.at(at).is_object()) {
                projectDocument.at(at)["size"] = sceneText.size();
                projectDocument.at(at)["sha256"] = sha256Hex(std::string_view(sceneText));
            }
        }
        const std::string projectText = projectDocument.dump(2) + "\n";
        std::filesystem::path sceneTemp, projectTemp;
        const auto discard = [&] {
            std::error_code ec;
            std::filesystem::remove(sceneTemp, ec);
            std::filesystem::remove(projectTemp, ec);
        };
        if (!scene.empty()) {
            auto staged = api::stageFileFlushed(scene, sceneText);
            if (!staged) {
                error = fmt::format("cannot write scene file '{}': {}", scene.string(), staged.error().message);
                return;
            }
            sceneTemp = *staged;
        }
        auto staged = api::stageFileFlushed(project, projectText);
        if (!staged) {
            error = staged.error().message;
            discard();
            return;
        }
        projectTemp = *staged;
        if (hold) {
            if (error = hold(); !error.empty()) {
                discard();
                return;
            }
        }
        const std::lock_guard files(guard->mutex);
        if (writtenAt(project) != projectAt || (!scene.empty() && writtenAt(scene) != sceneAt)) {
            error = "the project file was changed by something else while it was being saved";
            discard();
            return;
        }
        std::error_code ec;
        if (!scene.empty()) {
            std::filesystem::rename(sceneTemp, scene, ec);
        }
        if (!ec) {
            std::filesystem::rename(projectTemp, project, ec);
        }
        if (ec) {
            error = fmt::format("cannot write '{}': {}", project.string(), ec.message());
            discard();
            return;
        }
        if (auto kept = package::keepRecord(project); !kept) {
            log::warn("save: {}", kept.error().message);
        }
        ++guard->writes;
    }
};

bool Engine::saveWritten() const { return pendingSave_ != nullptr && pendingSave_->done.load(); }

std::shared_ptr<const SaveTicket> Engine::pendingSaveTicket() const {
    return pendingSave_ != nullptr ? pendingSave_->ticket : nullptr;
}

Result<std::shared_ptr<const SaveTicket>> Engine::beginSave(const std::filesystem::path& path) {
    finishSave();
    if (auto may = mayWriteInProject(path); !may) {
        return std::unexpected(may.error());
    }
    const auto sceneFile = sceneFileForSave(path, false);
    if (!sceneFile.empty()) {
        std::error_code ec;
        const bool ownFile = !compositionPath_.empty() && (normalAbsolute(compositionPath_) == sceneFile ||
                                                           std::filesystem::equivalent(compositionPath_, sceneFile, ec));
        if (!ownFile && std::filesystem::exists(sceneFile, ec)) {
            return fail("the scene must be written to '{}' and a different file is already there", sceneFile.string());
        }
        if (std::filesystem::weakly_canonical(compositionPath_, ec).parent_path() !=
            std::filesystem::weakly_canonical(sceneFile, ec).parent_path()) {
            if (auto r = saveProject(path); !r) {
                return std::unexpected(r.error());
            }
            return std::shared_ptr<const SaveTicket>{};
        }
    }
    if (path != projectPath_) {
        if (auto r = saveProject(path); !r) {
            return std::unexpected(r.error());
        }
        return std::shared_ptr<const SaveTicket>{};
    }
    const std::lock_guard files(fileGuard_->mutex);
    ++fileGuard_->writes; // an autosave in flight is now older than what is being saved
    auto save = std::make_shared<PendingSave>();
    save->guard = fileGuard_;
    save->hold = beforeSaveRenameForTest;
    save->project = path;
    save->compositionPath = compositionPath_;
    save->sceneEdit = sceneEdit_;
    save->sceneFileAhead = sceneFileAhead_;
    save->projectAt = PendingSave::writtenAt(path);
    if (!sceneFile.empty()) {
        save->scene = sceneFile;
        save->sceneAt = PendingSave::writtenAt(sceneFile);
        save->origins = parameterBasis_.origins;
        if (auto r = saveCompositionThrough(sceneFile,
                                            [&](const scene::Composition& comp) -> Result<void> {
                                                save->sceneDocument = comp.toJson();
                                                return {};
                                            });
            !r) {
            return std::unexpected(r.error());
        }
    } else if (composition() != nullptr) {
        save->compareWith = compositionPath_;
    }
    save->projectDocument = projectDocumentImpl(path, false, &save->live);
    save->revision = revisions_.project;
    save->generation = projectGeneration_;
    PendingSave* job = save.get();
    pendingSave_ = std::move(save);
    job->thread = std::thread([job] {
        try {
            job->write();
        } catch (const std::exception& e) {
            log::warn("save: the writing thread stopped: {}", e.what());
            job->error = "the project could not be turned into a file";
        }
        job->done = true;
    });
    return std::shared_ptr<const SaveTicket>(job->ticket);
}

void Engine::finishSave() {
    if (pendingSave_ == nullptr) {
        return;
    }
    const std::shared_ptr<PendingSave> save = std::move(pendingSave_);
    save->thread.join();
    if (!save->error.empty()) {
        log::error("save project: {}", save->error);
        if (save->generation == projectGeneration_ && !save->scene.empty()) {
            // The files are the old ones, so what the session knows of them is put back: the next save writes the scene
            // again, and a session undone to the saved state compares as saved.
            compositionPath_ = save->compositionPath;
            const bool editedSince = !save->sceneEdit.active && sceneEdit_.active;
            sceneEdit_ = std::move(save->sceneEdit);
            sceneFileAhead_ = save->sceneFileAhead || editedSince;
            std::vector<std::string> taken;
            for (const auto& [parameter, value] : parameterBasis_.origins.items()) {
                if (value.is_null()) {
                    taken.push_back(parameter);
                }
            }
            for (const std::string& parameter : taken) {
                if (const auto was = save->origins.find(parameter); was != save->origins.end()) {
                    parameterBasis_.origins[parameter] = *was;
                } else {
                    parameterBasis_.origins.erase(parameter);
                }
            }
        }
    } else if (save->generation == projectGeneration_) {
        setProjectPath(save->project);
        rememberArrival();
        projectBaseline_ = std::move(save->projectDocument);
        projectBaselineValid_ = true;
        revisions_.savedAt = save->revision; // edits made while it was written are still unsaved
    }
    save->ticket->error = save->error;
    save->ticket->finished = true;
}

// ---- ADR-3500: a project that came from someone else -------------------------------------------------------------

void Engine::rememberArrival() {
    if (!arrival_) {
        return;
    }
    if (const auto home = fence::realName(projectPath_).parent_path(); home != arrival_->home) {
        arrival_ = arrival::movedTo(*arrival_, projectPath_);
    }
    // What the person has put in since: the layers that are installed, and where the map sends. Hashed, and the saved
    // files read back, on a thread: a save in a show costs the frame nothing.
    std::vector<std::filesystem::path> layers;
    for (const auto& layer : shaderLayers_.layers()) {
        if (!layer->untried) {
            layers.push_back(layer->path);
        }
    }
    const control::ControlMap& map = controlHub_.map();
    const std::string sending = map.feedbackEnabled && !map.feedbackHost.empty()
                                    ? fmt::format("{}:{}", map.feedbackHost, map.feedbackPort)
                                    : std::string();
    remembering_ = {}; // the last one first: they write one file
    remembering_ = std::async(std::launch::async, [arrival = arrival_, project = std::filesystem::path(projectPath_), layers, sending]() mutable {
        const arrival::Ref held = std::move(arrival); // let go of when this is done, not when the next save comes
        std::set<std::string> shaders = held->shaders;
        for (const auto& file : layers) {
            if (auto hash = sha256File(file)) {
                shaders.insert(*hash);
            }
        }
        arrival::remember(held, project, shaders, sending);
    });
}

std::vector<Engine::LeftOut> Engine::leftOut(bool inShow) const {
    std::vector<LeftOut> out;
    if (!arrival_) {
        return out;
    }
    for (const arrival::Outside& o : arrival_->outside) {
        out.push_back({.kind = "file", .name = o.file.filename().string(), .detail = o.file.string(), .file = o.file.string()});
    }
    for (const auto& [file, why] : shaderProblems_) {
        if (!fence::refused(file)) {
            out.push_back({.kind = "shader", .name = std::filesystem::path(file).filename().string(), .detail = why, .file = file});
        }
    }
    if (!sendingHeld_.empty() && !controlHub_.map().feedbackEnabled) {
        out.push_back({.kind = "sending", .name = sendingHeld_, .detail = {}, .file = {}});
    }
    for (const auto& layer : shaderLayers_.layers()) {
        if (inShow && layer->untried && !shaderProblems_.contains(normalKey(layer->path))) {
            out.push_back({.kind = "waiting", .name = layer->path.filename().string(), .detail = {}, .file = layer->path.string()});
        }
    }
    return out;
}

std::size_t Engine::untriedShaders() const {
    return arrival_ == nullptr ? 0 : static_cast<std::size_t>(std::ranges::count_if(shaderLayers_.layers(), [&](const auto& layer) {
        return layer->untried && !shaderProblems_.contains(normalKey(layer->path));
    }));
}

void Engine::tryShaders(const ShaderTrial& trial, std::size_t most) {
    if (untriedShaders() == 0) {
        return;
    }
    std::set<std::string> passed;
    for (const auto& layer : shaderLayers_.layers()) {
        const std::string key = normalKey(layer->path);
        if (!layer->untried || shaderProblems_.contains(key)) {
            continue;
        }
        if (most-- == 0) {
            break;
        }
        if (const std::string why = trial(*layer); !why.empty()) {
            log::warn("shader '{}' came with the project and is not drawn: {}", layer->name, why);
            shaderProblems_[key] = why;
            continue;
        }
        layer->untried = false;
        if (const auto hash = sha256File(layer->path)) {
            passed.insert(*hash);
        }
    }
    arrival_ = arrival::withShaders(arrival_, passed); // a render's copy does not try it again
    applySurfaceShaders();
}

Result<void> Engine::allowLeftOut(const std::string& kind, const std::filesystem::path& scratch) {
    if (!arrival_) {
        return {};
    }
    remembering_ = {};
    if (kind == "sending") {
        if (sendingHeld_.empty()) {
            return {};
        }
        arrival_ = arrival::allow(*arrival_, false, {}, sendingHeld_);
        sendingHeld_.clear();
        control::ControlMap map = controlHub_.map();
        map.feedbackEnabled = true;
        controlHub_.setMap(std::move(map));
        return {};
    }
    std::set<std::string> shaders;
    if (kind == "shader") {
        for (const auto& [file, why] : shaderProblems_) {
            if (auto hash = fence::refused(file) ? fail("not this one") : sha256File(file)) {
                shaders.insert(*hash);
            }
        }
    }
    const bool files = kind == "file" && !arrival_->outside.empty();
    if (!files && shaders.empty()) {
        return {};
    }
    arrival_ = arrival::allow(*arrival_, files, shaders, {});
    // What was left out is in the document as it was written, so reading the session back in puts it in place.
    return reloadCurrentProject(scratch);
}

void Engine::setProjectPath(const std::filesystem::path& path) {
    projectPath_ = path;
    projectHome_.follow(projectHome());
    followsWhen_.clear();
}

std::filesystem::path Engine::projectHome() const {
    if (projectPath_.empty()) {
        return {};
    }
    std::error_code ec;
    return std::filesystem::absolute(projectPath_, ec).lexically_normal().parent_path();
}

bool Engine::projectGone() const { return projectFolderGone(projectHome()); }

std::filesystem::path Engine::projectMovedTo() const { return projectGone() ? projectHome_.where() : std::filesystem::path(); }

std::string Engine::projectGoneMessage() const { return avgen::projectGoneMessage(projectHome(), projectMovedTo(), followsWhen_); }

Result<void> Engine::mayWriteInProject(const std::filesystem::path& target) const {
    if (!projectGone()) {
        return {};
    }
    std::error_code ec;
    const auto real = [&](const std::filesystem::path& p) {
        return std::filesystem::weakly_canonical(std::filesystem::absolute(p, ec), ec);
    };
    const auto rel = real(target).lexically_relative(real(projectHome()));
    if (rel.empty() || *rel.begin() == "..") {
        return {};
    }
    return fail("{}", projectGoneMessage());
}

Result<void> Engine::saveProject(const std::filesystem::path& path) {
    finishSave();
    if (auto may = mayWriteInProject(path); !may) {
        return may;
    }
    const std::lock_guard files(fileGuard_->mutex);
    ++fileGuard_->writes;
    if (const auto sceneFile = sceneFileForSave(path, false); !sceneFile.empty()) {
        std::error_code ec;
        const bool ownFile = !compositionPath_.empty() && (normalAbsolute(compositionPath_) == sceneFile ||
                                                           std::filesystem::equivalent(compositionPath_, sceneFile, ec));
        if (!ownFile && std::filesystem::exists(sceneFile, ec)) {
            return fail("the scene must be written to '{}' and a different file is already there", sceneFile.string());
        }
        // ADR-3278: into another folder, every file the scene names is named from there, and the scene is opened before
        // anything is replaced.
        if (std::filesystem::weakly_canonical(compositionPath_, ec).parent_path() !=
            std::filesystem::weakly_canonical(sceneFile, ec).parent_path()) {
            const auto saved = saveProjectAs(path, SaveAsOptions{.copyFiles = false});
            return saved ? Result<void>{} : fail("{}", saved.error().message);
        }
        // The lossless writer, rebasing node and environment paths on the scene's folder (Engine::saveComposition).
        // The session now works in that file; the overlays below are computed against it, so they are empty.
        if (auto r = saveComposition(sceneFile); !r) {
            return r;
        }
    } else if (const auto why = sceneFileProblem(); !why.empty()) {
        return fail("The project was not saved, and nothing was changed: {}. Save As writes the scene that is open to a new project.",
                    why);
    }
    nlohmann::json doc = projectDocument(path);
    // 113 (B): an exclusive temp and a rename -- a link at `path` is replaced, never written through
    if (auto r = api::writeFileAtomic(path, doc.dump(2) + "\n"); !r) {
        return std::unexpected(r.error());
    }
    if (auto kept = package::keepRecord(path); !kept) { // the project is written: this only helps to find it
        log::warn("save: {}", kept.error().message);
    }
    setProjectPath(path);
    rememberArrival();
    // What is now on disk, in the shape the comparison uses. `doc` is the bytes that were just
    // written, so this cannot disagree with them (ADR-440).
    projectBaseline_ = std::move(doc);
    projectBaselineValid_ = true;
    revisions_.savedAt = revisions_.project; // ADR-2154
    return {};
}

void Engine::rewriteProjectFiles(const std::function<std::optional<std::filesystem::path>(const std::filesystem::path&)>& moved) {
    const auto move = [&](std::filesystem::path& p) {
        if (auto m = moved(p)) {
            p = *m;
        }
    };
    move(audioPath_);
    for (audio::AudioClip& clip : audioClips_) {
        move(clip.file);
    }
    for (StemState& stem : stems_) {
        move(stem.source.file);
    }
    move(environmentPath_);
    for (const auto& layer : layers_.layers()) {
        if (auto* picture = dynamic_cast<comp::PictureLayer*>(layer.get()); picture != nullptr && !picture->file().empty()) { // ADR-3410
            if (auto m = moved(picture->file())) {
                picture->moveFile(*m);
            }
        }
    }
    if (sonic_) {
        move(sonic_->notesPath);
    }
    for (const auto& layer : shaderLayers_.layers()) {
        move(layer->path);
    }
    if (auto* gltf = gltfScene()) {
        if (auto m = moved(gltf->path())) {
            gltf->setPath(*m);
        }
    }
    if (scene::Composition* comp = composition()) {
        // Absolute, so the next scene write (saveComposition) turns each into an id or a path against ITS folder.
        for (auto& node : comp->nodes()) {
            if (!node->asset.empty()) {
                if (auto m = moved(registry_.resolve(node->asset))) {
                    node->asset = *m;
                }
            }
        }
        if (!comp->lightRigPath().empty()) {
            if (auto m = moved(registry_.resolve(comp->lightRigPath()))) {
                comp->rebaseLightRigPath(*m);
            }
        }
    }
}

// ---- unsaved changes (ADR-440) ---------------------------------------------------------------
//
// **Why there is no `bool dirty_` set by every mutation.** This codebase has a documented family of
// defects where a hand-maintained list drifts from the thing it describes -- a visitor that skipped
// seven struct members, an unregister table missing two fields, a test harness copying a uniform
// block field by field. A dirty flag is the same shape, and its failure is silent in the direction
// that loses work: every new mutation site is one more chance to forget it. The honest basis is
// that a project is dirty when serialising it now differs from what a save would have written the
// last time it agreed with the disk.
//
// **Why that is not a comparison against the file.** Measured, on 2026-09-20, by loading eight
// example projects, changing nothing, and diffing an immediate save against the file it came from:
//
//     glowmere-valley-2        347 differing JSON paths   610 KB -> 618 KB
//     glowmere-valley-2-multicam  279                     675 KB -> 689 KB
//     temple                   801                        6.5 KB -> 60 KB
//     hero                    1069                        1.3 KB -> 67 KB
//     chamber                 1576                        3.1 KB -> 113 KB
//     fungi                   1584                        0.8 KB -> 92 KB
//     lab                     1879                        3.4 KB -> 121 KB
//     night-shift            19798                        33 KB -> 1.6 MB
//
// Not one project round-trips. A hand-written file records the handful of parameters somebody
// changed; a save writes every parameter the live session has registered, which is why night-shift
// grows forty-nine times. A prompt built on "differs from the file" fires on every project, every
// time, and a prompt that always fires trains the reflex that dismisses it.
//
// **So the baseline is a serialisation, not the file.** It is taken at the end of `loadProject` and
// again in `saveProject`, from the same builder the save uses, so both sides of the comparison are
// the same function of the same engine and the load's own lossiness cancels out. What is being
// measured is "has anything changed since this project was opened or saved", which is the question
// the dialog asks.
//
// **The one thing that still moves on its own**, from the same measurement, playing 600 frames
// (20 s) with no input at all and saving again from the same engine:
//
//     glowmere-valley-2-multicam   18 paths: heroes[0,2,3,4,5,6]/position[0..2]
//                                   2 paths: parameters/particles/visitor-beam/{spawnRate,emissive}
//     glowmere-valley-2             1 path:  heroes  (the key appears once the herd has walked)
//     the other six                 0 paths
//
// That is ADR-386's per-frame parameter writeback and the entity simulation, and it is the whole of
// it -- twenty paths across eight projects. `sampleDirty` absorbs it **by measuring it rather than
// naming it**: on a sample where the host reports that nothing touched the application, every
// difference is by definition the engine's own, so the baseline simply moves. No list of noisy keys
// exists to drift out of date, which is the property the flag could not have.
//
// And it is monotone: once dirty, dirty until a save or a load. Otherwise a quiet second after an
// edit would absorb the edit, which is the flag's failure mode reintroduced by the back door.
//
// **ADR-2154: no longer on a timer.** Studio sampled this every 6-12 idle frames; on Neon Dreams (22 MB)
// each sample was a 185 ms stall, the editor's p95 frame. The per-frame answer is now the revision
// counters, and this comparison runs on demand: at Close and Quit, and when a client asks
// (`project.diff_saved`). The attribution rule above is unchanged and is applied only to a difference the
// counters did not record -- an editor write that bypassed the edit history, or the engine's own drift.
SavedComparison Engine::compareWithSaved(UnrecordedChange unrecorded) {
    finishSave();
    SavedComparison out;
    if (!projectBaselineValid_) {
        return out; // nothing has been opened or saved: nothing to lose
    }
    const auto start = std::chrono::steady_clock::now();
    nlohmann::json doc = projectDocument(projectPath_);
    out.compared = true;
    out.differs = doc != projectBaseline_;
    if (out.differs) {
        const nlohmann::json patch = nlohmann::json::diff(projectBaseline_, doc);
        out.pathCount = patch.size();
        for (const nlohmann::json& op : patch) {
            if (out.paths.size() >= SavedComparison::kMaxPaths) {
                break;
            }
            out.paths.push_back(op.value("path", std::string{}));
        }
    }
    // ADR-2170: a scene edited as a document is unsaved work the project document does not show (a save writes the
    // scene file). Reported as the scene reference, so a "nothing differs" never clears it.
    if (sceneDocumentEdited()) {
        out.differs = true;
        ++out.pathCount;
        out.paths.push_back("/assets/scene");
    }
    if (!out.differs && revisions_.dirty()) {
        // An edit set back to where it was saved: the counters' one false positive, cleared here.
        revisions_.savedAt = revisions_.project;
        out.cleared = true;
    } else if (out.differs && !revisions_.dirty()) {
        out.unrecorded = true;
        // The dev assertion of 02-session-api.md 3.3: the counters missed a change. Either an editor
        // write that bypassed the edit history and every Session call (a false "clean" -- the
        // dangerous direction), or the engine's own writeback. The paths name which.
        std::string list;
        for (std::size_t k = 0; k < out.paths.size() && k < 12; ++k) {
            list += (k == 0 ? "" : ", ") + out.paths[k];
        }
        log::warn("unsaved changes: {} path(s) differ from the saved project with no revision recorded ({}): {}{}",
                  out.pathCount,
                  unrecorded == UnrecordedChange::Adopt    ? "an unrecorded writer; adopted as an edit"
                  : unrecorded == UnrecordedChange::Absorb ? "absorbed as the engine's own writeback"
                                                           : "reported",
                  list, out.pathCount > 12 ? ", ..." : "");
        if (unrecorded == UnrecordedChange::Adopt) {
            bumpProjectRevision();
        } else if (unrecorded == UnrecordedChange::Absorb) {
            projectBaseline_ = std::move(doc);
        }
    }
    out.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return out;
}

bool Engine::projectDirtyOnDemand(bool touchedSinceSave) {
    static_cast<void>(compareWithSaved(touchedSinceSave ? UnrecordedChange::Adopt : UnrecordedChange::Absorb));
    return revisions_.dirty();
}

void Engine::bumpProjectRevision(RevisionScope scope) {
    ++unrecordedEpoch_;
    static_cast<void>(bumpProjectRevisionFromHistory(scope));
}

std::uint64_t Engine::bumpProjectRevisionFromHistory(RevisionScope scope) {
    revisions_.project = nextRevision_++;
    if (scope == RevisionScope::Scene) {
        revisions_.scene = nextRevision_++;
    }
    if (!projectBaselineValid_) {
        // ADR-440's rule, kept: before the first load or save there is no document to lose, so nothing
        // is dirty (an editor started with no project never prompts at Quit).
        revisions_.savedAt = revisions_.project;
    }
    return revisions_.project;
}

void Engine::setApproved(params::ApprovedList next) {
    if (next == approved_) {
        return;
    }
    approved_ = std::move(next);
    ++approvedChanges_;
    bumpProjectRevision();
}

void Engine::noteAuthoredWriteWithoutUndo(RevisionScope scope) { bumpProjectRevision(scope); }

bool Engine::setAuthoredBaseWithoutUndo(params::IParameter& param, std::size_t component, float value) {
    const float before = param.baseComponent(component);
    param.setBaseComponent(component, value);
    const float after = param.baseComponent(component);
    if (after == before) {
        return false;
    }
    noteAuthoredWriteWithoutUndo();
    return true;
}

void Engine::resetAuthoredToDefaultWithoutUndo(params::IParameter& param) {
    std::vector<float> before;
    for (std::size_t i = 0; i < param.componentCount(); ++i) {
        before.push_back(param.baseComponent(i));
    }
    param.resetToDefault();
    for (std::size_t i = 0; i < param.componentCount(); ++i) {
        if (param.baseComponent(i) != before[i]) {
            noteAuthoredWriteWithoutUndo();
            return;
        }
    }
}

void Engine::setProjectRevision(std::uint64_t project, bool sceneChanged) {
    revisions_.project = project;
    if (sceneChanged) {
        revisions_.scene = nextRevision_++;
    }
    if (!projectBaselineValid_) {
        revisions_.savedAt = revisions_.project; // nothing to lose yet (see bumpProjectRevisionFromHistory)
    }
}

void Engine::resetProjectRevisions() {
    // A new document: fresh values (a rollback across the replacement restores the old ones, which
    // then cannot collide with these), clean, and whatever the edit history recorded is about the old one.
    revisions_.project = nextRevision_++;
    revisions_.scene = nextRevision_++;
    revisions_.savedAt = revisions_.project;
    ++unrecordedEpoch_;
}

void Engine::warmAssetHashes(const std::vector<std::filesystem::path>& files) {
    for (const std::filesystem::path& file : files) {
        if (file.empty()) {
            continue;
        }
        hashWarm_.push_back(std::async(std::launch::async, [file] {
            std::error_code ec;
            const auto size = std::filesystem::file_size(file, ec);
            if (!ec) {
                static_cast<void>(cachedSha256(file, size));
            }
        }));
    }
}

void Engine::awaitAssetHashes() {
    for (std::future<void>& f : hashWarm_) {
        f.wait();
    }
    hashWarm_.clear();
}

void Engine::markProjectSaved() {
    awaitAssetHashes(); // ADR-3070
    projectBaseline_ = projectDocument(projectPath_);
    projectBaselineValid_ = true;
    revisions_.savedAt = revisions_.project;
}

// ---- loading a project, and starting a new one ------------------------------------------------

Result<void> Engine::requireProjectScene() const {
    if (projectSceneError_.empty()) {
        return {};
    }
    return fail("the project's scene did not load, so what would be drawn is not the project's world: {}",
                projectSceneError_);
}

// ---- ADR-2164: the references the open project could not resolve -------------------------------------------------

bool Engine::keptSceneInForce() const {
    return kept_.scene.has_value() && sceneGeneration_ == kept_.sceneGeneration && composition() == nullptr &&
           dynamic_cast<const scene::GltfScene*>(controller_.get()) == nullptr;
}

bool Engine::keptAudioInForce() const {
    return kept_.audio.has_value() && audioGeneration_ == kept_.audioGeneration && audioClips_.empty() &&
           audioPath_.empty();
}

bool Engine::keptEnvironmentInForce() const {
    return kept_.environment.has_value() && environmentPath_ == kept_.environmentAtLoad &&
           sceneGeneration_ == kept_.sceneGeneration;
}

nlohmann::json Engine::keptFileRef(const std::filesystem::path& file, const std::filesystem::path& dir) const {
    if (const auto it = kept_.files.find(normalKey(file)); it != kept_.files.end()) {
        std::error_code ec;
        if (!std::filesystem::exists(file, ec)) {
            return rebaseRef(it->second, kept_.dir, dir);
        }
    }
    return assetRefJson(file, dir);
}

std::vector<Engine::FileReference> Engine::fileReferences() const {
    std::vector<FileReference> out;
    if (!audioPath_.empty()) {
        out.push_back({"audio", "/assets/audio", audioPath_});
    }
    for (std::size_t i = 0; i < audioClips_.size(); ++i) {
        if (!audioClips_[i].file.empty()) {
            out.push_back({"audioClip", fmt::format("/assets/audioClips/{}/file", i), audioClips_[i].file});
        }
    }
    for (std::size_t i = 0; i < stems_.size(); ++i) {
        if (!stems_[i].source.file.empty()) {
            out.push_back({"stem", fmt::format("/assets/stems/{}/file", i), stems_[i].source.file});
        }
    }
    if (!environmentPath_.empty()) {
        out.push_back({"environment", "/assets/environment", environmentPath_});
    }
    std::size_t at = 0; // ADR-3410: its place among the layers a save writes
    for (const auto& layer : layers_.layers()) {
        if (seq::CompositionLayerSink::ownedName(layer->name)) {
            continue;
        }
        if (const auto* picture = dynamic_cast<const comp::PictureLayer*>(layer.get()); picture != nullptr && !picture->file().empty()) {
            out.push_back({"picture", fmt::format("/composition/layers/{}/file", at), picture->file()});
        }
        ++at;
    }
    const auto& layers = shaderLayers_.layers();
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (layers[i] != nullptr && !layers[i]->path.empty()) {
            out.push_back({"shader", fmt::format("/shaders/{}/path", i), layers[i]->path});
        }
    }
    return out;
}

std::vector<Engine::UnresolvedReference> Engine::unresolvedReferences() const {
    std::vector<UnresolvedReference> out;
    const auto listed = [&](const std::string& key, bool clips) {
        std::error_code ec;
        if (std::filesystem::exists(key, ec) && !fence::refused(key)) {
            return false;
        }
        if (clips) {
            return std::any_of(audioClips_.begin(), audioClips_.end(),
                               [&](const audio::AudioClip& c) { return normalKey(c.file) == key; });
        }
        return std::any_of(stems_.begin(), stems_.end(),
                           [&](const StemState& s) { return normalKey(s.source.file) == key; });
    };
    for (const UnresolvedReference& r : kept_.list) {
        bool inForce = false;
        if (r.kind == "scene") {
            inForce = keptSceneInForce();
        } else if (r.kind == "audio") {
            inForce = keptAudioInForce();
        } else if (r.kind == "environment") {
            inForce = keptEnvironmentInForce();
        } else if (r.kind == "audioClip" || r.kind == "stem") {
            const bool clip = r.kind == "audioClip";
            if (clip && keptAudioInForce()) {
                inForce = true; // the whole arrangement is kept
            } else {
                inForce = std::any_of(kept_.files.begin(), kept_.files.end(), [&](const auto& f) {
                    return assetRefPath(f.second) == r.path && listed(f.first, clip);
                });
            }
        } else if (r.kind == "picture") { // ADR-3410
            inForce = std::any_of(layers_.layers().begin(), layers_.layers().end(), [&](const auto& l) {
                const auto* picture = dynamic_cast<const comp::PictureLayer*>(l.get());
                const auto it = picture == nullptr ? kept_.files.end() : kept_.files.find(normalKey(picture->file()));
                std::error_code ec;
                return it != kept_.files.end() && assetRefPath(it->second) == r.path &&
                       (!std::filesystem::exists(picture->file(), ec) || fence::refused(picture->file()));
            });
        } else if (r.kind == "shader") {
            inForce = true;
            for (std::size_t k = 0; k < kept_.shaders.size(); ++k) {
                if (fmt::format("/shaders/{}/path", kept_.shaders[k].first) == r.pointer) {
                    inForce = std::none_of(shaderLayers_.layers().begin(), shaderLayers_.layers().end(),
                                           [&](const auto& l) { return normalKey(l->path) == kept_.shaderFiles[k]; });
                }
            }
        }
        if (inForce) {
            out.push_back(r);
        }
    }
    return out;
}

// The transport's persistent half. A project with no "transport" block clears the loop rather than inheriting the one
// from whatever was open before: loading a project must not leave a range from another piece quietly governing this
// one. The same rule gives a project no tempo block no tempo override. Shared by the load and by
// `document.patch {project}` (ADR-2397).
void Engine::applyTransportBlock(const nlohmann::json* blockJson) {
    const nlohmann::json holder = blockJson != nullptr ? *blockJson : nlohmann::json();
    transport_.clearLoop();
    tempoOverride_ = {};
    beatAnchor_.reset();
    if (holder.is_object()) {
        const TransportBlock block = readTransport(holder);
        if (block.loop) {
            transport_.setLoop(*block.loop);
        }
        if (block.hasTempo) {
            const double bpm = block.bpm;
            // Provenance round-trips with the value. A file that somehow records a non-user
            // provenance here is not honoured: only a decision is persisted, so anything else
            // would be a measurement masquerading as one.
            const auto source = audio::tempoProvenanceFromToken(block.source);
            if (source == audio::TempoProvenance::UserOverride && bpm >= audio::kMinPlausibleBpm &&
                bpm <= audio::kMaxPlausibleBpm) {
                tempoOverride_ = audio::AudioTempo{.available = true,
                                                   .bpm = bpm,
                                                   .source = audio::TempoProvenance::UserOverride,
                                                   .confidence = 1.0};
                // ADR-1783: the marked beat, which makes the override the file's beat clock.
                if (block.anchor) {
                    if (const double anchor = *block.anchor; std::isfinite(anchor) && anchor >= 0.0) {
                        beatAnchor_ = anchor;
                    } else {
                        log::warn("project beat anchor {:g} ignored: not a time in the project", anchor);
                    }
                }
            } else if (bpm != 0.0) {
                log::warn("project tempo {:g} ({}) ignored", bpm, block.source);
            }
        }
    }
}

namespace {
thread_local std::uint64_t tlsProjectLoads = 0;
} // namespace

std::uint64_t Engine::projectLoadsOnThisThread() { return tlsProjectLoads; }

Result<void> Engine::loadProject(const std::filesystem::path& path) try {
    const project_use::Hold reading(std::filesystem::absolute(path).parent_path()); // before the first file is read
    struct Ahead { // it is about this opening and no later one
        std::optional<std::pair<std::filesystem::path, arrival::Ref>>& ref;
        ~Ahead() { ref.reset(); }
    } ahead{arrivedAhead_};
    ++tlsProjectLoads;
    finishSave();
    // ADR-3351: a save that was cut off is put back before anything is read, and a write in flight is over.
    {
        const std::lock_guard files(fileGuard_->mutex);
        ++fileGuard_->writes;
        if (auto back = app::autosave::finishInterrupted(std::filesystem::absolute(path).parent_path()); !back) {
            log::warn("autosave: {}", back.error().message);
        }
    }
    // ---- the stages, and what they cost -----------------------------------------------------
    //
    // The list is fixed and known before the first byte is read, which is what makes "stage 3 of 9"
    // a countable fact rather than a guess (ADR-064: a fabricated bar is indistinguishable from a
    // real one). Each stage's wall-clock is kept for `lastLoadTimings()`, because "opening a
    // project freezes the application" is not a number and the first job was to make it one.
    static constexpr std::array<std::string_view, 9> kStages{
        "Reading the project",  "Clearing the last project", "Loading audio",
        "Building the scene",   "Loading the environment",   "Layers and parameters",
        "Shaders and control",  "Timeline and automation",   "Finishing"};
    loadTimings_.clear();
    loadTimings_.reserve(kStages.size());
    auto stageStarted = std::chrono::steady_clock::now();
    int stageIndex = -1;
    const auto stage = [&](int index) {
        if (stageIndex >= 0 && stageIndex < static_cast<int>(kStages.size())) {
            const auto now = std::chrono::steady_clock::now();
            loadTimings_.emplace_back(
                std::string(kStages[static_cast<std::size_t>(stageIndex)]),
                std::chrono::duration<double, std::milli>(now - stageStarted).count());
            stageStarted = now;
        }
        stageIndex = index;
        if (loadReporter_) {
            loadReporter_(LoadStage{.name = kStages[static_cast<std::size_t>(index)],
                                    .index = index,
                                    .count = static_cast<int>(kStages.size())});
        }
    };
    // Closes the final stage's timing and prints the breakdown. Called on every exit that reached
    // a stage, including the failures -- a load that failed slowly is the one you most want the
    // numbers for.
    const auto finishTimings = [&] {
        stage(static_cast<int>(kStages.size()) - 1);
        stageIndex = -1;
        double total = 0.0;
        std::string line;
        for (const auto& [name, ms] : loadTimings_) {
            total += ms;
            if (ms >= 1.0) {
                line += fmt::format("{} {:.0f} ms; ", name, ms);
            }
        }
        log::info("project load: {:.0f} ms total -- {}", total, line.empty() ? "all stages under 1 ms" : line);
    };

    stage(0);
    if (std::ifstream probe(path); !probe) {
        return fail("cannot open '{}'", path.string());
    }
    // ADR-3068: the document the open has already read (loadFile, the recipe and project checks), handed over.
    nlohmann::json doc = takeJsonFile(path);
    if (doc.is_discarded()) {
        return fail("'{}' is not valid JSON", path.string());
    }
    if (!doc.is_object() || doc.value("format", std::string()) != params::kProjectFormatName) {
        return fail("'{}' is not an avgen project", path.string());
    }
    // Migrate once here so the two parameter passes below see a current document.
    auto migrated = params::migrateProject(doc);
    if (!migrated) {
        return std::unexpected(migrated.error());
    }
    for (const auto& step : migrated->steps) {
        log::info("project '{}' migrated: {}", path.filename().string(), step);
    }
    // ADR-2164: everything that can refuse the document is asked now, while the open project is still whole. A
    // refusal here changes nothing: not the path, not a value, not the editor's workspace (projectGeneration).
    if (auto checked = preflightProject(doc); !checked) {
        return fail("'{}' is not a valid project: {}", path.string(), checked.error().message);
    }
    Result<void> installed;
    try {
        installed = installProjectDocument(doc, path, stage, finishTimings);
    } catch (const nlohmann::json::exception& e) {
        installed = fail("'{}' is not a valid project: {}", path.string(), e.what());
    }
    if (!installed) {
        // Found only after the reset (a parameter value of the wrong type for the parameter this project's scene
        // registers, or an exception in a reader that needs the engine). The engine is half one project and half
        // the other, and it must not stay that way under the old project's path, or the next save writes the mix
        // over the old file (the 5,929 -> 1,059-byte run of 113/05-ui-readiness/02). A defined state instead: an
        // empty untitled project, which has no file a save could overwrite.
        const std::string why = installed.error().message;
        log::error("project '{}': {}; the session now has an empty untitled project", path.filename().string(), why);
        newProject();
        return fail("{} -- the project could not be opened after the last one was closed, so the session now has an "
                    "empty untitled project (nothing was saved)",
                    why);
    }
    return {};
} catch (const nlohmann::json::exception& e) {
    // A key of the wrong type (`"format": 1`) makes `.value()`/`.get<T>()` throw; nothing above
    // this caught it, so a damaged file terminated the application instead of failing to open
    // (tests/integration/test_project_malformed.cpp). Before the install: nothing has changed.
    return fail("'{}' is not a valid project: {}", path.string(), e.what());
}

Result<void> Engine::installProjectDocument(nlohmann::json& doc, const std::filesystem::path& path,
                                            const std::function<void(int)>& stage,
                                            const std::function<void()>& finishTimings) {
    stage(1);
    const auto dir = std::filesystem::absolute(path).parent_path();
    kept_ = KeptReferences{}; // ADR-2164: recorded below as each reference resolves or does not
    kept_.dir = dir;
    // ADR-3500: before any file it names is read. The one the background open worked out is used when there is one.
    remembering_ = {}; // the last project's, which would hold its fence up over this one
    const std::string session = arrival_ ? arrival_->session : std::string();
    if (arrivedAhead_ && arrivedAhead_->first == path) {
        arrival_ = std::move(arrivedAhead_->second);
    } else {
        arrival_ = arrival::of(path, doc);
    }
    arrivedAhead_.reset();
    shaderProblems_.clear();
    if (!arrival_ || arrival_->session != session) { // the same one, read back from a copy, has the same held back
        sendingHeld_.clear();
    }
    if (arrival_) {
        if (std::string target = arrival::hold(doc, *arrival_).sending; !target.empty()) {
            sendingHeld_ = std::move(target);
        }
    }
    sceneEdit_ = SceneDocumentEdit{}; // ADR-2170: a new document; nothing edited in it yet
    sceneFileAhead_ = false;
    resetProjectBasis(); // ADR-2132: none of the last document's basis survives into this one
    projectWarnings_.clear();
    projectSceneError_.clear();
    // ADR-902: binds in the middle of the load check routes against the bus and parameters alone;
    // the scene's facts are read once the scene is whole. Restored on every way out.
    livenessReady_ = false;
    struct LivenessReady {
        bool& ready;
        ~LivenessReady() { ready = true; }
    } livenessGuard{livenessReady_};
    // The last project's timeline goes now, not at stage 7 where this one's is read: every rebind on the way (the
    // audio, the stems, the scene) bound the old tracks against the new parameters, and a project switch logged and
    // recorded "timeline: unknown targets" naming the previous project's targets as this one's warning.
    timeline_.clear();
    // Back to factory before anything of this project's is applied.
    //
    // Opening a project is a *replacement*, not a merge: a parameter the document does not mention
    // is the default, not whatever the last project left behind. Sources, routes and presets were
    // always replaced; parameters were not, and the ones that leaked are the ones the engine owns
    // rather than the scene -- all of `post/*`, the camera's lens, exposure and focus, the input
    // gain -- because a scene swap is what clears the parameter set and those are re-registered
    // immediately afterwards.
    //
    // It has to happen *here*, before the scene loads, and not in the parameter pass further down:
    // a composition's own `post` block is authored state that lands between the two, and a reset
    // after it would erase it.
    //
    // Resetting the structs as well as the parameters matters for the same ordering reason:
    // `installController` re-registers post and camera parameters from them (`keep = post_`),
    // using the current values as the new *defaults*, so a stale struct here would come back as a
    // stale default that no later reset could tell from an authored one.
    ++projectGeneration_; // ADR-1390: the editor's view state goes with the project this replaces
    offlineWorker_->retire(); // ADR-3356
    for (params::IParameter* param : params_.ordered()) {
        if (param != nullptr && param->flags().serialized) {
            param->resetToDefault();
        }
    }
    post_ = scene::PostSettings{};
    lens_ = scene::LensSettings{};
    exposure_ = scene::ExposureSettings{};
    focus_ = scene::FocusSettings{};
    // The temporal effects (frame echo, mosh, feedback) re-register from `temporal_` the same way and were missing
    // here: after Feedback Mirror had played, every scene switched to kept its feedback on -- the owner's "spinning
    // tunnel that carried over from one scene" (2026-10-14; tests/integration/test_live_switch_carryover.cpp).
    temporal_ = scene::TemporalSettings{};
    meterSettings_ = MeterSettings{}; // ADR-896: the loop above reset the parameters; this, what they re-register from
    auto warn = [&](std::string message) {
        log::warn("project: {}", message);
        projectWarnings_.push_back(std::move(message));
    };
    auto sceneFailed = [&](const std::string& message) {
        projectSceneError_ = message;
        warn("scene: " + message);
    };
    // Resolves an asset reference (string or object form); a missing file is searched for under
    // the project folder by name, size and content hash and relinked with a warning.
    auto resolveAsset = [&](const nlohmann::json& j, const char* label) -> std::optional<std::filesystem::path> {
        const auto ref = readAssetRef(j);
        if (!ref) {
            return std::nullopt;
        }
        auto path = resolveFrom(ref->path, dir);
        std::error_code ec;
        if (std::filesystem::exists(path, ec) && !fence::refused(path)) {
            return path;
        }
        if (auto found = findRelinkCandidate(*ref, path, dir)) {
            warn(fmt::format("relinked {}: {} -> {}", label, ref->path, relativeTo(*found, dir)));
            return *found;
        }
        return path; // still missing: the loader reports it
    };
    // ADR-2164: a reference that did not resolve, kept as the document had it for every save.
    const auto unresolved = [&](std::string kind, std::string pointer, const nlohmann::json& ref, std::string reason) {
        kept_.list.push_back(UnresolvedReference{.kind = std::move(kind),
                                                 .pointer = std::move(pointer),
                                                 .path = assetRefPath(ref),
                                                 .reason = std::move(reason)});
    };
    const auto missing = [](const std::filesystem::path& p) {
        std::error_code ec;
        return p.empty() || !std::filesystem::exists(p, ec) || fence::refused(p);
    };
    const auto whyMissing = [](const std::filesystem::path& p) {
        return std::string(fence::refused(p) ? fence::kOutside : "file not found");
    };

    // ADR-1084, ADR-1100: the live block. Absent means the defaults (balanced, every field unset), not the last
    // project's. The reader is `readLiveBlock`, the one `document.patch {project}` checks with (ADR-2397).
    {
        const auto live = doc.find("live");
        LiveBlock block = readLiveBlock(live != doc.end() ? &*live : nullptr, warn);
        liveQualityStrategy_ = block.strategy;
        setLiveSettings(std::move(block.settings));
    }
    // ADR-1580/1581: the feeds, read before the sonic block, the audio and the stems so that each builds what they
    // need once. Absent means the mix feeds everything, not the last project's feeds.
    feeds_ = {};
    // Rebuilt as the sonic block, the audio and the stems arrive; said once, when they all have (below).
    feedsQuiet_ = true;
    struct LoudAgain {
        bool& quiet;
        ~LoudAgain() { quiet = false; }
    } loudAgain{feedsQuiet_};
    if (const auto block = doc.find("feeds"); block != doc.end()) {
        if (auto parsed = audio::Feeds::fromJson(*block)) {
            feeds_ = std::move(*parsed);
        } else {
            warn(parsed.error().message + "; the mix feeds everything");
        }
    }
    // ADR-1020: the Sonic Garden block, read before the audio so that loading the audio analyses its timbre
    // once. Absent means the subsystem is off, not inherited from the last project.
    {
        const auto block = doc.find("sonic");
        if (auto r = setSonic(block != doc.end() ? *block : nlohmann::json(), dir); !r) {
            warn("sonic: " + r.error().message);
        }
    }
    stage(2);
    // The audio is the project's too. A document that names none means silence, not whatever was
    // playing before: opening a project with no `assets.audio` used to leave the previous piece
    // loaded, under a scene it was never written for, with a transport whose duration came from it.
    //
    // A live *input* is a device choice rather than project state and is left running; a song it had
    // set aside goes with the project that owned it.
    {
        const auto assets = doc.find("assets");
        const bool statesAudio = assets != doc.end() && assets->is_object() &&
                                 (assets->contains("audioClips") || assets->contains("audio"));
        if (!statesAudio && (hasAudio() || !audioClips_.empty())) {
            if (auto r = setAudioClips({}); !r) {
                warn("audio: " + r.error().message);
            }
        }
    }

    // ---- assets first: they define the parameter surface the rest of the document targets ----
    if (const auto assets = doc.find("assets"); assets != doc.end() && assets->is_object()) {
        std::filesystem::path sceneEnvironment;
        if (assets->contains("audioClips") && (*assets)["audioClips"].is_array()) {
            // An arrangement wins over a single reference; they are never both written.
            std::vector<audio::AudioClip> clips;
            const auto& list = (*assets)["audioClips"];
            for (std::size_t i = 0; i < list.size(); ++i) {
                const auto& item = list[i];
                if (!item.is_object() || !item.contains("file")) {
                    continue;
                }
                audio::AudioClip clip = clipFromJson(item);
                clip.file = resolveAsset(item["file"], "audio clip").value_or(std::filesystem::path());
                if (missing(clip.file)) {
                    unresolved("audioClip", fmt::format("/assets/audioClips/{}/file", i), item["file"], whyMissing(clip.file));
                    kept_.files[normalKey(clip.file)] = item["file"];
                }
                clips.push_back(std::move(clip));
            }
            if (auto r = setAudioClips(std::move(clips)); !r) {
                warn("audio: " + r.error().message);
                // The arrangement this project names could not be built. Silence, not the last
                // project's piece standing in for it -- and the whole arrangement kept as written (ADR-2164).
                static_cast<void>(setAudioClips({}));
                kept_.audio = list;
                kept_.audioKey = "audioClips";
                if (kept_.list.empty() || kept_.list.back().kind != "audioClip") {
                    unresolved("audioClip", "/assets/audioClips", nlohmann::json(), r.error().message);
                }
            }
        } else if (assets->contains("audio")) {
            const auto audio = resolveAsset((*assets)["audio"], "audio");
            std::string failed;
            if (audio && *audio != audioPath_) {
                if (auto r = loadAudio(*audio); !r) {
                    warn("audio: " + r.error().message);
                    static_cast<void>(setAudioClips({})); // as above: silence, not the last piece
                    failed = missing(*audio) ? whyMissing(*audio) : r.error().message;
                }
            } else if (audio && missing(*audio)) {
                failed = whyMissing(*audio); // the same path the last project played, gone since
            }
            if (!failed.empty()) {
                kept_.audio = (*assets)["audio"];
                kept_.audioKey = "audio";
                unresolved("audio", "/assets/audio", (*assets)["audio"], failed);
            }
        }
        // ADR-1520: the analysis stems, after the mix they are checked against. A document with none has none.
        {
            std::vector<audio::StemSource> stems;
            if (const auto list = assets->find("stems"); list != assets->end() && list->is_array()) {
                for (std::size_t i = 0; i < list->size(); ++i) {
                    const auto& item = (*list)[i];
                    if (!item.is_object() || !item.contains("file")) {
                        warn("assets.stems: an entry without a file was skipped");
                        continue;
                    }
                    audio::StemSource stem = stemFromJson(item, warn);
                    stem.file = resolveAsset(item["file"], "stem").value_or(std::filesystem::path());
                    if (missing(stem.file)) {
                        unresolved("stem", fmt::format("/assets/stems/{}/file", i), item["file"], whyMissing(stem.file));
                        kept_.files[normalKey(stem.file)] = item["file"];
                    }
                    stems.push_back(std::move(stem));
                }
            }
            // ADR-3070: the files the saved baseline will hash, hashed meanwhile on workers.
            std::vector<std::filesystem::path> hashed;
            hashed.push_back(audioPath_);
            for (const audio::AudioClip& clip : audioClips_) {
                hashed.push_back(clip.file);
            }
            for (const audio::StemSource& stem : stems) {
                hashed.push_back(stem.file);
            }
            warmAssetHashes(hashed);
            if (!stems.empty() || !stems_.empty()) {
                setStems(std::move(stems));
            }
        }
        stage(3);
        if (assets->contains("scene") && (*assets)["scene"].is_object()) {
            const auto& sceneRef = (*assets)["scene"];
            const std::string kind = sceneRef.value("kind", std::string("orb"));
            if (kind == "orb") {
                if (orbScene() == nullptr) {
                    loadOrbScene();
                }
            } else if (kind == "gltf" && sceneRef.contains("path")) {
                const auto scenePath = resolveAsset(sceneRef["path"], "scene").value_or(std::filesystem::path());
                if (gltfScene() == nullptr || gltfScene()->path() != scenePath) {
                    if (auto r = loadScene(scenePath); !r) {
                        sceneFailed(r.error().message);
                    }
                }
            } else if (kind == "composition" && sceneRef.contains("path")) {
                const auto scenePath = resolveAsset(sceneRef["path"], "scene").value_or(std::filesystem::path());
                const auto previousEnvironment = environmentPath_;
                environmentPath_.clear();
                // ADR-330: the objects this session added to, and removed from, the scene it saves
                // by reference. Passed *into* the load rather than applied after it, so the
                // composition the engine ends up with is the one the parser would have built from a
                // scene file with those edits made -- and so it is in place before anything reads
                // the node list. That ordering is not taste: the `parameters` block further down
                // carries `nodes/<name>/...` values, a hero names a node, and the world effects name
                // a hero. Nodes are the most structural thing a project can say, so they go first.
                if (auto r = loadComposition(scenePath, doc.value("sceneNodes", nlohmann::json())); !r) {
                    environmentPath_ = previousEnvironment;
                    sceneFailed(r.error().message);
                } else {
                    sceneEnvironment = environmentPath_;
                }
            } else if (kind == "composition" && sceneRef.contains("inline")) {
                // No node edits here, deliberately: `assets.scene.inline` *is* `Composition::toJson`
                // and already carries the live node list. A difference beside it would be a second
                // answer -- the same reason `heroes` and the two effect lists are not written for an
                // inlined composition either.
                // ADR-2170: a copy written elsewhere (a render's snapshot) names the folder the live session resolved
                // the scene against; anything else resolves against the project's own.
                registry_.setBaseDirectory(sceneRef.contains("base") && sceneRef["base"].is_string()
                                               ? std::filesystem::path(sceneRef["base"].get<std::string>())
                                               : dir);
                auto comp = scene::Composition::fromJson(sceneRef["inline"], registry_);
                if (!comp) {
                    sceneFailed(comp.error().message);
                } else {
                    const float masterGain = modulator_.masterGain;
                    detachSceneParameters();
                    params_.clear();
                    modulator_.clearRoutes();
                    modulator_.masterGain = masterGain;
                    (*comp)->attach(params_, modulator_);
                    if (!(*comp)->environmentMap().empty()) {
                        sceneEnvironment = registry_.resolve((*comp)->environmentMap());
                    }
                    environmentPath_ = sceneEnvironment;
                    compositionPath_.clear();
                    const nlohmann::json inlinePost = (*comp)->postJson();
                    installController(std::move(*comp));
                    if (auto r = scene::applyPostJson(inlinePost, postParams_); !r) {
                        warn("scene: " + r.error().message);
                    }
                }
            } else {
                sceneFailed("unknown kind '" + kind + "'");
            }
            if (!projectSceneError_.empty()) {
                // ADR-2164: the scene this project names did not load. The orb stands in for it -- never the last
                // project's world, which a failed load used to leave installed (and a save then wrote its path into
                // this project) -- and the reference is kept as written, with the keys that only mean something
                // against that scene, for every save until the session installs another scene.
                if (composition() != nullptr || gltfScene() != nullptr) {
                    loadOrbScene();
                    compositionPath_.clear();
                }
                kept_.scene = sceneRef;
                for (const std::string_view key : kSceneOwnedKeys) {
                    if (const auto it = doc.find(std::string(key)); it != doc.end()) {
                        kept_.sceneKeys[std::string(key)] = *it;
                    }
                }
                const bool byPath = sceneRef.contains("path");
                const std::filesystem::path given =
                    byPath ? resolveFrom(assetRefPath(sceneRef["path"]), dir) : std::filesystem::path();
                unresolved("scene", byPath ? "/assets/scene/path" : "/assets/scene",
                           byPath ? sceneRef["path"] : nlohmann::json(),
                           byPath && missing(given) ? whyMissing(given) : projectSceneError_);
            }
        }
        stage(4);
        std::optional<std::filesystem::path> env;
        if (assets->contains("environment")) {
            env = resolveAsset((*assets)["environment"], "environment");
        }
        bool environmentLoaded = false;
        if (env) {
            std::string failed;
            if (*env != environmentPath_) {
                if (auto r = loadEnvironment(*env); !r) {
                    warn("environment: " + r.error().message);
                    failed = missing(*env) ? whyMissing(*env) : r.error().message;
                } else {
                    environmentLoaded = true;
                }
            } else if (missing(*env)) {
                failed = whyMissing(*env);
            } else {
                environmentLoaded = true;
            }
            if (!failed.empty()) {
                // ADR-2164: kept as written. And the last project's environment does not stand in for it: with no
                // scene environment underneath, the project has none.
                kept_.environment = (*assets)["environment"];
                unresolved("environment", "/assets/environment", (*assets)["environment"], failed);
            }
        }
        if (!environmentLoaded && sceneEnvironment.empty() && !environmentPath_.empty()) {
            environmentPath_.clear();
            controller_->scene().environment.environmentMap = scene::kInvalidTexture;
            if (auto* comp = composition()) {
                comp->setEnvironmentMap({});
            }
        }
    }
    // Shader layer paths are project-relative on disk (and relinked like other assets).
    // ADR-2164: each entry as written, beside the file it resolved to, so one that does not load is kept.
    std::vector<std::tuple<std::size_t, nlohmann::json, std::filesystem::path>> shaderEntries;
    if (doc.contains("shaders") && doc["shaders"].is_array()) {
        for (std::size_t i = 0; i < doc["shaders"].size(); ++i) {
            auto& entry = doc["shaders"][i];
            if (entry.is_object() && entry.contains("path") && entry["path"].is_string()) {
                const nlohmann::json asRead = entry;
                if (const auto shaderPath = resolveAsset(entry, "shader")) {
                    entry["path"] = shaderPath->string();
                    shaderEntries.emplace_back(i, asRead, *shaderPath);
                    // ADR-3500: checked before anything compiles it. One that fails is not installed and is kept as it
                    // was written, like one whose file is gone.
                    if (arrival_) {
                        if (std::string why = arrival::shaderProblem(*shaderPath, *arrival_); !why.empty()) {
                            shaderProblems_[normalKey(*shaderPath)] = std::move(why);
                        }
                    }
                }
            }
        }
    }

    stage(5);
    // ---- the session's effects, over the ones its scene authors ----
    //
    // Here, and for the reason the 2D composition below is here: the parameter block a few lines
    // down carries `fx/<id>/...` values, and `setEffects` is what *registers* those paths. Applied after the parameters, an
    // effect would arrive with every number back at its default and the project's own values would
    // already have been refused as unknown -- which is exactly what the 94 warnings this fix was
    // found by say.
    //
    // Over rather than instead of: the scene file is still the state that runs first (ADR-264), and
    // an absent key changes nothing. A present one is the session's answer, including an empty array,
    // which is how a deleted effect stays deleted.
    // ADR-276: the session's heroes, over the ones its scene authors. **Before** the effects, and
    // not by taste: an effect may be attached to a hero or name one as its source, and `Composition::setHeroes`
    // is what decides whether that name is real. The scene file's own reader orders them the same
    // way and says so (`composition.cpp`, "read after the heroes").
    //
    // Over rather than instead of (ADR-264): the scene file is still the state that runs first, an
    // absent key changes nothing, and a present one is the session's answer -- including an empty
    // array, which is how an unstarred object stays unstarred.
    if (const auto entry = doc.find("heroes"); entry != doc.end() && entry->is_array()) {
        std::vector<world::HeroPoint> heroes;
        heroes.reserve(entry->size());
        bool readable = true;
        for (std::size_t i = 0; i < entry->size(); ++i) {
            auto one = world::HeroPoint::fromJson((*entry)[i]);
            if (!one) {
                // Named, and the whole block refused rather than the member skipped: a hero that
                // quietly failed to load looks exactly like a hero nobody declared, which is
                // ADR-067 and ADR-070, twice bitten.
                warn(fmt::format("heroes[{}]: {}", i, one.error().message));
                readable = false;
                break;
            }
            heroes.push_back(std::move(*one));
        }
        if (readable) {
            if (auto* comp = composition(); comp != nullptr) {
                if (auto ok = comp->setHeroes(std::move(heroes)); !ok) {
                    warn("heroes: " + ok.error().message);
                }
            }
        }
    }
    // The authored lights the session ended with (the fifth of ADR-207's family; see the save).
    //
    // **Before `params::loadProject` below, and that ordering is the whole of whether this works.**
    // `setAuthoredLights` is what registers `lights/<id>/...`, and `params::loadProject` drops any
    // path it cannot find with a warning rather than keeping it -- so a lights block applied after
    // the parameters would leave every light's intensity, colour and position in the document and
    // in no parameter. That is ADR-358's shader-layer defect exactly, where `shader/<layer>/<input>`
    // was written by every save and met with "references unknown parameter; ignored" by every load.
    //
    // Over rather than instead of (ADR-264): an absent key changes nothing and the scene still runs
    // first; a present one is the session's answer, including an empty array, which is how a
    // deleted light stays deleted.
    if (const auto entry = doc.find("lights"); entry != doc.end() && entry->is_array()) {
        auto lights = scene::authoredLightsFromJson(*entry, "project");
        if (!lights) {
            warn(lights.error().message);
        } else if (auto* comp = composition(); comp != nullptr) {
            if (auto ok = comp->setAuthoredLights(std::move(*lights)); !ok) {
                warn("lights: " + ok.error().message);
            }
        }
    }
    // The session's cameras and authored camera track (ADR-751, the sixth of ADR-207's family; see
    // the save). **Before `params::loadProject`**, for the lights' reason: `setCameraDirection` is
    // what registers `cameras/<slug>/...`, and a rig's position and aim arrive in `parameters`.
    // Song Mode's `Directed` shots are not in the key -- they are regenerated -- so any the scene
    // file carries are kept rather than replaced.
    if (const auto entry = doc.find("cameraDirection"); entry != doc.end() && entry->is_object()) {
        auto direction = scene::CameraDirection::fromJson(*entry);
        if (!direction) {
            warn("cameraDirection: " + direction.error().message);
        } else if (auto* comp = composition(); comp != nullptr) {
            for (const scene::CameraShot& shot : comp->cameraDirection().shots) {
                if (shot.origin == scene::CameraShot::Origin::Directed) {
                    direction->shots.push_back(shot);
                }
            }
            if (auto ok = comp->setCameraDirection(std::move(*direction)); !ok) {
                warn("cameraDirection: " + ok.error().message);
            }
        }
    }
    // ADR-929: the session's staging -- the scene's scenarios plus the set pieces a plan compiled --
    // over the scene file's. **Before `params::loadProject`**, for the lights' reason: `setStaging`
    // registers `staging/<scenario>/...`, and a set piece's tuned values arrive in `parameters`.
    if (const auto entry = doc.find("staging"); entry != doc.end() && entry->is_object()) {
        auto staging = stage::stagingFromJson(*entry);
        if (!staging) {
            warn("staging: " + staging.error().message);
        } else if (auto* comp = composition(); comp != nullptr) {
            if (auto ok = comp->setStaging(std::move(*staging)); !ok) {
                warn("staging: " + ok.error().message);
            }
        }
    }
    // ADR-702: the session's effects -- every owner's, one list -- over the ones its scene authors.
    // After the heroes, because an effect can be attached to one. The pre-ADR-702 keys are named
    // rather than read (ADR-441: every tracked project was converted in the repository).
    for (const char* legacy : {"worldEffects", "atmosphericEffects"}) {
        if (doc.contains(legacy)) {
            warn(fmt::format("'{}' is an old effect format and was ignored; effects are one "
                             "'effects' array now",
                             legacy));
        }
    }
    if (const auto entry = doc.find("effects"); entry != doc.end() && entry->is_array()) {
        std::vector<world::EffectInstance> effects;
        effects.reserve(entry->size());
        bool readable = true;
        for (std::size_t i = 0; i < entry->size(); ++i) {
            auto one = world::EffectInstance::fromJson((*entry)[i]);
            if (!one) {
                // Named, and the whole block refused rather than the member skipped: an effect that
                // quietly failed to load looks exactly like one nobody declared.
                warn(fmt::format("effects[{}]: {}", i, one.error().message));
                readable = false;
                break;
            }
            effects.push_back(std::move(*one));
        }
        if (readable) {
            if (auto ok = setEffects(std::move(effects)); !ok) {
                warn("effects: " + ok.error().message);
            }
        }
    }
    // ---- the 2D composition (ADR-083) ----
    // Here, and not later: the parameter block below carries "layers/<id>/..." values, and the
    // timeline below carries tracks aimed at them. Both need the parameters to exist first, and a
    // project written before this feature existed simply has no "composition" key.
    removeLayerParameters();
    if (const auto composition = doc.find("composition"); composition != doc.end()) {
        nlohmann::json layers = *composition;
        if (layers.is_object() && layers.contains("layers") && layers["layers"].is_array()) { // ADR-3410
            for (std::size_t i = 0; i < layers["layers"].size(); ++i) {
                nlohmann::json& layer = layers["layers"][i];
                if (!layer.is_object() || !layer.contains("file")) {
                    continue;
                }
                const auto file = resolveAsset(layer["file"], "picture");
                if (!file || assetRefPath(layer["file"]).empty()) {
                    continue;
                }
                if (missing(*file)) {
                    warn(fmt::format("the picture of layer '{}' is missing: {}", layer.value("name", std::string{}), assetRefPath(layer["file"])));
                    kept_.files[normalKey(*file)] = layer["file"];
                    unresolved("picture", fmt::format("/composition/layers/{}/file", i), layer["file"], whyMissing(*file));
                }
                layer["file"] = file->generic_string();
            }
        }
        if (auto r = layers_.fromJson(layers); !r) {
            return r;
        }
        layers_.loadPictures();
    } else {
        layers_.clear();
    }
    layers_.attach(params_);
    syncResponseControls(); // ADR-1062: a scene load clears the parameters; the response's must exist for the file's values
    // ADR-1043: the palette, attached BEFORE the parameter block below so its values land on the first pass (ADR-1420:
    // with a selector there are seven palette parameters; attached after, every load warned that each was unknown
    // before the second pass quietly applied it), and before the timeline so its tracks find them.
    if (!palette_.empty()) {
        palette_.detach(params_);
    }
    palette_ = params::Palette{};
    paletteReported_ = 0;
    if (doc.contains("palette")) {
        auto palette = params::Palette::fromJson(doc["palette"]);
        if (!palette) {
            return std::unexpected(palette.error());
        }
        palette_ = std::move(*palette);
        palette_.attach(params_);
    }
    performControls_.clear(); // ADR-3421
    if (doc.contains("performControls")) {
        auto controls = params::performControlsFromJson(doc["performControls"]);
        if (!controls) {
            return std::unexpected(controls.error());
        }
        performControls_ = std::move(*controls);
    }

    // ADR-2132: the scene is applied and the project's own values are not, yet -- so this is the moment every
    // parameter holds the scene's value. What a save compares against, and what the document itself said.
    captureParameterOrigins();
    if (const auto block = doc.find("parameters"); block != doc.end() && block->is_object()) {
        parameterBasis_.loaded = *block;
    }
    for (const auto& [key, value] : doc.items()) {
        if (!isProjectKey(key)) {
            projectExtras_[key] = value;
        }
    }
    if (auto r = params::loadProject(doc, params_, modulator_, &sources_, &presets_); !r) {
        return r;
    }
    controlHub_.setSendsOnlyWhenOn(arrival_ != nullptr); // ADR-3500
    if (doc.contains("control")) {
        auto map = control::ControlMap::fromJson(doc["control"]);
        if (!map) {
            return std::unexpected(map.error());
        }
        for (const std::string& w : map->warnings) {
            warn(w); // ADR-1700: a user mapping set aside, an unknown key -- said, not silently dropped
        }
        controlHub_.setMap(std::move(*map));
        const std::string tempo = doc["control"].value("tempoSource", std::string("analysis"));
        if (const auto source = tempoSourceFromName(tempo)) {
            setTempoSource(*source);
        } else {
            return fail("control.tempoSource '{}' unknown (analysis|midi)", tempo);
        }
        // ADR-896: the meter moved to the `music/meter/*` parameters and these keys are not read.
        // Said, not silently dropped -- a phrase length that loads without a word and does nothing is
        // the no-op family -- and not aliased either (ADR-442): the tracked projects were stripped.
        for (const char* stale : {"phraseBars", "sectionPhrases"}) {
            if (doc["control"].contains(stale)) {
                warn(fmt::format("control.{} is no longer read; the meter's settings are the parameters "
                                 "music/meter/phraseBars and music/meter/sectionPhrases",
                                 stale));
            }
        }
    } else {
        controlHub_.setMap(control::ControlMap{});
        setTempoSource(TempoSource::Analysis);
    }
    stage(6);
    outputs_ = doc.contains("outputs") && doc["outputs"].is_array() ? doc["outputs"] : nlohmann::json::array();
    ensureControlSource();
    controlSource().resetToRest(); // ADR-1612: a loaded project starts with its knobs at rest
    sources_.attach(bus_, params_);
    if (doc.contains("shaders")) {
        if (!shaderProblems_.empty()) {
            auto& list = doc["shaders"];
            list.erase(std::remove_if(list.begin(), list.end(),
                                      [&](const nlohmann::json& entry) {
                                          return entry.is_object() && entry.contains("path") && entry["path"].is_string() &&
                                                 shaderProblems_.contains(normalKey(entry["path"].get<std::string>()));
                                      }),
                       list.end());
        }
        const auto problemOf = [&](const std::filesystem::path& file) -> const std::string* {
            const auto it = shaderProblems_.find(normalKey(file));
            return it == shaderProblems_.end() ? nullptr : &it->second;
        };
        if (auto r = shaderLayers_.fromJson(doc["shaders"]); !r) {
            return r;
        }
        if (arrival_) { // ADR-3500: the check reads the code; how long it takes is tried before it is drawn (tryShaders)
            for (const auto& layer : shaderLayers_.layers()) {
                const auto hash = sha256File(layer->path);
                layer->untried = !hash || !arrival_->shaders.contains(*hash);
            }
        }
        for (const auto& [index, asRead, file] : shaderEntries) {
            const bool installed = std::any_of(shaderLayers_.layers().begin(), shaderLayers_.layers().end(),
                                               [&](const auto& layer) { return normalKey(layer->path) == normalKey(file); });
            if (!installed) {
                kept_.shaders.emplace_back(index, asRead);
                kept_.shaderFiles.push_back(normalKey(file));
                unresolved("shader", fmt::format("/shaders/{}/path", index), asRead,
                           missing(file) ? whyMissing(file) : problemOf(file) ? *problemOf(file) : std::string("the shader did not load"));
            }
        }
        // ADR-358. A shader layer's ISF inputs ARE parameters -- `ShaderLayerSet::registerInputs`
        // adds one per input under "shader/<layer>/<input>" -- but they do not exist until the
        // line above has run, and `params::loadProject` ran twenty-five lines up. So every
        // `"shader/..."` a project wrote was met with "references unknown parameter; ignored" and
        // the layer drew its file defaults. Not a hypothetical: the Tree of Life's cosmos layer
        // has eleven inputs and no project in the repository has ever been able to set one, which
        // is why the defect went unseen -- nobody could author the thing that would have shown it.
        //
        // A second, narrow pass rather than moving the load: `loadProject` also installs sources,
        // routes and presets, and reordering the whole of it to serve one prefix is a change whose
        // blast radius is every project. This one touches exactly the paths that could not
        // previously be set, so no existing picture moves -- there is no project in the repository
        // with a `shader/` parameter in it, because until now writing one did nothing.
        if (const auto parameters = doc.find("parameters");
            parameters != doc.end() && parameters->is_object()) {
            std::size_t applied = 0;
            for (const auto& [path, value] : parameters->items()) {
                if (!path.starts_with("shader/")) {
                    continue;
                }
                params::IParameter* param = params_.find(path);
                if (param == nullptr) {
                    log::warn("project references unknown shader parameter '{}'; ignored", path);
                    continue;
                }
                if (auto r = params::parameterFromJson(*param, value); !r) {
                    log::warn("project parameter '{}': {}", path, r.error().message);
                    continue;
                }
                ++applied;
            }
            // Said out loud, because the pass twenty lines up has already warned that these paths
            // are unknown -- it ran before the layers existed -- and a reader watching the log
            // would otherwise have only the warning and no sign that they were set after all.
            if (applied > 0) {
                log::info("project: {} shader-layer parameter(s) applied after the layers loaded", applied);
            }
        }
    } else {
        shaderLayers_.clear();
    }
    stage(7);
    if (doc.contains("timeline")) {
        if (auto r = timeline_.fromJson(doc["timeline"]); !r) {
            return r;
        }
    } else {
        timeline_.clear();
    }
    // ADR-225. Reset when absent rather than inherited, like everything else on this path: a
    // project written before this block existed, or one nobody directed, opens with the defaults
    // and no message -- its absence is the ordinary state, not a fault.
    autoDirector_ = AutoDirectorSettings{};
    if (const auto director = doc.find("autoDirector"); director != doc.end()) {
        auto parsed = AutoDirectorSettings::fromJson(*director);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        autoDirector_ = *parsed;
    }
    // ADR-249. Cleared when absent for the same reason the settings are reset: a project with no
    // plan must not inherit the last one's, or Song Mode would direct this piece to another one's
    // sections.
    // ADR-755. Cleared when absent, like the song plan: a project must not inherit another's
    // provenance. A plan this build cannot read is a warning and is kept verbatim, because dropping
    // it here would make the next save delete it -- the defect family this program exists to avoid.
    directingPlans_.clear();
    unreadableDirectingPlans_.clear();
    // ADR-931: cleared when absent, like the plans they are about.
    directingEvaluations_.clear();
    if (const auto evaluations = doc.find("directingEvaluations"); evaluations != doc.end() && evaluations->is_array()) {
        for (std::size_t i = 0; i < evaluations->size(); ++i) {
            if (auto e = directing::EvaluationReport::fromJson((*evaluations)[i])) {
                directingEvaluations_.push_back(std::move(*e));
            } else {
                warn(fmt::format("directingEvaluations[{}]: not an evaluation; dropped", i));
            }
        }
    }
    if (const auto plans = doc.find("directingPlans"); plans != doc.end() && plans->is_array()) {
        for (std::size_t i = 0; i < plans->size(); ++i) {
            directing::PlanParse parsed = directing::parsePlan((*plans)[i]);
            if (parsed.plan) {
                directingPlans_.push_back(std::move(*parsed.plan));
                continue;
            }
            unreadableDirectingPlans_.push_back((*plans)[i]);
            const auto firstError = std::find_if(parsed.issues.begin(), parsed.issues.end(), [](const directing::Issue& issue) {
                return issue.severity == directing::Severity::Error;
            });
            warn(fmt::format("directingPlans[{}]: kept but not read: {}", i,
                             firstError != parsed.issues.end() ? firstError->message : std::string("unreadable")));
        }
    }
    songPlan_ = SongPlan{};
    if (const auto plan = doc.find("songPlan"); plan != doc.end()) {
        auto parsed = songPlanFromJson(*plan);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        songPlan_ = std::move(*parsed);
    }
    // ADR-158. Cleared when absent, like the timeline above: a project without a cut must not
    // inherit the last one's, or the camera would chase a hero this scene has never heard of.
    if (auto* comp = composition()) {
        std::vector<scene::AimFollow> shots;
        if (const auto follow = doc.find("cameraAimFollow"); follow != doc.end()) {
            shots = aimFollowFromJson(*follow, "cameraAimFollow", warn);
        }
        comp->setAimFollow(std::move(shots));
        // ADR-892. Cleared when absent, as the table is: a project without a continuous take must
        // not inherit the last one's ownership of the frame.
        const auto take = doc.find("cameraContinuousTake");
        comp->setContinuousTake(take != doc.end() && take->is_boolean() && take->get<bool>());
        // ADR-217, and for exactly the reason the table above round-trips: an offline render reloads
        // the project before drawing it, so a hold that only existed in memory would make a rendered
        // file differ from the window that asked for it. It is derived rather than stored -- the
        // settings are already in `autoDirector`, and storing it twice would let the two disagree.
        // A project with no cut gets no hold, because `setAimHold` on an empty scenario is off.
    }
    // ADR-207, and cleared when absent for the same reason the aim-follow table is: a project with
    // no cut must not inherit the last one's, or a world effect would fire against a schedule for a
    // film this scene has never been in.
    shotSpans_ = doc.contains("cameraShotSpans") ? shotSpansFromJson(doc["cameraShotSpans"], warn)
                                                 : std::vector<world::ShotSpan>{};
    // ADR-582, and cleared when absent for the same reason: a project with nothing parked must not
    // inherit the last one's parked cut, or "Resume director" would restore another film's camera.
    // A project saved before this block existed has none, and opens exactly as it always did.
    parkedCut_ = ParkedDirectorsCut{};
    if (const auto parked = doc.find("parkedDirector"); parked != doc.end()) {
        auto cut = parkedCutFromJson(*parked, warn);
        if (!cut) {
            return std::unexpected(cut.error());
        }
        parkedCut_ = std::move(*cut);
    }
    cueState_ = {};
    cueApplied_ = false;
    states_ = StateMachine{};
    if (doc.contains("states")) {
        if (auto r = states_.fromJson(doc["states"]); !r) {
            return r;
        }
        if (auto r = states_.validate(presets_); !r) {
            log::warn("project states: {}", r.error().message);
        }
    }
    worldMacros_.clear();
    if (doc.contains("worldMacros")) {
        if (!doc["worldMacros"].is_array()) {
            return fail("'worldMacros' must be an array");
        }
        for (const auto& mj : doc["worldMacros"]) {
            auto m = WorldMacro::fromJson(mj);
            if (!m) {
                return std::unexpected(m.error());
            }
            worldMacros_.push_back(std::move(*m));
        }
    }
    if (doc.contains("director")) {
        auto director = WorldDirector::fromJson(doc["director"]);
        if (!director) {
            return std::unexpected(director.error());
        }
        director_ = std::move(*director);
    } else {
        director_ = WorldDirector{};
    }
    applyWorldMacros();
    states_.reset(params_, presets_, 0.0, &runWrites_);
    if (doc.contains("render")) {
        auto r = RenderSettings::fromJson(doc["render"]);
        if (!r) {
            return std::unexpected(r.error());
        }
        render_ = *r;
    } else {
        render_ = RenderSettings{};
    }
    // ADR-2203: the editor's Draft view. A project with no block gets the defaults; a bad entry is one warning and is
    // left out, never a failed load (it changes the editor's view, never the picture).
    // ADR-2900: the timeline's groups and which are collapsed. Forgiving, like the Draft view: a block this build cannot
    // read is one warning, the timeline shows its tracks ungrouped, and the block is kept for the next save.
    timelineGroups_ = {};
    timelineGroupsUnread_ = nullptr;
    ++timelineGroupsRevision_;
    if (const auto t = doc.find("timelineGroups"); t != doc.end() && !t->is_null()) {
        if (auto parsed = seq::TimelineGroups::fromJson(*t)) {
            timelineGroups_ = std::move(*parsed);
        } else {
            warn(fmt::format("{}; the timeline shows its tracks ungrouped and the block is kept as it is",
                             parsed.error().message));
            timelineGroupsUnread_ = *t;
        }
    }
    // ADR-3203: a project with no block, or a new one, starts with an empty direction; a field the file holds that cannot
    // be read is one warning and is left empty, never a failed load.
    {
        std::vector<std::string> problems;
        creativeDirection_ = params::CreativeDirection::fromJsonLenient(
            doc.contains("creativeDirection") ? doc["creativeDirection"] : nlohmann::json(), problems);
        for (const std::string& problem : problems) {
            warn(problem);
        }
    }
    // ADR-3371: lenient, like the direction.
    {
        std::vector<std::string> problems;
        approved_ = params::ApprovedList::fromJsonLenient(doc.contains("approved") ? doc["approved"] : nlohmann::json(), problems);
        for (const std::string& problem : problems) {
            warn(problem);
        }
    }
    // ADR-3204: lenient, like the direction: a block that cannot be read is one warning and no stored analysis, never a
    // failed load. Nothing is analysed here and no provider is asked; the beat clock reads the block in rebuildFeeds.
    {
        std::vector<std::string> problems;
        songAnalysis_ = music::SongAnswers::fromJsonLenient(doc.contains("songAnalysis") ? doc["songAnalysis"] : nlohmann::json(),
                                                           problems);
        for (const std::string& problem : problems) {
            warn(problem);
        }
    }
    timelineCollapsed_.clear();
    ++timelineCollapsedRevision_;
    timelineView_ = {};
    ++timelineViewRevision_;
    timelineOrganiseMark_.reset();
    if (const auto e = doc.find("editor"); e != doc.end() && e->is_object()) {
        if (const auto tl = e->find("timeline"); tl != e->end() && tl->is_object()) {
            if (const auto c = tl->find("collapsed"); c != tl->end() && c->is_array()) {
                for (const auto& id : *c) {
                    if (id.is_string()) {
                        timelineCollapsed_.push_back(id.get<std::string>());
                    }
                }
            }
            if (const auto d = tl->find("density"); d != tl->end() && d->is_string()) {
                timelineView_.density = d->get<std::string>();
            }
            if (const auto td = tl->find("trackDensity"); td != tl->end() && td->is_object()) {
                for (const auto& [id, v] : td->items()) {
                    if (v.is_string()) {
                        timelineView_.trackDensity.emplace(id, v.get<std::string>());
                    }
                }
            }
            if (const auto f = tl->find("flat"); f != tl->end() && f->is_boolean()) {
                timelineView_.flat = f->get<bool>();
            }
            if (const auto o = tl->find("open"); o != tl->end() && o->is_array()) {
                for (const auto& id : *o) {
                    if (id.is_string()) {
                        timelineView_.open.push_back(id.get<std::string>());
                    }
                }
            }
        }
    }
    editorDraft_ = {};
    if (const auto e = doc.find("editor"); e != doc.end() && e->is_object()) {
        if (const auto d = e->find("draft"); d != e->end() && d->is_object()) {
            if (const auto f = d->find("features"); f != d->end() && f->is_object()) {
                for (const auto& [id, t] : f->items()) {
                    const bool known = std::find(std::begin(rendering::kDraftFeatureIds),
                                                 std::end(rendering::kDraftFeatureIds),
                                                 id) != std::end(rendering::kDraftFeatureIds);
                    const auto treatment =
                        t.is_string() ? rendering::draftTreatmentFromName(t.get<std::string>()) : std::nullopt;
                    if (!known) {
                        warn(fmt::format("editor.draft: '{}' is not a heavy feature; ignored", id));
                    } else if (!treatment) {
                        warn(fmt::format("editor.draft.features.{}: {} is not full, reduced, standin or hidden; "
                                         "the default is kept",
                                         id, t.dump()));
                    } else {
                        editorDraft_.features.emplace_back(id, *treatment);
                    }
                }
            }
            if (const auto c = d->find("clock"); c != d->end()) {
                if (c->is_string() && (*c == "frozen" || *c == "ambient")) {
                    editorDraft_.frozenClock = *c == "frozen";
                } else {
                    warn(fmt::format("editor.draft.clock: {} is not frozen or ambient; frozen is kept", c->dump()));
                }
            }
        }
    }
    // A project with no "pathtrace" block gets the defaults rather than inheriting the trace
    // settings of whatever was open before -- the same rule the transport's loop follows, and for
    // the same reason: 512 samples set for one piece must not silently govern the next.
    if (doc.contains("pathtrace")) {
        auto r = PathTraceSettings::fromJson(doc["pathtrace"]);
        if (!r) {
            return std::unexpected(r.error());
        }
        pathTrace_ = *r;
    } else {
        pathTrace_ = PathTraceSettings{};
    }
    // The transport's persistent half (ADR-102, ADR-394, ADR-1783); `applyTransportBlock` has the rules.
    applyTransportBlock(doc.contains("transport") ? &doc["transport"] : nullptr);
    // Parameter values for sources and shader inputs arrive in the same document; apply them
    // again now that those parameters exist (unknown-at-first-pass paths were skipped).
    if (auto r = params::loadProject(doc, params_, modulator_, nullptr, nullptr); !r) {
        return r;
    }
    // And re-anchor the entity layer, because the document that just landed can *move nodes*.
    //
    // A project serialises every node's position, rotation and scale -- Glowmere Valley 2's carries
    // 5,489 parameters -- and those values are applied *over* whatever the scene registered. The
    // entity layer was bound before that happened, so every entity driving a node the project moved
    // went on believing the node was where the scene file put it while the renderer drew it where
    // the project said. Nothing reported the disagreement and nothing closed it: measured in
    // Glowmere, the saucer's entity and the saucer's node were **28.661 m apart for the whole run**,
    // which is why an animal lifted correctly onto the beam's drawn axis was dragged twenty-eight
    // metres sideways on the way up (ADR-264).
    //
    // `installEntities` is idempotent and re-derives each anchor from the node's world transform,
    // now read from the parameter *bases* -- so this is the whole of the fix and it is general: it
    // is about projects and nodes, and knows nothing about saucers.
    if (scene::Composition* comp = composition(); comp != nullptr) {
        comp->installEntities();
    }
    livenessReady_ = true; // the scene is whole: this bind reads its facts
    rebind();
    modulator_.resetState();
    // The sequence goes on last, after every parameter a bake could possibly name exists: the
    // scene's nodes, the camera, the post chain, the sources and the shader inputs. Installing it
    // earlier would bind its tracks to a parameter set that was still being built, which is how a
    // feature ends up correct in every respect except that it does nothing (ADR-075).
    sequence_ = seq::Sequence{};
    sequenceTargets_.clear();
    sequenceReport_ = seq::InstallReport{};
    if (doc.contains("sequence")) {
        auto parsed = seq::Sequence::fromJson(doc["sequence"]);
        if (!parsed) {
            return fail("project sequence: {}", parsed.error().message);
        }
        sequence_ = std::move(*parsed);
        if (auto r = installSequence(); !r) {
            // A sequence that will not install is a load warning, not a load failure: the rest of
            // the project is perfectly good and the author needs to see the piece to fix it.
            log::warn("project sequence: {}", r.error().message);
            noteBindingProblem(fmt::format("sequence: {}", r.error().message));
        }
    }
    // ADR-902: every route, track and effect, now that everything a rule reads exists -- the shot
    // spans, the sequence's markers, the scene's programs and nodes.
    feedsQuiet_ = false;
    rebuildFeeds(); // ADR-1580/1581: every stem is known now (a key that names none is said), and no grid or feed of
                    // the last project's survives into this one
    if (input_ && channels_) {
        std::vector<std::string> keys;
        for (const signals::StemSignals& s : inputSignals_) {
            keys.push_back(s.key);
        }
        channels_->stop();
        rebuildChannelAnalysis(keys); // the live sources' roles under this project's feeds
    }
    reportRouteLiveness();
    // ADR-2132: the named paths nothing answered now that everything has loaded -- kept verbatim by every save. And
    // the named paths that only repeat the scene, which an earlier build's save wrote by the hundred: said once, with
    // the way to clear them, and never rewritten behind the author's back.
    for (const auto& [p, value] : parameterBasis_.loaded.items()) {
        if (params_.find(p) == nullptr) {
            parameterBasis_.unknownAtLoad.insert(p);
        }
    }
    // Both are said in the log, not added to projectWarnings(): neither is a fault in what loaded -- the project runs
    // exactly as its file says -- and the warnings list is what a person (and a test) reads as "this load went wrong".
    if (!parameterBasis_.unknownAtLoad.empty()) {
        log::info("project: {} parameter(s) this build does not register were kept, unapplied, for the next save",
                  parameterBasis_.unknownAtLoad.size());
    }
    if (const std::size_t pinned = pinnedOverrides().paths.size(); pinned >= kPinnedOverridesReported) {
        log::warn("project: {} of the project's {} parameter value(s) only repeat the scene's own value, so the scene "
                  "file cannot change them (an older save wrote every value). They are kept; "
                  "`avgen --project <file> --drop-pinned-overrides --save-project <file>` removes them",
                  pinned, parameterBasis_.loaded.size());
    }
    finishTimings();
    setProjectPath(path);
    // A loaded project is a different piece. The transport stops and parks at its start rather than
    // carrying the previous project's playhead into it -- opening a project while another is playing
    // used to leave the new one running from wherever the old one had got to.
    refreshTransport();
    transport_.stop();
    seekSeconds(transport_.positionSeconds());
    reportCuePresetOverrides();
    // The baseline for "has anything changed since this was opened" (ADR-440). Taken here, at the
    // end of the load and from the same builder a save uses, rather than from `doc` -- the document
    // that was read is not the document this engine would write, by between 279 and 19,798 JSON
    // paths depending on the project, and a baseline taken from it would report every project dirty
    // the instant it opened. The comment on `compareWithSaved` has the measurement.
    // ADR-2164: what the load left in place of each reference it kept; a later change to it ends the keeping.
    kept_.sceneGeneration = sceneGeneration_;
    kept_.audioGeneration = audioGeneration_;
    kept_.environmentAtLoad = environmentPath_;
    if (!kept_.list.empty()) {
        log::warn("project: {} reference(s) did not resolve; each is kept as written and saved unchanged",
                  kept_.list.size());
    }
    if (const auto nodes = doc.find("sceneNodes"); nodes != doc.end() && nodes->is_object()) {
        // ADR-3276: what an earlier session took out of the scene file; a node that takes such a name is an edit.
        for (const auto& name : nodes->value("removed", nlohmann::json::array())) {
            if (name.is_string()) {
                sceneEdit_.removed.emplace(name.get<std::string>(), nlohmann::json());
            }
        }
    }
    // ADR-3444: whether live input drives is the new document's, not the last one's.
    if (liveSonic_.running() && showReaction_ == ShowReaction::None) {
        liveSonicFromEdit_ = !(liveForced_ || projectIsLive());
    }
    applyLiveRule();
    resetProjectRevisions(); // ADR-2154
    markProjectSaved();
    log::info("project '{}' loaded: {} parameters, {} routes, {} sources, {} presets, {} timeline tracks, {} cues, {} warning(s)",
              path.filename().string(), params_.size(), modulator_.routes().size(), sources_.sources().size(),
              presets_.presets().size(), timeline_.tracks().size(), timeline_.cues().size(), projectWarnings_.size());
    return {};
}

void Engine::newProject() {
    finishSave();
    remembering_ = {};
    arrival_.reset(); // ADR-3500: a new project is the person's own
    controlHub_.setSendsOnlyWhenOn(false);
    shaderProblems_.clear();
    sendingHeld_.clear();
    ++projectGeneration_; // ADR-1390
    offlineWorker_->retire(); // ADR-3356
    sceneEdit_ = SceneDocumentEdit{}; // ADR-2170
    directingPlans_.clear();
    unreadableDirectingPlans_.clear();
    directingEvaluations_.clear();
    sequence_ = seq::Sequence{};
    sequenceTargets_.clear();
    sequenceReport_ = seq::InstallReport{};
    removeLayerParameters();
    layers_.clear();
    timeline_.clear();
    cueState_ = {};
    cueApplied_ = false;
    presets_.clear();
    sources_.clear();
    shaderLayers_.clear();
    environmentPath_.clear();
    if (!palette_.empty()) {
        palette_.detach(params_); // ADR-1043
    }
    palette_ = params::Palette{};
    performControls_.clear();
    loadOrbScene(); // clears the parameter set and routes, re-registers sources/post/shaders
    // Every parameter the engine owns, not only post. `camera/lens`, `camera/exposure` and
    // `camera/focus` sit in the same never-cleared set and used to survive File > New, which made
    // "new project" mean something different from "open project".
    for (auto* p : params_.ordered()) {
        const std::string_view path = p->path();
        if (path.starts_with("post/") || path.starts_with("camera/lens/") ||
            path.starts_with("camera/exposure/") || path.starts_with("camera/focus/") ||
            path == "audio/inputGain") {
            p->resetToDefault();
        }
    }
    post_ = scene::PostSettings{};
    lens_ = scene::LensSettings{};
    exposure_ = scene::ExposureSettings{};
    focus_ = scene::FocusSettings{};
    render_ = RenderSettings{};
    editorDraft_ = {}; // ADR-2203
    creativeDirection_ = {}; // ADR-3203: a new project starts with no direction
    approved_ = {};          // ADR-3371: nor approvals
    songAnalysis_.reset();   // ADR-3204: nor stored answers
    controlHub_.setMap(control::ControlMap{});
    outputs_ = nlohmann::json::array();
    setTempoSource(TempoSource::Analysis);
    clock_.live = {}; // ADR-3359: beat 1 is the start
    clock_.chord = {};
    chordFromKeys_ = false;
    pendingBeatMark_ = -1;
    taps_.clear();
    // The meter's settings belong to a piece (ADR-896); a new one starts detected.
    setMeterSettings(MeterSettings{});
    ensureControlSource();
    sources_.attach(bus_, params_);
    modulator_.masterGain = 1.0f;
    // File > New is a project with no audio, like opening one that names none: the clip list was
    // already cleared here but the *installed* buffer was not, so the last piece kept playing.
    // A live input is a device choice and is left running (see `loadProject`).
    audioClips_.clear();
    clipSources_.clear();
    audioMix_ = audio::MixReport{};
    // The stems and the feeds belong to the piece too: without this the last project's stems were in the new one, and
    // were saved with it.
    setStems({});
    setFeeds(audio::Feeds{});
    static_cast<void>(installAudio(nullptr)); // with a live input open, this drops a song set aside
    setProjectPath({});
    projectWarnings_.clear();
    projectSceneError_.clear();
    kept_ = KeptReferences{}; // ADR-2164
    transport_.clearLoop();
    refreshTransport();
    transport_.stop();
    // A new project is clean: there is nothing in it yet to lose (ADR-440). Last, so the baseline
    // photographs the engine this function has finished resetting rather than the one it started
    // with -- taken at the top it would make File > New produce an immediately-dirty project.
    resetProjectBasis(); // ADR-2132: and every value it holds is the new document's origin
    // ADR-3444: whether live input drives is the new document's, not the last one's.
    if (liveSonic_.running() && showReaction_ == ShowReaction::None) {
        liveSonicFromEdit_ = !(liveForced_ || projectIsLive());
    }
    applyLiveRule();
    resetProjectRevisions(); // ADR-2154
    markProjectSaved();
}

// ---- referenced files and bundle export -------------------------------------------------------

std::vector<std::filesystem::path> Engine::referencedFiles() const {
    std::vector<std::filesystem::path> files;
    auto add = [&](const std::filesystem::path& p) {
        if (p.empty()) {
            return;
        }
        const auto abs = std::filesystem::absolute(p).lexically_normal();
        if (std::find(files.begin(), files.end(), abs) == files.end()) {
            files.push_back(abs);
        }
    };
    add(audioPath_);
    for (const audio::AudioClip& clip : audioClips_) {
        add(clip.file); // every file the arrangement plays, not only the one `audioPath_` names
    }
    add(environmentPath_);
    if (const auto* gltf = dynamic_cast<const scene::GltfScene*>(controller_.get())) {
        add(gltf->path());
    }
    if (!compositionPath_.empty()) {
        add(compositionPath_);
        visitSceneFileAssets(std::filesystem::absolute(compositionPath_), [&](const auto& p, bool) { add(p); });
    } else if (const auto* comp = dynamic_cast<const scene::Composition*>(controller_.get())) {
        for (const auto& node : comp->nodes()) {
            if (!node->asset.empty()) {
                const auto asset = registry_.resolve(node->asset);
                add(asset);
                if (node->kind == scene::NodeKind::Scene) {
                    visitSceneFileAssets(asset, [&](const auto& p, bool) { add(p); });
                }
            }
        }
    }
    for (const FileReference& r : fileReferences()) {
        if (r.kind == "picture") { // ADR-3410
            add(r.file);
        }
    }
    for (const auto& layer : shaderLayers_.layers()) {
        add(layer->path);
    }
    return files;
}

// ---- ADR-2397: the project document, block by block -------------------------------------------------------------
//
// One table. Each key is read by the reader `loadProject` runs for it and written by the writer `projectDocument` runs for
// it; `document.patch {document: "project"}`, a transaction's rollback and the editor's undo all go through here, so
// there is no second definition of what a block is.

namespace {

constexpr std::string_view kPatchableBlocks[] = {"live",      "feeds",   "assets.stems", "assets.audio", "transport",
                                                 "render",    "pathtrace", "cameraShotSpans", "parkedDirector", "autoDirector",
                                                 "palette",   "effects",   "sources",   "sequence",  "timelineGroups",
                                                 "performControls"}; // ADR-3421: the palette and the last
// ADR-3186: blocks a transaction's snapshot and the edit history restore that document.patch does not write: the
// shader layers (shader.add and its siblings own them, behind the shader check), and (ADR-3203) the creative direction
// (`project.set_creative_direction` and the person's own route own it, behind the rule that an agent never changes the
// person's text).
// The director's aim table and its continuous take (ADR-3242) ride with the cut: camera.direct and its siblings own them.
// ADR-3320: the `sonic` block (project.set_live_mode owns it) and the assistant-editable part of the control map (the
// midi.* tools own it; the OSC settings, the devices, the scene's defaults and the rig are never part of it).
constexpr std::string_view kSnapshotOnlyBlocks[] = {"sonic", "shaders", "creativeDirection", "songAnalysis",
                                                   "cameraAimFollow", "cameraContinuousTake", "midiMappings",
                                                   "composition"}; // ADR-3393: text.* own it

// The file an `assets.*` entry names, resolved against the project's folder. Empty when it names none.
std::filesystem::path blockFile(const nlohmann::json& item, const std::filesystem::path& dir) {
    if (!item.is_object() || !item.contains("file")) {
        return {};
    }
    const auto ref = readAssetRef(item["file"]);
    return ref ? resolveFrom(ref->path, dir) : std::filesystem::path{};
}

bool fileExists(const std::filesystem::path& p) {
    std::error_code ec;
    return !p.empty() && std::filesystem::exists(p, ec);
}

// The arrangement an `assets.audio` block names, or why it cannot be read. `dir` resolves the files.
Result<std::vector<audio::AudioClip>> readAudioBlock(const nlohmann::json& value, const std::filesystem::path& dir,
                                                     bool requireFiles) {
    std::vector<audio::AudioClip> clips;
    if (value.is_null()) {
        return clips;
    }
    if (!value.is_object()) {
        return fail("'assets.audio' must be an object holding `audio` or `audioClips`");
    }
    const bool hasSingle = value.contains("audio");
    const bool hasList = value.contains("audioClips");
    if (hasSingle && hasList) {
        return fail("assets.audio and assets.audioClips are never both present: two places naming the audio disagree");
    }
    if (hasSingle) {
        const auto ref = readAssetRef(value["audio"]);
        if (!ref) {
            return fail("assets.audio: not a file reference");
        }
        const auto file = resolveFrom(ref->path, dir);
        if (requireFiles && !fileExists(file)) {
            return fail("assets.audio: '{}' does not exist", file.string());
        }
        clips.push_back(audio::AudioClip{.file = file});
    } else if (hasList) {
        if (!value["audioClips"].is_array()) {
            return fail("assets.audioClips must be an array");
        }
        std::size_t i = 0;
        for (const auto& item : value["audioClips"]) {
            if (!item.is_object() || !item.contains("file") || !readAssetRef(item["file"])) {
                return fail("assets.audioClips[{}] needs a `file` reference", i);
            }
            audio::AudioClip clip = clipFromJson(item);
            clip.file = blockFile(item, dir);
            if (requireFiles && !fileExists(clip.file)) {
                return fail("assets.audioClips[{}]: '{}' does not exist", i, clip.file.string());
            }
            clips.push_back(std::move(clip));
            ++i;
        }
    }
    return clips;
}

Result<std::vector<audio::StemSource>> readStemsBlock(const nlohmann::json& value, const std::filesystem::path& dir,
                                                      bool requireFiles) {
    std::vector<audio::StemSource> stems;
    if (value.is_null()) {
        return stems;
    }
    if (!value.is_array()) {
        return fail("'assets.stems' must be an array");
    }
    std::vector<std::string> problems;
    const std::function<void(std::string)> collect = [&](std::string m) { problems.push_back(std::move(m)); };
    for (std::size_t i = 0; i < value.size(); ++i) {
        const auto& item = value[i];
        if (!item.is_object() || !item.contains("file") || !readAssetRef(item["file"])) {
            return fail("assets.stems[{}] needs a `file` reference", i);
        }
        audio::StemSource stem = stemFromJson(item, collect);
        if (!problems.empty()) {
            return fail("assets.stems[{}]: {}", i, problems.front());
        }
        stem.file = blockFile(item, dir);
        if (requireFiles && !fileExists(stem.file)) {
            return fail("assets.stems[{}]: '{}' does not exist", i, stem.file.string());
        }
        stems.push_back(std::move(stem));
    }
    return stems;
}

} // namespace

nlohmann::json Engine::sonicBlockJson(const std::filesystem::path& dir) const {
    if (!sonic_) {
        return nlohmann::json();
    }
    // As it was loaded, with its notes path written relative to the project.
    nlohmann::json block = sonic_->document;
    if (!sonic_->notesPath.empty()) {
        const std::string rel = relativeTo(sonic_->notesPath, dir);
        if (block.contains("notes") && block["notes"].is_object()) { // ADR-1667: the object form, kept
            block["notes"]["path"] = rel;
        } else {
            block["notes"] = rel;
        }
    }
    return block;
}

std::span<const std::string_view> Engine::patchableProjectBlocks() { return kPatchableBlocks; }
std::span<const std::string_view> Engine::snapshotOnlyProjectBlocks() { return kSnapshotOnlyBlocks; }

std::filesystem::path Engine::projectBlockDir() const {
    // An unsaved project has no folder: references are written, and read, against the process's.
    return projectPath_.empty() ? std::filesystem::current_path() : std::filesystem::absolute(projectPath_).parent_path();
}

nlohmann::json Engine::projectBlock(std::string_view key) const {
    const auto dir = projectBlockDir();
    if (key == "live") {
        return liveBlockJson();
    }
    if (key == "feeds") {
        nlohmann::json feeds = feeds_.toJson();
        return feeds.empty() ? nlohmann::json() : feeds;
    }
    if (key == "assets.stems") {
        return stemsJson(dir);
    }
    if (key == "assets.audio") {
        nlohmann::json audio = audioAssetsJson(dir);
        return audio.empty() ? nlohmann::json() : audio;
    }
    if (key == "transport") {
        return transportBlockJson();
    }
    if (key == "render") {
        return render_.toJson();
    }
    if (key == "pathtrace") {
        return pathTrace_.toJson();
    }
    if (key == "cameraShotSpans") {
        return shotSpansJson();
    }
    if (key == "parkedDirector") {
        return parkedCut_.empty() ? nlohmann::json() : parkedCutToJson(parkedCut_);
    }
    if (key == "cameraAimFollow") {
        const auto* comp = composition();
        return comp == nullptr || comp->aimFollow().empty() ? nlohmann::json() : aimFollowToJson(comp->aimFollow());
    }
    if (key == "cameraContinuousTake") {
        const auto* comp = composition();
        return comp != nullptr && comp->continuousTake() ? nlohmann::json(true) : nlohmann::json();
    }
    if (key == "autoDirector") {
        return autoDirector_.toJson(); // always the whole block: a default is the settings a person sees
    }
    if (key == "effects") {
        nlohmann::json out = nlohmann::json::array();
        for (const world::EffectInstance& e : effects()) {
            out.push_back(e.toJson());
        }
        return out;
    }
    if (key == "sources") {
        return sources_.toJson();
    }
    if (key == "shaders") {
        return shadersBlockJson(dir); // ADR-3186
    }
    if (key == "composition") {
        return compositionBlockJson(); // ADR-3393
    }
    if (key == "sonic") {
        return sonicBlockJson(dir); // ADR-3320
    }
    if (key == "midiMappings") {
        return control::midiMappingsBlock(controlHub_.map()); // ADR-3320
    }
    if (key == "creativeDirection") {
        return creativeDirection_.toJson(); // ADR-3203: null when no field has text
    }
    if (key == "songAnalysis") {
        return songAnalysis_ ? songAnalysis_->toJson() : nlohmann::json(); // ADR-3204
    }
    if (key == "palette") {
        return palette_.empty() ? nlohmann::json() : palette_.toJson();
    }
    if (key == "performControls") {
        return params::performControlsToJson(performControls_);
    }
    if (key == "sequence") {
        return hasSequence() ? sequence_.toJson() : nlohmann::json();
    }
    if (key == "timelineGroups") {
        if (!timelineGroups_.empty()) {
            return timelineGroups_.toJson();
        }
        return timelineGroupsUnread_;
    }
    return nlohmann::json();
}

Result<void> Engine::checkProjectBlock(std::string_view key, const nlohmann::json& value, BlockFiles files) const try {
    const auto dir = projectBlockDir();
    std::vector<std::string> problems;
    const std::function<void(std::string)> collect = [&](std::string m) { problems.push_back(std::move(m)); };
    if (key == "live") {
        const LiveBlock block = readLiveBlock(value.is_null() ? nullptr : &value, collect);
        if (!problems.empty()) {
            return fail("{}", problems.front());
        }
        return {};
    }
    if (key == "feeds") {
        if (value.is_null()) {
            return {};
        }
        if (auto r = audio::Feeds::fromJson(value); !r) {
            return std::unexpected(r.error());
        }
        return {};
    }
    if (key == "assets.stems") {
        auto r = readStemsBlock(value, dir, files == BlockFiles::Found);
        return r ? Result<void>{} : std::unexpected(r.error());
    }
    if (key == "assets.audio") {
        auto r = readAudioBlock(value, dir, files == BlockFiles::Found);
        return r ? Result<void>{} : std::unexpected(r.error());
    }
    if (key == "transport") {
        if (value.is_null()) {
            return {};
        }
        if (!value.is_object()) {
            return fail("'transport' must be an object");
        }
        const TransportBlock block = readTransport(value);
        if (block.hasTempo) {
            const auto source = audio::tempoProvenanceFromToken(block.source);
            if (source != audio::TempoProvenance::UserOverride) {
                return fail("transport.tempo.source must be \"user\": only a decision is persisted, never a measurement");
            }
            if (!(block.bpm >= audio::kMinPlausibleBpm && block.bpm <= audio::kMaxPlausibleBpm)) {
                return fail("transport.tempo.bpm {:g} is outside {:g}..{:g}", block.bpm, audio::kMinPlausibleBpm,
                            audio::kMaxPlausibleBpm);
            }
            if (block.anchor && !(std::isfinite(*block.anchor) && *block.anchor >= 0.0)) {
                return fail("transport.tempo.anchor must be a time in the project (0 or more)");
            }
        }
        if (block.loop && block.loop->enabled && !(block.loop->endSeconds > block.loop->startSeconds)) {
            return fail("transport.loop is enabled but its end is not after its start");
        }
        return {};
    }
    if (key == "render") {
        auto r = RenderSettings::fromJson(value.is_null() ? nlohmann::json::object() : value);
        return r ? Result<void>{} : std::unexpected(r.error());
    }
    if (key == "pathtrace") {
        auto r = PathTraceSettings::fromJson(value.is_null() ? nlohmann::json::object() : value);
        return r ? Result<void>{} : std::unexpected(r.error());
    }
    if (key == "cameraShotSpans") {
        if (value.is_null()) {
            return {};
        }
        // The load skips what it cannot read; a patch says so.
        if (!value.is_array() || !std::all_of(value.begin(), value.end(), [](const auto& e) { return e.is_object(); })) {
            return fail("'cameraShotSpans' must be an array of span objects");
        }
        static_cast<void>(shotSpansFromJson(value, collect));
        if (!problems.empty()) {
            return fail("{}", problems.front());
        }
        return {};
    }
    if (key == "parkedDirector") {
        if (value.is_null()) {
            return {};
        }
        auto r = parkedCutFromJson(value, collect);
        if (!r) {
            return std::unexpected(r.error());
        }
        if (!problems.empty()) {
            return fail("{}", problems.front());
        }
        return {};
    }
    if (key == "autoDirector") {
        auto r = AutoDirectorSettings::fromJson(value.is_null() ? nlohmann::json::object() : value);
        return r ? Result<void>{} : std::unexpected(r.error());
    }
    if (key == "timelineGroups") {
        if (value.is_null()) {
            return {};
        }
        auto r = seq::TimelineGroups::fromJson(value);
        return r ? Result<void>{} : std::unexpected(r.error());
    }
    if (key == "effects") {
        if (!value.is_array()) {
            return fail("'effects' must be an array");
        }
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (auto one = world::EffectInstance::fromJson(value[i]); !one) {
                return fail("effects[{}]: {}", i, one.error().message);
            }
        }
        return {};
    }
    if (key == "sources") {
        signals::SourceRack scratch;
        return scratch.fromJson(value.is_null() ? nlohmann::json::array() : value);
    }
    if (key == "shaders") {
        return checkShadersBlock(value, dir); // ADR-3186
    }
    if (key == "composition") {
        return checkCompositionBlock(value); // ADR-3393
    }
    if (key == "sonic") {
        if (value.is_null()) {
            return {};
        }
        auto r = sonic::SonicSetup::fromJson(value, dir); // ADR-3320
        return r ? Result<void>{} : std::unexpected(r.error());
    }
    if (key == "midiMappings") {
        control::ControlMap scratch;
        return control::applyMidiMappingsBlock(scratch, value); // ADR-3320
    }
    if (key == "creativeDirection") {
        auto r = params::CreativeDirection::fromJson(value); // ADR-3203
        return r ? Result<void>{} : std::unexpected(r.error());
    }
    if (key == "songAnalysis") {
        if (value.is_null()) {
            return {};
        }
        auto r = music::SongAnswers::fromJson(value); // ADR-3204
        return r ? Result<void>{} : std::unexpected(r.error());
    }
    if (key == "palette") {
        if (value.is_null()) {
            return {};
        }
        auto palette = params::Palette::fromJson(value);
        return palette ? Result<void>{} : std::unexpected(palette.error());
    }
    if (key == "performControls") {
        auto controls = params::performControlsFromJson(value);
        if (!controls) {
            return std::unexpected(controls.error());
        }
        for (const params::PerformControl& c : *controls) {
            const params::IParameter* p = params_.find(c.parameter);
            if (files == BlockFiles::Found && (p == nullptr || p->componentCount() != 1)) {
                return fail("performControls: '{}' is {}", c.parameter,
                            p == nullptr ? "not a parameter this project has; make what it belongs to first" : "not a single number");
            }
        }
        return {};
    }
    if (key == "cameraAimFollow" || key == "cameraContinuousTake") {
        return {}; // read as a load reads them, which forgives an entry it cannot use
    }
    if (key == "sequence") {
        if (value.is_null()) {
            return {};
        }
        if (auto parsed = seq::Sequence::fromJson(value); !parsed) {
            return fail("project sequence: {}", parsed.error().message);
        }
        // ADR-3280: a load plays an unknown value as "fit" and says so; an edit is refused, so its writer hears of it.
        for (const auto& actor : value.value("actors", nlohmann::json::array())) {
            for (const auto& cue : actor.value("clips", nlohmann::json::array())) {
                seq::PoseAdjust adjust{};
                if (const auto it = cue.find("adjust");
                    it != cue.end() && (!it->is_string() || !seq::poseAdjustFromName(it->get<std::string>(), adjust))) {
                    return fail("project sequence: a clip cue's adjust must be \"fit\", \"height\" or \"final\"");
                }
                if (const auto it = cue.find("contacts"); it != cue.end()) { // ADR-3284
                    if (auto parsed = seq::plannedContactsFromJson(*it); !parsed) {
                        return fail("project sequence: {}", parsed.error().message);
                    }
                }
            }
        }
        return {};
    }
    return fail("'{}' is not a block of the project document that can be written here", key);
} catch (const nlohmann::json::exception& e) {
    return fail("{}: {}", key, e.what());
}

Result<void> Engine::applyProjectBlock(std::string_view key, const nlohmann::json& value, BlockFiles files) {
    const auto dir = projectBlockDir();
    const std::function<void(std::string)> quiet = [](std::string) {};
    if (key == "live") {
        LiveBlock block = readLiveBlock(value.is_null() ? nullptr : &value, quiet);
        liveQualityStrategy_ = block.strategy;
        setLiveSettings(std::move(block.settings));
        return {};
    }
    if (key == "feeds") {
        audio::Feeds feeds;
        if (!value.is_null()) {
            auto parsed = audio::Feeds::fromJson(value);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            feeds = std::move(*parsed);
        }
        setFeeds(std::move(feeds));
        return {};
    }
    if (key == "assets.stems") {
        auto stems = readStemsBlock(value, dir, false);
        if (!stems) {
            return std::unexpected(stems.error());
        }
        setStems(std::move(*stems));
        return {};
    }
    if (key == "assets.audio") {
        auto clips = readAudioBlock(value, dir, false);
        if (!clips) {
            return std::unexpected(clips.error());
        }
        if (*clips == audioClips_) {
            return {};
        }
        const bool lost = files == BlockFiles::AsRecorded &&
                          std::any_of(clips->begin(), clips->end(), [](const audio::AudioClip& c) { return !fileExists(c.file); });
        auto installed = setAudioClips(std::move(*clips));
        if (!installed && lost) {
            // As a load leaves it: silence, and the reference kept as written (ADR-2164).
            static_cast<void>(setAudioClips({}));
            kept_.audioKey = value.contains("audioClips") ? "audioClips" : "audio";
            nlohmann::json kept = value.at(kept_.audioKey);
            if (kept.is_array()) {
                for (auto& item : kept) {
                    item["file"] = rebaseRef(item["file"], dir, kept_.dir);
                }
            } else {
                kept = rebaseRef(kept, dir, kept_.dir);
            }
            kept_.audio = std::move(kept);
            kept_.audioGeneration = audioGeneration_;
            return {};
        }
        return installed;
    }
    if (key == "transport") {
        applyTransportBlock(value.is_null() ? nullptr : &value);
        return {};
    }
    if (key == "render") {
        auto r = RenderSettings::fromJson(value.is_null() ? nlohmann::json::object() : value);
        if (!r) {
            return std::unexpected(r.error());
        }
        render_ = *r;
        return {};
    }
    if (key == "pathtrace") {
        auto r = PathTraceSettings::fromJson(value.is_null() ? nlohmann::json::object() : value);
        if (!r) {
            return std::unexpected(r.error());
        }
        pathTrace_ = *r;
        return {};
    }
    if (key == "cameraShotSpans") {
        setShotSpans(value.is_null() ? std::vector<world::ShotSpan>{} : shotSpansFromJson(value, quiet));
        return {};
    }
    if (key == "parkedDirector") {
        if (value.is_null()) {
            parkedCut_ = ParkedDirectorsCut{};
            return {};
        }
        auto r = parkedCutFromJson(value, quiet);
        if (!r) {
            return std::unexpected(r.error());
        }
        parkedCut_ = std::move(*r);
        return {};
    }
    if (key == "cameraAimFollow" || key == "cameraContinuousTake") {
        if (auto* comp = composition(); comp != nullptr) {
            if (key == "cameraAimFollow") {
                comp->setAimFollow(aimFollowFromJson(value, "cameraAimFollow", quiet));
            } else {
                comp->setContinuousTake(value.is_boolean() && value.get<bool>());
            }
        }
        return {};
    }
    if (key == "autoDirector") {
        auto r = AutoDirectorSettings::fromJson(value.is_null() ? nlohmann::json::object() : value);
        if (!r) {
            return std::unexpected(r.error());
        }
        autoDirector_ = *r;
        return {};
    }
    if (key == "effects") {
        std::vector<world::EffectInstance> list;
        for (const auto& item : value) {
            auto one = world::EffectInstance::fromJson(item);
            if (!one) {
                return std::unexpected(one.error());
            }
            list.push_back(std::move(*one));
        }
        return setEffects(std::move(list));
    }
    if (key == "sources") {
        auto changed = setSourcesDocument(*this, value.is_null() ? nlohmann::json::array() : value);
        if (!changed) {
            return std::unexpected(changed.error());
        }
        if (*changed) {
            rebind();
            modulator_.resetState();
        }
        return {};
    }
    if (key == "shaders") {
        return applyShadersBlock(value, dir); // ADR-3186
    }
    if (key == "composition") {
        return applyCompositionBlock(value); // ADR-3393
    }
    if (key == "sonic") {
        return applySonicBlock(value, dir); // ADR-3320
    }
    if (key == "midiMappings") {
        control::ControlMap& map = controlHub_.map(); // ADR-3320: in place, so no device is closed or reopened
        if (control::midiMappingsBlock(map) == value) {
            return {};
        }
        const std::vector<control::ControlMap::Channel> was = map.channels();
        if (auto r = control::applyMidiMappingsBlock(map, value); !r) {
            return r;
        }
        controlHub_.mappingsChanged();
        // A channel nothing declares or drives any more leaves the control source too, so an undone declaration is
        // not saved.
        const std::vector<control::ControlMap::Channel> now = map.channels();
        for (const auto& c : was) {
            if (std::none_of(now.begin(), now.end(), [&](const auto& n) { return n.name == c.name; })) {
                controlSource().removeChannel(c.name);
            }
        }
        ensureControlSource();
        for (const auto& c : now) {
            if (!c.event && map.restFor(c.name) == nullptr) {
                controlSource().setRest(c.name, 0.0f); // a rest that was taken away
            }
        }
        rebind(); // a new channel is on the bus, and routes from it bind
        return {};
    }
    if (key == "creativeDirection") {
        auto parsed = params::CreativeDirection::fromJson(value); // ADR-3203
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        creativeDirection_ = std::move(*parsed);
        return {};
    }
    if (key == "songAnalysis") {
        // ADR-3204: null takes the block away (the undo of a first use_analysis).
        std::optional<music::SongAnswers> answers;
        if (!value.is_null()) {
            auto parsed = music::SongAnswers::fromJson(value);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            answers = std::move(*parsed);
        }
        setSongAnalysis(std::move(answers));
        return {};
    }
    if (key == "timelineGroups") {
        // ADR-2900. Presentation only: installing it re-bakes nothing.
        if (value.is_null()) {
            timelineGroups_ = {};
        } else {
            auto parsed = seq::TimelineGroups::fromJson(value);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            timelineGroups_ = std::move(*parsed);
        }
        timelineGroupsUnread_ = nullptr;
        ++timelineGroupsRevision_;
        return {};
    }
    if (key == "palette") { // its values are the block's: toJson writes what the parameters hold
        params::Palette next;
        if (!value.is_null()) {
            auto parsed = params::Palette::fromJson(value);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            next = std::move(*parsed);
        }
        if (!palette_.empty()) {
            palette_.detach(params_);
        }
        palette_ = std::move(next);
        paletteReported_ = 0;
        if (!palette_.empty()) {
            palette_.attach(params_);
        }
        rebind();
        return {};
    }
    if (key == "performControls") {
        auto controls = params::performControlsFromJson(value);
        if (!controls) {
            return std::unexpected(controls.error());
        }
        performControls_ = std::move(*controls);
        return {};
    }
    if (key == "sequence") {
        if (value.is_null()) {
            if (hasSequence()) {
                clearSequence();
            }
            return {};
        }
        auto parsed = seq::Sequence::fromJson(value);
        if (!parsed) {
            return fail("project sequence: {}", parsed.error().message);
        }
        auto installed = setSequence(std::move(*parsed));
        return installed ? Result<void>{} : std::unexpected(installed.error());
    }
    return fail("'{}' is not a block of the project document that can be written here", key);
}

Result<void> Engine::applyProjectBlocks(const std::map<std::string, nlohmann::json>& blocks, BlockFiles files) {
    for (const auto& [key, value] : blocks) {
        if (auto r = checkProjectBlock(key, value, files); !r) {
            return fail("{}: {}", key, r.error().message);
        }
    }
    // Installed in the order the load installs them: the sequence last, after every parameter a bake can name.
    std::vector<std::string> order;
    for (const std::string_view key : kPatchableBlocks) {
        if (key == "sources") {
            // ADR-3186: the shader layers before the source rack, as the load installs them: a route the rack's
            // restore rebinds may target a layer's input.
            for (const std::string_view only : kSnapshotOnlyBlocks) {
                if (blocks.contains(std::string(only))) {
                    order.emplace_back(only);
                }
            }
        }
        if (blocks.contains(std::string(key))) {
            order.emplace_back(key);
        }
    }
    std::map<std::string, nlohmann::json> before;
    for (const std::string& key : order) {
        before[key] = projectBlock(key);
    }
    std::vector<std::string> done;
    for (const std::string& key : order) {
        done.push_back(key);
        if (auto r = applyProjectBlock(key, blocks.at(key), files); !r) {
            // Put every block this call touched back, the failing one included, in reverse.
            std::string undone;
            for (auto it = done.rbegin(); it != done.rend(); ++it) {
                if (auto back = applyProjectBlock(*it, before.at(*it), BlockFiles::AsRecorded); !back) {
                    undone += fmt::format(" ({} did not restore: {})", *it, back.error().message);
                }
            }
            return fail("{}: {}{}", key, r.error().message, undone);
        }
    }
    return {};
}


// ---- self-contained projects: import what lives outside, and the repairs AV Gen can make ---------------------------

namespace {

// `dir`/name for `source`, never over a file with other bytes: a taken name is reused when the bytes are the same,
// else the copy is <stem>-<n><ext>. `planned` holds the destinations this call has already chosen, with their hash.
std::filesystem::path chooseDestination(const std::filesystem::path& dir, const std::filesystem::path& source,
                                        const std::string& hash, std::map<std::filesystem::path, std::string>& planned,
                                        bool& existing) {
    std::error_code ec;
    existing = false;
    std::filesystem::path target = dir / source.filename();
    for (int n = 2;; ++n) {
        if (const auto it = planned.find(target); it != planned.end()) {
            if (it->second == hash) {
                existing = true;
                return target;
            }
        } else if (!std::filesystem::exists(target, ec)) {
            break;
        } else if (const auto there = sha256File(target); there && *there == hash) {
            existing = true;
            break;
        }
        target = dir / fmt::format("{}-{}{}", source.stem().string(), n, source.extension().string());
    }
    planned.emplace(target, hash);
    return target;
}

} // namespace

Result<Engine::LocalizeReport> Engine::localizeReferences(const std::vector<std::filesystem::path>& only,
                                                          const std::function<bool(const std::filesystem::path&)>& canRead,
                                                          const std::function<bool(const std::filesystem::path&)>& canWrite) {
    std::error_code ec;
    const std::filesystem::path folder =
        projectPath_.empty() ? std::filesystem::path{} : normalAbsolute(projectPath_).parent_path();
    if (folder.empty()) {
        return fail("this session has no project to import into");
    }
    const auto canon = [&](const std::filesystem::path& p) {
        return std::filesystem::weakly_canonical(p.is_relative() ? folder / p : p, ec);
    };
    std::set<std::filesystem::path> wanted;
    for (const auto& p : only) {
        wanted.insert(canon(p));
    }
    struct Source {
        std::filesystem::path file;
        std::string kind;
        std::string pointer;
    };
    std::vector<Source> sources;
    std::set<std::filesystem::path> seen;
    LocalizeReport report;
    const auto consider = [&](const std::string& kind, const std::string& pointer, const std::filesystem::path& file) {
        if (file.empty() || !std::filesystem::is_regular_file(file, ec)) {
            return; // missing: the report's unresolved[], not an import
        }
        const auto key = canon(file);
        if (!wanted.empty() && !wanted.contains(key)) {
            return;
        }
        if (api::classifyReference(folder, file).scope != api::ReferenceScope::External) {
            return; // under the project folder is inside the project (owner, 2026-12-14)
        }
        if (canRead && !canRead(file)) {
            report.skipped.push_back(normalAbsolute(file));
            return;
        }
        if (seen.insert(key).second) {
            sources.push_back({normalAbsolute(file), kind, pointer});
        }
    };
    if (sonic_ && !sonic_->notesPath.empty()) { // ADR-1020: the sonic block's MIDI notes file lives with the music
        consider("notes", "/sonic/notes", sonic_->notesPath);
    }
    for (const FileReference& r : fileReferences()) {
        if (r.kind == "audio" || r.kind == "audioClip" || r.kind == "stem") { // environment and shader layers: not imported
            consider(r.kind, r.pointer, r.file);
        }
    }
    if (sources.empty()) {
        return report;
    }
    std::map<std::filesystem::path, std::string> planned;
    std::map<std::filesystem::path, std::filesystem::path> mapping; // normalAbsolute(source) -> destination
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> toCopy;
    for (const Source& s : sources) {
        const auto hash = sha256File(s.file);
        if (!hash) {
            return fail("cannot read '{}': {}", s.file.string(), hash.error().message);
        }
        bool existing = false;
        const auto target = chooseDestination(folder / "audio", s.file, *hash, planned, existing);
        mapping[s.file] = target;
        if (!existing) {
            toCopy.emplace_back(s.file, target);
        }
        report.files.push_back({s.kind, s.pointer, s.file, target, !existing});
    }
    for (const auto& [from, to] : toCopy) { // each place, before the first is written
        if (canWrite && !canWrite(to)) {
            return fail("'{}' may not be written, so nothing was", to.string());
        }
    }
    for (const auto& [from, to] : toCopy) {
        std::filesystem::create_directories(to.parent_path(), ec);
        if (auto copied = api::copyFileAtomic(from, to); !copied) {
            for (const auto& made : report.created) {
                std::filesystem::remove(made, ec);
            }
            return fail("cannot copy '{}' into the project: {}", from.string(), copied.error().message);
        }
        report.created.push_back(to);
    }
    rewriteProjectFiles([&](const std::filesystem::path& p) -> std::optional<std::filesystem::path> {
        if (p.empty()) {
            return std::nullopt;
        }
        if (const auto it = mapping.find(normalAbsolute(p)); it != mapping.end()) {
            return it->second;
        }
        return std::nullopt;
    });
    log::info("localized {} file(s) into '{}'", report.files.size(), folder.string());
    return report;
}

std::vector<Engine::ProjectFix> Engine::projectFixes() const {
    std::vector<ProjectFix> out;
    if (projectPath_.empty()) {
        return out;
    }
    const auto dir = projectBlockDir();
    std::error_code ec;
    const std::vector<UnresolvedReference> broken = unresolvedReferences();
    if (!std::filesystem::is_directory(dir / "assets", ec) &&
        std::ranges::any_of(broken, [&](const UnresolvedReference& r) { return assets::inAssetsFolder(r.path, dir / "assets"); })) {
        out.push_back({"assets_folder", "assets_folder", "Create It", {}, "assets", "Creates the project's assets folder."});
    }
    // A reference to a missing file whose file is in the project folder now (the load relinks what it finds; this is
    // what turned up after, an import or a move).
    for (const UnresolvedReference& r : broken) {
        std::filesystem::path missing;
        nlohmann::json ref;
        if (r.kind == "stem" || r.kind == "audioClip") {
            for (const auto& [key, value] : kept_.files) {
                if (assetRefPath(value) == r.path) {
                    missing = key;
                    ref = value;
                }
            }
        } else if (r.kind == "audio" && kept_.audio && !kept_.audio->is_array()) {
            ref = *kept_.audio;
            missing = resolveFrom(r.path, kept_.dir);
        }
        const auto parsed = readAssetRef(ref.is_null() ? nlohmann::json(r.path) : ref);
        if (missing.empty() || !parsed) {
            continue;
        }
        if (const auto found = findRelinkCandidate(*parsed, missing, dir)) {
            out.push_back({"relink:" + r.kind + ":" + r.path, "relink", "Relink", {}, r.path,
                           "Points the reference at " + relativeTo(*found, dir) + "."});
        }
    }
    // The stem-set check's offered moves (ADR-3205). Stems that start together move together: one repair for the set.
    const auto warningWith = [](const std::vector<audio::StemDiagnostic>& list, std::string_view words) {
        for (const audio::StemDiagnostic& d : list) {
            if (d.severity == audio::StemSeverity::Warning && d.message.find(words) != std::string::npos) {
                return d.message;
            }
        }
        return std::string{};
    };
    if (stemSet_.sharedOffer) {
        if (std::string warning = warningWith(stemSet_.set, "the stems start together"); !warning.empty()) {
            out.push_back({"stem_offset:*", "stem_offset", "Set the Offsets", std::move(warning), "*",
                           fmt::format("Moves all {} stems by the same start, to line up with the mix.", stems_.size())});
        }
    }
    for (std::size_t i = 0; !stemSet_.sharedOffer && i < stems_.size(); ++i) {
        if (i >= stemSet_.offer.size() || !stemSet_.offer[i]) {
            continue; // aligned, unsure, or a stem of another song: no offered fix
        }
        std::string warning = warningWith(stems_[i].mix, "lines up with the mix");
        if (warning.empty()) {
            continue;
        }
        const double aligned = stems_[i].source.offsetSeconds + stemSet_.lagSeconds[i];
        out.push_back({"stem_offset:" + stems_[i].source.key, "stem_offset", "Set the Offset", std::move(warning),
                       stems_[i].source.key, fmt::format("Sets the offset to {:.4f} s.", aligned)});
    }
    return out;
}

Result<std::vector<std::string>> Engine::applyProjectFixes(const std::vector<std::string>& ids) {
    std::vector<std::string> done;
    const auto dir = projectBlockDir();
    for (const ProjectFix& fix : projectFixes()) {
        if (!ids.empty() && std::find(ids.begin(), ids.end(), fix.id) == ids.end()) {
            continue;
        }
        if (fix.kind == "assets_folder") {
            std::error_code ec;
            std::filesystem::create_directories(dir / "assets", ec);
            if (ec) {
                return fail("cannot create '{}': {}", (dir / "assets").string(), ec.message());
            }
        } else if (fix.kind == "stem_offset") {
            std::vector<audio::StemSource> list;
            for (std::size_t i = 0; i < stems_.size(); ++i) {
                list.push_back(stems_[i].source);
                if ((fix.target == "*" || stems_[i].source.key == fix.target) && i < stemSet_.lagSeconds.size()) {
                    list.back().offsetSeconds += stemSet_.lagSeconds[i];
                }
            }
            setStems(std::move(list));
        } else if (fix.kind == "relink") {
            // The block as the document has it, with the missing reference's path replaced, applied as a block so
            // the load's own reader decodes the file. One undoable edit: the blocks are what the edit capture holds.
            const std::string kind = fix.id.substr(7, fix.id.find(':', 7) - 7);
            if (kind == "stem") {
                nlohmann::json block = projectBlock("assets.stems");
                for (auto& item : block) {
                    const auto ref = readAssetRef(item["file"]);
                    if (ref && ref->path == fix.target) {
                        if (const auto found = findRelinkCandidate(*ref, resolveFrom(ref->path, dir), dir)) {
                            item["file"] = assetRefJson(*found, dir);
                        }
                    }
                }
                if (auto r = applyProjectBlock("assets.stems", block); !r) {
                    return std::unexpected(r.error());
                }
            } else if (kind == "audio" && kept_.audio && !kept_.audio->is_array()) {
                const auto ref = readAssetRef(*kept_.audio);
                const auto found = ref ? findRelinkCandidate(*ref, resolveFrom(ref->path, kept_.dir), dir) : std::nullopt;
                if (found) {
                    if (auto r = applyProjectBlock("assets.audio", nlohmann::json{{"audio", assetRefJson(*found, dir)}}); !r) {
                        return std::unexpected(r.error());
                    }
                }
            } else if (kind == "audioClip" && kept_.audio && kept_.audio->is_array()) {
                nlohmann::json list = *kept_.audio;
                for (auto& item : list) {
                    const auto ref = item.is_object() && item.contains("file") ? readAssetRef(item["file"]) : std::nullopt;
                    if (ref && ref->path == fix.target) {
                        if (const auto found = findRelinkCandidate(*ref, resolveFrom(ref->path, kept_.dir), dir)) {
                            item["file"] = assetRefJson(*found, dir);
                        }
                    }
                }
                if (auto r = applyProjectBlock("assets.audio", nlohmann::json{{"audioClips", list}}); !r) {
                    return std::unexpected(r.error());
                }
            }
        }
        done.push_back(fix.id);
    }
    return done;
}

// ---- ADR-3072: a project open prepared on a worker ---------------------------------------------------------------

bool backgroundOpenEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("AVGEN_BACKGROUND_OPEN");
        return env == nullptr || std::string_view(env) != "0";
    }();
    return enabled;
}

namespace {

// What the load will ask for, read from the document the way `installProjectDocument` reads it. Every helper here is
// the load's own (readAssetRef, resolveFrom, clipFromJson, stemFromJson); a reference the load would relink is not
// chased -- the load relinks it and does that part itself.
std::optional<std::filesystem::path> preparedAsset(const nlohmann::json& j, const std::filesystem::path& dir) {
    const auto ref = readAssetRef(j);
    if (!ref) {
        return std::nullopt;
    }
    std::filesystem::path path = resolveFrom(ref->path, dir);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || fence::refused(path)) {
        return std::nullopt;
    }
    return path;
}

// The song and its stems, as `setAudioClips`/`loadAudio`, `installAudio`, `refreshSonicTimbre` and `setStems` analyse
// them. Fills the analysis cache under the keys the load computes, and keeps the decoded files for
// `ClipSources::adopt`.
// What the audio and the scene threads each prepared, said from either thread.
struct PrepareNotes {
    std::mutex mutex;
    std::vector<std::string>& done;
    void operator()(std::string line) {
        const std::lock_guard lock(mutex);
        done.push_back(std::move(line));
    }
};

void prepareAudio(const nlohmann::json& doc, const std::filesystem::path& dir, const std::atomic<bool>& cancel,
                  const std::function<void(int)>& stage, audio::ClipSources& decoded, PrepareNotes& note) {
    const auto assets = doc.find("assets");
    if (assets == doc.end() || !assets->is_object()) {
        return;
    }
    std::vector<audio::AudioClip> clips;
    if (const auto list = assets->find("audioClips"); list != assets->end() && list->is_array()) {
        for (const auto& item : *list) {
            if (!item.is_object() || !item.contains("file")) {
                continue;
            }
            audio::AudioClip clip = clipFromJson(item);
            if (const auto file = preparedAsset(item["file"], dir)) {
                clip.file = *file;
                clips.push_back(std::move(clip));
            } else {
                return; // the load relinks or reports it; a partial arrangement would be another mix
            }
        }
    } else if (const auto audio = assets->find("audio"); audio != assets->end()) {
        if (const auto file = preparedAsset(*audio, dir)) {
            clips.push_back(audio::AudioClip{.file = *file});
        }
    }
    std::optional<audio::AudioFile> mix;
    if (!clips.empty()) {
        if (!decoded.sync(clips).empty() || cancel.load()) {
            return;
        }
        auto mixed = audio::mixArrangement(clips, decoded);
        if (!mixed || mixed->frameCount() == 0) {
            return;
        }
        mix = std::move(*mixed);
        // `installAudio`'s seeding of the beat grid from the arrangement's embedded tempo.
        const audio::AudioTempo tempo = audio::arrangementEmbeddedTempo(clips, decoded);
        analysis::BeatTrackerConfig beatConfig;
        if (tempo.available) {
            beatConfig.preferredBpm = static_cast<float>(tempo.bpm);
            beatConfig.priorWidthOctaves = audio::kSeededPriorWidthOctaves;
        }
        analysis::AnalyzerConfig config;
        config.sampleRate = mix->sampleRate();
        analysis::CachedTrack analysed =
            analysis::analyzeTrackCached(*mix, config, beatConfig, analysis::AnalysisCache::shared());
        note(analysed.hit ? "song (cached)" : "song");
        if (cancel.load()) {
            return;
        }
        // The timbre, when the project has a `sonic` block (`setSonic`, then `refreshSonicTimbre`).
        if (const auto block = doc.find("sonic"); block != doc.end() && !block->is_null()) {
            if (auto setup = sonic::SonicSetup::fromJson(*block, dir); setup && !analysed.track.empty()) {
                bool hit = false;
                static_cast<void>(sonic::analyzeTimbreCached(analysed.track, analysed.key, setup->timbreConfig,
                                                             analysis::AnalysisCache::shared(), &hit));
                note(hit ? "timbre (cached)" : "timbre");
            }
        }
    }
    if (cancel.load()) {
        return;
    }
    // The stems, at the rate `setStems` will analyse them at: the mix's (the engine's analyzer rate is the song's).
    const auto list = assets->find("stems");
    if (list == assets->end() || !list->is_array() || list->empty() || !mix) {
        return;
    }
    stage(2);
    audio::Feeds feeds;
    if (const auto block = doc.find("feeds"); block != doc.end()) {
        if (auto parsed = audio::Feeds::fromJson(*block)) {
            feeds = std::move(*parsed);
        }
    }
    std::vector<audio::StemSource> stems;
    std::vector<std::string> taken;
    for (const auto& item : *list) {
        if (!item.is_object() || !item.contains("file")) {
            continue;
        }
        audio::StemSource stem = stemFromJson(item, kQuiet);
        const auto file = preparedAsset(item["file"], dir);
        if (!file) {
            continue;
        }
        stem.file = *file;
        // `setStems`' keys: a key that is not valid or is taken is made from the label.
        if (stem.label.empty()) {
            stem.label = stem.key.empty() ? stem.file.stem().string() : stem.key;
        }
        if (!audio::validStemKey(stem.key) || std::find(taken.begin(), taken.end(), stem.key) != taken.end()) {
            stem.key = audio::makeStemKey(stem.label, taken);
        }
        taken.push_back(stem.key);
        stems.push_back(std::move(stem));
    }
    std::vector<std::thread> workers;
    std::atomic<int> analysed{0};
    std::atomic<int> cached{0};
    workers.reserve(stems.size());
    for (const audio::StemSource& stem : stems) {
        workers.emplace_back([&, stem, rate = mix->sampleRate()] {
            if (cancel.load()) {
                return;
            }
            analysis::StemAnalysisConfig config;
            config.analyzer.sampleRate = rate;
            config.hits = feeds.feedsResponse(stem.key) || feeds.feedsResponse(audio::roleFeedKey(stem.role));
            config.gainDb = stem.gainDb;
            audio::StemFileFacts facts;
            bool hit = false;
            if (analysis::analyzeStemFileCached(stem.file, config, facts, analysis::AnalysisCache::shared(), &hit)) {
                analysed.fetch_add(1);
                cached.fetch_add(hit ? 1 : 0);
            }
        });
    }
    for (std::thread& w : workers) {
        w.join();
    }
    note(fmt::format("{} stem(s) ({} cached)", analysed.load(), cached.load()));
}

// The scene, as `loadComposition` and `installComposition` load it: the composition file (its glTF nodes' scenes)
// and the composition attached once, which loads the procedural nodes' mesh assets and images and fills the
// procedural and LOD memos. Into a registry of the worker's own, with the base directory the load gives the engine's.
std::unique_ptr<assets::AssetRegistry> prepareScene(const nlohmann::json& doc, const std::filesystem::path& dir,
                                                   const std::atomic<bool>& cancel, PrepareNotes& note) {
    const auto assets = doc.find("assets");
    if (assets == doc.end() || !assets->is_object()) {
        return nullptr;
    }
    const auto scene = assets->find("scene");
    if (scene == assets->end() || !scene->is_object() || scene->value("kind", std::string("orb")) != "composition") {
        return nullptr;
    }
    std::unique_ptr<scene::Composition> comp;
    auto registry = std::make_unique<assets::AssetRegistry>();
    if (scene->contains("path")) {
        const auto file = preparedAsset((*scene)["path"], dir);
        if (!file) {
            return nullptr;
        }
        const auto path = std::filesystem::absolute(*file).lexically_normal();
        registry->setBaseDirectory(path.parent_path());
        auto loaded = scene::Composition::loadFile(path, *registry, doc.value("sceneNodes", nlohmann::json()));
        if (!loaded) {
            return nullptr;
        }
        comp = std::move(*loaded);
    } else if (scene->contains("inline")) {
        registry->setBaseDirectory(scene->contains("base") && (*scene)["base"].is_string()
                                       ? std::filesystem::path((*scene)["base"].get<std::string>())
                                       : dir);
        auto built = scene::Composition::fromJson((*scene)["inline"], *registry);
        if (!built) {
            return nullptr;
        }
        comp = std::move(*built);
    } else {
        return nullptr;
    }
    if (cancel.load()) {
        return nullptr;
    }
    params::ParameterSet params;
    params::Modulator modulator;
    comp->attach(params, modulator);
    comp.reset(); // before the registry: the composition holds a reference to it
    note(fmt::format("scene ({} glTF scene(s), {} image(s))", registry->sceneCount(), registry->imageCount()));
    return registry;
}

} // namespace

PreparedProject prepareProject(const std::filesystem::path& path, const std::atomic<bool>& cancel,
                               const std::function<void(const PrepareProgress&)>& progress) {
    static constexpr std::array<std::string_view, 3> kStages{"Reading the project", "Preparing the scene and the song",
                                                             "Preparing the stems"};
    const auto started = std::chrono::steady_clock::now();
    PreparedProject out;
    out.path = path;
    std::mutex stageMutex;
    int reached = -1;
    const auto stage = [&](int index) {
        const std::lock_guard lock(stageMutex);
        if (index <= reached || !progress) {
            return;
        }
        reached = index;
        progress(PrepareProgress{.stage = std::string(kStages[static_cast<std::size_t>(index)]),
                                 .index = index,
                                 .count = static_cast<int>(kStages.size())});
    };
    try {
        stage(0);
        // ADR-3068's slot: the document the open already read, shared, never copied into what this returns.
        nlohmann::json doc;
        {
            const auto read = readJsonFile(path);
            if (!read || read->is_discarded() || !read->is_object() ||
                read->value("format", std::string()) != params::kProjectFormatName) {
                return out; // not a project the load would open; it says why itself
            }
            doc = *read;
        }
        out.project = true;
        auto migrated = params::migrateProject(doc);
        if (!migrated) {
            return out;
        }
        const auto dir = std::filesystem::absolute(path).parent_path();
        out.arrival = arrival::of(path, doc); // ADR-3500: up before anything the project names is read
        if (out.arrival) {
            static_cast<void>(arrival::hold(doc, *out.arrival));
        }
        PrepareNotes note{.done = out.done};
        stage(1);
        // The audio on a thread of its own, beside the scene: they share nothing but the read-only document and
        // thread-safe caches, and each writes only its own product.
        std::thread audio([&] {
            try {
                prepareAudio(doc, dir, cancel, stage, out.clips, note);
            } catch (const std::exception& e) {
                log::info("background open: the audio was not prepared ({})", e.what());
            }
        });
        if (!cancel.load()) {
            try {
                out.registry = prepareScene(doc, dir, cancel, note);
            } catch (const std::exception& e) {
                log::info("background open: the scene was not prepared ({})", e.what());
            }
        }
        audio.join();
    } catch (const std::exception& e) {
        log::info("background open: '{}' was not prepared ({})", path.filename().string(), e.what());
    }
    out.cancelled = cancel.load();
    out.millis = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return out;
}

void Engine::adoptPrepared(PreparedProject&& prepared) {
    arrivedAhead_.emplace(prepared.path, std::move(prepared.arrival)); // null too: it was asked, and is the person's own
    const std::size_t assets = prepared.registry ? registry_.adopt(*prepared.registry) : 0;
    const std::size_t files = clipSources_.adopt(std::move(prepared.clips));
    log::info("background open: '{}' prepared on a worker in {:.0f} ms ({}); {} asset(s) and {} audio file(s) adopted",
              prepared.path.filename().string(), prepared.millis,
              prepared.done.empty() ? std::string("nothing") : fmt::format("{}", fmt::join(prepared.done, ", ")),
              assets, files);
}

ProjectPrepare::ProjectPrepare(std::filesystem::path path) : path_(std::move(path)) {
    thread_ = std::thread([this] {
        PreparedProject prepared = prepareProject(path_, cancel_, [this](const PrepareProgress& at) {
            const std::lock_guard lock(mutex_);
            progress_ = at;
        });
        {
            const std::lock_guard lock(mutex_);
            result_ = std::move(prepared);
        }
        finished_.store(true, std::memory_order_release);
    });
}

ProjectPrepare::~ProjectPrepare() {
    cancel_.store(true);
    if (thread_.joinable()) {
        thread_.join();
    }
}

bool ProjectPrepare::project() const {
    const std::lock_guard lock(mutex_);
    return finished() && result_.project;
}

PrepareProgress ProjectPrepare::progress() const {
    const std::lock_guard lock(mutex_);
    return progress_;
}

PreparedProject ProjectPrepare::take() {
    if (!finished()) {
        return {};
    }
    const std::lock_guard lock(mutex_);
    if (taken_) {
        return {};
    }
    taken_ = true;
    return std::move(result_);
}

} // namespace avgen::app
