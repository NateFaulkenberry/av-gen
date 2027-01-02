// ADR-3278: Save As. Decide, prepare, prove, swap, move over -- in that order.
//
//   1. decide    every file the project and its scene name gets a place in the new project; nothing is written;
//   2. prepare   the copies and the new scene are written into a hidden folder beside the target, laid out as they will be;
//   3. prove     that scene is opened from there;
//   4. swap      each file is renamed into place, the project file last; a file that was there is kept until the end;
//   5. move over the session is pointed at the new files.
//
// Up to (4) nothing anybody can see has changed. After it, a failure puts back the files and the session.
//
// An exported bundle is the same, and always puts the session back: it is a Save As that nobody moves into.

#include "app/project_package.hpp"
#include "app/engine.hpp"
#include "take/take_format.hpp"

#include "api/asset_root.hpp"
#include "api/copy_place.hpp"
#include "api/open_for_write.hpp"
#include "assets/asset_notes.hpp"
#include "assets/asset_probe.hpp"
#include "comp/picture_layer.hpp"
#include "core/file_fence.hpp"
#include "core/log.hpp"
#include "graph/graph.hpp"
#include "params/serialization.hpp"
#include "scene/composition.hpp"
#include "scene/scene_files.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <set>

#include <fcntl.h>
#include <unistd.h>

namespace avgen::app {

namespace fs = std::filesystem;
using nlohmann::json;
using Failure = Engine::SaveAsFailure;
using api::occupied;
using api::sameBytes;

namespace {

fs::path realPath(const fs::path& p) {
    std::error_code ec;
    auto out = fs::weakly_canonical(p, ec);
    if (ec) {
        out = fs::absolute(p, ec).lexically_normal();
    }
    return out;
}

std::optional<fs::path> below(const fs::path& file, const fs::path& dir) {
    if (dir.empty()) {
        return std::nullopt;
    }
    const auto rel = file.lexically_relative(dir);
    if (rel.empty() || *rel.begin() == ".." || rel == ".") {
        return std::nullopt;
    }
    return rel;
}

bool isFile(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec) && !fence::refused(p); // ADR-3500: one that was left out is not copied either
}

std::string readAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// The files a model names, as paths relative to its folder. Nothing for one that cannot be read.
std::vector<fs::path> modelFiles(const fs::path& model) {
    std::vector<fs::path> out;
    const auto doc = assets::readGltfDocument(model);
    if (!doc) {
        return out;
    }
    for (const char* list : {"buffers", "images"}) {
        const auto it = doc->find(list);
        if (it == doc->end() || !it->is_array()) {
            continue;
        }
        for (const json& item : *it) {
            if (!item.is_object() || !item.contains("uri") || !item["uri"].is_string()) {
                continue;
            }
            const std::string uri = item["uri"].get<std::string>();
            if (uri.starts_with("data:")) {
                continue;
            }
            std::string decoded;
            for (std::size_t i = 0; i < uri.size(); ++i) {
                if (uri[i] == '%' && i + 2 < uri.size() && std::isxdigit(static_cast<unsigned char>(uri[i + 1])) &&
                    std::isxdigit(static_cast<unsigned char>(uri[i + 2]))) {
                    decoded.push_back(static_cast<char>(std::stoi(uri.substr(i + 1, 2), nullptr, 16)));
                    i += 2;
                } else {
                    decoded.push_back(uri[i]);
                }
            }
            const auto rel = fs::path(decoded).lexically_normal();
            if (!rel.empty() && std::find(out.begin(), out.end(), rel) == out.end() &&
                fence::admitFrom(model, model.parent_path() / rel)) {
                out.push_back(rel);
            }
        }
    }
    return out;
}

// A scattered layer's variation is seeded from its asset's name. Where a rewriting gave the file another name, the
// layer keeps the one it had, so the copy looks as the original does.
void keepVariationNames(const json& before, json& after) {
    if (before.is_object() && after.is_object()) {
        for (const auto& [key, value] : before.items()) {
            const auto it = after.find(key);
            if (it == after.end()) {
                continue;
            }
            if (key == "scatter" && value.is_array() && it->is_array() && value.size() == it->size()) {
                for (std::size_t i = 0; i < value.size(); ++i) {
                    const json& was = value[i];
                    json& now = (*it)[i];
                    if (was.is_object() && now.is_object() && was.contains("asset") && now.contains("asset") &&
                        was["asset"] != now["asset"] && !now.contains("variationAsset")) {
                        now["variationAsset"] = was["asset"];
                    }
                }
            }
            keepVariationNames(value, *it);
        }
    } else if (before.is_array() && after.is_array()) {
        for (std::size_t i = 0; i < std::min(before.size(), after.size()); ++i) {
            keepVariationNames(before[i], after[i]);
        }
    }
}

// ---- 1. decide ---------------------------------------------------------------------------------------------------

struct Plan {
    struct File {
        fs::path from;
        fs::path to;
        std::optional<std::string> text; // a document whose references change is written, not copied
    };
    fs::path from;   // the old project's folder; empty when the session has none, or it is the same folder
    fs::path to;     // the new project's folder
    bool copies = true;  // false: every file stays where it is and only its name in the scene changes
    bool notes = true; // what is noted about a file goes with it
    std::function<bool(const fs::path&)> canRead;
    const assets::AssetRegistry* registry = nullptr;

    std::map<fs::path, fs::path> placed; // canonical source -> its place
    std::map<fs::path, std::size_t> fileAt; // place -> index in `files`
    std::vector<File> files;
    std::vector<fs::path> inPlace; // already in the new project's folder; the proof needs them too
    std::set<fs::path> walked;     // sources whose own references have been handled
    std::vector<std::pair<fs::path, fs::path>> models; // each model that is copied or in place already, and its place
    std::vector<fs::path> missing;
    std::set<fs::path> modelsLack; // those of `missing` that a model names, and is loaded without
    std::vector<fs::path> skipped;

    void add(const fs::path& source, const fs::path& dest) {
        placed.emplace(source, dest);
        if (fileAt.emplace(dest, files.size()).second) {
            files.push_back({source, dest, std::nullopt});
        }
    }

