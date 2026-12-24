#include "music/providers/apple_music.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string_view>

#include <sys/sysctl.h>
#include <unistd.h>

namespace avgen::music::providers::apple {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kFormat = "avgen-apple-music";
constexpr int kVersion = 1;

std::string tail(const std::string& text) {
    // The last line the helper wrote is its own message; a long dump is cut to something a log line can hold.
    std::string t = text;
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) {
        t.pop_back();
    }
    const std::size_t nl = t.rfind('\n');
    if (nl != std::string::npos) {
        t.erase(0, nl + 1);
    }
    if (t.size() > 200) {
        t.erase(200);
    }
    return t;
}

bool finite(const json& v) { return v.is_number() && std::isfinite(v.get<double>()); }

} // namespace

double timeoutFor(double songSeconds) {
    const double d = std::isfinite(songSeconds) ? std::max(0.0, songSeconds) : 0.0;
    return std::clamp(60.0 + 0.5 * d, 120.0, 1800.0);
}

std::optional<fs::path> locateHelper(const fs::path& dir) {
    const fs::path p = dir / kHelperName;
    std::error_code ec;
    if (fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0) {
        return p;
    }
    return std::nullopt;
}

int macOsMajorVersion() {
    char buf[64] = {};
    std::size_t len = sizeof buf;
    if (::sysctlbyname("kern.osproductversion", buf, &len, nullptr, 0) != 0) {
        return 0;
    }
    return std::atoi(buf);
}

Outcome<AppleAnalysis> parseHelperOutput(const std::string& text) {
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return unavailable("the Apple music helper's output is not JSON");
    }
    if (j.value("format", "") != kFormat) {
        return unavailable("the output is not the Apple music helper's");
    }
    if (!j.contains("version") || !j["version"].is_number_integer() || j["version"].get<int>() != kVersion) {
        return unavailable("the Apple music helper's output has a version this build does not read");
    }
    AppleAnalysis out;
    auto spans = [&](const char* key, auto&& each) -> std::optional<std::string> {
        if (!j.contains(key)) {
            return std::nullopt;
        }
        if (!j[key].is_array()) {
            return std::string(key) + " is not a list";
        }
        for (const json& e : j[key]) {
            if (!e.is_object() || !e.contains("start") || !e.contains("end") || !finite(e["start"]) ||
                !finite(e["end"]) || e["start"].get<double>() < 0.0 || e["end"].get<double>() <= e["start"].get<double>()) {
                return std::string(key == std::string("sections") ? "a section" : "a key range") +
                       " has times that make no sense";
            }
            if (auto err = each(e)) {
                return err;
            }
        }
        return std::nullopt;
    };
    if (auto err = spans("sections", [&](const json& e) -> std::optional<std::string> {
            out.sections.push_back({e["start"].get<double>(), e["end"].get<double>()});
            return std::nullopt;
        })) {
        return unavailable("bad section data: " + *err);
    }
    if (auto err = spans("keys", [&](const json& e) -> std::optional<std::string> {
            const std::string tonic = e.value("tonic", "");
            const std::string mode = e.value("mode", "");
            if (tonic.empty() || (mode != "major" && mode != "minor")) {
                return std::string("a key range has no tonic or mode");
            }
            out.keys.push_back({e["start"].get<double>(), e["end"].get<double>(), tonic, mode});
            return std::nullopt;
        })) {
        return unavailable("bad key data: " + *err);
    }
    for (const char* key : {"beats", "bars"}) {
        if (!j.contains(key)) {
            continue;
        }
        if (!j[key].is_array()) {
            return unavailable(std::string("bad beat data: ") + key + " is not a list");
        }
        std::vector<double>& dst = std::string(key) == "beats" ? out.beats : out.bars;
        for (const json& v : j[key]) {
            if (!finite(v) || v.get<double>() < 0.0) {
                return unavailable(std::string("bad beat data: ") + key + " holds a value that is not a time");
            }
            dst.push_back(v.get<double>());
        }
        if (!std::is_sorted(dst.begin(), dst.end())) {
            return unavailable(std::string("bad beat data: ") + key + " are out of order");
        }
    }
    if (j.contains("bpm") && !j["bpm"].is_null()) {
        if (!finite(j["bpm"]) || j["bpm"].get<double>() <= 0.0) {
            return unavailable("bad beat data: the tempo is not a number");
        }
        out.bpm = j["bpm"].get<double>();
    }
    if (j.contains("unavailable") && j["unavailable"].is_array()) {
        for (const json& u : j["unavailable"]) {
            if (u.is_object()) {
                out.unavailable.push_back(u.value("what", "something") + ": " + u.value("reason", "no reason given"));
            }
        }
    }
    out.osVersion = j.value("os", "");
    out.seconds = finite(j.value("seconds", json())) ? j["seconds"].get<double>() : 0.0;
    out.peakMemoryMb = finite(j.value("peakMemoryMb", json())) ? j["peakMemoryMb"].get<double>() : 0.0;
    return out;
}

Outcome<AppleAnalysis> analyse(const fs::path& audio, const Options& options, const RunControl& control) {
    if (control.cancelled()) {
        return cancelledOutcome();
    }
    const int os = options.osMajorVersion > 0 ? options.osMajorVersion : macOsMajorVersion();
    if (os < kMinimumMacOsMajor) {
        return unavailable("Apple's music analysis needs macOS " + std::to_string(kMinimumMacOsMajor) +
                           " or later (this is macOS " + std::to_string(os) + ")");
    }
    std::error_code ec;
    if (options.helper.empty() || !fs::is_regular_file(options.helper, ec)) {
        return unavailable("the Apple music helper is not installed");
    }
    if (::access(options.helper.c_str(), X_OK) != 0) {
        return unavailable("the Apple music helper is not executable");
    }
    if (!options.runner) {
        return unavailable("no way to run the Apple music helper was given");
    }
    control.report(0.0, "asking Apple's music analysis");
    const fs::path workDir = options.workDir.empty() ? fs::temp_directory_path(ec) : options.workDir;
    auto ran = options.runner({options.helper.string(), audio.string()}, workDir, control.cancel, options.timeoutSeconds);
    if (!ran) {
        return unavailable("the Apple music helper could not be started: " + ran.error().message);
    }
    if (ran->cancelled) {
        return cancelledOutcome();
    }
    if (ran->timedOut) {
        return unavailable("the Apple music helper timed out after " +
                           std::to_string(static_cast<int>(std::lround(options.timeoutSeconds))) + " s");
    }
    if (ran->exitCode != 0) {
        std::string why = "the Apple music helper failed (exit " + std::to_string(ran->exitCode) + ")";
        if (const std::string t = tail(ran->err); !t.empty()) {
            why += ": " + t;
        }
        return unavailable(std::move(why));
    }
    auto parsed = parseHelperOutput(ran->out);
    control.report(1.0, "done");
    return parsed;
}

} // namespace avgen::music::providers::apple
