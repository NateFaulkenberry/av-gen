#include "ui/edit/render_edit_logic.hpp"

#include "app/render_settings.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>

namespace avgen::ui::edit {

using nlohmann::json;

int clampQuality(double value) {
    return std::clamp(static_cast<int>(std::lround(value)), kMinQuality, kMaxQuality);
}

double clampSupersample(double value) {
    return std::clamp(std::round(value * 20.0) / 20.0, kMinSupersample, kMaxSupersample);
}

json renderFieldPatch(std::string_view key, const json& was, const json& value) {
    const std::string path = "/render/" + std::string(key);
    return json::array({json{{"op", "test"}, {"path", path}, {"value", was}},
                        json{{"op", "replace"}, {"path", path}, {"value", value}}});
}

std::vector<std::string> aovChoices() {
    std::vector<std::string> out;
    for (const std::string_view name : app::RenderSettings::aovNames()) {
        out.emplace_back(name);
    }
    return out;
}

std::vector<std::string> aovsSelected(const std::string& aovs) {
    std::vector<std::string> wanted;
    std::size_t at = 0;
    while (at <= aovs.size()) {
        const std::size_t comma = aovs.find(',', at);
        std::string name = aovs.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        const std::size_t first = name.find_first_not_of(' ');
        const std::size_t last = name.find_last_not_of(' ');
        name = first == std::string::npos ? std::string{} : name.substr(first, last - first + 1);
        if (!name.empty()) {
            wanted.push_back(std::move(name));
        }
        if (comma == std::string::npos) {
            break;
        }
        at = comma + 1;
    }
    std::vector<std::string> out;
    for (const std::string& known : aovChoices()) {
        if (std::find(wanted.begin(), wanted.end(), known) != wanted.end()) {
            out.push_back(known);
        }
    }
    return out;
}

std::string aovsWith(const std::string& aovs, const std::string& name, bool on) {
    std::vector<std::string> now = aovsSelected(aovs);
    const auto it = std::find(now.begin(), now.end(), name);
    if (on && it == now.end()) {
        now.push_back(name);
    } else if (!on && it != now.end()) {
        now.erase(it);
    }
    std::string out;
    for (const std::string& known : aovChoices()) {
        if (std::find(now.begin(), now.end(), known) != now.end()) {
            out += (out.empty() ? "" : ",") + known;
        }
    }
    return out;
}

std::string aovSupersampleConflict(const std::string& aovs, double supersample) {
    if (supersample > 1.0 && !aovsSelected(aovs).empty()) {
        return "The extra passes can't be made while supersampling is above 1.00x.";
    }
    return {};
}

std::string renderCodecLabel(const std::string& codec) { return "Render codec: " + codec; }
std::string renderQualityLabel(int quality) { return fmt::format("Render quality: {}", quality); }
std::string renderSupersampleLabel(double supersample) { return fmt::format("Render supersample: {:.2f}x", supersample); }
std::string renderAovLabel(const std::string& name, bool on) {
    return fmt::format("Render pass {}: {}", name, on ? "on" : "off");
}

std::vector<std::string> drawDistanceChoices() { return {"tier", "live", "unlimited"}; }
std::string drawDistanceName(const std::string& limits) {
    if (limits == "live") {
        return "As in the viewport";
    }
    if (limits == "unlimited") {
        return "No limit";
    }
    return "As the detail level";
}
std::string videoBackendName(const std::string& backend) {
    return backend == "native" ? "Built in" : backend == "ffmpeg" ? "FFmpeg" : "Automatic";
}
std::vector<std::string> videoBackendChoices() { return {"auto", "native", "ffmpeg"}; }
int clampEncoderThreads(double value) { return std::clamp(static_cast<int>(std::lround(value)), 0, kMaxEncoderThreads); }

std::string renderDrawDistanceLabel(const std::string& limits) { return "Render draw distance: " + drawDistanceName(limits); }
std::string renderBackendLabel(const std::string& backend) { return "Render encoder: " + videoBackendName(backend); }
std::string renderMuxAudioLabel(bool on) { return std::string("Render with the song: ") + (on ? "on" : "off"); }
std::string renderEncoderThreadsLabel(int threads) { return fmt::format("Render encoder threads: {}", threads); }

std::vector<std::string> renderRowPointers() {
    return {"/render/codec",  "/render/quality", "/render/supersample", "/render/aovs",
            "/render/limits", "/render/backend", "/render/muxAudio",    "/render/encoderThreads"};
}

} // namespace avgen::ui::edit