    // The place of `file` in the new project, or its own path when it stays where it is.
    fs::path place(const fs::path& file, scene::SceneFileRef::Body body, const fs::path& importFolder, int depth) {
        using Body = scene::SceneFileRef::Body;
        const fs::path source = realPath(file);
        if (const auto it = placed.find(source); it != placed.end()) {
            follow(source, it->second, body, depth);
            return it->second;
        }
        const auto inOld = from.empty() ? std::nullopt : below(source, from);
        if (!isFile(source)) {
            // Without an extension it may be a library's name for a thing rather than a file.
            if (source.has_extension() && std::find(missing.begin(), missing.end(), source) == missing.end()) {
                missing.push_back(source);
            }
            return inOld ? to / *inOld : source;
        }
        if (!copies) {
            placed.emplace(source, source);
            return source;
        }
        if (canRead && !canRead(file)) {
            if (std::find(skipped.begin(), skipped.end(), file) == skipped.end()) {
                skipped.push_back(file);
            }
            return source;
        }
        // A project kept in a folder of the old project's is still its own folder.
        const bool toInsideFrom = !from.empty() && below(to, from).has_value();
        if (below(source, to) && (!inOld || toInsideFrom)) {
            placed.emplace(source, source);
            inPlace.push_back(source);
            follow(source, source, body, depth);
            return source;
        }
        std::vector<fs::path> beside;
        bool mirrors = inOld.has_value(); // it keeps its place in the project's folder
        if (body == Body::Model) {
            for (const auto& rel : modelFiles(source)) {
                const fs::path side = (source.parent_path() / rel).lexically_normal();
                if (rel.is_absolute() || !isFile(side)) {
                    continue;
                }
                mirrors = mirrors && below(side, from);
                beside.push_back(rel);
            }
        }
        fs::path dest;
        if (mirrors) {
            dest = to / *inOld;
        } else if (const auto shared = body == Body::Model ? folderShared(source, beside) : std::nullopt; shared) {
            dest = *shared;
        } else {
            dest = api::placeForCopy(to / importFolder, source, std::move(beside), [&](const fs::path& at) {
                const auto it = fileAt.find(at);
                return it != fileAt.end() ? files[it->second].from : fs::path{};
            });
        }
        add(source, dest);
        // What is recorded about a file goes where the file goes.
        if (const fs::path note = assets::notesFileOf(source); notes && isFile(note) && (!canRead || canRead(note))) {
            add(note, assets::notesFileOf(dest));
        }
        follow(source, dest, body, depth);
        return dest;
    }

    // The place beside an already placed model from the same folder that names one of the same files, where everything
    // `source` names fits: the file they share is then written, and loaded, once. Empty when there is none.
    [[nodiscard]] std::optional<fs::path> folderShared(const fs::path& source, const std::vector<fs::path>& beside) const {
        const auto fits = [&](const fs::path& file, const fs::path& at) {
            if (const auto it = fileAt.find(at); it != fileAt.end()) {
                return api::sameBytes(files[it->second].from, file);
            }
            return !api::occupied(at) || api::sameBytes(file, at);
        };
        for (const auto& [other, at] : models) {
            if (other.parent_path() != source.parent_path() || below(at, to / "assets" / "models") == std::nullopt) {
                continue;
            }
            const auto theirs = modelFiles(other);
            if (std::none_of(beside.begin(), beside.end(), [&](const fs::path& rel) {
                    return std::find(theirs.begin(), theirs.end(), rel) != theirs.end();
                })) {
                continue;
            }
            const fs::path dest = at.parent_path() / source.filename();
            if (fits(source, dest) && std::all_of(beside.begin(), beside.end(), [&](const fs::path& rel) {
                    const fs::path side = (dest.parent_path() / rel).lexically_normal();
                    return below(side, to).has_value() && fits((source.parent_path() / rel).lexically_normal(), side);
                })) {
                return dest;
            }
        }
        return std::nullopt;
    }

    // What `source` names comes too, and `source` is written again when a name in it changes.
    void follow(const fs::path& source, const fs::path& dest, scene::SceneFileRef::Body body, int depth) {
        using Body = scene::SceneFileRef::Body;
        if (body == Body::Plain || depth > scene::Composition::kMaxNestingDepth || !walked.insert(source).second) {
            return;
        }
        if (body == Body::Model) {
            models.emplace_back(source, dest);
            for (const auto& rel : modelFiles(source)) {
                const auto side = realPath(source.parent_path() / rel);
                if (rel.is_absolute()) {
                    continue; // it finds that file from anywhere
                }
                if (!isFile(side)) {
                    modelsLack.insert(side);
                    if (std::find(missing.begin(), missing.end(), side) == missing.end()) {
                        missing.push_back(side);
                    }
                    continue;
                }
                // Each model looks for a file from its own folder, so two that share one both bring it.
                const auto at = (dest.parent_path() / rel).lexically_normal();
                if (!below(at, to) || (canRead && !canRead(side))) {
                    continue; // it stays where it is; what a copy would be without stops the save
                }
                if (at == side) {
                    placed.emplace(side, side);
                    inPlace.push_back(side);
                } else {
                    add(side, at);
                }
            }
            return;
        }
        json doc = json::parse(readAll(source), nullptr, false);
        if (!doc.is_object()) {
            return; // the proof says what is wrong with it
        }
        const json before = doc;
        if (body == Body::Scene) {
            rewriteScene(doc, source.parent_path(), dest.parent_path(), depth + 1);
        } else {
            const auto visit = [&](const scene::SceneFileRef& ref) {
                rewrite(ref, source.parent_path(), dest.parent_path(), depth + 1);
            };
            if (body == Body::Graph) {
                scene::forEachGraphFile(doc, visit);
            } else if (body == Body::Material) {
                scene::forEachMaterialFile(doc, visit);
            } else {
                scene::forEachAssetListFile(doc, visit);
            }
        }
        if (doc == before) {
            return;
        }
        if (const auto it = fileAt.find(dest); it != fileAt.end()) {
            files[it->second].text = doc.dump(2) + "\n";
        }
    }

    void rewriteScene(json& doc, const fs::path& oldFolder, const fs::path& newFolder, int depth) {
        const json before = doc;
        scene::forEachSceneFile(doc, oldFolder,
                                [&](const scene::SceneFileRef& ref) { rewrite(ref, oldFolder, newFolder, depth); });
        keepVariationNames(before, doc);
    }

