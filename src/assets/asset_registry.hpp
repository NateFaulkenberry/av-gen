#pragma once

// Asset registry (milestone 0.7, ADR-017): loads each file once and hands out shared, immutable
// assets keyed by resolved path. Paths are resolved against a base directory (the project's
// directory) so scene files stay relocatable. Reloading a path produces a new asset object;
// consumers compare `version` to notice.

#include "assets/gltf_loader.hpp"
#include "assets/image_decode_cache.hpp"
#include "core/error.hpp"
#include "scene/scene.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

namespace avgen::assets {

struct SceneAsset {
    std::filesystem::path path;   // resolved, absolute
    scene::Scene scene;           // meshes, textures, entities, lights, cameras as imported
    GltfLoadSummary summary;
    std::uint64_t version = 1;
};

struct ImageAsset {
    std::filesystem::path path;
    scene::TextureData image;
    std::uint64_t version = 1;
};

class AssetRegistry {
public:
    explicit AssetRegistry(std::filesystem::path baseDirectory = {});

    void setBaseDirectory(std::filesystem::path baseDirectory);
    // Stable asset IDs resolve within the registry base: asset://project/<path> maps to
    // <base>/assets/<path>, while asset://builtin/<path> maps to <base>/<path>. Legacy filesystem
    // paths continue to resolve unchanged.
    [[nodiscard]] const std::filesystem::path& baseDirectory() const { return base_; }
    // Absolute paths pass through; relative ones are joined with the base directory (or the
    // current directory when no base is set). Normalised (lexically) but not required to exist.
    [[nodiscard]] std::filesystem::path resolve(const std::filesystem::path& path) const;
    // Inverse of resolve() for saving: relative to the base directory when possible.
    [[nodiscard]] std::filesystem::path relativise(const std::filesystem::path& path) const;
    // Returns a stable project ID when the resolved file lives under <base>/assets; legacy and
    // external files return an empty string so save/migration never relabels arbitrary content.
    [[nodiscard]] std::string assetId(const std::filesystem::path& path) const;

    // Cached loads. Errors are not cached (a failing path is retried on the next call).
    [[nodiscard]] Result<std::shared_ptr<const SceneAsset>> loadScene(const std::filesystem::path& path);
    [[nodiscard]] Result<std::shared_ptr<const ImageAsset>> loadImage(const std::filesystem::path& path, bool srgb);

    // Re-reads a file and replaces its cache entry (version + 1). Unknown paths load fresh.
    [[nodiscard]] Result<void> reload(const std::filesystem::path& path);
    void clear();
    // ADR-3072: takes the scenes and images another registry loaded (a background open's prepare) that this one does
    // not hold yet, under the keys they were loaded with. The entries are immutable once built, so the two registries
    // share them; nothing this one holds is replaced. Returns how many entries were taken.
    std::size_t adopt(const AssetRegistry& prepared);
    // ADR-1392: what one project used. The cache was never emptied, so an editor that had opened twenty projects held
    // every glTF and image all twenty had decoded -- for the rest of the session, and the whole lot was freed at quit.
    // `beginUse` starts a record of what is loaded from here on; `releaseUnused` drops every entry that was not, and
    // returns how many. A project load brackets its composition with the two, so the cache holds the open project's
    // assets (an asset still held elsewhere stays alive through its own shared_ptr; only the cache's claim goes).
    void beginUse();
    std::size_t releaseUnused();

    [[nodiscard]] std::size_t sceneCount() const { return scenes_.size(); }
    [[nodiscard]] std::size_t imageCount() const { return images_.size(); }
    [[nodiscard]] std::vector<std::filesystem::path> loadedPaths() const;
    // ADR-3065: the images the scenes loaded since the last release decoded, one per content; emptied by
    // `releaseUnused` and `clear`, so it lasts a project's load.
    [[nodiscard]] const ImageDecodeCache& decodedImages() const { return decodedImages_; }

private:
    [[nodiscard]] std::filesystem::path absoluteBase() const; // base (or cwd), absolute and canonical

    std::filesystem::path base_;
    std::map<std::string, std::shared_ptr<const SceneAsset>> scenes_;
    std::map<std::string, std::shared_ptr<const ImageAsset>> images_; // key: path + "|srgb"
    std::set<std::string> used_; // ADR-1392: keys loaded or found since beginUse
    bool tracking_ = false;
    ImageDecodeCache decodedImages_;
};

} // namespace avgen::assets
