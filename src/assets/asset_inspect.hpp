#pragma once

// ADR-2442: `asset.inspect`'s engine half. Two depths over one file, run on a worker thread as a CPU job
// (api/cpu_jobs.hpp): `structure` reads the glTF document (or the image/audio header) and decodes nothing;
// `load` adds what the engine's own loader and decoders find, on a private AssetRegistry.
//
// Nothing here touches an Engine, a session or a path policy: the caller resolved the file and holds the roots.

#include "assets/asset_registry.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>

namespace avgen::assets {

struct InspectControl {
    std::function<bool()> cancelled;                          // polled between stages; empty: never
    std::function<void(double, const std::string&)> progress; // 0..1 and a phase in words; empty: ignored
};

struct InspectOutcome {
    nlohmann::json value = nullptr;
    std::string error;      // empty on success; a file that does not parse at all
    bool cancelled = false;
};

// `type` is the catalogue's: model, environment, texture, audio. `depth` is "structure" or "load". `limit` caps the
// nodes, materials and images arrays (truncated: true). `anchor` is the project folder, for the private registry.
[[nodiscard]] InspectOutcome inspectAsset(const std::filesystem::path& file, const std::string& type,
                                          const std::filesystem::path& anchor, const std::string& depth,
                                          std::size_t limit, const InspectControl& control);

// The glTF structure of an already-parsed document (exposed for tests): nodes, meshes, materials, images, skins,
// animations, extensions, dependencies, totals. `baseDir` resolves image and buffer URIs.
[[nodiscard]] nlohmann::json describeGltfStructure(const nlohmann::json& document, const std::filesystem::path& baseDir,
                                                   std::size_t limit);

// ADR-2156: what the engine's own load of an imported model found -- `GltfLoadSummary`, plus the counts and names an
// author checks a file against (triangles, the clips and their lengths, the parts, the joints). `joints` counts the rig's
// joints INCLUDING the ancestors above the skin's (ADR-086); `asset.inspect` reports both numbers under different names.
[[nodiscard]] nlohmann::json importSummaryJson(const SceneAsset& asset);

} // namespace avgen::assets
