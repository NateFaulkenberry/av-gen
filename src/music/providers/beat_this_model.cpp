#include "music/providers/beat_this_model.hpp"

#include "core/hash.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <fstream>

namespace avgen::music::providers::beat_this {

namespace fs = std::filesystem;

Outcome<std::string> treeSha256(const fs::path& dir) {
    std::error_code ec;
    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            files.push_back(it->path());
        }
    }
    if (ec) {
        return unavailable("cannot read the model folder: " + ec.message());
    }
    std::vector<std::pair<std::string, fs::path>> named;
    for (const fs::path& f : files) {
        named.emplace_back(fs::relative(f, dir, ec).generic_string(), f);
    }
    std::sort(named.begin(), named.end());
    Sha256 total;
    for (const auto& [rel, path] : named) {
        auto h = sha256File(path);
        if (!h) {
            return unavailable("cannot read " + rel + ": " + h.error().message);
        }
        total.update(rel + "\n" + std::to_string(fs::file_size(path, ec)) + "\n" + *h + "\n");
    }
    return total.finishHex();
}

namespace {

Outcome<ModelFolder> parseFolder(const fs::path& dir) {
    const fs::path manifest = dir / kModelManifestName;
    std::ifstream in(manifest);
    if (!in) {
        return unavailable("no " + std::string(kModelManifestName) + " in " + dir.filename().string());
    }
    nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
    if (j.is_discarded() || !j.is_object() || j.value("format", "") != "avgen-beat-this-model") {
        return unavailable("the Beat This! model manifest is not readable");
    }
    ModelFolder f;
    f.dir = dir;
    f.identity.variant = j.value("variant", "");
    f.identity.precision = j.value("precision", "");
    f.identity.version = j.value("modelVersion", "");
    f.identity.checksum = j.value("modelTreeSha256", "");
    f.checkpointSha256 = j.value("checkpointSha256", "");
    f.licenceFile = j.value("licence", "");
    const std::string compiled = j.value("compiledModel", "");
    if (f.identity.checksum.size() != 64 || f.identity.variant.empty() || compiled.empty() ||
        compiled.find("..") != std::string::npos || compiled.front() == '/') {
        return unavailable("the Beat This! model manifest is incomplete");
    }
    if (j.value("chunkFrames", 0) != static_cast<int>(kChunkFrames) ||
        j.value("borderFrames", 0) != static_cast<int>(kBorderFrames)) {
        return unavailable("the Beat This! model was made for a different chunk size than this build");
    }
    f.compiled = dir / compiled;
    std::error_code ec;
    if (!fs::is_directory(f.compiled, ec)) {
        return unavailable("the Beat This! model folder has no " + compiled);
    }
    // Hash the compiled model only: the manifest names it, and the licence text may be reworded without a new model.
    auto sum = treeSha256(f.compiled);
    if (!sum) {
        return std::unexpected(sum.error());
    }
    if (*sum != f.identity.checksum) {
        return unavailable("the Beat This! model files do not match their recorded checksum; fetch them again");
    }
    return f;
}

} // namespace

Outcome<ModelFolder> readModelFolder(const fs::path& dir) {
    try {
        return parseFolder(dir);
    } catch (const nlohmann::json::exception&) { // a field of the wrong type is a damaged manifest, not a crash
        return unavailable("the Beat This! model manifest has a field of the wrong type");
    }
}

Outcome<void> requireShippedModel(const ModelFolder& folder) {
    if (folder.identity.variant != kShippedVariant || folder.identity.precision != kShippedPrecision) {
        return unavailable("the installed Beat This! model is not the version this app uses");
    }
    const auto sum = sha256File(folder.compiled / "weights" / "weight.bin");
    if (!sum || *sum != kShippedWeightsSha256) {
        return unavailable("the installed Beat This! model is not the version this app uses");
    }
    return {};
}

Outcome<ModelFolder> locateModel(std::span<const fs::path> roots) {
    std::error_code ec;
    for (const fs::path& root : roots) {
        if (!root.empty() && fs::exists(root / kModelManifestName, ec)) {
            return readModelFolder(root);
        }
    }
    return unavailable("the Beat This! model is not installed (run tools/models/fetch_beat_this.py)");
}

std::vector<fs::path> defaultModelRoots(const fs::path& exeDir, const fs::path& sourceDir) {
    std::vector<fs::path> roots;
    if (const char* env = std::getenv("AVGEN_BEAT_THIS_DIR"); env != nullptr && *env != '\0') {
        // An explicit folder is the only one asked: a broken one is reported as broken, not quietly replaced by another.
        return {fs::path(env)};
    }
    if (!exeDir.empty()) {
        roots.push_back(exeDir / "models" / "beat_this");
        roots.push_back(exeDir / ".." / "share" / "avgen" / "models" / "beat_this");
        roots.push_back(exeDir / ".." / "Resources" / "models" / "beat_this"); // inside "AV Gen.app"
    }
    if (!sourceDir.empty()) {
        roots.push_back(sourceDir / "models" / "beat_this");
    }
    return roots;
}

} // namespace avgen::music::providers::beat_this