    void rewrite(const scene::SceneFileRef& ref, const fs::path& oldFolder, const fs::path& newFolder, int depth) {
        using Base = scene::SceneFileRef::Base;
        const std::string written = ref.value.get<std::string>();
        const fs::path path(written);
        const bool id = written.starts_with("asset://");
        fs::path source = ref.base == Base::Registry || id ? registry->resolve(path)
                          : path.is_absolute()             ? path
                                                           : oldFolder / path;
        if (written.starts_with("asset://builtin/")) {
            return;
        }
        if (ref.body == scene::SceneFileRef::Body::Graph) {
            // A graph read from a file is in the scene's document afterwards, and what it names is still beside that file.
            // A name found in neither place is the graph library's, which is found the same way from anywhere.
            for (const fs::path& at : {source, fs::path(source.string() + ".graph.json"), graph::sourceDirectory() / path,
                                       fs::path((graph::sourceDirectory() / path).string() + ".graph.json")}) {
                if (isFile(at)) {
                    source = at;
                    break;
                }
            }
            if (!isFile(source)) {
                return;
            }
        }
        const fs::path dest = place(source, ref.body, fs::path("assets") / ref.kind, depth);
        const fs::path& base = ref.base == Base::Registry ? to : newFolder;
        const auto inAssets = below(dest, to / "assets");
        if ((ref.nodeAsset || id) && inAssets && ref.base == Base::Registry) {
            ref.value = "asset://project/" + inAssets->generic_string();
        } else if (!id && !path.is_absolute() && (base / path).lexically_normal() == dest) {
            return; // it says the same thing from the new place
        } else if (below(dest, to) || !copies) {
            ref.value = dest.lexically_relative(base).generic_string();
        } else {
            ref.value = dest.generic_string();
        }
    }
};

// Every text in a document with the text that took its place in the rewritten one: a rewriting changes no other part. A `_`
// key is somebody's note.
void eachText(const json& before, const json& after, const std::function<void(const std::string&, const std::string&)>& visit) {
    if (before.is_string() && after.is_string()) {
        visit(before.get_ref<const std::string&>(), after.get_ref<const std::string&>());
    } else if (before.is_object() && after.is_object()) {
        for (const auto& [key, value] : before.items()) {
            if (const auto it = after.find(key); it != after.end() && !key.starts_with('_')) {
                eachText(value, *it, visit);
            }
        }
    } else if (before.is_array() && after.is_array()) {
        for (std::size_t i = 0; i < std::min(before.size(), after.size()); ++i) {
            eachText(before[i], after[i], visit);
        }
    }
}

// For a scene that cannot be read again: what it is to write for each file name it holds. `held` are the names it writes in
// place of its own already.
scene::SceneFileNames namesFrom(json before, json after, const fs::path& oldFolder, const fs::path& newFolder, scene::SceneFileNames held,
                                const std::function<bool(const scene::SceneFileRef&)>& only = {}) {
    using Name = std::pair<scene::SceneFileRef::Base, std::string>;
    const auto namesOf = [&only](json& scene, const fs::path& folder) {
        std::vector<Name> names;
        scene::forEachSceneFile(scene, folder, [&](const scene::SceneFileRef& ref) {
            if (!only || only(ref)) {
                names.emplace_back(ref.base, ref.value.get<std::string>());
            }
        });
        return names;
    };
    const auto was = namesOf(before, oldFolder);
    const auto now = namesOf(after, newFolder);
    std::map<Name, std::string> step;
    for (std::size_t i = 0; i < std::min(was.size(), now.size()); ++i) {
        step.emplace(was[i], now[i].second);
    }
    for (auto& [own, written] : held.names) {
        if (const auto it = step.find({own.first, written}); it != step.end()) {
            written = it->second;
        }
    }
    if (held.names.empty()) {
        held.folder = oldFolder;
    }
    held.names.insert(step.begin(), step.end());
    return held;
}

// What the things in a document are called: a node is often called after the file it came from.
void eachName(const json& doc, std::set<std::string>& names) {
    if (doc.is_object()) {
        if (const auto it = doc.find("name"); it != doc.end() && it->is_string()) {
            names.insert(it->get<std::string>());
        }
    }
    if (doc.is_structured()) {
        for (const json& child : doc) {
            eachName(child, names);
        }
    }
}

// Whether a text can be the name of a file: a name with an extension. Prose and a library's name for a thing are not.
bool mayBeFile(const std::string& text) {
    return !text.empty() && text.size() < 1024 && text.find('\n') == std::string::npos && !text.starts_with("asset://builtin/") &&
           fs::path(text).has_extension();
}

// ---- 2 and 4. the hidden folder, and the swap -----------------------------------------------------------------------

class Swap {
public:
    explicit Swap(fs::path target) : target_(std::move(target)) {}
    Swap(const Swap&) = delete;
    Swap& operator=(const Swap&) = delete;
    // Not finished: everything goes back. A process that stops here instead leaves `folder()`, with every file that was
    // replaced under `replaced/`.
    ~Swap() {
        if (!finished_) {
            undo();
        }
        std::error_code ec;
        if (!stage_.empty()) {
            fs::remove_all(stage_, ec);
        }
        if (!finished_) {
            for (auto it = made_.rbegin(); it != made_.rend(); ++it) {
                fs::remove(*it, ec); // only when empty
            }
        }
    }

    Result<void> open(const std::string& stem) {
        if (auto r = makeFolders(target_); !r) {
            return r;
        }
        const std::string pattern = (target_ / fmt::format(".{}.saving-XXXXXX", stem)).string();
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        if (::mkdtemp(name.data()) == nullptr) {
            return fail("cannot write in '{}': {}", target_.string(), std::strerror(errno));
        }
        stage_ = name.data();
        return {};
    }

    [[nodiscard]] const fs::path& folder() const { return stage_; }
    [[nodiscard]] fs::path staged(const fs::path& dest) const { return stage_ / "new" / dest.lexically_relative(target_); }

    Result<void> copy(const fs::path& from, const fs::path& dest) {
        std::error_code ec;
        fs::create_directories(staged(dest).parent_path(), ec);
        return api::copyFileAtomic(from, staged(dest));
    }
    Result<void> write(const fs::path& dest, const std::string& text) {
        std::error_code ec;
        fs::create_directories(staged(dest).parent_path(), ec);
        return api::writeFileAtomic(staged(dest), text);
    }
    // A file that is in the new project already, seen from the hidden folder too.
    Result<void> show(const fs::path& file) {
        std::error_code ec;
        const auto at = staged(file);
        if (fs::exists(at, ec)) {
            return {};
        }
        fs::create_directories(at.parent_path(), ec);
        fs::create_hard_link(file, at, ec);
        return ec ? api::copyFileAtomic(file, at) : Result<void>{};
    }

    // `dest` becomes the file prepared for it. What was there is kept in the hidden folder.
    Result<void> put(const fs::path& dest) {
        if (auto r = makeFolders(dest.parent_path()); !r) {
            return r;
        }
        std::error_code ec;
        Done done{dest, {}};
        if (occupied(dest)) {
            done.kept = stage_ / "replaced" / dest.lexically_relative(target_);
            fs::create_directories(done.kept.parent_path(), ec);
            // A second name for the old file first, so there is no moment without one. A link has no second name.
            if (!fs::is_symlink(fs::symlink_status(dest, ec))) {
                fs::create_hard_link(dest, done.kept, ec);
            } else {
                fs::rename(dest, done.kept, ec);
            }
            if (ec) {
                ec.clear();
                fs::rename(dest, done.kept, ec);
            }
            if (ec) {
                return fail("cannot replace '{}': {}", dest.string(), ec.message());
            }
            replaced_ = true;
            sync(staged(dest));
        }
        done_.push_back(done);
        fs::rename(staged(dest), dest, ec);
        if (ec) {
            return fail("cannot write '{}': {}", dest.string(), ec.message());
        }
        return {};
    }

    void finish() {
        if (replaced_) { // the new files are on the disk before the old ones go
            if (const int fd = ::open(target_.c_str(), O_RDONLY); fd >= 0) {
#ifdef F_FULLFSYNC
                ::fcntl(fd, F_FULLFSYNC);
#else
                ::fsync(fd);
#endif
                ::close(fd);
            }
        }
        finished_ = true;
    }

private:
    struct Done {
        fs::path dest;
        fs::path kept; // empty: nothing was there
    };

    static void sync(const fs::path& file) {
        if (const int fd = ::open(file.c_str(), O_RDONLY); fd >= 0) {
            ::fsync(fd);
            ::close(fd);
        }
    }

    Result<void> makeFolders(const fs::path& dir) {
        std::vector<fs::path> need;
        std::error_code ec;
        for (fs::path at = dir; !at.empty() && !fs::exists(at, ec); at = at.parent_path()) {
            need.push_back(at);
        }
        for (auto it = need.rbegin(); it != need.rend(); ++it) {
            if (!fs::create_directory(*it, ec) || ec) {
                return fail("cannot make the folder '{}': {}", it->string(), ec ? ec.message() : std::string("something is in its place"));
            }
            made_.push_back(*it);
        }
        return {};
    }

