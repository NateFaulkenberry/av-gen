#pragma once

// The Render workspace's project settings, the logic half, ImGui-free (ADR-2462; plan Phase E, E-14).
//
// Codec, quality, supersample, the AOV set, the draw distance, the video backend, mux audio and the encoder threads are the
// project's `render` block. They are written with
// `document.patch {document: "project"}` (ADR-2397), as the Audio and Timeline tabs write theirs: one patch of the
// block, one history entry named for what changed. Built here as RFC 6902 operations that open with a `test` of the
// value being replaced, so an edit made from a stale read is refused whole instead of landing on another value.

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::edit {

inline constexpr int kMinQuality = 0;   // RenderSettings::quality's range
inline constexpr int kMaxQuality = 100;
inline constexpr double kMinSupersample = 1.0; // 1 is off; the renderer clamps to 2
inline constexpr double kMaxSupersample = 2.0;

[[nodiscard]] int clampQuality(double value);
// Rounded to 0.05, so a drag does not store 1.4999999.
[[nodiscard]] double clampSupersample(double value);

// `replace /render/<key>` guarded by a `test` of `was`. Keys: "codec", "quality", "supersample", "aovs", "limits",
// "backend", "muxAudio", "encoderThreads".
[[nodiscard]] nlohmann::json renderFieldPatch(std::string_view key, const nlohmann::json& was, const nlohmann::json& value);

// What the project's `aovs` comma list names, in the order `RenderSettings::aovNames()` lists them; a name this build
// does not know is dropped (the panel offers only known names).
[[nodiscard]] std::vector<std::string> aovsSelected(const std::string& aovs);
// The list with `name` switched on or off, in canonical order, comma-joined. Empty when none is left.
[[nodiscard]] std::string aovsWith(const std::string& aovs, const std::string& name, bool on);
// Every AOV this build can export.
[[nodiscard]] std::vector<std::string> aovChoices();

// The engine refuses an AOV export combined with supersampling above 1 (an identifier, a normal and a depth edge have no
// correct downsample). The reason, or "" when `aovs` and `supersample` can stand together. The panel disables the control
// that would make the pair and says this beside it, so the refusal is never the first a person hears of it.
[[nodiscard]] std::string aovSupersampleConflict(const std::string& aovs, double supersample);

// The words the `render.limits` setting takes (what the engine's `RenderSettings::validate` accepts), in the order the
// control lists them, and the words a person reads for each.
[[nodiscard]] std::vector<std::string> drawDistanceChoices(); // "tier", "live", "unlimited"
[[nodiscard]] std::string drawDistanceName(const std::string& limits);
// The words the `render.backend` setting takes: "auto", "native", "ffmpeg".
[[nodiscard]] std::vector<std::string> videoBackendChoices();
[[nodiscard]] std::string videoBackendName(const std::string& backend);
inline constexpr int kMaxEncoderThreads = 16; // RenderSettings::encoderThreads' range is 0..16
[[nodiscard]] int clampEncoderThreads(double value);

// The history labels: what a person reads in the History tab.
[[nodiscard]] std::string renderCodecLabel(const std::string& codec);
[[nodiscard]] std::string renderQualityLabel(int quality);
[[nodiscard]] std::string renderSupersampleLabel(double supersample);
[[nodiscard]] std::string renderAovLabel(const std::string& name, bool on);
[[nodiscard]] std::string renderDrawDistanceLabel(const std::string& limits);
[[nodiscard]] std::string renderBackendLabel(const std::string& backend);
[[nodiscard]] std::string renderMuxAudioLabel(bool on);
[[nodiscard]] std::string renderEncoderThreadsLabel(int threads);

// The `render` block's own keys the four rows write, for the landing table.
[[nodiscard]] std::vector<std::string> renderRowPointers();

} // namespace avgen::ui::edit
