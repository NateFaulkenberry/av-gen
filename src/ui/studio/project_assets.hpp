#pragma once

// Import into the project, and what the project references from outside it (ADR-2274; plan §5.1, owner direction
// 2026-11-27: projects carry their own assets). ImGui-free.
//
// Import is separate from Open. It never replaces the project: each file is COPIED into the open project's own
// assets/ folder by the engine (asset.import, asset.import_audio, audio.import_stem all copy on main). A project file
// handed to Import is refused with "open it instead", and a file the engine cannot take is refused before any call.
//
// "Reference without copying" and "Bundle into this project" belong to programme 115's asset-root contract
// (`mode: reference`, `project.localize_assets`, `scope` on every asset record). Until the engine has them the UI says
// so ("not in this build") and computes nothing in their place: `scopeOf` reads the record's `scope` and answers
// Unknown when there is none; `bundleGate` reads session.info's toolDetail for project.localize_assets.

#include "ui/studio/app_state.hpp"
#include "ui/studio/project_flows.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace avgen::ui::studio {

enum class ImportKind : std::uint8_t {
    Model,       // .glb .gltf
    Environment, // .hdr .exr
    Texture,     // .png .jpg .jpeg
    Audio,       // .wav .aif .aiff .flac .mp3: the music, or a stem
    Project,     // a project .json: not an import -- open it
    Unsupported,
};
[[nodiscard]] const char* importKindName(ImportKind kind);
[[nodiscard]] ImportKind importKindOf(const std::filesystem::path& file);

enum class ImportMode : std::uint8_t {
    Copy,      // the default: into <project>/assets/
    Reference, // keep it where it is (asset-root contract `mode: reference`): not in this build
};

enum class AudioRole : std::uint8_t {
    Ask,   // ask when the project already has music; otherwise it becomes the music
    Music, // the project's track (asset.import_audio)
    Stem,  // an analysis stem (audio.import_stem)
};

struct ImportRequest {
    std::vector<std::filesystem::path> files;
    ImportMode mode = ImportMode::Copy;
    AudioRole audio = AudioRole::Ask;
};

// What the engine of this build can do for imports.
struct ImportCapabilities {
    bool referenceMode = false; // asset.import {mode: "reference"} (asset-root contract)
};

// A stem key from a file name: lower-case letters, digits and _ ("Kick Drum.wav" -> "kick_drum").
[[nodiscard]] std::string stemKeyFor(const std::filesystem::path& file);
// One stem key per file, in order, each unique among the list ("kick.wav" twice -> kick, kick_2).
[[nodiscard]] std::vector<std::string> stemKeysFor(const std::vector<std::filesystem::path>& files);
// Which of several audio files is the project's own track: the first one named like a full mix (mix, master, full,
// song), else the first. -1 for no files.
[[nodiscard]] int defaultMainTrack(const std::vector<std::filesystem::path>& files);

[[nodiscard]] std::unique_ptr<ProjectFlow> makeImportFlow(ImportRequest request, SessionFacts session,
                                                         ImportCapabilities capabilities = {});

// ---- what the project references from outside ----

enum class AssetScope : std::uint8_t {
    Project,          // under the project's assets/: an asset with an asset://project/ id
    ProjectUnmanaged, // in the project folder but outside assets/ (e.g. an old audio/): localize moves it in
    External,         // outside the project folder: the project is not self-contained
    Builtin,  // the engine's own resource
    Unknown,  // the record carries no scope: not in this build
};
[[nodiscard]] const char* assetScopeName(AssetScope scope);
[[nodiscard]] AssetScope scopeOf(const nlohmann::json& assetRecord);

struct ExternalAssets {
    bool known = false;           // at least one record said its scope: the counts below are the engine's
    std::size_t external = 0;
    std::size_t unmanaged = 0;           // project-unmanaged: inside the folder, outside assets/
    std::size_t project = 0;
    std::vector<nlohmann::json> records; // the external and unmanaged ones, as the engine sent them (to bundle)
};
// From an asset listing's result (`{assets: [...]}` or `{items: [...]}`).
[[nodiscard]] ExternalAssets externalAssets(const nlohmann::json& listing);

// "Bundle into this project": enabled when the engine has project.localize_assets, available and permitted;
// otherwise the reason, "Bundling into the project is not in this build" when it is not supported at all. Reads
// session.info's `toolDetail` (asked with tools: ["project.localize_assets"]).
inline constexpr const char* kLocalizeTool = "project.localize_assets";
[[nodiscard]] ActionGate bundleGate(const nlohmann::json& sessionInfo);

} // namespace avgen::ui::studio