    void undo() {
        std::error_code ec;
        for (auto it = done_.rbegin(); it != done_.rend(); ++it) {
            if (!it->kept.empty()) {
                fs::rename(it->kept, it->dest, ec);
                if (ec) {
                    log::error("save as: '{}' was not put back: {}; it is kept at '{}'", it->dest.string(), ec.message(),
                               it->kept.string());
                    stage_.clear(); // and stays there
                }
            } else {
                fs::remove(it->dest, ec);
            }
        }
        done_.clear();
    }

    fs::path target_;
    fs::path stage_;
    std::vector<fs::path> made_;
    std::vector<Done> done_;
    bool replaced_ = false;
    bool finished_ = false;
};

} // namespace

// ---- 5. the session, to go back to ----------------------------------------------------------------------------------

namespace {
std::vector<comp::PictureLayer*> pictureLayers(const comp::LayerStack& layers) {
    std::vector<comp::PictureLayer*> out;
    for (const auto& layer : layers.layers()) {
        if (auto* picture = dynamic_cast<comp::PictureLayer*>(layer.get())) out.push_back(picture);
    }
    return out;
}
} // namespace

struct Engine::SessionFiles {
    fs::path project;
    fs::path composition;
    fs::path model;
    fs::path environment;
    fs::path audio;
    std::vector<fs::path> clips;
    std::vector<fs::path> stems;
    std::vector<fs::path> shaders;
    std::vector<fs::path> pictures; // of the picture layers, in the order of the layers
    fs::path notes;
    fs::path registryBase;
    struct NodeNames {
        fs::path asset;
        std::string source;
        std::vector<std::string> layers;
        std::vector<std::string> variations; // each layer's `variationAsset`
    };
    std::vector<NodeNames> nodes;
    fs::path rig;
    fs::path sceneEnvironment;
    std::vector<MovedScene> moved;
    KeptReferences kept;
    SceneDocumentEdit sceneEdit;
    params::ParameterBasis basis;
    json baseline;
    bool baselineValid = false;
    ProjectRevisions revisions;
    fs::path graphs;
    fs::path graphOwn; // ADR-3356: the open graph's own folder (it belongs to the graph)
    scene::SceneFileNames fileNames;
    json scene; // the composition's document and its parameters' values: for a session that was rebuilt
    json overrides;
};

Engine::SessionFiles Engine::sessionFiles() {
    SessionFiles s;
    s.project = projectPath_;
    s.composition = compositionPath_;
    if (const auto* gltf = gltfScene()) s.model = gltf->path();
    s.environment = environmentPath_;
    s.audio = audioPath_;
    for (const auto& clip : audioClips_) s.clips.push_back(clip.file);
    for (const auto& stem : stems_) s.stems.push_back(stem.source.file);
    for (const auto& layer : shaderLayers_.layers()) s.shaders.push_back(layer->path);
    if (sonic_) s.notes = sonic_->notesPath;
    s.registryBase = registry_.baseDirectory();
    s.kept = kept_;
    s.moved = movedScenes_;
    s.sceneEdit = sceneEdit_;
    s.basis = parameterBasis_;
    for (const comp::PictureLayer* p : pictureLayers(layers_)) s.pictures.push_back(p->file());
    s.baseline = projectBaseline_;
    s.baselineValid = projectBaselineValid_;
    s.revisions = revisions_;
    s.graphs = graph::sourceDirectory();
    if (scene::Composition* comp = composition()) {
        if (const graph::Graph* g = comp->graph()) {
            s.graphOwn = g->sourceDir;
        }
        for (const auto& node : comp->nodes()) {
            SessionFiles::NodeNames names{node->asset, node->procedural.source.asset, {}};
            for (const world::ScatterLayer& layer : node->ecology.layers) {
                names.layers.push_back(layer.asset);
                names.variations.push_back(layer.variationAsset);
            }
            s.nodes.push_back(std::move(names));
        }
        s.rig = comp->lightRigPath();
        s.fileNames = comp->fileNames();
        s.sceneEnvironment = comp->environmentMap();
        const params::RunWrites::Authored run(runWrites_, params_);
        s.scene = comp->toJson();
        const scene::Composition::AuthoredValues authored(*comp);
        s.overrides = params::overrideParameters(params_, parameterBasis_);
    }
    return s;
}

// The routes are the project's: they keep the state they run in, and are bound to the parameters of the scene that was read.
// The characters go back to where they stood: the piece may be playing.
Result<void> Engine::rebuildScene(const json& document, const json& overrides) {
    std::vector<params::ModRoute> routes = modulator_.routes();
    const scene::SceneController* was = controller_.get();
    auto read = setCompositionJson(document);
    if (read) {
        const json values{{"format", params::kProjectFormatName}, {"version", params::kProjectFormatVersion}, {"parameters", overrides}};
        read = params::loadProject(values, params_, modulator_, nullptr, nullptr);
    }
    if (controller_.get() != was) {
        for (params::ModRoute& route : routes) {
            route.targetParam = nullptr;
        }
        modulator_.routes() = std::move(routes);
        rebind();
        settleRereadScene();
    }
    return read;
}

void Engine::restoreSessionFiles(SessionFiles&& s, bool rebuilt) {
    registry_.setBaseDirectory(s.registryBase);
    if (rebuilt) {
        if (auto r = rebuildScene(s.scene, s.overrides); !r) {
            log::error("save as: the open scene could not be read again: {}", r.error().message);
        }
    }
    if (scene::Composition* comp = composition(); comp != nullptr && comp->nodes().size() == s.nodes.size()) {
        for (std::size_t i = 0; i < s.nodes.size(); ++i) {
            scene::CompositionNode& node = *comp->nodes()[i];
            node.asset = s.nodes[i].asset;
            node.procedural.source.asset = s.nodes[i].source;
            for (std::size_t k = 0; k < std::min(node.ecology.layers.size(), s.nodes[i].layers.size()); ++k) {
                node.ecology.layers[k].asset = s.nodes[i].layers[k];
                node.ecology.layers[k].variationAsset = s.nodes[i].variations[k];
            }
        }
        if (!s.rig.empty()) comp->rebaseLightRigPath(s.rig);
        comp->setEnvironmentMap(s.sceneEnvironment);
        comp->setFileNames(std::move(s.fileNames));
    }
    projectPath_ = std::move(s.project);
    compositionPath_ = std::move(s.composition);
    if (auto* gltf = gltfScene()) gltf->setPath(std::move(s.model));
    environmentPath_ = std::move(s.environment);
    audioPath_ = std::move(s.audio);
    for (std::size_t i = 0; i < s.clips.size(); ++i) audioClips_[i].file = s.clips[i];
    for (std::size_t i = 0; i < s.stems.size(); ++i) stems_[i].source.file = s.stems[i];
    for (std::size_t i = 0; i < s.shaders.size(); ++i) shaderLayers_.layers()[i]->path = s.shaders[i];
    if (const auto pictures = pictureLayers(layers_); pictures.size() == s.pictures.size()) {
        for (std::size_t i = 0; i < pictures.size(); ++i) pictures[i]->moveFile(s.pictures[i]);
    }
    if (sonic_) sonic_->notesPath = std::move(s.notes);
    kept_ = std::move(s.kept);
    movedScenes_ = std::move(s.moved);
    sceneEdit_ = std::move(s.sceneEdit);
    parameterBasis_ = std::move(s.basis);
    projectBaseline_ = std::move(s.baseline);
    projectBaselineValid_ = s.baselineValid;
    revisions_ = s.revisions;
    graph::setSourceDirectory(std::move(s.graphs));
    if (scene::Composition* comp = composition(); comp != nullptr && comp->graph() != nullptr) {
        comp->graph()->sourceDir = std::move(s.graphOwn);
    }
}

