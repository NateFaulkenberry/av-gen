#pragma once

// Beat This! model files: finding the folder `tools/models/fetch_beat_this.py` wrote, checking it, and loading it into
// Core ML. The weights are never in the repository; with no folder every call here answers "not available, <reason>" and
// the app carries on without the provider.
//
// The folder holds `beat_this_model.json` (what the model is), `BeatThis.mlmodelc` (compiled Core ML), and the model's
// licence text. The JSON carries `modelTreeSha256`, a hash over every file of the compiled folder; it is recomputed at
// every load, so a damaged or swapped file is refused rather than run.

#include "music/providers/beat_this.hpp"

#include <filesystem>
#include <memory>
#include <span>
#include <string>

namespace avgen::music::providers::beat_this {

inline constexpr const char* kModelManifestName = "beat_this_model.json";

// The one model the app runs and a package carries: the official `final0` checkpoint at half precision. The manifest's
// own checksum only says a folder is intact, not that it is this model. The weights come out of the conversion the same
// every time (Core ML's bookkeeping files do not), so they are what is pinned. cmake/Install.cmake reads this line.
inline constexpr const char* kShippedWeightsSha256 = "e1ca62e049dfa7bcb5c8114b06d46a195a34392b1c724690da8bdfa4b3e6bce1";
inline constexpr const char* kShippedVariant = "final0";
inline constexpr const char* kShippedPrecision = "16";

struct ModelFolder {
    std::filesystem::path dir;
    std::filesystem::path compiled; // the .mlmodelc folder
    ModelIdentity identity;
    std::string checkpointSha256;   // the official checkpoint it was converted from
    std::string licenceFile;        // name inside `dir`
};

// sha256 over the regular files under `dir` in path order: for each, "<relative path>\n<size>\n<file sha256>\n".
// tools/models/fetch_beat_this.py writes the same value.
[[nodiscard]] Outcome<std::string> treeSha256(const std::filesystem::path& dir);

// Reads and verifies one folder (manifest present and sane, compiled model present, tree hash matches).
[[nodiscard]] Outcome<ModelFolder> readModelFolder(const std::filesystem::path& dir);

// Whether a folder readModelFolder accepted is the shipped model above; any other is not available, with the reason.
[[nodiscard]] Outcome<void> requireShippedModel(const ModelFolder& folder);

// The first root that holds a manifest. A root that holds one which fails verification is reported, not skipped, so a
// damaged install is never hidden by a second copy elsewhere. No roots, or none with a manifest: unavailable.
[[nodiscard]] Outcome<ModelFolder> locateModel(std::span<const std::filesystem::path> roots);

// The places a built or installed app looks, in order ($AVGEN_BEAT_THIS_DIR, when set, is the only one): <exe>/models/beat_this,
// <exe>/../share/avgen/models/beat_this, <exe>/../Resources/models/beat_this ("AV Gen.app"), <repo>/models/beat_this (a
// development build; empty `sourceDir` skips it).
[[nodiscard]] std::vector<std::filesystem::path> defaultModelRoots(const std::filesystem::path& exeDir,
                                                                    const std::filesystem::path& sourceDir);

// Loads a verified folder into Core ML. `Default`: a float32 model runs on every compute unit, a float16 one on the CPU
// and Neural Engine only, because the GPU's half-precision overflows in this network (measured, see docs).
// `CpuAndNeuralEngine` keeps the GPU out whatever the precision, so a background analysis never competes with the
// picture; it is what the app's own job asks for (ADR-3204).
enum class ComputeChoice { Default, CpuOnly, CpuAndNeuralEngine };
[[nodiscard]] Outcome<std::unique_ptr<FrameModel>> loadCoreMlModel(const ModelFolder& folder,
                                                                   ComputeChoice compute = ComputeChoice::Default);

} // namespace avgen::music::providers::beat_this
