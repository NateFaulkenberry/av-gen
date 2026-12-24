// ADR-3204: the real providers. See song_providers.hpp.

#include "app/song_providers.hpp"

#include "app/directing_evaluate.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "music/providers/beat_this_model.hpp"

#include <nlohmann/json.hpp>

#include <sys/sysctl.h>
#include <unistd.h>
#include <mach-o/dyld.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>

namespace avgen::app {

namespace {

namespace fs = std::filesystem;
namespace bt = music::providers::beat_this;
namespace ap = music::providers::apple;
using music::providers::Outcome;
using music::providers::RunControl;
using music::providers::unavailable;

fs::path executableDir() {
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    if (_NSGetExecutablePath(buffer.data(), &size) != 0) {
        return {};
    }
    std::error_code ec;
    const fs::path p = fs::weakly_canonical(fs::path(buffer.c_str()), ec);
    return (ec ? fs::path(buffer.c_str()) : p).parent_path();
}

bool turnedOff() {
    const char* v = std::getenv("AVGEN_MUSIC_PROVIDERS");
    return v != nullptr && std::string(v) == "off";
}

std::string sysctlText(const char* name) {
    char buf[128] = {};
    std::size_t len = sizeof(buf);
    return ::sysctlbyname(name, buf, &len, nullptr, 0) == 0 ? std::string(buf) : std::string();
}

// ---- Beat This! -------------------------------------------------------------------------------------------------------

bool cpuOnly() {
    const char* v = std::getenv("AVGEN_BEAT_THIS_COMPUTE");
    return v != nullptr && std::string(v) == "cpu";
}

// The model folder named by the first root that has a manifest. Reads the manifest alone: the files are verified when
// the model is loaded, inside the job.
std::optional<fs::path> modelRoot() {
    const fs::path source =
#ifdef AVGEN_SOURCE_DIR
        fs::path(AVGEN_SOURCE_DIR);
#else
        fs::path();
#endif
    std::error_code ec;
    for (const fs::path& root : bt::defaultModelRoots(executableDir(), source)) {
        if (!root.empty() && fs::exists(root / bt::kModelManifestName, ec)) {
            return root;
        }
    }
    return std::nullopt;
}

// Artists and agents read "not installed"; the script that installs it goes to the log.
std::unexpected<music::providers::Unavailable> notInstalled() {
    log::info("Beat This! model not found; tools/models/fetch_beat_this.py installs it");
    return unavailable("the Beat This! model is not installed");
}

Outcome<std::string> beatThisVersion() {
    if (turnedOff()) {
        return unavailable("analysis providers are turned off (AVGEN_MUSIC_PROVIDERS=off)");
    }
    const auto root = modelRoot();
    if (!root) {
        return notInstalled();
    }
    std::ifstream in(*root / bt::kModelManifestName);
    const nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
    // A manifest of the wrong shape is "not readable", never an exception out of the job.
    const auto text = [&](const char* key) -> std::optional<std::string> {
        const auto it = j.is_object() ? j.find(key) : j.end();
        return j.is_object() && it != j.end() && it->is_string() ? std::optional<std::string>(it->get<std::string>())
                                                                 : std::nullopt;
    };
    const auto sum = text("modelTreeSha256");
    if (!sum || sum->empty()) {
        return unavailable("the Beat This! model manifest is not readable");
    }
    // Another precision or size is refused before the cache is asked, so an answer it once gave is not served either.
    if (text("variant") != bt::kShippedVariant || text("precision") != bt::kShippedPrecision) {
        return unavailable("the installed Beat This! model is not the version this app uses");
    }
    // The model's own checksum is the version: a different file is a different answer.
    return text("modelVersion").value_or("beat_this") + ", " + *sum + (cpuOnly() ? ", cpu" : ", cpu+neural engine");
}

Outcome<bt::BeatThisResult> runBeatThis(const audio::AudioFile& song, const RunControl& control) {
    const auto root = modelRoot();
    if (!root) {
        return notInstalled();
    }
    // Loaded here and freed when this call ends: nothing holds the model between analyses.
    auto folder = bt::readModelFolder(*root);
    if (!folder) {
        return std::unexpected(folder.error());
    }
    if (auto shipped = bt::requireShippedModel(*folder); !shipped) {
        return std::unexpected(shipped.error());
    }
    auto model = bt::loadCoreMlModel(*folder, cpuOnly() ? bt::ComputeChoice::CpuOnly : bt::ComputeChoice::CpuAndNeuralEngine);
    if (!model && !cpuOnly()) {
        // The Neural Engine would not take it: the CPU alone once, then the engine's own beats.
        log::warn("Beat This!: loading on the Neural Engine failed ({}); trying the CPU alone", model.error().reason);
        model = bt::loadCoreMlModel(*folder, bt::ComputeChoice::CpuOnly);
    }
    if (!model) {
        return std::unexpected(model.error());
    }
    return bt::analyseBeatThis(**model, song.mono(), static_cast<double>(song.sampleRate()), control);
}

// ---- Apple ------------------------------------------------------------------------------------------------------------

std::optional<fs::path> helperPath() { return ap::locateHelper(executableDir()); }

Outcome<std::string> appleVersion() {
    if (turnedOff()) {
        return unavailable("analysis providers are turned off (AVGEN_MUSIC_PROVIDERS=off)");
    }
    if (ap::macOsMajorVersion() < ap::kMinimumMacOsMajor) {
        return unavailable("Apple's music analysis needs macOS " + std::to_string(ap::kMinimumMacOsMajor) + " or later");
    }
    const auto helper = helperPath();
    if (!helper) {
        return unavailable("the Apple music helper is not installed");
    }
    // The helper's own bytes name it (a small file), and the macOS build says which framework answered.
    auto sum = sha256File(*helper);
    if (!sum) {
        return unavailable("the Apple music helper cannot be read: " + sum.error().message);
    }
    return "avgen_apple_music " + sum->substr(0, 12) + ", macOS " + sysctlText("kern.osproductversion") + " (" +
           sysctlText("kern.osversion") + ")";
}

// The song as a WAV in the system's temporary folder, for the helper to read; removed when the call ends, whatever
// happens.
struct TempWav {
    fs::path path;
    ~TempWav() {
        std::error_code ec;
        if (!path.empty()) {
            fs::remove(path, ec);
        }
    }
};

Outcome<ap::AppleAnalysis> runApple(const audio::AudioFile& song, const RunControl& control) {
    const auto helper = helperPath();
    if (!helper) {
        return unavailable("the Apple music helper is not installed");
    }
    static std::atomic<unsigned> counter{0};
    std::error_code ec;
    TempWav wav;
    wav.path = fs::temp_directory_path(ec) / ("avgen-song-" + std::to_string(::getpid()) + "-" +
                                              std::to_string(counter.fetch_add(1)) + ".wav");
    if (auto r = song.writeWav(wav.path); !r) {
        return unavailable("the song could not be written for the helper: " + r.error().message);
    }
    ap::Options options;
    options.helper = *helper;
    options.timeoutSeconds = ap::timeoutFor(song.durationSeconds());
    options.workDir = wav.path.parent_path();
    options.runner = [](const std::vector<std::string>& argv, const fs::path& workDir, const std::atomic<bool>* cancel,
                        double timeout) -> Result<ap::ChildResult> {
        auto ran = runProcess(argv, workDir, cancel, timeout);
        if (!ran) {
            return std::unexpected(ran.error());
        }
        return ap::ChildResult{ran->exitCode, ran->timedOut, ran->cancelled, std::move(ran->out), std::move(ran->err)};
    };
    return ap::analyse(wav.path, options, control);
}

} // namespace

// A provider that throws is a provider that is not available: nothing escapes into the job.
template <typename R, typename... A>
std::function<R(A...)> guarded(R (*fn)(A...), const char* who) {
    return [fn, who](A... args) -> R {
        try {
            return fn(args...);
        } catch (const std::exception& e) {
            log::warn("{} failed unexpectedly: {}", who, e.what());
        } catch (...) {
            log::warn("{} failed unexpectedly", who);
        }
        return unavailable(std::string(who) + " failed unexpectedly");
    };
}

music::SongProviders makeSongProviders() {
    music::SongProviders p;
    p.beatThis.version = guarded(beatThisVersion, "Beat This!");
    p.beatThis.run = guarded(runBeatThis, "Beat This!");
    p.apple.version = guarded(appleVersion, "Apple's music analysis");
    p.apple.run = guarded(runApple, "Apple's music analysis");
    return p;
}

} // namespace avgen::app