std::function<void()> Engine::followMovedProject() {
    const fs::path now = projectMovedTo();
    return now.empty() ? std::function<void()>{} : moveSessionTo(now, nullptr);
}

std::function<void()> Engine::moveSessionTo(const fs::path& now, bool* namesChanged) {
    bool sceneNamesChanged = false;
    const fs::path given = projectHome();
    const fs::path real = realPath(given);
    // A name that leads out of the project (`../music/a.wav`) was written from the old place, and is whole from here on
    // unless it leads to the same file from the new one.
    const fs::path base = realPath(registry_.resolve("."));
    fs::path newBase = base;
    const bool baseMoves = FolderMove{real, now}.apply(newBase);
    const auto outside = [&](const fs::path& p) -> std::optional<fs::path> {
        if (!baseMoves || p.empty() || p.is_absolute() || p.generic_string().starts_with("asset://")) {
            return std::nullopt;
        }
        const fs::path was = (base / p).lexically_normal();
        if (below(was, real) || (newBase / p).lexically_normal() == was) {
            return std::nullopt;
        }
        sceneNamesChanged = true;
        return was;
    };
    const auto move = [&](fs::path& p) {
        if (auto was = outside(p)) {
            p = *was;
        }
        if (!p.is_absolute()) {
            return; // named from a folder that is moved below
        }
        const fs::path normal = p.lexically_normal();
        if (normal == given || normal == real || realPath(p) == real) {
            p = now;
        } else if (const auto a = below(normal, given)) {
            p = now / *a;
        } else if (const auto b = below(realPath(p), real)) {
            p = now / *b;
        }
    };
    const auto moveName = [&](std::string& name) {
        fs::path p(name);
        move(p);
        if (p.is_absolute()) {
            name = p.string();
        }
    };
    auto before = std::make_shared<SessionFiles>(sessionFiles());
    SessionFiles s = *before;
    s.project = now / projectPath_.filename();
    for (fs::path* p : {&s.composition, &s.model, &s.environment, &s.audio, &s.notes, &s.registryBase, &s.rig, &s.sceneEnvironment,
                        &s.kept.dir, &s.graphs, &s.graphOwn, &s.fileNames.folder}) {
        move(*p);
    }
    for (std::vector<fs::path>* list : {&s.clips, &s.stems, &s.shaders, &s.pictures}) {
        std::ranges::for_each(*list, move);
    }
    for (SessionFiles::NodeNames& node : s.nodes) {
        move(node.asset);
        moveName(node.source);
        std::ranges::for_each(node.layers, moveName);
    }
    for (MovedScene& moved : s.moved) {
        move(moved.base);
        move(moved.folder);
        for (auto& [from, to] : moved.placed) {
            move(to);
        }
    }
    restoreSessionFiles(std::move(s), false);
    if (namesChanged != nullptr) {
        *namesChanged = sceneNamesChanged;
    }
    return [this, before] { restoreSessionFiles(SessionFiles(*before), false); };
}

fs::path Engine::renamedTo() const {
    if (projectPath_.empty()) {
        return {};
    }
    const fs::path now = projectHome_.movedTo();
    const fs::path home = projectHome();
    std::error_code ec;
    // Something has the old name: another item, or this one after a change of capital letters only.
    if (now.empty() || inTrash(now) || (!projectGone() && !fs::equivalent(home, now, ec))) {
        return {};
    }
    // The folder is the same one (it was held open); the project must still be in it.
    const fs::path file = now / projectPath_.filename();
    if (fs::exists(package::recordFile(now), ec)) {
        const auto recorded = package::projectFileIn(now);
        return recorded && *recorded == file ? now : fs::path{};
    }
    const std::vector<fs::path> projects = package::projectsIn(now);
    return std::ranges::find(projects, file) != projects.end() ? now : fs::path{};
}

std::optional<FolderMove> Engine::renamePending() const {
    const fs::path now = renamedTo();
    return now.empty() ? std::nullopt : std::optional(FolderMove{projectHome(), now});
}

std::optional<FolderMove> Engine::followRename() {
    finishSave();
    const fs::path now = renamedTo();
    if (now.empty()) {
        return std::nullopt;
    }
    const FolderMove move{projectHome(), now};
    const fs::path file = now / projectPath_.filename();
    // Names that lead out of the project are written from its place, so a project moved elsewhere has to be saved again.
    const json before = projectBaselineValid_ ? projectDocument(projectPath_) : json();
    MovedScene was;
    was.projectGeneration = projectGeneration_;
    was.base = realPath(registry_.resolve("."));
    was.folder = compositionPath_.empty() ? was.base : realPath(compositionPath_).parent_path();
    was.whole = {realPath(move.from), now};
    // How many of the files the scene names are found, once the project's own are looked for where they are now.
    const auto found = [&](const FolderMove& whole) {
        std::size_t n = 0;
        if (const scene::Composition* comp = composition()) {
            json document = comp->toJson();
            const fs::path base = realPath(registry_.resolve("."));
            const fs::path folder = compositionPath_.empty() ? base : realPath(compositionPath_).parent_path();
            scene::forEachSceneFile(document, folder, [&](const scene::SceneFileRef& ref) {
                const std::string written = ref.value.get<std::string>();
                const bool byRegistry = ref.base == scene::SceneFileRef::Base::Registry || written.starts_with("asset://");
                fs::path file = (byRegistry ? registry_.resolve(written) : folder / written).lexically_normal();
                (void)whole.apply(file);
                n += isFile(file) ? 1 : 0;
            });
        }
        return n;
    };
    const std::size_t had = found(was.whole);
    bool sceneNames = false;
    const std::function<void()> back = moveSessionTo(now, &sceneNames);
    if (found({}) < had) { // it names something outside itself in a way that only works from the old place
        back();
        return std::nullopt;
    }
    movedScenes_.push_back(std::move(was));
    setProjectPath(file);
    if (sceneNames && !compositionPath_.empty()) {
        sceneFileAhead_ = true;
    }
    if (projectBaselineValid_ && (sceneNames || before != projectDocument(projectPath_))) {
        bumpProjectRevision();
    }
    followedRenames_.push_back(move);
    log::info("project: it was renamed or moved while it was open; now working in '{}'", now.string());
    return move;
}

std::expected<Engine::SaveAsReport, Engine::SaveAsFailure> Engine::saveProjectAs(const fs::path& path, const SaveAsOptions& options) {
    finishSave();
    // ADR-3414: from where the project is now. A refusal leaves the session as it was.
    struct GoBack {
        std::function<void()> go;
        ~GoBack() {
            if (go) go();
        }
    } followed{followMovedProject()};
    const auto refuse = [](std::string message, fs::path at = {}, bool conflict = false) {
        return std::unexpected(SaveAsFailure{std::move(message), std::move(at), conflict});
    };
    const fs::path file = realPath(fs::absolute(path).parent_path()) / path.filename();
    // The folder may be reached through a link of the person's: the files are written to where it leads, and the session keeps
    // the path it was given.
    const auto asGiven = [real = file.parent_path(), given = fs::absolute(path).parent_path()](const fs::path& p) {
        const auto rel = below(p, real);
        return rel ? given / *rel : p == real ? given : p;
    };
    const std::string stem = file.stem().string();
    const fs::path sceneFile = sceneFileForSave(file, true);

    const std::string notDone = options.forSharing ? "The copy was not made, and nothing was changed"
                                                   : "The project was not saved, and nothing was changed";

    // ---- decide
    Plan plan;
    plan.to = file.parent_path();
    if (!projectPath_.empty()) {
        plan.from = realPath(fs::absolute(projectPath_).parent_path());
        if (plan.from == plan.to || !options.copyFiles) {
            plan.from.clear();
        }
    }
    plan.copies = options.copyFiles;
    plan.canRead = options.canRead;
    plan.notes = !options.forSharing;
    plan.registry = &registry_;
    for (const auto& [from, to] : options.copies) {
        plan.add(realPath(from), plan.to / to);
    }
    using Body = scene::SceneFileRef::Body;
    const auto project = [&](const fs::path& p, const char* folder) {
        if (!p.empty() && options.copyFiles) {
            plan.place(p, Body::Plain, folder, 0);
        }
    };
    for (const FileReference& r : fileReferences()) {
        project(r.file, r.kind == "environment" ? "assets/environments" : r.kind == "picture" ? "assets/textures" : r.kind == "shader" ? "shaders" : "audio");
    }
    if (sonic_) {
        project(sonic_->notesPath, "audio");
    }
    // ADR-3335: Save As carries the project's takes. A shared copy has them only when asked: their sound may hold a voice.
    if (options.copyFiles && options.takes && !plan.from.empty()) {
        std::error_code ec;
        for (fs::directory_iterator take(plan.from / "takes", ec), end; !ec && take != end; take.increment(ec)) {
            // The projects a take switched to are beside its events (`scene-1.json`, ...).
            std::vector<std::string> names{take::kHeaderFile, take::kEventsFile, take::kAudioFile};
            std::error_code listed;
            for (fs::directory_iterator f(take->path(), listed), last; !listed && f != last; f.increment(listed)) {
                const std::string name = f->path().filename().string();
                if (name.starts_with("scene-") && name.ends_with(".json")) {
                    names.push_back(name);
                }
            }
            for (const std::string& name : names) {
                if (const fs::path source = take->path() / name; isFile(source)) {
                    plan.add(source, plan.to / "takes" / take->path().filename() / name);
                }
            }
        }
    }
    if (const auto* gltf = gltfScene(); gltf != nullptr && options.copyFiles) {
        plan.place(gltf->path(), Body::Model, "assets/models", 0);
    }
    // What the project could not find when it was opened: written on as it was read, and named.
    for (const UnresolvedReference& r : unresolvedReferences()) {
        const fs::path file = realPath(kept_.dir / r.path);
        if (!r.path.empty() && !r.path.starts_with("asset://") && !isFile(file) &&
            std::find(plan.missing.begin(), plan.missing.end(), file) == plan.missing.end()) {
            plan.missing.push_back(file);
        }
    }
    json document;
    json original; // `document` with the names as they are now
    std::vector<fs::path> missingInScene;
    if (scene::Composition* comp = composition()) {
        const params::RunWrites::Authored run(runWrites_, params_); // ADR-3276
        document = comp->toJson();
        if (document.contains("environment")) {
            // The session's own map, not the one the day and night cycle has bound at this moment.
            if (environmentPath_.empty()) {
                document["environment"].erase("map");
            } else {
                document["environment"]["map"] = registry_.resolve(environmentPath_).generic_string();
            }
        }
        original = document;
        const std::size_t known = plan.missing.size();
        plan.rewriteScene(document, compositionPath_.empty() ? registry_.resolve(".") : realPath(compositionPath_).parent_path(),
                          plan.to, 0);
        missingInScene.assign(plan.missing.begin() + static_cast<std::ptrdiff_t>(known), plan.missing.end());
    }
    if (options.forSharing) { // whoever gets it has only what is in it
        for (const auto* list : {&plan.missing, &plan.skipped}) {
            for (const fs::path& gone : *list) {
                if (!plan.modelsLack.contains(gone)) {
                    return refuse(fmt::format("{}: the project uses '{}', which {}.", notDone, gone.string(),
                                              fence::refused(gone)     ? fence::kOutside
                                              : list == &plan.missing ? "is missing"
                                                                      : "may not be read"),
                                  gone);
                }
            }
        }
    }
    // What stands where the new files go.
    const auto blocked = [&](const fs::path& dest, const char* what, const fs::path& own) -> std::optional<SaveAsFailure> {
        std::error_code ec;
        for (fs::path at = dest.parent_path(); !at.empty(); at = at.parent_path()) {
            if (occupied(at)) {
                if (!fs::is_directory(at, ec)) {
                    return SaveAsFailure{fmt::format("'{}' is in the way: a folder has to go there", at.string()), at, true};
                }
                break;
            }
        }
        if (occupied(dest) && !fs::exists(dest, ec)) {
            return SaveAsFailure{fmt::format("'{}' is a link to a file that is not there; it was left alone", dest.string()), dest, true};
        }
        if (const std::string why = options.refusesWrite ? options.refusesWrite(dest) : std::string{}; !why.empty()) {
            return SaveAsFailure{fmt::format("{}: {}", notDone, why), dest, false, true};
        }
        if (!occupied(dest)) {
            return std::nullopt;
        }
        if (!fs::is_regular_file(dest, ec)) {
            return SaveAsFailure{fmt::format("'{}' is in the way: a file has to go there", dest.string()), dest, true};
        }
        if (!options.overwrite && (own.empty() || !fs::equivalent(dest, own, ec))) {
            return SaveAsFailure{fmt::format("{} already exists at '{}'", what, dest.string()), dest, true};
        }
        return std::nullopt;
    };
    if (auto b = blocked(file, "a project", projectPath_)) return std::unexpected(*b);
    if (!sceneFile.empty()) {
        if (auto b = blocked(sceneFile, "a scene", compositionPath_)) return std::unexpected(*b);
    }
    std::vector<const Plan::File*> toCopy;
    for (const Plan::File& f : plan.files) {
        if (f.to == file || f.to == sceneFile) {
            return refuse(fmt::format("the project already has a file of its own named '{}'; choose another name",
                                      f.to.filename().string()),
                          f.to, true);
        }
        std::error_code ec;
        const bool same = f.text ? isFile(f.to) && readAll(f.to) == *f.text : sameBytes(f.from, f.to);
        if (same) {
            plan.inPlace.push_back(f.to);
            continue;
        }
        if (auto b = blocked(f.to, "a different file", {})) return std::unexpected(*b);
        toCopy.push_back(&f);
    }

    // ---- prepare
    const auto step = [&](const char* name) -> Result<void> { return options.checkpoint ? options.checkpoint(name) : Result<void>{}; };
    Swap swap(plan.to);
    if (auto r = swap.open(stem); !r) return refuse(r.error().message);
    for (std::size_t i = 0; i < toCopy.size(); ++i) {
        const Plan::File* f = toCopy[i];
        if (options.copying) {
            if (auto r = options.copying(i, toCopy.size()); !r) return refuse(r.error().message);
        }
        if (auto r = f->text ? swap.write(f->to, *f->text) : swap.copy(f->from, f->to); !r) {
            return refuse(fmt::format("{}: '{}' could not be copied: {}", notDone, f->from.string(), r.error().message));
        }
    }
    // ---- prove
    const auto there = [&](const fs::path& at) {
        const fs::path place = at.lexically_normal();
        return isFile(place) || (below(place, plan.to) && isFile(swap.staged(place)));
    };
    // What each model names: the reader opens a model without its pictures.
    for (const auto& [source, dest] : plan.models) {
        for (const fs::path& rel : modelFiles(source)) {
            if (!rel.is_absolute() && isFile(source.parent_path() / rel) && !there(dest.parent_path() / rel)) {
                return refuse(fmt::format("{}: the model '{}' uses '{}', which could not be brought along.", notDone, source.string(),
                                          (source.parent_path() / rel).lexically_normal().string()),
                              source.parent_path() / rel);
            }
        }
    }
    if (!sceneFile.empty()) {
        for (const fs::path& there : plan.inPlace) {
            if (auto r = swap.show(there); !r) return refuse(r.error().message);
        }
        if (auto r = swap.write(sceneFile, document.dump(2) + "\n"); !r) return refuse(r.error().message);
        // With nothing copied, the files it names are where it will find them, so it is opened from its own folder under
        // a hidden name.
        fs::path proof = swap.staged(sceneFile);
        if (!options.copyFiles) {
            proof = plan.to / (swap.folder().filename().string() + ".scene.json");
            if (auto r = api::copyFileAtomic(swap.staged(sceneFile), proof); !r) return refuse(r.error().message);
        }
        // No file is lost on the way, whatever the key that names it: the reader only warns about some, and says nothing
        // of others. This does not use the list of what a scene can name, so a name that is missing in that list is found
        // here.
        const fs::path sceneFolder = compositionPath_.empty() ? registry_.resolve(".") : realPath(compositionPath_).parent_path();
        std::vector<std::string> lost;
        const auto compare = [&](const json& before, const json& after, const fs::path& oldFolder, const fs::path& newFolder) {
            std::set<std::string> names;
            eachName(before, names);
            eachText(before, after, [&](const std::string& was, const std::string& now) {
                if (!mayBeFile(was) || names.contains(was)) {
                    return;
                }
                const bool id = was.starts_with("asset://");
                if (!isFile(registry_.resolve(was)) && (id || !isFile(oldFolder / was))) {
                    return; // not a file, or one that was missing already
                }
                if (!there(assets::AssetRegistry(plan.to).resolve(now)) && (now.starts_with("asset://") || !there(newFolder / now)) &&
                    std::find(lost.begin(), lost.end(), was) == lost.end()) {
                    lost.push_back(was);
                }
            });
        };
        compare(original, document, sceneFolder, plan.to);
        for (const Plan::File& f : plan.files) {
            if (plan.walked.contains(f.from) && f.from.extension() == ".json") {
                const json before = json::parse(readAll(f.from), nullptr, false);
                compare(before, f.text ? json::parse(*f.text, nullptr, false) : before, f.from.parent_path(), f.to.parent_path());
            }
        }
        if (!lost.empty()) {
            std::string names;
            for (const std::string& name : lost) {
                names += fmt::format("{}'{}'", names.empty() ? "" : ", ", name);
            }
            return refuse(fmt::format("{}: the scene uses {}, and would not find {} from the new folder.", notDone, names, lost.size() == 1 ? "it" : "them"),
                          lost.front());
        }
        assets::AssetRegistry fresh(options.copyFiles ? swap.folder() / "new" : plan.to);
        // Where a graph's own files are looked for is one setting for the program: the proof sets it, and it goes back.
        const fs::path graphs = graph::sourceDirectory();
        graph::setSourceDirectory({});
        auto opened = scene::Composition::loadFile(proof, fresh);
        if (!options.copyFiles) {
            std::error_code ec;
            fs::remove(proof, ec);
        }
        graph::setSourceDirectory(graphs);
        // A node the reader cannot make is left out with a warning, so an open scene is not enough: it has every node this
        // session has. (One that was left out when this scene was opened is written as it was, and is left out again.)
        std::string leftOut;
        if (opened && document.contains("nodes")) {
            for (const json& node : document["nodes"]) {
                if (const std::string name = node.value("name", std::string{});
                    composition()->findNode(name) != nullptr && (*opened)->findNode(name) == nullptr) {
                    leftOut += fmt::format("{}'{}'", leftOut.empty() ? "" : ", ", name);
                }
            }
        }
        // An ordinary save keeps the work whatever is missing: the scene names the file still, and is whole when it is back.
        const bool keeps = !options.copyFiles && !missingInScene.empty();
        if ((!opened || !leftOut.empty()) && !keeps) {
            const bool one = missingInScene.size() == 1;
            if (!missingInScene.empty()) {
                std::string names;
                for (const fs::path& m : missingInScene) {
                    names += fmt::format("{}'{}' (it was in '{}')", names.empty() ? "" : ", ", m.filename().string(),
                                         m.parent_path().string());
                }
                return refuse(fmt::format("{}. The scene uses {} missing: {}. "
                                          "Put {} back, or take out what uses {}, and save again.{}",
                                          notDone, one ? "a file that is" : "files that are", names, one ? "it" : "them", one ? "it" : "them",
                                          projectPath_.empty() || options.forSharing ? "" : " Save still works, and keeps your changes in the open project."),
                              missingInScene.front());
            }
            std::string why = opened ? fmt::format("it would open without {}", leftOut) : opened.error().message;
            const std::string hidden = (swap.folder() / "new").string();
            for (auto at = why.find(hidden); at != std::string::npos; at = why.find(hidden)) {
                why.replace(at, hidden.size(), plan.to.string());
            }
            return refuse(fmt::format("{}: the new copy of the scene does not open whole: {}", notDone, why));
        }
    }

    // ---- swap
    SaveAsReport report;
    const auto put = [&](const fs::path& dest) -> Result<void> {
        const bool existed = occupied(dest);
        if (auto r = swap.put(dest); !r) return r;
        (existed ? report.overwritten : report.created).push_back(dest);
        return {};
    };
    SessionFiles before = sessionFiles();
    bool rebuilt = false;
    const auto giveUp = [&](const std::string& why) {
        restoreSessionFiles(std::move(before), rebuilt);
        return refuse(fmt::format("{}: {}", notDone, why));
    };
    for (const Plan::File* f : toCopy) {
        if (auto r = put(f->to); !r) return giveUp(r.error().message);
        report.copied.push_back(f->to);
    }
    if (!sceneFile.empty()) {
        if (auto r = put(sceneFile); !r) return giveUp(r.error().message);
    }
    if (auto r = step("files"); !r) return giveUp(r.error().message);

    // ---- move over
    rewriteProjectFiles([&](const fs::path& p) -> std::optional<fs::path> {
        if (p.empty()) {
            return std::nullopt;
        }
        const fs::path source = realPath(p);
        if (const auto it = plan.placed.find(source); it != plan.placed.end()) {
            return asGiven(it->second);
        }
        if (!isFile(source)) {
            if (const auto rel = below(source, plan.from)) {
                return asGiven(plan.to / *rel);
            }
        }
        return std::nullopt;
    });
    // A reference kept unresolved (ADR-2164) is written as it was read, relative to its folder: the folder moved.
    if (!plan.from.empty() && realPath(kept_.dir) == plan.from) {
        kept_.dir = asGiven(plan.to);
    }
    if (scene::Composition* comp = composition()) {
        const fs::path registryBefore = registry_.resolve(".");
        MovedScene was;
        was.projectGeneration = projectGeneration_;
        was.base = realPath(registry_.resolve("."));
        was.folder = before.composition.empty() ? was.base : realPath(before.composition).parent_path();
        was.placed = plan.placed;
        if (was.base != plan.to || was.folder != plan.to) {
            movedScenes_.push_back(std::move(was));
        }
        if (!environmentPath_.empty()) {
            environmentPath_ = registry_.resolve(environmentPath_);
        }
        registry_.setBaseDirectory(asGiven(plan.to));
        // The names as the new file has them.
        const auto at = [](const json& node, const std::string& pointer) -> const json* {
            const json::json_pointer p(pointer);
            return node.contains(p) && node.at(p).is_string() ? &node.at(p) : nullptr;
        };
        for (const json& node : document.value("nodes", json::array())) {
            auto* live = comp->findNode(node.value("name", std::string{}));
            if (live == nullptr) {
                continue;
            }
            if (node.contains("asset")) {
                live->asset = node["asset"].get<std::string>();
            }
            // What these built is there already, from the same bytes.
            if (const json* source = at(node, "/procedural/source/asset"); source != nullptr && !live->procedural.source.asset.empty()) {
                live->procedural.source.asset = source->get<std::string>();
            }
            for (std::size_t i = 0; i < live->ecology.layers.size(); ++i) {
                if (const json* layer = at(node, fmt::format("/scatter/{}/asset", i)); layer != nullptr) {
                    live->ecology.layers[i].asset = layer->get<std::string>();
                }
                if (const json* name = at(node, fmt::format("/scatter/{}/variationAsset", i)); name != nullptr) {
                    live->ecology.layers[i].variationAsset = name->get<std::string>();
                }
            }
        }
        const json environment = document.value("environment", json::object());
        if (!comp->lightRigPath().empty() && environment.contains("lightRig") && environment["lightRig"].is_string()) {
            comp->rebaseLightRigPath(environment["lightRig"].get<std::string>());
        }
        if (!environmentPath_.empty()) {
            comp->setEnvironmentMap(environment.value("map", std::string{}));
        }
        const auto agrees = [&] {
            const params::RunWrites::Authored run(runWrites_, params_);
            return comp->toJson() == document;
        };
        const fs::path oldFolder = before.composition.empty() ? registryBefore : realPath(before.composition).parent_path();
        bool same = agrees();
        if (!same) {
            // An entity took in its profile when the scene was read, and nothing opens that file again. So where only those
            // names differ the open scene stays, and with it everything that runs in it. Any other file is opened by its name
            // later on.
            const scene::SceneFileNames held = comp->fileNames();
            comp->setFileNames(namesFrom(original, document, oldFolder, plan.to, held,
                                         [](const scene::SceneFileRef& ref) { return std::string_view(ref.kind) == "entities"; }));
            same = agrees();
            if (!same) {
                comp->setFileNames(held);
            }
        }
        if (!same) { // some name changed that only a reading of the document changes in the session
            rebuilt = true;
            if (auto r = rebuildScene(document, before.overrides); !r) {
                // With a file missing it cannot be read again. It stays as it is, and writes the new names.
                rebuilt = composition() != comp;
                if (options.copyFiles || missingInScene.empty() || rebuilt) return giveUp(r.error().message);
                comp->setFileNames(namesFrom(original, document, oldFolder, plan.to, comp->fileNames()));
            }
        } else if (!environmentPath_.empty()) {
            comp->setEnvironmentMap(environmentPath_);
        }
        if (document.contains("graph")) {
            graph::setSourceDirectory(asGiven(plan.to));
            // `comp` may be gone (the scene was read again just above): the open one is asked for.
            if (scene::Composition* now = composition(); now != nullptr && now->graph() != nullptr) {
                now->graph()->sourceDir = asGiven(plan.to); // ADR-3356: its own folder moves with it
            }
        }
        compositionPath_ = asGiven(sceneFile);
        sceneEdit_ = SceneDocumentEdit{}; // ADR-2170: the file holds the document
        const params::RunWrites::Authored run(runWrites_, params_); // the file has what the author set, not the playhead's values
        sceneHoldsItsValues();
    }
    if (auto r = step("session"); !r) return giveUp(r.error().message);

    json doc = projectDocument(file);
    if (auto r = swap.write(file, doc.dump(2) + "\n"); !r) return giveUp(r.error().message);
    if (auto r = put(file); !r) return giveUp(r.error().message);
    if (auto r = step("project"); !r) return giveUp(r.error().message);
    swap.finish();
    if (auto kept = package::keepRecord(file); !kept) {
        log::warn("save: {}", kept.error().message);
    }
    followed.go = nullptr;
    setProjectPath(asGiven(file));
    if (!options.forSharing) {
        rememberArrival();
    }
    projectBaseline_ = std::move(doc);
    projectBaselineValid_ = true;
    revisions_.savedAt = revisions_.project; // ADR-2154
    for (const auto& [from, to] : plan.placed) {
        report.files.emplace_back(from, asGiven(to));
    }
    for (auto* list : {&report.created, &report.overwritten, &report.copied}) {
        std::ranges::transform(*list, list->begin(), asGiven);
    }
    report.skipped = std::move(plan.skipped);
    report.missing = std::move(plan.missing);
    for (const fs::path& gone : report.missing) {
        log::warn("save: '{}' was missing before the save, and still is", gone.string());
    }
    return report;
}

json Engine::sceneFromHistory(json document) const {
    for (auto it = movedScenes_.rbegin(); it != movedScenes_.rend(); ++it) {
        if (it->projectGeneration != projectGeneration_) {
            continue;
        }
        const fs::path here = realPath(registry_.resolve("."));
        const json before = document;
        scene::forEachSceneFile(document, here, [&](const scene::SceneFileRef& ref) {
            const std::string written = ref.value.get<std::string>();
            if (written.starts_with("asset://builtin/") || isFile(registry_.resolve(written))) {
                return;
            }
            const bool byRegistry = ref.base == scene::SceneFileRef::Base::Registry || written.starts_with("asset://");
            fs::path source = realPath(byRegistry ? assets::AssetRegistry(it->base).resolve(written) : it->folder / written);
            if (ref.body == scene::SceneFileRef::Body::Graph && !isFile(source)) {
                source += ".graph.json"; // a graph may be named without its extension
            }
            const auto moved = it->placed.find(source);
            fs::path now = moved != it->placed.end() ? moved->second : source;
            (void)it->whole.apply(now);
            if (isFile(now)) {
                ref.value = now.lexically_relative(here).generic_string();
            }
        });
        keepVariationNames(before, document);
    }
    return document;
}

} // namespace avgen::app
